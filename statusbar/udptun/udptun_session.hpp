#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Templated TX/RX session loop driven by a Codec.
///
/// The data structures (TxContext, RxContext, LoopState) are non-template
/// — they bundle per-run state (sockets, timerfds, trackers, identities)
/// independent of which codec is in use. The algorithms (send_packet,
/// drain_rx, run_main_loop, finalize_run) are templated on Codec; the
/// codec interface is documented in udptun_codec_concept.hpp.
///
/// Header-only: each consumer instantiates the templates against their
/// own Codec type. This keeps codec-method calls fully inlinable on the
/// hot RX path.

#include "statusbar/colbin/colbin_writer.hpp"
#include "statusbar/csv/csv.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_atomic_triple_buffer.hpp"
#include "statusbar/itc/itc_published.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/itc/itc_telemetry_counter.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/net/net.hpp"
#include "statusbar/ptpclient/ptpclient_tai_translator.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/realtime/realtime_clock_line.hpp"
#include "statusbar/realtime/realtime_clock_sample.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/status/catch_or_status.hpp"
#include "statusbar/status/throw_or_abort.hpp"
#include "statusbar/udptun/udptun_clock_gate.hpp"
#include "statusbar/udptun/udptun_codec_concept.hpp"
#include "statusbar/udptun/udptun_csv_record.hpp"
#include "statusbar/udptun/udptun_deadline_timer.hpp"
#include "statusbar/udptun/udptun_identity.hpp"
#include "statusbar/udptun/udptun_loss_snapshot.hpp"
#include "statusbar/udptun/udptun_per_source_tracker.hpp"
#include "statusbar/udptun/udptun_record_sink.hpp"
#include "statusbar/udptun/udptun_redundant_rx.hpp"
#include "statusbar/udptun/udptun_redundant_tx.hpp"
#include "statusbar/udptun/udptun_report.hpp"
#include "statusbar/udptun/udptun_self_timeline.hpp"
#include "statusbar/udptun/udptun_session_helpers.hpp"
#include "statusbar/udptun/udptun_stats.hpp"
#include "statusbar/udptun/udptun_time_source.hpp"
#include "statusbar/udptun/udptun_tx_cursor.hpp"
#include "statusbar/udptun/udptun_tx_history.hpp"
#include "statusbar/udptun/udptun_wire_clock.hpp"

#if defined(__linux__)
#    include "statusbar/gptp/gptp_slave_session.hpp"
#    include "statusbar/udptun/udptun_gptp_clock_source.hpp"
#endif

#include <poll.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <concepts>
#include <cstdint>
#include <cstdio>
#include <iostream>
#include <optional>
#include <ostream>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include <sys/socket.h>
#include <sys/types.h>

namespace statusbar::udptun {

/// Per-run TX state bundled together so send_packet doesn't take a
/// dozen positional parameters. References its dependents — built once
/// at the top of run_normal-style code and passed by const&.
///
/// `tx_buf` is a pre-allocated, pre-zeroed working buffer sized for
/// `header_size + payload_bytes`. send_packet writes only the codec
/// header into it on each tick; the trailing payload bytes stay at
/// zero across the run. Owning the buffer as a fixed-size span (not a
/// vector) keeps the hot TX path allocation-free.
///
/// `tx_failures` is incremented when sendto() returns -1 with
/// MSG_DONTWAIT (e.g. ENOBUFS from a saturated TX queue). Counts both
/// primary and redundant emissions so the reporter can show how many
/// scheduled sends actually made it onto the wire.
struct TxContext
{
    int udp_fd;
    net::SocketAddress const& peer;
    TxIdentityPair const& tx;
    uint32_t tx_interval_us;
    /// Sender-applied offset between acquisition (now_wall) and the
    /// presentation time stamped on the wire: PT = now_wall + WCL.
    /// 0 disables the offset (PT == acquisition).
    int64_t worst_case_latency_ns;
    WireClock const& clock;
    std::span<uint8_t> tx_buf;
    TxHistory& tx_history;
    RedundantTxBuffer& redundant_buffer;
    /// Counter updated only on the TX path; the reporter thread takes
    /// wait-free snapshots via TelemetryCounter::load() — no locking
    /// on the hot send path.
    statusbar::itc::TelemetryCounter<uint64_t>& tx_failures;
    /// Sender's most recently stamped PT, updated by send_packet. Used
    /// by Session<C> as the upper bound for self_redundancy_.flush_all
    /// at end-of-run.
    statusbar::itc::Published<int64_t>& last_tx_pt_ns;
};

/// Per-run RX state for drain_rx, drain_inflight_after_stop and
/// handle_report.
struct RxContext
{
    int udp_fd;
    ieee::Eui64 my_pair_id;
    /// Expected peer address for the source-address gate (Layer 1). When
    /// `source_gate_enabled` is true, drain_rx drops any datagram whose
    /// source host does not match `peer` (host only — NAT may rewrite the
    /// port). Enabled only for a valid *unicast* peer; disabled for
    /// multicast (many legitimate senders, kernel enforces group
    /// membership) and for RX-only nodes with no configured peer.
    net::SocketAddress peer;
    bool source_gate_enabled;
    /// Sender-side WCL — assumed identical to the receiver's local
    /// config because both endpoints in a deployment pick the same
    /// value. Used to recover real one-way transit and RTT from the
    /// wire-relative "lateness vs PT":
    ///   transit = (rx_wall - PT) + WCL
    ///   rtt     = (rx_wall_loopback - PT) + WCL
    /// Without this offset the recorded latencies would all be skewed
    /// by -WCL because the on-wire stamp is PT, not acquisition.
    int64_t worst_case_latency_ns;
    /// Constant offset (signed, ns) added to the cross-clock latency
    /// calculation only — compensates for a known per-deployment bias
    /// between the peer's GM and ours (e.g. two GPS receivers each
    /// disciplined to ~1 µs of TAI but with a known constant residual
    /// between them). 0 = no compensation. Not applied to
    /// self-redundancy / RTT, which use only the local clock.
    int64_t peer_tai_offset_ns;
    WireClock const& clock;
    PerSourceTracker& tracker;
    LatencyStats& rtt_stats;
    RedundantRxTracker& self_redundancy;
    /// Optional per-packet CSV sink. When `csv_sink.ring == nullptr`
    /// (the default), the append is a no-op and the RT path takes no
    /// extra work beyond the null check. The session owns the backing
    /// ring and atomic counter; RxContext just borrows pointers.
    CsvSink csv_sink;
    /// Latest PT observed from any direction, updated by
    /// process_one_rx_datagram. Drives the cutoff for
    /// self_redundancy_.scan. Atomic so the reporter thread can read
    /// it lockless from outside the RX-driving thread.
    statusbar::itc::Published<int64_t>& last_rx_pt_ns;
    /// Which of our own packets can be measured when they come back (see
    /// SelfPacketTimeline). One stamped before the wire clock moved to the
    /// timeline it arrives on is discarded. Null measures every one.
    SelfPacketTimeline const* self_timeline{nullptr};
};

/// The packet about to be sent, numbered @p sequence, is stamped on the
/// wire timeline @p epoch. When that is another than the last packet's,
/// what the receive side holds belongs to the old timeline: the loss
/// tracker starts afresh and the scan reference is cleared. Our packets
/// still on their way are discarded as they arrive (SelfPacketTimeline).
/// @param timeline Which of our packets were stamped on which timeline
/// @param rx The receive side of the same session
/// @param sequence The sequence number of the packet about to be sent
/// @param epoch The timeline of the wire time it is stamped with
inline void follow_wire_timeline(
    SelfPacketTimeline& timeline, RxContext const& rx, uint32_t const sequence, uint64_t const epoch) noexcept
{
    if (!timeline.stamped(sequence, epoch)) {
        return;
    }
    rx.self_redundancy.restart();
    rx.last_rx_pt_ns.publish(0);
}

/// Build and send the redundant copy: replays the primary's `sequence`
/// and `presentation_time_ns` from `replay` but stamps with the
/// redundant identity. Reuses tx_buf in place; the primary already
/// filled bytes [0..header) and zero-padded any payload, and the
/// codec's encode only touches the header.
template <Codec C>
void send_redundant_replay(C const& codec, TxContext const& ctx, RedundantTxBuffer::Entry const& replay) noexcept
{
    codec.encode(ctx.tx_buf, ctx.tx.redundant_id, replay.sequence, WireTimeline::to_ns(replay.stamp()), ctx.tx_interval_us);
    ssize_t const sent =
        ::sendto(ctx.udp_fd, ctx.tx_buf.data(), ctx.tx_buf.size(), MSG_DONTWAIT, ctx.peer.sockaddr(), ctx.peer.length());
    if (sent < 0) {
        ctx.tx_failures.add();
    }
}

/// Encode the primary numbered @p seq, stamped @p presentation_time, and
/// send it. The buffer is zeroed when the session is made and the codec
/// writes only the header, so the payload stays zero through the run.
template <Codec C>
void send_primary(C const& codec, TxContext const& ctx, uint32_t const seq, WireTime const presentation_time) noexcept
{
    codec.encode(ctx.tx_buf, ctx.tx.primary_id, seq, WireTimeline::to_ns(presentation_time), ctx.tx_interval_us);
    ssize_t const sent =
        ::sendto(ctx.udp_fd, ctx.tx_buf.data(), ctx.tx_buf.size(), MSG_DONTWAIT, ctx.peer.sockaddr(), ctx.peer.length());
    if (sent < 0) {
        ctx.tx_failures.add();
    }
}

/// Send the redundant copy of the primary that went out one temporal shift
/// before @p now. Nothing goes while the redundant stream is off, and for
/// the first shift after the start, when no primary is that old yet.
template <Codec C>
void replay_shifted_redundant(C const& codec, TxContext const& ctx, realtime::MonotonicRawClock::time_point const now) noexcept
{
    if (!ctx.tx.redundant_enabled) {
        return;
    }
    // An instant one shift back that the clock cannot hold is before every primary.
    auto const target = realtime::checked_subtract(now.time_since_epoch(), realtime::Nanoseconds{ctx.tx.temporal_shift_ns});
    if (!target.has_value()) {
        return;
    }
    if (auto replay = ctx.redundant_buffer.entry_at_or_before(realtime::MonotonicRawClock::time_point{*target})) {
        send_redundant_replay(codec, ctx, *replay);
    }
}

/// Drain the TX timerfd, send a primary packet, record into both
/// tx_history (for the report path) and redundant_buffer (for the
/// redundant TX path), and conditionally send the redundant replay.
/// Skipped if `synced` is false (the clocks are outside the user's limits, see judge_clocks()).
///
/// On-wire timestamp is the **presentation time**:
/// `PT = wire(now) + worst_case_latency_ns`. The receiver uses
/// PT as the slot key in its redundancy / reordering tracker;
/// reordering within RTT is implicit. With worst_case_latency_ns == 0,
/// PT collapses to the acquisition wall time and the receiver's
/// "lateness" metric (rx_wall - PT) equals real one-way transit.
/// Note the primary numbered @p seq as sent at @p now: the next packet
/// takes the number after it, and the history says how many had gone by
/// that instant.
inline void note_primary_sent(
    TxContext const& ctx,
    std::atomic<uint32_t>& sequence,
    uint32_t const seq,
    realtime::MonotonicRawClock::time_point const now) noexcept
{
    sequence.store(seq + 1, std::memory_order_relaxed);
    ctx.tx_history.record(now, seq + 1);
}

/// Shared TX tail for both send paths: publish the presentation time, encode +
/// sendto the primary, record it for redundancy, replay the temporally-shifted
/// redundant copy, and advance the sequence. @p presentation_time is on the
/// wire's timeline and goes into the packet. @p now is the CLOCK_MONOTONIC_RAW
/// instant the redundancy ring and the transmit history are kept against.
/// The two are different clocks and cannot be passed in each other's place.
template <Codec C>
void emit_packet(
    C const& codec,
    TxContext const& ctx,
    std::atomic<uint32_t>& sequence,
    WireTime const presentation_time,
    realtime::MonotonicRawClock::time_point const now) noexcept
{
    uint32_t const seq = sequence.load(std::memory_order_relaxed);
    ctx.last_tx_pt_ns.publish(WireTimeline::to_ns(presentation_time));
    send_primary(codec, ctx, seq, presentation_time);
    ctx.redundant_buffer.record(now, seq, presentation_time);
    replay_shifted_redundant(codec, ctx, now);
    note_primary_sent(ctx, sequence, seq, now);
}

/// The same in counts of nanoseconds, the form that came first.
template <Codec C>
void emit_packet(
    C const& codec, TxContext const& ctx, std::atomic<uint32_t>& sequence, int64_t presentation_time_ns, int64_t now_mraw) noexcept
{
    emit_packet(codec, ctx, sequence, WireTimeline::from_ns(presentation_time_ns), realtime::MonotonicRawClock::from_ns(now_mraw));
}

/// Send a packet stamped @p scheduled, a wire time the caller made, plus
/// the worst-case latency. @p now is the CLOCK_MONOTONIC_RAW instant the
/// caller read just before the call; it times the redundancy ring and the
/// transmit history. A stamp the wire's timeline cannot hold is not sent,
/// and is counted with the sends that failed.
template <Codec C>
void send_packet_at(
    C const& codec,
    TxContext const& ctx,
    std::atomic<uint32_t>& sequence,
    WireTime const scheduled,
    realtime::MonotonicRawClock::time_point const now) noexcept
{
    auto const presentation_time = presentation_time_after(scheduled, realtime::Nanoseconds{ctx.worst_case_latency_ns});
    if (!presentation_time.has_value()) {
        ctx.tx_failures.add();
        return;
    }
    emit_packet(codec, ctx, sequence, *presentation_time, now);
}

/// Told form: @p now is the CLOCK_MONOTONIC_RAW instant the caller read just
/// before the call, and the packet is stamped with the wire time there.
template <Codec C>
void send_packet(
    C const& codec,
    TxContext const& ctx,
    std::atomic<uint32_t>& sequence,
    bool synced,
    realtime::MonotonicRawClock::time_point const now) noexcept
{
    if (!synced) {
        return;  // no transmit while the clocks are outside the user's limits
    }
    send_packet_at(codec, ctx, sequence, ctx.clock.wire(now).time, now);
}

/// Asking form: reads CLOCK_MONOTONIC_RAW itself and sends at that instant.
template <Codec C>
void send_packet(C const& codec, TxContext const& ctx, std::atomic<uint32_t>& sequence, bool synced) noexcept
{
    send_packet(codec, ctx, sequence, synced, realtime::read_monotonic_raw());
}

/// send_packet_at() with the wire time as a count of nanoseconds, the form
/// that came first. The time is whatever the wire's timeline is, which is
/// gPTP time only where both ends follow one grandmaster.
template <Codec C>
void send_packet_at_gptp(
    C const& codec,
    TxContext const& ctx,
    std::atomic<uint32_t>& sequence,
    int64_t scheduled_gptp_ns,
    realtime::MonotonicRawClock::time_point const now) noexcept
{
    send_packet_at(codec, ctx, sequence, WireTimeline::from_ns(scheduled_gptp_ns), now);
}

/// Asking form: reads CLOCK_MONOTONIC_RAW itself for the ring and the history.
template <Codec C>
void send_packet_at_gptp(C const& codec, TxContext const& ctx, std::atomic<uint32_t>& sequence, int64_t scheduled_gptp_ns) noexcept
{
    send_packet_at_gptp(codec, ctx, sequence, scheduled_gptp_ns, realtime::read_monotonic_raw());
}

/// Self-loopback: this packet's pair-id matches our local pair-id, so
/// it's our own primary or redundant (or legacy single-stream) coming
/// back via the reflector. Primary always feeds rtt_stats and the
/// coverage tracker; a redundant feeds rtt_stats only when it actually
/// rescued a primary loss — that sample's latency is naturally inflated
/// by the temporal shift, which correctly reflects user-visible
/// delivery time on the fallback path.
///
/// The on-wire stamp is the **presentation time**, so the literal
/// `rx_gptp - tx_gptp` is *lateness vs. PT*. To recover real RTT
/// (transit-out + transit-back), the sender adds its own WCL back —
/// the receiver-half of the loop is also our own process, so WCL is
/// known here.
///
/// This form is given the round trip @p rtt already worked out.
template <Codec C>
void route_self_measured(
    C const& codec,
    RxContext const& ctx,
    typename C::DecodedPacket const& p,
    PacketRole const role,
    realtime::Nanoseconds const rtt) noexcept
{
    WireTime const presentation_time = WireTimeline::from_ns(codec.tx_gptp_ns(p));
    if (role == PacketRole::SelfRedundant) {
        if (ctx.self_redundancy.on_redundant(presentation_time)) {
            ctx.rtt_stats.record(rtt.count());
        }
        return;
    }
    if (role == PacketRole::SelfPrimary) {
        ctx.self_redundancy.on_primary(presentation_time);
    }
    // SelfPrimary and SelfLegacy both feed RTT.
    ctx.rtt_stats.record(rtt.count());
}

/// One of our own packets, back at the wire time @p rx_wire. The round
/// trip is worked out here; one that cannot be held leaves the packet out
/// of every figure.
template <Codec C>
void route_self_pair_packet(
    C const& codec,
    RxContext const& ctx,
    typename C::DecodedPacket const& p,
    WireTime const rx_wire,
    PacketRole const role) noexcept
{
    auto const rtt =
        time_on_the_way(WireTimeline::from_ns(codec.tx_gptp_ns(p)), rx_wire, realtime::Nanoseconds{ctx.worst_case_latency_ns});
    if (rtt.has_value()) {
        route_self_measured(codec, ctx, p, role, *rtt);
    }
}

/// The same with the arrival as counts of nanoseconds, the form that came
/// first. The CLOCK_MONOTONIC_RAW count was never used.
template <Codec C>
void route_self_pair_packet(
    C const& codec,
    RxContext const& ctx,
    typename C::DecodedPacket const& p,
    int64_t /*rx_mraw*/,
    int64_t rx_gptp,
    PacketRole role) noexcept
{
    route_self_pair_packet(codec, ctx, p, WireTimeline::from_ns(rx_gptp), role);
}

/// Whether @p role is one of our own packets coming back.
[[nodiscard]] constexpr auto is_self_role(PacketRole const role) noexcept -> bool
{
    return (role == PacketRole::SelfPrimary) || (role == PacketRole::SelfRedundant) || (role == PacketRole::SelfLegacy);
}

/// Whether the stamp of the decoded packet @p pkt can be measured against
/// @p rx_wire, the wire time it arrived at.
///
/// Layer 2: the presentation time is attacker-controlled wire data. It keys
/// the redundancy slot map (negative -> out-of-bounds index) and drives
/// self_redundancy_.scan via last_rx_pt. Anything not plausibly a real
/// GPS-TAI PT is turned away before it is used anywhere. (See
/// presentation_time_plausible.)
///
/// Our own packet, stamped before the wire clock moved to the timeline it
/// arrives on, is turned away too: its stamp and its arrival cannot be
/// compared, and it must not reach the scan reference, the round trip
/// figures or the loss tracker.
template <Codec C>
[[nodiscard]] auto rx_stamp_measurable(
    C const& codec, RxContext const& ctx, typename C::DecodedPacket const& pkt, BoundedWireTime const& rx_wire) noexcept -> bool
{
    if (!presentation_time_plausible(WireTimeline::from_ns(codec.tx_gptp_ns(pkt)), rx_wire.time)) {
        return false;
    }
    bool const ours = is_self_role(codec.classify(pkt, ctx.my_pair_id));
    return !ours || (ctx.self_timeline == nullptr) || ctx.self_timeline->measurable(codec.sequence(pkt), rx_wire.epoch);
}

/// The figure a packet of @p role is recorded with: for one of our own,
/// the round trip; for a remote one, the time on the way from the peer,
/// with the offset between the two ends' TAI put in. Nothing when the
/// figure cannot be held.
[[nodiscard]] inline auto rx_latency(
    RxContext const& ctx, PacketRole const role, WireTime const presentation_time, WireTime const rx_wire) noexcept
    -> std::optional<realtime::Nanoseconds>
{
    auto const own = time_on_the_way(presentation_time, rx_wire, realtime::Nanoseconds{ctx.worst_case_latency_ns});
    if (is_self_role(role) || !own.has_value()) {
        return own;
    }
    return realtime::checked_add(*own, realtime::Nanoseconds{ctx.peer_tai_offset_ns});
}

/// Record one measured packet for the CSV stream and give it to the
/// figures of its role. Remote redundant duplicates are recorded and then
/// dropped, so one logical stream is not counted twice in the per-source
/// list. The record and the per-source list hold counts of nanoseconds,
/// which is where the typed times end.
template <Codec C>
void record_and_route(
    C const& codec,
    RxContext const& ctx,
    typename C::DecodedPacket const& pkt,
    PacketRole const role,
    WireTime const rx_wire,
    realtime::Nanoseconds const latency) noexcept
{
    ctx.csv_sink.append(UdpTunCsvRecord{
        .rx_gptp_ns = WireTimeline::to_ns(rx_wire),
        .presentation_time_ns = codec.tx_gptp_ns(pkt),
        .latency_ns = latency.count(),
        .sender_id = codec.sender_id(pkt),
        .sequence = codec.sequence(pkt),
        .interval_us = codec.announced_interval_us(pkt),
        .role = static_cast<uint8_t>(role),
        ._pad = {},
    });
    if (is_self_role(role)) {
        route_self_measured(codec, ctx, pkt, role, latency);
    } else if (role != PacketRole::RemoteRedundant) {
        ctx.tracker.observe(
            codec.sender_id(pkt),
            codec.sequence(pkt),
            latency.count(),
            WireTimeline::to_ns(rx_wire),
            codec.announced_interval_us(pkt));
    }
}

/// Measure one decoded packet whose stamp can be measured
/// (rx_stamp_measurable) and dispatch it: the scan reference, the record
/// for the CSV stream, and the figures of its role. A packet whose figure
/// cannot be held is counted as invalid and changes nothing else.
/// @param rx_wire The wire time the packet was received at
template <Codec C>
void measure_rx_packet(C const& codec, RxContext const& ctx, typename C::DecodedPacket const& pkt, WireTime const rx_wire) noexcept
{
    WireTime const presentation_time = WireTimeline::from_ns(codec.tx_gptp_ns(pkt));
    PacketRole const role = codec.classify(pkt, ctx.my_pair_id);
    auto const latency = rx_latency(ctx, role, presentation_time, rx_wire);
    if (!latency.has_value()) {
        ctx.tracker.increment_dropped_invalid();
        return;
    }
    if (WireTimeline::to_ns(presentation_time) > ctx.last_rx_pt_ns.load()) {
        ctx.last_rx_pt_ns.publish(WireTimeline::to_ns(presentation_time));
    }
    record_and_route(codec, ctx, pkt, role, rx_wire, *latency);
}

/// Decode one received datagram and dispatch it. Pre-sync packets are
/// discarded (the wire-time source is unreliable before the first sync).
/// A datagram that does not decode, or whose stamp cannot be measured
/// (rx_stamp_measurable), is counted as invalid. @p rx is the
/// CLOCK_MONOTONIC_RAW instant the datagram is received at: the one the
/// caller read for the whole drain, or for this datagram.
template <Codec C>
void process_one_rx_datagram(
    C const& codec,
    RxContext const& ctx,
    std::span<uint8_t const> bytes,
    bool synced,
    realtime::MonotonicRawClock::time_point const rx) noexcept
{
    if (!synced) {
        return;
    }
    auto pkt_or = codec.decode(bytes);
    if (!pkt_or.has_value()) {
        ctx.tracker.increment_dropped_invalid();
        return;
    }
    BoundedWireTime const rx_wire = ctx.clock.wire(rx);
    if (!rx_stamp_measurable(codec, ctx, *pkt_or, rx_wire)) {
        ctx.tracker.increment_dropped_invalid();
        return;
    }
    measure_rx_packet(codec, ctx, *pkt_or, rx_wire.time);
}

/// The same with the arrival as a count of nanoseconds, the form that came first.
template <Codec C>
void process_one_rx_datagram(
    C const& codec, RxContext const& ctx, std::span<uint8_t const> bytes, bool synced, int64_t rx_mraw) noexcept
{
    process_one_rx_datagram(codec, ctx, bytes, synced, realtime::MonotonicRawClock::from_ns(rx_mraw));
}

/// One datagram taken from a socket.
struct TakenDatagram
{
    ssize_t bytes{0};       ///< what recvmsg() gave: 0 or less when there was none
    bool cut_short{false};  ///< it was longer than the buffer, which holds only its start
};

/// Takes one datagram from @p fd into @p buf without waiting, and says in @p src
/// where it came from. A datagram that did not fit is known by the mark the
/// kernel puts in the message's flags. MSG_TRUNC is not passed in to ask for
/// the whole length: not every system honours that, and one that does not
/// gives the mark back on every datagram.
[[nodiscard]] inline auto take_datagram(int const fd, std::span<uint8_t> const buf, net::SocketAddress& src) noexcept
    -> TakenDatagram
{
    src.reset_length();
    struct iovec iov{.iov_base = buf.data(), .iov_len = buf.size()};
    struct msghdr msg{
        .msg_name = src.sockaddr(),
        .msg_namelen = static_cast<socklen_t>(sizeof(struct sockaddr_storage)),
        .msg_iov = &iov,
        .msg_iovlen = 1,
        .msg_control = nullptr,
        .msg_controllen = 0,
        .msg_flags = 0,
    };
    ssize_t const n = ::recvmsg(fd, &msg, MSG_DONTWAIT);
    return {.bytes = n, .cut_short = (msg.msg_flags & MSG_TRUNC) != 0};
}

/// Whether a datagram from @p src goes on to the parser, counting it when it
/// does not.
[[nodiscard]] inline auto datagram_admitted(RxContext const& ctx, net::SocketAddress const& src, bool const cut_short) noexcept
    -> bool
{
    // Layer 1 source-address gate: on a unicast tunnel the only
    // legitimate sender is the configured peer. Drop anything else
    // before it reaches the parser — this is the primary defense
    // against off-path injection on the public-internet socket.
    if (ctx.source_gate_enabled && !same_host(src, ctx.peer)) {
        ctx.tracker.increment_dropped_invalid();
        return false;
    }
    // The datagram was larger than our buffer; the bytes we can see are
    // a prefix only, so we can't decode safely.
    if (cut_short) {
        ctx.tracker.increment_truncated();
        return false;
    }
    return true;
}

/// Drain the UDP socket nonblocking-recvmsg loop. Each successfully
/// received datagram goes through process_one_rx_datagram; recvmsg
/// returning <= 0 (EAGAIN/EINTR or zero-length) ends the loop and
/// returns control to the caller's poll().
///
/// The buffer is sized for jumbo Ethernet (MTU ~9000) so OWLM and
/// AAF-over-Annex-J consumers don't truncate on networks that allow
/// large frames. When a peer sends something even larger than that, the
/// kernel marks the datagram as cut short, and it is counted and skipped
/// (no partial decode).
///
/// rx_mraw is sampled once per drain from CLOCK_MONOTONIC_RAW and used
/// for every packet in the drain. We DO NOT use SO_TIMESTAMPNS_NEW /
/// SO_TIMESTAMPNS: those carry the CLOCK_REALTIME stamp, and a
/// clock_settime step (phc2sys / chronyd / systemd-timesyncd) between
/// arrival and drain corrupts the translation by exactly the step
/// size, producing single-packet latency anomalies. CLOCK_MONOTONIC_RAW
/// is immune to wall-clock discontinuities. The cost is RX-time
/// quantisation to the drain cadence — bounded by one wan_timer tick
/// (default 1 ms), well below any inter-host transit time of interest.
///
/// Reader form: @p receive_time is called once for each datagram, after the
/// datagram has left the socket, and the datagram is received at the
/// CLOCK_MONOTONIC_RAW instant it returns. A caller that wants one instant
/// for the whole drain uses the told form below.
template <Codec C, realtime::ReadsClock<realtime::MonotonicRawClock> ReceiveTime>
void drain_rx(C const& codec, RxContext const& ctx, bool synced, ReceiveTime receive_time) noexcept
{
    std::array<uint8_t, 9216> buf{};

    while (true) {
        net::SocketAddress src{};
        TakenDatagram const taken = take_datagram(ctx.udp_fd, buf, src);
        if (taken.bytes <= 0) {
            return;
        }
        if (!datagram_admitted(ctx, src, taken.cut_short)) {
            continue;
        }
        realtime::MonotonicRawClock::time_point const rx = receive_time();
        process_one_rx_datagram(codec, ctx, std::span<uint8_t const>{buf}.first(static_cast<size_t>(taken.bytes)), synced, rx);
    }
}

/// Told form: @p now is the CLOCK_MONOTONIC_RAW instant the caller read just
/// before the call, and every datagram taken in this drain is received then.
template <Codec C>
void drain_rx(C const& codec, RxContext const& ctx, bool synced, realtime::MonotonicRawClock::time_point const now) noexcept
{
    drain_rx(codec, ctx, synced, [now]() noexcept { return now; });
}

/// Asking form: reads CLOCK_MONOTONIC_RAW itself, once, for the receive time.
template <Codec C>
void drain_rx(C const& codec, RxContext const& ctx, bool synced) noexcept
{
    drain_rx(codec, ctx, synced, realtime::read_monotonic_raw());
}

/// Post-Ctrl-C drain: keep accepting RX packets for one grace window
/// so packets still in flight at stop can arrive before the final
/// summary classifies them as missing. A second SIGINT (EINTR on poll)
/// breaks the drain early.
///
/// This is a loop of its own, so it is given what it needs: @p read_now
/// returns the CLOCK_MONOTONIC_RAW instant, for the window's end, and is
/// called once at the start and once after each wait; @p drain empties the
/// socket @p udp_fd, and is called each time the socket has something.
/// @p window is how long the drain lasts.
template <realtime::ReadsClock<realtime::MonotonicRawClock> ReadNow, std::invocable Drain>
void drain_inflight_after_stop(int const udp_fd, realtime::Nanoseconds const window, ReadNow read_now, Drain drain) noexcept
{
    realtime::MonotonicRawClock::time_point const drain_until = instant_after(read_now(), window);
    while (read_now() < drain_until) {
        pollfd pfd{.fd = udp_fd, .events = POLLIN, .revents = 0};
        int const rv = ::poll(&pfd, 1, /*timeout_ms*/ 50);
        if ((rv > 0) && ((pfd.revents & POLLIN) != 0)) {
            drain();
        } else if ((rv < 0) && (errno == EINTR)) {
            break;
        }
    }
}

/// The same with the window as a count of nanoseconds, the form that came first.
template <realtime::ReadsClock<realtime::MonotonicRawClock> ReadNow, std::invocable Drain>
void drain_inflight_after_stop(int const udp_fd, int64_t const drain_ns, ReadNow read_now, Drain drain) noexcept
{
    drain_inflight_after_stop(udp_fd, realtime::Nanoseconds{drain_ns}, std::move(read_now), std::move(drain));
}

/// The same drain, reading CLOCK_MONOTONIC_RAW itself.
template <Codec C>
void drain_inflight_after_stop(C const& codec, RxContext const& ctx, bool synced, realtime::Nanoseconds const window) noexcept
{
    drain_inflight_after_stop(
        ctx.udp_fd,
        window,
        []() noexcept { return realtime::read_monotonic_raw(); },
        [&codec, &ctx, synced]() noexcept { drain_rx(codec, ctx, synced); });
}

/// The same with the window as a count of nanoseconds, the form that came first.
template <Codec C>
void drain_inflight_after_stop(C const& codec, RxContext const& ctx, bool synced, int64_t drain_ns) noexcept
{
    drain_inflight_after_stop(codec, ctx, synced, realtime::Nanoseconds{drain_ns});
}

// ---------------------------------------------------------------------------
// Session<C> — owning struct for a udptun run.
// ---------------------------------------------------------------------------

/// Static configuration for a udptun Session — transport, timing, payload,
/// identity-discovery inputs, and tracking caps. Codec-agnostic.
struct SessionConfig
{
    // Transport
    std::string interface;  ///< empty = wildcard bind, no SO_BINDTODEVICE
    std::string peer_host;  ///< empty when tx_interval_us == 0 (RX only)
    uint16_t peer_port{0};
    uint16_t local_port{0};
    bool ipv6{false};
    int dscp{-1};  ///< -1 disables DSCP
    int mcast_ttl{1};

    // Timing
    uint64_t tx_interval_us{100'000};  ///< 0 = RX only
    uint64_t report_interval_us{1'000'000};

    /// Sender-applied offset between acquisition (now_wall) and the
    /// presentation time stamped on the wire: PT = now_wall + WCL.
    /// 0 disables the offset (PT == acquisition; receiver's lateness
    /// metric equals real one-way transit).
    int64_t worst_case_latency_ns{0};

    /// Constant signed offset (ns) added to cross-clock one-way latency
    /// measurements. Compensates for a known per-deployment bias between
    /// the peer's grandmaster TAI and ours (typical: two GPS-disciplined
    /// GMs that each track TAI to ~1 µs but with a small residual offset
    /// between them). Sign convention: positive when the peer's clock
    /// leads ours, i.e. add this value to recover real transit time.
    /// 0 = no compensation; only applied to RemotePrimary / RemoteLegacy
    /// packets, never to RTT or self-redundancy.
    int64_t peer_tai_offset_ns{0};

    /// Translate the wire timeline to absolute GPS-TAI. The master clock
    /// (ptp4l-fed PHC / gPTP slave) keeps its ns-class short-term
    /// stability, but its epoch is whatever the local (free-running
    /// switch) GM advertises — NOT TAI. When enabled, a
    /// ptpclient::GpsTaiTranslator tracks (master − CLOCK_REALTIME) with
    /// a 3-state Kalman filter (CLOCK_REALTIME is chrony-disciplined to
    /// the site's GPS NTP source) and every on-wire timestamp — PT on TX,
    /// rx_gptp on RX — is mapped master→TAI. Two sites doing the same
    /// thing share one absolute timeline, so cross-site one-way latency
    /// is directly meaningful. In realtime mode the master IS
    /// CLOCK_REALTIME, so this degenerates to "+ tai_minus_utc_ns" (UTC
    /// wire → TAI wire). Neither ptp4l, the PHC, nor kernel TAI is
    /// touched.
    bool wire_clock_gps_tai{false};

    /// TAI − UTC in ns, applied manually (37 s, in force since
    /// 2017-01-01). Only used when wire_clock_gps_tai is set.
    int64_t tai_minus_utc_ns{37'000'000'000LL};

    /// The largest worst-case error of the master clock link (the gPTP
    /// slave's bridge, or the ptp4l PHC bridge) the session measures and
    /// transmits on. The link keeps converting with the rate and offset it
    /// had when synchronization is interrupted, and its error grows from
    /// then; the session runs on until the error passes this limit, and
    /// resumes when synchronization brings it back inside. Negative takes
    /// any bounded link. Not consulted by the realtime time source, which
    /// has no master link.
    int64_t max_clock_error_ns{DEFAULT_MAX_CLOCK_ERROR_NS};

    /// The largest worst-case error of the system clock the session runs
    /// on, when the wire timeline is made from it (wire_clock_gps_tai, or
    /// the realtime time source). 0 reports the bound without enforcing
    /// one: a figure measured on one machine's own clock does not depend
    /// on it, only a figure compared across sites does.
    int64_t max_utc_error_ns{0};

    /// How fast the system clock's worst-case error grows from the last
    /// update by its time daemon, in parts per billion.
    uint32_t utc_holdover_drift_ppb{realtime::DEFAULT_HOLDOVER_DRIFT_PPB};

    /// An error of the system clock that its own report does not show, in
    /// nanoseconds, added to its bound at every update: what lies between
    /// the time source and this clock that the time daemon does not
    /// measure. See realtime::UtcClockQualityTracker::Config::fixed_error.
    int64_t utc_fixed_error_ns{0};

    // Payload size past the codec header.
    uint32_t payload_bytes{0};

    // Wire-time source: gPTP slave (default), ptp4l-fed PHC, or
    // CLOCK_REALTIME. The Session sets up the source in its
    // constructor — doing it inside Session (rather than handing in a
    // pre-emplaced optional) avoids moving non-movable resources like
    // gptp::SlaveSession.
    TimeSourceConfig time_source{};

    // Tracking caps + histogram config.
    size_t max_sources{32};
    statusbar::stats::AtomicHistogramConfig latency_hist{};

    /// Optional pre-opened, already-bound UDP fd. When valid, setup_udp
    /// adopts it (non-blocking is set, BINDTODEVICE / multicast are still
    /// applied, but no fresh socket is created or bound). Used by tools
    /// that performed a STUN rendezvous and want to keep the same source
    /// port + NAT mapping. Ownership transfers via std::move into
    /// SessionConfig and from there into Session; on Session ctor failure
    /// the FileDescriptor's destructor closes the fd cleanly.
    net::FileDescriptor preopened_udp{};

    /// Optional tripwire / wake-latency diagnostics for the realtime
    /// timer thread. When engaged, run_realtime() constructs an owned
    /// TripwireMonitor from this config, wraps each tick in a
    /// ScopedTripwireObserver, and a tripwire fire propagates as a
    /// TripwireFiredException that unwinds the timer thread cleanly.
    /// std::nullopt = no tripwire monitor, no diagnostics.
    std::optional<realtime::TraceConfig> trace{};

    /// Bridge-stability gate. Bootstrap waits indefinitely (until
    /// stop) for the gPTP↔mraw bridge to produce N consecutive anchor
    /// refreshes whose rate_offset_ppt and offset both stay within
    /// the configured spread thresholds. Until this gate releases,
    /// the realtime timer doesn't start, so no OWLM TX happens with
    /// a stale or wandering bridge mapping.
    /// Defaults: 16 samples, 3.0 ppm rate spread, 100 µs offset spread.
    /// Field testing on RPi5 shows the bridge has unsmoothed
    /// per-sample rate noise with periodic bursts to ±15 ppm; clean
    /// stretches sit around 1–2 ppm spread. 3 ppm separates the two.
    int bridge_stable_samples{16};
    double bridge_stable_rate_ppm{3.0};
    int64_t bridge_stable_offset_ns{100'000};

    /// Realtime timer for the WAN transport loop (Linux + gPTP only).
    /// When `period_ns > 0` and gPTP is locked, Session::run() drives
    /// the poll loop from a `realtime::Timer` thread aligned to the
    /// gPTP clock domain. Each tick: drain RX, dispatch gPTP fds, tick
    /// gPTP, optionally TX. Decoupled from `tx_interval_us` — TX fires
    /// only every `tx_interval_us / (wan_timer.period_ns / 1000)`
    /// ticks. `period_ns == 0` falls back to the portable poll loop
    /// driven by DeadlineTimer + monotonic clock. The `name` field is
    /// overridden internally to "udptun_rt"; everything else (cpu,
    /// priority, busy_wait, histograms…) is honored.
    realtime::TimerConfig wan_timer{.period_ns = 1'000'000};

    /// Path for the per-packet CSV stream. Empty (the default) disables
    /// the feature; no file is opened and the RX hot path does only a
    /// null-pointer check per packet. When non-empty, Session opens the
    /// file in its constructor and runs a low-priority writer thread
    /// that drains an SPSC ring fed by the RX path — so the realtime
    /// timer thread never blocks on disk I/O. Stops + joins the writer
    /// inside flush_csv().
    std::string csv_output_path{};
    /// Path for a per-packet binary stream (.colbin). Empty (default)
    /// disables. Shares the SPSC ring with the CSV path; the same
    /// writer thread drains and writes to whichever sinks are enabled.
    /// The on-disk row is a memcpy of UdpTunCsvRecord (48 bytes/row),
    /// mmap-appended for negligible per-packet write cost.
    std::string bin_output_path{};
    /// Pre-allocated colbin capacity in bytes. The writer maps this in full at
    /// start and NEVER grows (no mid-run mremap that would stall the data
    /// plane); writing past it stops recording with capacity_exceeded. Default
    /// = `default_colbin_capacity_bytes` (15 min @ 96 kHz). Size for the run.
    uint64_t bin_capacity_bytes{default_colbin_capacity_bytes};
};

/// Single-threaded udptun session. Owns every per-run resource that used
/// to live on the stack of a tool's `run_normal` (UDP socket, periodic
/// timerfds, RX/TX trackers, redundancy buffers, gPTP slave). Provides
/// `run(stop)` to drive the poll loop, `drain_after_stop` for
/// post-shutdown RX drain, and report/finalize methods that surface the
/// accumulated stats.
///
/// Non-copyable, non-movable: members hold references / atomics / fds
/// that don't tolerate relocation. Heap-allocate if the owner needs
/// runtime polymorphism over codec types.
template <Codec C>
class Session
{
  public:
    /// Caller-supplied codec-specific identity builder. Session calls
    /// this once during construction with the locally discovered MAC;
    /// the callback returns the codec's TxIdentityPair (primary_id,
    /// redundant_id, redundant_enabled, temporal_shift_ns) and the
    /// canonical pair_id used to detect self-loopback. Codec-specific
    /// helpers like `owlm::make_owlm_eui64` and `owlm::eui64_pair_id`
    /// live in the calling tool, not here.
    using IdentityBuilder = statusbar::sg14::inplace_function<std::pair<TxIdentityPair, ieee::Eui64>(ieee::Eui48 const&), 64>;

    /// Construct a fully-initialised session. Performs (in order):
    ///   1. local-identity discovery — starts a gPTP slave session if
    ///      configured, or reads the MAC directly via SIOCGIFHWADDR.
    ///   2. codec-specific identity construction via `build_identity`.
    ///   3. UDP socket bind + multicast setup if `peer` is multicast.
    ///   4. periodic timerfd creation for TX (if tx_interval_us > 0)
    ///      and the report ticker.
    /// Throws std::system_error on any step's failure. The gPTP slave
    /// session is owned in place as a member; SlaveSession is
    /// non-movable, which is why it's set up inside the constructor
    /// rather than passed in.
    Session(SessionConfig cfg, C codec, IdentityBuilder build_identity)
        : cfg_{std::move(cfg)}
        , codec_{std::move(codec)}
        , tracker_{cfg_.latency_hist, cfg_.max_sources}
        , rtt_stats_{cfg_.latency_hist}
        , tx_buf_(codec_.header_size() + cfg_.payload_bytes, uint8_t{0})
        , self_redundancy_{slot_width_for_tracker(cfg_.tx_interval_us)}
        , record_sink_{cfg_.csv_output_path, cfg_.bin_output_path, cfg_.bin_capacity_bytes}
    {
        adopt_identity(build_identity);
        setup_wire_clock();
        setup_udp();
        arm_timers();
        // The per-packet recorder (CSV/colbin ring + writer thread) is the record_sink_
        // member: it opened its files and started its thread during member init, and
        // its dtor stops+joins on destruction or a throw here (RAII replaces the old
        // "start the thread last, join it by hand" dance).
    }

    Session(Session const&) = delete;
    auto operator=(Session const&) -> Session& = delete;
    Session(Session&&) = delete;
    auto operator=(Session&&) -> Session& = delete;

    /// Drive the session loop until `stop` is set. On Linux with a
    /// configured wan_timer (period_ns > 0) and a master-clock source
    /// (gptp-slave or ptp4l), dispatches to the realtime::Timer-driven
    /// path (run_realtime). Otherwise falls through to the portable
    /// DeadlineTimer + poll loop (run_polling).
    void run(statusbar::itc::StopToken& stop)
    {
#if defined(__linux__)
        if (cfg_.wan_timer.period_ns > 0 && (gptp_session_.has_value() || ptp4l_ctx_.has_value())) {
            run_realtime(stop);
            return;
        }
#endif
        run_polling(stop);
    }

    /// Portable polling loop: build pollfd array, poll() with the
    /// nearest DeadlineTimer's deadline as timeout, dispatch any ready
    /// fds, fire any due timers. Used on macOS and on Linux when
    /// wan_timer.period_ns == 0 or gPTP isn't available.
    void run_polling(statusbar::itc::StopToken& stop)
    {
        TxContext const tx_ctx = build_tx_context();
        RxContext const rx_ctx = build_rx_context();

        while (!stop.stop_requested()) {
            auto fds = build_session_pollfds();
            if (!poll_until_due(fds)) {
                continue;
            }
            bool const usable = serve_ready(fds, rx_ctx);
            serve_timers(tx_ctx, rx_ctx, usable);
        }
    }

    /// Wait in poll() for a ready fd or the nearest DeadlineTimer.
    /// @return False when a signal interrupted the wait: nothing to serve
    [[nodiscard]] auto poll_until_due(SessionPollFds& fds) noexcept -> bool
    {
        auto const earliest = earlier_deadline(tx_timer_.next_deadline(), report_timer_.next_deadline());
        int const timeout_ms = deadline_to_poll_timeout_ms(realtime::read_monotonic_raw(), earliest, /*max_ms=*/100);
        int const rv = ::poll(fds.data(), fds.size(), timeout_ms);
        return !(rv < 0 && errno == EINTR);
    }

    /// Judge the clocks, then dispatch every ready fd: gPTP to the slave,
    /// the UDP socket to the RX drain. Ends with the slave's periodic tick.
    /// @return The verdict on the clocks, for what the caller does next
    auto serve_ready(SessionPollFds const& fds, RxContext const& rx_ctx) noexcept -> bool
    {
        auto const now = std::chrono::steady_clock::now();
        bool const usable = judge_clocks(realtime::read_monotonic_raw());
        for (auto const& pfd : fds) {
            if ((pfd.revents & POLLIN) == 0) {
                continue;
            }
            if (gptp_dispatch_if_owned(pfd.fd, now)) {
                continue;
            }
            if (pfd.fd == udp_.get()) {
                drain(rx_ctx, usable);
            }
        }
        gptp_periodic_tick(now);
        return usable;
    }

    /// The polling loop's due work: the periodic samples, a packet when the
    /// TX timer fired, the report when its timer did.
    void serve_timers(TxContext const& tx_ctx, RxContext const& rx_ctx, bool const usable) noexcept
    {
        realtime::MonotonicRawClock::time_point const timers_now = realtime::read_monotonic_raw();
        periodic_samples(timers_now);
        if (tx_timer_.consume_due(timers_now) > 0) {
            // The clocks are read whether or not a packet goes out: nothing
            // is sent while they are outside the user's limits.
            realtime::MonotonicRawClock::time_point const now = read_now();
            if (usable) {
                send_stamped(tx_ctx, rx_ctx, now);
            }
        }
        if (report_timer_.consume_due(timers_now) > 0) {
            handle_report_tick();
        }
    }

    /// Stamp one packet with the wire time at @p now and send it. The
    /// wire time names its timeline, which is followed first.
    void send_stamped(TxContext const& tx_ctx, RxContext const& rx_ctx, realtime::MonotonicRawClock::time_point const now) noexcept
    {
        BoundedWireTime const wire = clock_.wire(now);
        follow_wire_timeline(self_timeline_, rx_ctx, sequence_.load(std::memory_order_relaxed), wire.epoch);
        send_packet_at(codec_, tx_ctx, sequence_, wire.time, now);
    }

#if defined(__linux__)
    /// Realtime-timer-driven loop. The `realtime::Timer` runs in its
    /// own SCHED_FIFO thread, fires the callback at master-clock-aligned
    /// deadlines, and never does IO. Each tick:
    ///   1. Non-blocking poll(timeout=0) over gPTP + udp fds; dispatch.
    ///   2. gptp_session_->tick(now) (no-op in ptp4l mode).
    ///   3. If the master time has reached the TX cursor, send a
    ///      primary + redundant pair and move the cursor to the next
    ///      multiple of cfg.tx_interval_us (see TxCursor). This
    ///      decouples the TX cadence from the tick cadence:
    ///      --wan_timer.period_ns=1000000 plus --tx-interval-us=100000
    ///      means "drain RX every 1ms, transmit every 100ms".
    ///
    /// The clock under the realtime::Timer differs by mode:
    ///   - gptp-slave: LineClock<GptpClock<0>> on the rated line of the
    ///                 in-process gPTP slave's bridge.
    ///   - ptp4l:      LineClock<GptpClock<0>> on the PHC line of the
    ///                 regression bridge over /dev/ptpN.
    ///
    /// A separate reporter thread polls stats every report_interval_us
    /// and prints — so the RT callback itself stays IO-free.
    void run_realtime(statusbar::itc::StopToken& stop)
    {
        using namespace statusbar::realtime;

        // gptp-slave needs a bridge-stable warmup before the timer
        // starts; ptp4l mode skips it because setup_ptp_app_with_fallback
        // already blocked until the regression bridge is healthy.
        if (gptp_session_.has_value()) {
            if (!warmup_gptp_slave_bridge(stop)) {
                return;  // stop requested mid-warmup
            }
        }

        int64_t const tx_interval_ns = interval_from_us(cfg_.tx_interval_us).count();

        // The first TX is due at the next tx-interval boundary in master
        // time, and each one after it at the next. tx_interval_ns == 0
        // disables TX entirely (RX-only run).
        tx_cursor_.start(consume_master(), realtime::Nanoseconds{tx_interval_ns});

        if (gptp_session_.has_value()) {
            run_realtime_with_adapter(stop, tx_interval_ns, LineClock<GptpClock<0>>{gptp_session_->bridge().gptp_line()});
        } else if (ptp4l_ctx_.has_value()) {
            run_realtime_with_adapter(stop, tx_interval_ns, LineClock<GptpClock<0>>{ptp4l_ctx_->bridge->phc_line()});
        }
    }

    /// gptp-slave-specific bootstrap: drive gPTP to sync from the main
    /// thread before spawning the realtime timer. realtime::Timer's
    /// wait_until_ready blocks the timer thread until the adapter is
    /// healthy — but the adapter only becomes healthy when gPTP
    /// processes incoming messages, and those are processed via
    /// gptp_session_->dispatch() which the RT callback owns. Without
    /// this bootstrap, the timer would wait for sync forever while
    /// gPTP messages piled up undrained.
    ///
    /// Exit condition: the bridge has produced N consecutive anchor
    /// refreshes whose cached rate_offset_ppt and offset stay inside
    /// the configured spreads. The gptp::GptpTimeBridge stores the
    /// most recent sample's rate without any smoothing, so during the
    /// servo's initial pull-in (or after a clock_settime fallback)
    /// the cached rate can swing tens of ppm sample-to-sample. Calls
    /// to to_gptp_rated()/from_gptp_rated() during that window
    /// translate timestamps wrong by milliseconds-to-seconds, which
    /// corrupts both PT (sender side) and rx_gptp (receiver side)
    /// for OWLM measurement. We block here until the rolling window
    /// of `bridge_stable_samples` recent samples has spread inside
    /// `bridge_stable_rate_ppm` and `bridge_stable_offset_ns`. Block
    /// forever until satisfied — Ctrl-C still exits via `stop`.
    ///
    /// @return true on warm-up success, false if `stop` fired first.
    [[nodiscard]] auto warmup_gptp_slave_bridge(statusbar::itc::StopToken& stop) -> bool
    {
        BridgeStabilityWindow window{
            cfg_.bridge_stable_samples,
            static_cast<int64_t>(cfg_.bridge_stable_rate_ppm * 1'000'000.0),
            cfg_.bridge_stable_offset_ns};
        RxContext const rx_ctx = build_rx_context();
        while (!stop.stop_requested() && !bridge_warmed_up(window)) {
            warmup_poll_once(rx_ctx);
        }
        return !stop.stop_requested();
    }

    /// Gives @p window the bridge's latest anchor, once the slave is synced.
    [[nodiscard]] auto bridge_warmed_up(BridgeStabilityWindow& window) -> bool
    {
        if (!gptp_session_->synced()) {
            return false;
        }
        auto const& bridge = gptp_session_->bridge();
        return window.add(bridge.last_anchor_gptp_ns(), bridge.rate_offset_ppt(), bridge.offset());
    }

    /// One poll of the warm-up, 50 ms at most: gPTP's sockets are served, and the tunnel's is
    /// drained so the kernel's buffer does not back up. What is drained is discarded, since the
    /// clocks are not usable yet.
    void warmup_poll_once(RxContext const& rx_ctx)
    {
        auto fds = build_session_pollfds();
        int const rv = ::poll(fds.data(), fds.size(), /*timeout_ms*/ 50);
        if ((rv < 0) && (errno == EINTR)) {
            return;
        }
        auto const now = std::chrono::steady_clock::now();
        for (auto const& pfd : fds) {
            warmup_serve(pfd, now, rx_ctx);
        }
        gptp_periodic_tick(now);
    }

    void warmup_serve(pollfd const& pfd, std::chrono::steady_clock::time_point const now, RxContext const& rx_ctx)
    {
        if ((pfd.revents & POLLIN) == 0) {
            return;
        }
        if (gptp_dispatch_if_owned(pfd.fd, now)) {
            return;
        }
        if (pfd.fd == udp_.get()) {
            drain(rx_ctx, /*usable=*/false);
        }
    }

    /// One realtime-timer tick: tripwire wake-gate, drain gPTP + udp, periodic gPTP,
    /// GPS-TAI training sample, and (when synced and past the TX cursor) send the next
    /// primary packet, then the tripwire duration-gate. Extracted verbatim from the
    /// timer callback so run_realtime_with_adapter reads as setup + run + teardown; the
    /// former lambda captures are now explicit parameters. @p monitor_ptr is null when
    /// no trace config is active.
    template <typename ClockT>
    void realtime_tick(
        statusbar::realtime::TimerEvent<ClockT> const& event,
        TxContext const& tx_ctx,
        RxContext const& rx_ctx,
        int64_t tx_interval_ns,
        statusbar::realtime::TripwireMonitor* monitor_ptr,
        statusbar::itc::StopToken& stop)
    {
        auto const tripwire_start_ns = wake_gate(event, monitor_ptr, stop);
        if (!tripwire_start_ns) {
            return;  // wake threshold exceeded — abort this tick
        }
        bool const usable = drain_ready(rx_ctx);
        periodic_samples(realtime::read_monotonic_raw());
        if (tx_interval_ns > 0 && usable) {
            send_if_due(tx_ctx, rx_ctx);
        }
        duration_gate(event, monitor_ptr, stop, *tripwire_start_ns);
    }

    /// The tripwire's wake check, at the entry of a tick. Suppressed when
    /// either:
    ///   - stop flag is set (shutdown drain may be slow / blocked),
    ///   - the master clock is outside the session's limit (never
    ///     synchronized, on a new timeline, or coasting for too long:
    ///     the wake error says nothing until it is back inside).
    /// @return The tripwire's start time for duration_gate(), 0 when the
    ///         check was suppressed, or nothing when the wake threshold was
    ///         exceeded and the tick is to be abandoned
    template <typename ClockT>
    [[nodiscard]] auto wake_gate(
        statusbar::realtime::TimerEvent<ClockT> const& event,
        statusbar::realtime::TripwireMonitor* monitor_ptr,
        statusbar::itc::StopToken& stop) -> std::optional<int64_t>
    {
        if (monitor_ptr == nullptr || stop.stop_requested() || !judge_clocks(realtime::read_monotonic_raw())) {
            return 0;
        }
        int64_t const tripwire_start_ns = observe_wake_and_handle_tripwire(*monitor_ptr, event);
        if (tripwire_start_ns == 0) {
            return std::nullopt;
        }
        return tripwire_start_ns;
    }

    /// Drain gPTP + udp non-blocking. timeout_ms=0 means "tell me what's
    /// ready right now"; the timer already slept to the deadline. In ptp4l
    /// mode the gPTP helpers are no-ops (gptp_session_ is empty).
    /// @return The verdict on the clocks
    auto drain_ready(RxContext const& rx_ctx) noexcept -> bool
    {
        auto fds = build_session_pollfds();
        ::poll(fds.data(), fds.size(), /*timeout_ms*/ 0);
        return serve_ready(fds, rx_ctx);
    }

    /// Send the next primary packet when the master clock has reached the
    /// TX cursor.
    void send_if_due(TxContext const& tx_ctx, RxContext const& rx_ctx) noexcept
    {
        // Use the bridge's live master-clock reading, not
        // the event's scheduled.time. realtime::Timer's scheduled
        // time is anchored to adapter.now_ns() at run_loop start and
        // increments by period_ns each tick, but that anchor
        // doesn't track mid-run clock steps (the gPTP slave's
        // clock_settime fallback for large initial offsets
        // bypasses the bridge offset; ptp4l-fed PHC step is
        // similar). The live read is always in the current
        // time domain — at the cost of a clock read per send,
        // we get correct PT values even after a discontinuity.
        // The TX cadence cursor stays in the master (bridge-now)
        // domain. The stamped PT, however, MUST go through the same
        // WireClock path from a RAW instant that RX (ctx.clock.wire_ns(rx_mraw))
        // and the gps-tai training sampler (master_clock_.wire(pair.raw))
        // use. Stamping it from consume_master()
        // instead diverges from master_clock_.wire(now) by a large,
        // PHC-epoch-dependent constant that does NOT cancel in fwd+rev
        // (it produced an impossible negative cross-site RTT on a-e —
        // see ptpclient_tai_translator_test tx_must_share_rx_master_source).
        // In master mode clock_ and master_clock_ share one line, so
        // this also makes RT-mode TX match the portable polling path
        // (send_packet, which stamps via ctx.clock.wire(now)).
        if (tx_cursor_.due(consume_master())) {
            send_stamped(tx_ctx, rx_ctx, read_now());
        }
    }

    /// The tripwire's duration check, at the exit of a tick: gated on the
    /// same conditions as the wake check, so a stop or a clock that left
    /// its limit during the callback suppresses the trip.
    template <typename ClockT>
    void duration_gate(
        statusbar::realtime::TimerEvent<ClockT> const& event,
        statusbar::realtime::TripwireMonitor* monitor_ptr,
        statusbar::itc::StopToken& stop,
        int64_t const tripwire_start_ns)
    {
        if (monitor_ptr != nullptr && tripwire_start_ns != 0 && !stop.stop_requested() && clock_gate_.usable()) {
            (void)observe_duration_and_handle_tripwire(*monitor_ptr, event, tripwire_start_ns);
        }
    }

    /// Templated body of run_realtime: builds the realtime::Timer,
    /// spawns the reporter thread, idle-waits for stop. The adapter
    /// type encodes which clock source drives the timer (gptp-slave
    /// or ptp4l); everything else (callback body, tripwire wiring,
    /// reporter cadence) is identical across modes.
    template <typename AdapterT>
    void run_realtime_with_adapter(statusbar::itc::StopToken& stop, int64_t tx_interval_ns, AdapterT adapter)
    {
        using namespace statusbar::realtime;
        TxContext const tx_ctx = build_tx_context();
        RxContext const rx_ctx = build_rx_context();

        TimerConfig tcfg = cfg_.wan_timer;
        tcfg.name = "udptun_rt";
        tcfg.period_ns = cfg_.wan_timer.period_ns;
        // The ptp4l source's ptp.no-mlock reaches the timer too: it must not
        // lock the process's memory that the setup was told to leave alone.
        tcfg.lock_memory = wan_timer_locks_memory(cfg_.time_source, cfg_.wan_timer.lock_memory);

        // Optional tripwire monitor — owned here, lives until this
        // method returns. Callback captures by pointer (nullptr when
        // no trace config provided). RAII Start guards lifecycle.
        std::optional<TripwireMonitor> tripwire_monitor;
        std::optional<TripwireMonitorStart> tripwire_start;
        if (cfg_.trace.has_value()) {
            tripwire_monitor.emplace(*cfg_.trace);
            tripwire_start.emplace(*tripwire_monitor, &stop);
        }
        TripwireMonitor* const monitor_ptr = tripwire_monitor ? &*tripwire_monitor : nullptr;

        using ClockT = typename AdapterT::clock_type;
        auto callback = [this, &tx_ctx, &rx_ctx, tx_interval_ns, monitor_ptr, &stop](
                            TimerEvent<ClockT> const& event, statusbar::stats::AtomicWakeStats::Snapshot const& /*stats*/) {
            realtime_tick(event, tx_ctx, rx_ctx, tx_interval_ns, monitor_ptr, stop);
        };

        Timer<AdapterT> timer{tcfg, std::move(callback), std::move(adapter)};
        timer.start();

        // Reporter thread: prints stats every report_interval_us. Uses
        // stop.wait_for_stop() so the reporter wakes immediately when
        // stop is requested from any path.
        int64_t const report_interval_us = static_cast<int64_t>(cfg_.report_interval_us);
        std::thread reporter{[this, &stop, report_interval_us]() {
            // Exception barrier (run_guarded): print_live_report can throw; an
            // exception escaping a thread entry calls std::terminate. On a throw,
            // stop reporting rather than abort the process.
            run_guarded("udptun live-report thread", [this, &stop, report_interval_us]() {
                auto const period = std::chrono::microseconds(report_interval_us);
                while (!stop.stop_requested()) {
                    if (stop.wait_for_stop(period)) {
                        break;
                    }
                    print_live_report(std::cout);
                }
            });
        }};

        // Short-poll idle wait. SIGINT/SIGTERM's signal_set() is
        // signal-safe but doesn't cv-notify, so a sentinel-long
        // wait_for_stop wouldn't wake until its timeout. 100ms poll
        // matches the watchdog cadence and is plenty fast for a
        // graceful shutdown.
        while (!stop.stop_requested()) {
            (void)stop.wait_for_stop(std::chrono::milliseconds(100));
        }

        timer.stop();
        // Reporter wakes on stop. On request_stop() (called by the
        // watchdog when its deadline fires) it wakes immediately via
        // cv-notify; on a pure signal_set() path (SIGINT/SIGTERM with
        // no --duration-s) it wakes on its next wait_for_stop
        // timeout, up to one report_interval_us later.
        if (reporter.joinable()) {
            reporter.join();
        }

        // Snapshot the timer's wake/duration histograms before the timer
        // object goes out of scope. Histograms are populated every tick
        // regardless of tripwire, so the snapshot is always meaningful.
        latest_wake_stats_ = timer.stats();

        if (cfg_.trace.has_value()) {
            print_timer_stats(timer);
        }
    }
#endif

  public:
    /// Diagnostic counters from the active time-source bridge's
    /// AtomicTripleBuffer-protected state — `(rate, offset_ns)` for
    /// ptp4l mode, `(offset, ppt, prev_gptp, prev_app)` for gptp-slave
    /// mode. `overruns` counts publishes that overwrote a still-
    /// unconsumed prior publish. Non-zero is expected and benign: the
    /// sampler publishes at ~500 Hz while the RT-timer consumer reads
    /// at ~8 kHz, so most "overruns" just mean the wan_timer didn't
    /// happen to consume between two sample publishes. `available` is
    /// false in realtime mode (no bridge at all).
    struct BridgeBufferStats
    {
        uint64_t overruns{0};
        bool available{false};
    };
    [[nodiscard]] auto bridge_buffer_stats() const noexcept -> BridgeBufferStats
    {
#if defined(__linux__)
        if (ptp4l_ctx_.has_value()) {
            return {
                .overruns = ptp4l_ctx_->bridge->regression_buffer_overruns(),
                .available = true,
            };
        }
        if (gptp_session_.has_value()) {
            return {
                .overruns = gptp_session_->bridge().rated_buffer_overruns(),
                .available = true,
            };
        }
#endif
        return {};
    }

    /// Stop the gPTP slave and drain any RX packets still in flight at
    /// shutdown. @p window is how long the drain lasts, typically the
    /// value returned by `natural_drain()`. Idempotent for the gptp stop;
    /// the drain terminates early on a second SIGINT (EINTR on poll).
    void drain_after_stop(realtime::Nanoseconds const window)
    {
        gptp_stop();
        // The stopped slave's bridge still converts, coasting: packets in
        // flight are measured for as long as it stays inside the limit.
        bool const drain_synced = judge_clocks(realtime::read_monotonic_raw());
        RxContext const rx_ctx = build_rx_context();
        drain_inflight_after_stop(
            udp_.get(),
            window,
            []() noexcept { return realtime::read_monotonic_raw(); },
            [this, &rx_ctx, drain_synced]() noexcept { drain(rx_ctx, drain_synced); });
    }

    /// The same with the window as a count of nanoseconds, the form that came first.
    void drain_after_stop(int64_t drain_ns) { drain_after_stop(realtime::Nanoseconds{drain_ns}); }

    /// Two-RTT-plus-floor drain window derived from observed max RTT.
    /// Suitable input for `drain_after_stop`.
    [[nodiscard]] auto natural_drain() const noexcept -> realtime::Nanoseconds
    {
        return rtt_grace(realtime::Nanoseconds{rtt_stats_.time_stats.snapshot().max_ns});
    }

    /// The same as a count of nanoseconds, the form that came first.
    [[nodiscard]] auto natural_drain_ns() const noexcept -> int64_t { return natural_drain().count(); }

    /// Print the live report (per-source lines + RTT line) to `out`. The
    /// run loop calls this on each report_tfd expiration via
    /// handle_report_tick, but it can also be invoked externally on the
    /// owning thread.
    void print_live_report(std::ostream& out)
    {
        // A short length of time, which a double holds well.
        double const wall = std::chrono::duration<double>(realtime::read_monotonic_raw() - start_).count();
        auto const loss = live_loss_stats();
        bool const red_enabled = tx_state_.redundant_enabled;
        // Show wire-timeline time: master + the published TAI shift
        // (0 unless --wire-clock=gps-tai), so the printed gptp_ns matches
        // what actually goes on the wire.
        ::statusbar::udptun::print_live_report(
            out,
            wall,
            tracker_,
            &rtt_stats_,
            &loss.tx,
            red_enabled ? &loss.redundancy : nullptr,
            cached_master_ns() + last_tai_shift_ns_.load());
        print_clock_report(out, clock_report_.consume());
    }

    /// The loss figures of a report, TX side and redundancy.
    struct LossDisplay
    {
        TxLossStats tx;
        RedundancyDisplayStats redundancy;
    };

    /// The live report's loss figures. The TX history and the redundancy
    /// tracker belong to the packet thread; this is their latest published
    /// snapshot (publish_loss_snapshot).
    [[nodiscard]] auto live_loss_stats() -> LossDisplay
    {
        LossSnapshot const loss = loss_snapshot_.consume();
        return {
            .tx = {.sent_total = loss.sent_total, .sent_at_cutoff = loss.sent_at_cutoff, .tx_failures = tx_failures_.load()},
            .redundancy = {.recovered = loss.recovered, .true_loss = loss.true_loss, .primary_received = loss.primary_received}};
    }

    /// The session's clocks as the packet thread last judged them: each
    /// worst-case error, the limit, and how the link has kept to it.
    [[nodiscard]] auto clock_report() noexcept -> ClockReport { return clock_report_.consume(); }

    /// Drain and close the record-sink writer thread. No-op when recording is
    /// disabled. Returns the first write error the writer thread observed, if any.
    [[nodiscard]] auto flush_csv() -> Status { return record_sink_.flush(); }

    /// Returns true if at least one per-packet sink (CSV or colbin) is configured.
    [[nodiscard]] auto record_sink_enabled() const noexcept -> bool { return record_sink_.enabled(); }

    /// Number of CSV records dropped because the SPSC ring was full (writer thread fell
    /// behind disk for longer than the ring depth).
    [[nodiscard]] auto csv_records_dropped() const noexcept -> uint64_t { return record_sink_.records_dropped(); }

    /// Print the end-of-run summary (per-source lines + histograms +
    /// dropped/truncated counters) to `out`. Should be called after
    /// `drain_after_stop` so tail packets are accounted before any
    /// remaining redundancy entries are flushed as true_loss.
    void print_final_summary(std::ostream& out, std::string_view label)
    {
        uint32_t const sent = sequence_.load(std::memory_order_relaxed);
        TxLossStats tx{.sent_total = sent, .sent_at_cutoff = sent, .tx_failures = tx_failures_.load()};
        bool const red_enabled = tx_state_.redundant_enabled;
        RedundancyDisplayStats const red = red_enabled ? final_redundancy() : RedundancyDisplayStats{};
        ::statusbar::udptun::print_final_summary(
            out, label, tracker_, &rtt_stats_, &tx, red_enabled ? &red : nullptr, cached_master_ns() + last_tai_shift_ns_.load());
        print_clock_report(out, clock_report_.consume());
    }

    /// The end-of-run redundancy figures: sweep the cursor through every PT
    /// we sent; empty slots along the way count as true_loss.
    [[nodiscard]] auto final_redundancy() -> RedundancyDisplayStats
    {
        self_redundancy_.flush_all(WireTimeline::from_ns(last_tx_pt_.load()));
        return {
            .recovered = self_redundancy_.recovered(),
            .true_loss = self_redundancy_.true_loss(),
            .primary_received = self_redundancy_.primary_received()};
    }

    /// Final snapshot of the realtime timer's wake-error and
    /// callback-duration histograms (plus min/max/avg/stddev). Populated
    /// at the end of `run()` when the realtime-timer path was taken;
    /// `std::nullopt` for run_polling or before `run()` finishes.
    /// Histograms are accumulated every tick regardless of `trace`, so
    /// the snapshot is always meaningful when present.
#if defined(__linux__)
    [[nodiscard]] auto latest_wake_stats() const noexcept -> std::optional<statusbar::stats::AtomicWakeStats::Snapshot> const&
    {
        return latest_wake_stats_;
    }
#endif

    [[nodiscard]] auto sent_count() const noexcept -> uint32_t { return sequence_.load(std::memory_order_relaxed); }
    [[nodiscard]] auto tx_failures() const noexcept -> uint64_t { return tx_failures_.load(); }
    [[nodiscard]] auto tracker() const noexcept -> PerSourceTracker const& { return tracker_; }
    [[nodiscard]] auto rtt_stats() const noexcept -> LatencyStats const& { return rtt_stats_; }
    [[nodiscard]] auto tx_state() const noexcept -> TxIdentityPair const& { return tx_state_; }
    [[nodiscard]] auto local_mac() const noexcept -> ieee::Eui48 const& { return local_mac_; }
    [[nodiscard]] auto redundancy_enabled() const noexcept -> bool { return tx_state_.redundant_enabled; }

  private:
    /// The master's clock, which the transmit cursor runs on: the one
    /// place the session names which gPTP domain that is.
    using MasterClock = realtime::GptpClock0;

    void setup_udp()
    {
        bool use_ipv6 = cfg_.ipv6;
        if (cfg_.tx_interval_us > 0) {
            auto pres = net::SocketAddress::from_string(cfg_.peer_host, std::to_string(cfg_.peer_port));
            if (!pres) {
                statusbar::throw_or_abort(std::errc::invalid_argument, "invalid peer address");
            }
            peer_ = *pres;
            use_ipv6 = (peer_.family() == AF_INET6);
        }
        if (cfg_.preopened_udp.valid()) {
            udp_ = std::move(cfg_.preopened_udp);
        } else {
            auto local_addr =
                use_ipv6 ? net::SocketAddress::ipv6_any(cfg_.local_port) : net::SocketAddress::ipv4_any(cfg_.local_port);
            auto udp_res = net::create_udp_socket(local_addr, /*do_bind=*/true, cfg_.dscp);
            if (!udp_res) {
                statusbar::throw_or_abort(udp_res.error(), "create_udp_socket failed");
            }
            udp_ = net::FileDescriptor{std::move(*udp_res)};
        }
        if (auto st = net::set_nonblocking(udp_.get()); !st) {
            statusbar::throw_or_abort(st.error(), "set_nonblocking failed");
        }
        // RX kernel-side timestamping (SO_TIMESTAMPNS_NEW) was removed
        // intentionally: its CLOCK_REALTIME basis turns clock_settime
        // events (phc2sys / chronyd / systemd-timesyncd steps) into
        // single-packet latency anomalies of size = step. drain_rx
        // self-samples CLOCK_MONOTONIC_RAW at drain-loop start instead,
        // which quantises RX timestamps to the drain cadence (≤ one
        // wan_timer tick, default 1 ms) but is immune to wall-clock
        // discontinuities.
        int const fam = use_ipv6 ? AF_INET6 : AF_INET;
        bind_to_interface(udp_.get(), fam, cfg_.interface);
        if (peer_.valid() && is_ipv4_multicast(peer_)) {
            if (!configure_multicast(udp_.get(), cfg_.interface, peer_, cfg_.mcast_ttl)) {
                statusbar::throw_or_abort(std::errc::io_error, "configure_multicast failed");
            }
        }
    }

    [[nodiscard]] auto build_tx_context() noexcept -> TxContext
    {
        return TxContext{
            .udp_fd = udp_.get(),
            .peer = peer_,
            .tx = tx_state_,
            .tx_interval_us = static_cast<uint32_t>(cfg_.tx_interval_us),
            .worst_case_latency_ns = cfg_.worst_case_latency_ns,
            .clock = clock_,
            .tx_buf = std::span<uint8_t>(tx_buf_),
            .tx_history = tx_history_,
            .redundant_buffer = redundant_buffer_,
            .tx_failures = tx_failures_,
            .last_tx_pt_ns = last_tx_pt_,
        };
    }

    [[nodiscard]] auto build_rx_context() noexcept -> RxContext
    {
        return RxContext{
            .udp_fd = udp_.get(),
            .my_pair_id = my_pair_id_,
            .peer = peer_,
            .source_gate_enabled = peer_.valid() && !is_ipv4_multicast(peer_),
            .worst_case_latency_ns = cfg_.worst_case_latency_ns,
            .peer_tai_offset_ns = cfg_.peer_tai_offset_ns,
            .clock = clock_,
            .tracker = tracker_,
            .rtt_stats = rtt_stats_,
            .self_redundancy = self_redundancy_,
            .csv_sink = record_sink_.sink(),
            .last_rx_pt_ns = last_rx_pt_,
            .self_timeline = &self_timeline_,
        };
    }

    /// Slot width for the self-loopback redundancy tracker. In RX-only
    /// runs (tx_interval_us == 0) the tracker is dormant; we still need
    /// a positive slot_width for construction, so use a 1 ms placeholder.
    [[nodiscard]] static auto slot_width_for_tracker(uint64_t const tx_interval_us) noexcept -> realtime::Nanoseconds
    {
        return (tx_interval_us > 0) ? interval_from_us(tx_interval_us) : realtime::Nanoseconds{1'000'000};
    }

    void handle_report_tick()
    {
        // DeadlineTimer-driven now: no kernel fd to drain, just emit.
        print_live_report(std::cout);
    }

    /// Wire the configured time source (gptp-slave, ptp4l, realtime)
    /// into the session in a single place so the rest of the class
    /// doesn't sprinkle `#if defined(__linux__)` everywhere. On
    /// non-Linux platforms only the realtime path is supported;
    /// gptp-slave and ptp4l fall back to it with a warning.
    [[nodiscard]] auto bring_up_local_identity() -> std::optional<ieee::Eui48>
    {
#if defined(__linux__)
        switch (cfg_.time_source.kind) {
            case TimeSourceKind::GptpSlave:
                return setup_local_identity(cfg_.time_source.identity, gptp_session_);
            case TimeSourceKind::Ptp4l:
                return bring_up_ptp4l();
            case TimeSourceKind::Realtime:
                return read_mac_for_non_gptp_modes();
        }
        return std::nullopt;
#else
        return read_mac_for_non_gptp_modes();
#endif
    }

#if defined(__linux__)
    [[nodiscard]] auto bring_up_ptp4l() -> std::optional<ieee::Eui48>
    {
        // Bound the wait for the ptp4l PHC bridge to become healthy. wait_for_healthy()
        // has its timeout disabled by default (0) and was handed an always-false abort
        // predicate, so an unhealthy /dev/ptp0 (e.g. ptp4l not disciplining the PHC) made
        // it loop forever. Because bring_up_ptp4l() runs in the Session constructor —
        // before run_normal() installs the stop signal and arms the --duration-s watchdog —
        // that hang ignored both Ctrl-C and the run deadline while the already-bound UDP
        // socket backed up (the 41-minute zombie holding the port). Fail fast: once the
        // deadline passes is_shutdown() returns true, so setup_ptp_app_with_fallback()
        // returns the error without falling back to the system clock, the ctor fails, and
        // owlm exits non-zero.
        constexpr auto health_timeout = std::chrono::seconds{30};
        auto const health_deadline = std::chrono::steady_clock::now() + health_timeout;
        auto ctx_or = ptpclient::setup_ptp_app_with_fallback(
            cfg_.time_source.ptp4l, [health_deadline]() noexcept { return std::chrono::steady_clock::now() >= health_deadline; });
        if (!ctx_or) {
            logging::console().error("ptp4l: setup_ptp_app_with_fallback failed: {}", logging::embed<48>(ctx_or.error().message()));
            return std::nullopt;
        }
        ptp4l_ctx_.emplace(std::move(*ctx_or));
        return read_mac_for_non_gptp_modes();
    }
#endif

    [[nodiscard]] auto read_mac_for_non_gptp_modes() -> std::optional<ieee::Eui48>
    {
        std::string iface = cfg_.time_source.mac_interface;
#if defined(__linux__)
        if (iface.empty()) {
            iface = cfg_.time_source.identity.fallback_interface.empty()
                ? cfg_.time_source.identity.gptp_session_config.interface
                : cfg_.time_source.identity.fallback_interface;
        }
#else
        if (iface.empty()) {
            iface = cfg_.time_source.identity.fallback_interface;
        }
#endif
        return read_mac_from_interface(iface);
    }

    /// Bring up the time source, learn the local MAC and let the caller's
    /// builder name the session's TX identities from it.
    void adopt_identity(IdentityBuilder const& build_identity)
    {
        auto mac = bring_up_local_identity();
        if (!mac) {
            statusbar::throw_or_abort(std::errc::io_error, "local identity setup failed");
        }
        local_mac_ = *mac;
        auto built = build_identity(local_mac_);
        tx_state_ = built.first;
        my_pair_id_ = built.second;
    }

    /// The wire timeline: the master's line, the GPS-TAI mapping on top of
    /// it when configured, and the gate that judges both clocks.
    void setup_wire_clock()
    {
        master_clock_.line = build_wire_line();
        if (cfg_.wire_clock_gps_tai) {
            compose_gps_tai_clock();
        } else {
            clock_.line = master_clock_.line;
        }
        clock_gate_ = ClockGate{ClockGate::Config{
            .max_link_error_ns = cfg_.max_clock_error_ns,
            .max_utc_error_ns = cfg_.max_utc_error_ns,
            .has_link = has_master_link(),
            .tracks_utc = cfg_.wire_clock_gps_tai || !has_master_link()}};
    }

    void compose_gps_tai_clock()
    {
        tai_translator_ = ptpclient::GpsTaiTranslator{ptpclient::GpsTaiTranslator::Config{
            .tai_minus_utc_ns = cfg_.tai_minus_utc_ns,
        }};
        // Master to TAI on top of the master's line. Until the mapping has
        // its first pair the time is the master's own, and
        // tai_sample_tick() feeds one on the first loop tick, before any TX.
        clock_.line = make_gps_tai_line(master_clock_, tai_translator_);
    }

    /// Empties the tunnel's socket. With a master link every datagram of the
    /// drain is received at the instant the drain began, which is read here
    /// (see drain_rx). Where the wire is stamped from the system clock, each
    /// datagram is received at a reading of that clock taken after it left
    /// the socket: a reading taken before could be earlier than the stamp
    /// of a packet that was sent, and arrived, while the drain ran.
    void drain(RxContext const& rx_ctx, bool const usable) noexcept
    {
        if (has_master_link()) {
            drain_rx(codec_, rx_ctx, usable, realtime::read_monotonic_raw());
            return;
        }
        drain_rx(codec_, rx_ctx, usable, [this]() noexcept { return read_now(); });
    }

    /// The loop's reading of CLOCK_MONOTONIC_RAW, for what it stamps next.
    /// Where the wire is stamped from the system clock, the two clocks are
    /// read together and the pair is told to the wire clock, so that the
    /// wire time at the instant returned is the system clock's reading. On
    /// the packet thread only.
    [[nodiscard]] auto read_now() noexcept -> realtime::MonotonicRawClock::time_point
    {
        if (has_master_link()) {
            return realtime::read_monotonic_raw();
        }
        realtime::ClockSample<realtime::UtcClock> const pair = read_system_pair();
        system_line_.tell(pair);
        return pair.raw;
    }

    /// The system clock and CLOCK_MONOTONIC_RAW read together, with how well
    /// the system clock says it is known.
    [[nodiscard]] auto read_system_pair() const noexcept -> realtime::ClockSample<realtime::UtcClock>
    {
        return realtime::read_clock_sample([]() noexcept { return realtime::read_utc(); }, utc_tracker_.quality());
    }

    void arm_timers()
    {
        start_ = realtime::read_monotonic_raw();
        if (cfg_.tx_interval_us > 0) {
            realtime::Nanoseconds const tx_interval = interval_from_us(cfg_.tx_interval_us);
            tx_timer_.arm(instant_after(start_, tx_interval), tx_interval);
        }
        realtime::Nanoseconds const report_interval = interval_from_us(cfg_.report_interval_us);
        report_timer_.arm(instant_after(start_, report_interval), report_interval);
    }

    /// The master's line for the configured time source. Without a master
    /// link the wire is stamped from the system clock, through the pair
    /// read_now() tells.
    [[nodiscard]] auto build_wire_line() -> WireClock::Line
    {
#if defined(__linux__)
        if (gptp_session_.has_value() && (cfg_.time_source.kind == TimeSourceKind::GptpSlave)) {
            return make_gptp_slave_line(gptp_session_->bridge());
        }
        if (ptp4l_ctx_.has_value() && (cfg_.time_source.kind == TimeSourceKind::Ptp4l)) {
            return make_ptp4l_line(*ptp4l_ctx_->bridge);
        }
#endif
        return make_system_clock_line(system_line_);
    }

    /// Whether a master clock link exists: the gPTP slave's bridge or the
    /// ptp4l PHC bridge. The realtime time source has none.
    [[nodiscard]] auto has_master_link() const noexcept -> bool
    {
#if defined(__linux__)
        return gptp_session_.has_value() || ptp4l_ctx_.has_value();
#else
        return false;
#endif
    }

    /// How well the master link is known now. It is refreshed at each
    /// synchronization and coasts in between and through a loss, so this
    /// never says "unsynchronized": it says how large the error may be.
    /// It is the quality of the line the wire clock stamps with: for the
    /// gPTP slave that is the bridge's offset-only line, gptp_offset_line()
    /// (see make_gptp_slave_translator), which drifts at the whole rate
    /// offset once Syncs stop.
    [[nodiscard]] auto link_quality() const noexcept -> realtime::ClockQuality
    {
#if defined(__linux__)
        if (gptp_session_.has_value()) {
            return gptp_session_->bridge().gptp_offset_line().load().quality;
        }
        if (ptp4l_ctx_.has_value()) {
            return ptp4l_ctx_->bridge->phc_line().load().quality;
        }
#endif
        return {};
    }

    /// Judge the session's clocks against its limits at @p now, on the
    /// packet thread. This is the session's one question about its time
    /// source; it replaces the protocol's synchronized flag.
    /// @return Whether the session may measure and transmit
    auto judge_clocks(realtime::MonotonicRawClock::time_point const now) noexcept -> bool
    {
        sample_utc(now);
        bool const usable = clock_gate_.judge(link_quality(), utc_tracker_.quality(), now);
        follow_link_timeline(now);
        publish_clock_report(now);
        return usable;
    }

    /// Keep the GPS-TAI mapping to the master link it was learned from. A
    /// link on a new timeline (a new grandmaster, a step) has a new offset
    /// from the system clock: what the filter learned is dropped. A link
    /// that is usable and has no mapping yet gets its first sample here,
    /// before anything is stamped through it. No-op unless wire_clock_gps_tai.
    void follow_link_timeline(realtime::MonotonicRawClock::time_point const now) noexcept
    {
        if (!cfg_.wire_clock_gps_tai) {
            return;
        }
        if (clock_gate_.link_timeline_changed()) {
            tai_translator_.reset();
        }
        if (clock_gate_.link_usable() && !tai_translator_.has_sample()) {
            take_tai_sample(now);
        }
    }

    /// The system clock's own report of its error, read once a second when
    /// the wire timeline is made from that clock.
    void sample_utc(realtime::MonotonicRawClock::time_point const now) noexcept
    {
        if (!clock_gate_.tracks_utc() || (now < next_utc_sample_)) {
            return;
        }
        next_utc_sample_ = instant_after(now, UTC_SAMPLE_INTERVAL);
        utc_tracker_.sample();
    }

    void publish_clock_report(realtime::MonotonicRawClock::time_point const now) noexcept
    {
        if (now < next_clock_report_) {
            return;
        }
        next_clock_report_ = instant_after(now, LOSS_SNAPSHOT_INTERVAL);
        ClockReport report = clock_gate_.report();
        report.tai_self_corrections = tai_translator_.self_corrections();
        clock_report_.publish(report);
    }

    /// Reads master time now once, a RAW read through the active
    /// bridge's line (the gPTP slave's rated line, or ptp4l's PHC line),
    /// and caches the result in cached_master_ns_ as a side effect so
    /// multi-reader callers can read it race-free. May only be
    /// called from one thread at a time, the cache's one writer: the
    /// writer transfers between the main thread (during setup /
    /// shutdown) and the wan_timer thread (during steady-state
    /// operation). The clock's first instant in realtime mode (no master).
    [[nodiscard]] auto consume_master() noexcept -> MasterClock::time_point
    {
        MasterClock::time_point value{};
#if defined(__linux__)
        if (gptp_session_.has_value()) {
            realtime::LineClock<MasterClock> const gptp{gptp_session_->bridge().gptp_line()};
            value = gptp.from_raw(realtime::read_monotonic_raw()).time;
        } else if (ptp4l_ctx_.has_value()) {
            realtime::LineClock<MasterClock> const phc{ptp4l_ctx_->bridge->phc_line()};
            value = phc.from_raw(realtime::read_monotonic_raw()).time;
        }
#endif
        cached_master_ns_.publish(MasterClock::to_ns(value));  // a count: the reports print it
        return value;
    }

    /// Multi-reader. Returns the value most recently stored by
    /// consume_master(). Single Published<int64_t>::load() —
    /// race-free regardless of how many threads call it concurrently.
    /// Staleness: at most one wan_timer tick (~125 µs) behind the
    /// real-time master clock during steady-state operation; reads 0
    /// before the first consume_master() call.
    [[nodiscard]] auto cached_master_ns() const noexcept -> int64_t { return cached_master_ns_.load(); }

    /// GPS-TAI sampler: rate-limited (4 Hz) paired read of the master
    /// timeline vs CLOCK_REALTIME, fed to the Kalman translator. The
    /// realtime reads bracket the master read; their midpoint is the
    /// paired UTC instant. Runs on the loop thread (RT callback or
    /// polling loop) so the translator stays single-threaded. The
    /// master read goes through master_clock_ (mraw→master mapping; no
    /// PHC syscall in ptp4l mode), the same timeline the RX path and
    /// the RT scheduler use. No-op unless wire_clock_gps_tai, and while the
    /// master link is outside its limit.
    /// The packet thread's periodic bookkeeping: the TAI sampler and the live
    /// report's loss snapshot.
    void periodic_samples(realtime::MonotonicRawClock::time_point const now) noexcept
    {
        tai_sample_tick(now);
        publish_loss_snapshot(now);
    }

    /// The live report's TX-side figures, taken here on the thread that owns
    /// the TX history and the redundancy tracker and published whole for the
    /// reporter thread (see udptun_loss_snapshot.hpp). 20 Hz is plenty for a
    /// report printed about once a second and keeps the tracker scan off most
    /// ticks. The scan reference is the latest observed PT from any RX, or,
    /// before the first self-loopback echo, the latest stamped PT, so empty
    /// slots are still retired.
    void publish_loss_snapshot(realtime::MonotonicRawClock::time_point const now) noexcept
    {
        if (now < next_loss_snapshot_) {
            return;
        }
        next_loss_snapshot_ = instant_after(now, LOSS_SNAPSHOT_INTERVAL);
        int64_t const last_rx = last_rx_pt_.load();  // published as counts, where 0 is none yet
        loss_snapshot_.publish(take_loss_snapshot(
            tx_history_,
            self_redundancy_,
            {.sent_total = sequence_.load(std::memory_order_relaxed),
             .now = now,
             .grace = natural_drain(),
             .latest_pt = WireTimeline::from_ns((last_rx != 0) ? last_rx : last_tx_pt_.load())}));
    }

    void tai_sample_tick(realtime::MonotonicRawClock::time_point const now) noexcept
    {
        // A master link outside its limit is not learned from: its time
        // may be anything, and the filter would carry that into the
        // mapping long after the link came back.
        if (!cfg_.wire_clock_gps_tai || (now < next_tai_sample_) || !clock_gate_.link_usable()) {
            return;
        }
        take_tai_sample(now);
    }

    /// One paired reading of the master timeline and the system clock into
    /// the GPS-TAI translator, on the loop thread.
    void take_tai_sample(realtime::MonotonicRawClock::time_point const now) noexcept
    {
        next_tai_sample_ = instant_after(now, TAI_SAMPLE_INTERVAL);
        learn_tai(read_system_pair());
    }

    /// Told form of the above: @p pair is the system clock and
    /// CLOCK_MONOTONIC_RAW as they were read together. The master's time at
    /// that instant and the system clock's reading go to the GPS-TAI
    /// mapping, with how well each is known.
    void learn_tai(realtime::ClockSample<realtime::UtcClock> const& pair) noexcept
    {
        if (!has_master_link()) {
            system_line_.tell(pair);  // the master is the system clock: its time at the pair is the pair's
        }
        BoundedWireTime const master = master_clock_.wire(pair.raw);
        ptpclient::GpsTaiPairQuality const quality{
            .accuracy = accuracy_sum(pair.reading.accuracy, master.accuracy),
            .drift_bound_ppb = utc_tracker_.quality().drift_bound_ppb,
            .epoch = pair.reading.epoch};
        // A pair the mapping refuses changes nothing in it; the next one comes a quarter of a second later.
        (void)tai_translator_.add_sample(master.time, pair.reading.time, quality);
        // Race-free view of the master→TAI shift for the reporter thread
        // (which must not touch the single-threaded Kalman state).
        int64_t const master_ns = WireTimeline::to_ns(master.time);
        last_tai_shift_ns_.publish(tai_translator_.tai_ns(master_ns) - master_ns);
    }

    [[nodiscard]] auto build_session_pollfds() noexcept -> SessionPollFds
    {
#if defined(__linux__)
        return build_pollfds(gptp_session_, udp_.get());
#else
        return build_pollfds_udp_only(udp_.get());
#endif
    }

    [[nodiscard]] auto gptp_dispatch_if_owned(int fd, std::chrono::steady_clock::time_point now) -> bool
    {
#if defined(__linux__)
        if (gptp_session_.has_value() && gptp_session_->owns_fd(fd)) {
            gptp_session_->dispatch(fd, now);
            return true;
        }
        return false;
#else
        (void)fd;
        (void)now;
        return false;
#endif
    }

    void gptp_periodic_tick(std::chrono::steady_clock::time_point now)
    {
#if defined(__linux__)
        if (gptp_session_.has_value()) {
            gptp_session_->tick(now);
        }
#else
        (void)now;
#endif
    }

    void gptp_stop()
    {
#if defined(__linux__)
        if (gptp_session_.has_value()) {
            gptp_session_->stop();
        }
#endif
    }

    SessionConfig cfg_;
    C codec_;
#if defined(__linux__)
    // gPTP slave session is owned in place — SlaveSession is non-movable
    // (deletes both copy and move), so its address must stay stable for
    // Session's lifetime. setup_local_identity emplaces into this
    // optional during construction.
    std::optional<gptp::SlaveSession> gptp_session_{};
    // Ptp4l mode owns a PtpAppContext (client + bridge + sampling
    // guard). Mutually exclusive with gptp_session_; only one of the
    // two is populated based on cfg_.time_source.kind.
    std::optional<ptpclient::PtpAppContext> ptp4l_ctx_{};
#endif
    // Updated by consume_master(); read by cached_master_ns().
    // Decouples the SPSC bridge consumer (wan_timer or main during
    // setup/shutdown) from multi-reader callers (reporter thread,
    // shutdown summary).
    statusbar::itc::Published<int64_t> cached_master_ns_{};
    ieee::Eui48 local_mac_{};
    TxIdentityPair tx_state_{};
    ieee::Eui64 my_pair_id_{};
    WireClock clock_{};
    /// The system clock against CLOCK_MONOTONIC_RAW, told by read_now()
    /// where the wire is stamped from it (no master link). Only touched on
    /// the loop thread.
    SystemClockLine system_line_{};
    /// Inner mraw→master mapping (gPTP slave / ptp4l bridge / realtime).
    /// When wire_clock_gps_tai is off, clock_ holds the same line;
    /// when on, clock_ composes tai_translator_ on top of this.
    WireClock master_clock_{};
    /// GPS-TAI translator state. Only touched on the loop thread (RT
    /// callback or polling loop): tai_sample_tick() feeds it and the clock_
    /// closure reads it. No cross-thread use.
    ptpclient::GpsTaiTranslator tai_translator_{};
    realtime::MonotonicRawClock::time_point next_tai_sample_{};
    static constexpr realtime::Nanoseconds TAI_SAMPLE_INTERVAL{250'000'000};  // 4 Hz
    /// (TAI − master) as of the last sampler update. Published for the
    /// reporter thread so the live report can show wire-timeline time
    /// without touching the Kalman state. 0 until the first sample (and
    /// always 0 with wire_clock_gps_tai off).
    statusbar::itc::Published<int64_t> last_tai_shift_ns_{};
    /// The live report's TX-side figures as the packet thread last published
    /// them (publish_loss_snapshot); the reporter thread consumes.
    statusbar::itc::AtomicTripleBuffer<LossSnapshot> loss_snapshot_{};
    realtime::MonotonicRawClock::time_point next_loss_snapshot_{};
    static constexpr realtime::Nanoseconds LOSS_SNAPSHOT_INTERVAL{50'000'000};  // 20 Hz
    /// The session's clocks against its limits. Packet thread only; the
    /// reporter reads what it publishes in clock_report_.
    ClockGate clock_gate_{};
    realtime::UtcClockQualityTracker utc_tracker_{realtime::UtcClockQualityTracker::Config{
        .drift_bound_ppb = cfg_.utc_holdover_drift_ppb, .fixed_error = realtime::Nanoseconds{cfg_.utc_fixed_error_ns}}};
    realtime::MonotonicRawClock::time_point next_utc_sample_{};
    static constexpr realtime::Nanoseconds UTC_SAMPLE_INTERVAL{1'000'000'000};  // the system updates its figure once a second
    statusbar::itc::AtomicTripleBuffer<ClockReport> clock_report_{};
    realtime::MonotonicRawClock::time_point next_clock_report_{};
    net::SocketAddress peer_{};
    net::FileDescriptor udp_{-1};
    DeadlineTimer tx_timer_{};
    DeadlineTimer report_timer_{};
    PerSourceTracker tracker_;
    LatencyStats rtt_stats_;
    std::vector<uint8_t> tx_buf_;
    TxHistory tx_history_{};
    RedundantTxBuffer redundant_buffer_{};
    RedundantRxTracker self_redundancy_;
    statusbar::itc::TelemetryCounter<uint64_t> tx_failures_{};
    std::atomic<uint32_t> sequence_{0};
    /// When the next TX is due on the master's clock. Used by the RT
    /// callback only; not accessed cross-thread. Started in
    /// run_realtime() at the first tx_interval boundary after session
    /// start.
    TxCursor<MasterClock> tx_cursor_{};
    /// Which of our own packets were stamped on the wire timeline we
    /// stamp on now. Packet thread only.
    SelfPacketTimeline self_timeline_{};
    /// When the timers were armed: the start the live report counts from.
    realtime::MonotonicRawClock::time_point start_{};
    /// Most recently stamped PT (set by send_packet via TxContext).
    /// Used as the upper bound for self_redundancy_.flush_all.
    statusbar::itc::Published<int64_t> last_tx_pt_{};
    /// Most recently observed PT from any RX (set by
    /// process_one_rx_datagram via RxContext). Used as the scan
    /// reference for self_redundancy_.scan; falls back to last_tx_pt_
    /// before the first echo arrives.
    statusbar::itc::Published<int64_t> last_rx_pt_{};
    /// CSV streaming state. The ring is the SPSC FIFO between the RX
    /// hot path (producer) and `csv_writer_thread_` (consumer); writer
    /// thread owns the open file via `csv_writer_`. `csv_writer_stop_`
    /// signals the writer to drain and exit; `csv_writer_error_` holds
    /// the first errno seen (0 = healthy). All addresses are stable for
    /// the run since Session is non-movable; RxContext borrows pointers.
#if defined(__linux__)
    /// Final snapshot of the realtime timer's wake/duration stats. Set
    /// at the end of run_realtime_with_adapter (after timer.stop), so
    /// callers can read it once `run()` has returned.
    std::optional<statusbar::stats::AtomicWakeStats::Snapshot> latest_wake_stats_{};
#endif
    // Per-packet CSV/colbin recorder (SPSC ring + writer thread). Declared last so it
    // is the last member constructed (thread starts after everything it might race) and
    // the first destroyed (thread stops before the state it reads goes away).
    RecordSink record_sink_;
};

}  // namespace statusbar::udptun
