// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file owlm_session_told_test.cpp
/// @brief The tunnel session's send and receive steps with the OWLM codec, told the time: what a
/// packet is stamped with, when the history says it was sent, and what a received one measures.
/// No socket is opened: sending on descriptor -1 fails and is counted, and a received datagram is
/// handed over as bytes.

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_published.hpp"
#include "statusbar/itc/itc_telemetry_counter.hpp"
#include "statusbar/net/net.hpp"
#include "statusbar/owlm/owlm_codec.hpp"
#include "statusbar/owlm/owlm_eui64.hpp"
#include "statusbar/owlm/owlm_packet.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_clock_sample.hpp"
#include "statusbar/stats/stats.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/udptun/udptun_session.hpp"
#include "statusbar/udptun/udptun_wire_clock.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <span>

using namespace statusbar;

namespace {

using realtime::MonotonicRawClock;
using realtime::Nanoseconds;
using realtime::UtcClock;

constexpr int64_t SECOND = 1'000'000'000;
constexpr int64_t MILLISECOND = 1'000'000;
constexpr int64_t RAW_AT_PAIR = 100 * SECOND;
constexpr int64_t UTC_AT_PAIR = 1'700'000'000 * SECOND;
constexpr int64_t WORST_CASE_LATENCY = 5 * MILLISECOND;
constexpr ieee::Eui48 OUR_MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x0a};
constexpr ieee::Eui48 THEIR_MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x0b};

constexpr auto raw_at(int64_t const ns) -> MonotonicRawClock::time_point
{
    return MonotonicRawClock::from_ns(ns);
}

/// A wire clock stamped from the system clock, told one pair: RAW 100 s is UTC_AT_PAIR.
struct ToldWire
{
    udptun::SystemClockLine system{};
    udptun::WireClock clock{.line = udptun::make_system_clock_line(system)};

    ToldWire()
    {
        system.tell(
            {.raw = raw_at(RAW_AT_PAIR),
             .reading = {.time = UtcClock::from_ns(UTC_AT_PAIR), .accuracy = Nanoseconds{2'000}, .epoch = 0}});
    }
};

/// All a transmit needs, with no socket: every send fails and is counted.
struct Sender
{
    ToldWire wire{};
    net::SocketAddress peer{};
    udptun::TxIdentityPair identity{
        .primary_id = owlm::make_owlm_eui64(OUR_MAC, owlm::PRIMARY_MID_BYTES),
        .redundant_id = owlm::make_owlm_eui64(OUR_MAC, owlm::REDUNDANT_MID_BYTES),
        .redundant_enabled = false,
        .temporal_shift_ns = 0};
    std::array<uint8_t, owlm::OwlmPacket::HEADER_SIZE> buffer{};
    udptun::TxHistory history{};
    udptun::RedundantTxBuffer redundant{};
    itc::TelemetryCounter<uint64_t> failures{};
    itc::Published<int64_t> last_stamp{};
    std::atomic<uint32_t> sequence{0};
    owlm::OwlmCodec codec{};

    [[nodiscard]] auto context() -> udptun::TxContext
    {
        return {
            .udp_fd = -1,
            .peer = peer,
            .tx = identity,
            .tx_interval_us = 1'000,
            .worst_case_latency_ns = WORST_CASE_LATENCY,
            .clock = wire.clock,
            .tx_buf = buffer,
            .tx_history = history,
            .redundant_buffer = redundant,
            .tx_failures = failures,
            .last_tx_pt_ns = last_stamp};
    }

    /// The packet the buffer holds: the last one encoded.
    [[nodiscard]] auto last_packet() const -> owlm::OwlmPacket
    {
        auto const packet = codec.decode(buffer);
        return packet.has_value() ? *packet : owlm::OwlmPacket{};
    }
};

/// All a receive needs, with no socket.
struct Receiver
{
    ToldWire wire{};
    udptun::PerSourceTracker tracker{
        stats::AtomicHistogramConfig{.low_ns = 0, .high_ns = 256 * MILLISECOND, .bin_width_ns = MILLISECOND}, 4};
    udptun::LatencyStats rtt{stats::AtomicHistogramConfig{.low_ns = 0, .high_ns = 256 * MILLISECOND, .bin_width_ns = MILLISECOND}};
    udptun::RedundantRxTracker redundancy{MILLISECOND};
    itc::Published<int64_t> last_stamp{};
    udptun::SelfPacketTimeline timeline{};
    owlm::OwlmCodec codec{};

    [[nodiscard]] auto context(int64_t const peer_tai_offset_ns = 0) -> udptun::RxContext
    {
        return {
            .udp_fd = -1,
            .my_pair_id = owlm::eui64_pair_id(owlm::make_owlm_eui64(OUR_MAC, owlm::PRIMARY_MID_BYTES)),
            .peer = {},
            .source_gate_enabled = false,
            .worst_case_latency_ns = WORST_CASE_LATENCY,
            .peer_tai_offset_ns = peer_tai_offset_ns,
            .clock = wire.clock,
            .tracker = tracker,
            .rtt_stats = rtt,
            .self_redundancy = redundancy,
            .csv_sink = {},
            .last_rx_pt_ns = last_stamp,
            .self_timeline = &timeline};
    }

    /// The wire clock moves to the timeline @p epoch: the same times, under another name.
    void wire_moves_to(uint64_t const epoch)
    {
        wire.system.tell(
            {.raw = raw_at(RAW_AT_PAIR),
             .reading = {.time = UtcClock::from_ns(UTC_AT_PAIR), .accuracy = Nanoseconds{2'000}, .epoch = epoch}});
    }

    /// A packet from @p mac stamped @p stamp_ns, as bytes.
    [[nodiscard]] auto packet(ieee::Eui48 const& mac, uint32_t const sequence, int64_t const stamp_ns) const
        -> std::array<uint8_t, owlm::OwlmPacket::HEADER_SIZE>
    {
        std::array<uint8_t, owlm::OwlmPacket::HEADER_SIZE> bytes{};
        (void)codec.encode(bytes, owlm::make_owlm_eui64(mac, owlm::PRIMARY_MID_BYTES), sequence, stamp_ns, 1'000);
        return bytes;
    }

    /// The largest latency recorded for the one remote source seen.
    [[nodiscard]] auto remote_latency_max() const -> int64_t
    {
        for (auto const& source : tracker.sources()) {
            if (source.in_use.load()) {
                return source.stats->time_stats.snapshot().max_ns;
            }
        }
        return INT64_MIN;
    }
};

}  // namespace

// A packet is stamped with the wire time at the instant the caller read, plus the worst-case
// latency, and the history and the redundancy ring say it was sent at that instant.
TEST(owlm_session_told, a_packet_is_stamped_with_the_wire_time_of_the_instant_told)
{
    Sender sender{};
    auto const ctx = sender.context();
    int64_t const now = RAW_AT_PAIR + (3 * MILLISECOND);
    udptun::send_packet(sender.codec, ctx, sender.sequence, /*synced=*/true, raw_at(now));
    int64_t const stamp = UTC_AT_PAIR + (3 * MILLISECOND) + WORST_CASE_LATENCY;
    EXPECT_EQ(sender.last_stamp.load(), stamp);
    EXPECT_EQ(sender.last_packet().tx_gptp_ns, stamp);
    EXPECT_EQ(sender.last_packet().sequence, uint32_t{0});
    EXPECT_EQ(sender.sequence.load(), uint32_t{1});
    EXPECT_EQ(sender.failures.load(), uint64_t{1});
    EXPECT_EQ(sender.history.sent_count_at_or_before(now), uint64_t{1});
    EXPECT_EQ(sender.history.sent_count_at_or_before(now - 1), uint64_t{0});
    auto const kept = sender.redundant.entry_at_or_before(now);
    EXPECT_TRUE(kept.has_value() && (kept->record_time_mraw_ns == now) && (kept->tx_gptp_ns == stamp));
}

// While the clocks are outside the limits nothing is sent, stamped or recorded.
TEST(owlm_session_told, nothing_is_sent_while_the_clocks_are_not_usable)
{
    Sender sender{};
    auto const ctx = sender.context();
    udptun::send_packet(sender.codec, ctx, sender.sequence, /*synced=*/false, raw_at(RAW_AT_PAIR));
    EXPECT_EQ(sender.sequence.load(), uint32_t{0});
    EXPECT_EQ(sender.failures.load(), uint64_t{0});
    EXPECT_EQ(sender.last_stamp.load(), int64_t{0});
    EXPECT_EQ(sender.history.size(), size_t{0});
}

// The realtime timer's send is stamped with the wire time its caller made, plus the worst-case
// latency, and is recorded at the instant told.
TEST(owlm_session_told, a_scheduled_packet_is_stamped_with_the_time_given_and_recorded_at_the_instant_told)
{
    Sender sender{};
    auto const ctx = sender.context();
    int64_t const now = RAW_AT_PAIR + (7 * MILLISECOND);
    int64_t const scheduled = 1'800'000'000 * SECOND;
    udptun::send_packet_at_gptp(sender.codec, ctx, sender.sequence, scheduled, raw_at(now));
    EXPECT_EQ(sender.last_packet().tx_gptp_ns, scheduled + WORST_CASE_LATENCY);
    EXPECT_EQ(sender.history.sent_count_at_or_before(now), uint64_t{1});
    EXPECT_EQ(sender.history.sent_count_at_or_before(now - 1), uint64_t{0});
}

// The redundant copy is the packet sent the temporal shift before the instant told: 20 ms after
// the first packet, the second send replays the first, under the redundant identity.
TEST(owlm_session_told, the_redundant_copy_is_the_packet_of_one_shift_before_the_instant_told)
{
    Sender sender{};
    sender.identity.redundant_enabled = true;
    sender.identity.temporal_shift_ns = 20 * MILLISECOND;
    auto const ctx = sender.context();
    udptun::send_packet(sender.codec, ctx, sender.sequence, true, raw_at(RAW_AT_PAIR));
    EXPECT_EQ(sender.failures.load(), uint64_t{1});  // nothing is old enough to replay
    udptun::send_packet(sender.codec, ctx, sender.sequence, true, raw_at(RAW_AT_PAIR + (20 * MILLISECOND)));
    EXPECT_EQ(sender.failures.load(), uint64_t{3});  // the second primary and the replay of the first
    auto const replay = sender.last_packet();
    EXPECT_TRUE(replay.sender_eui64 == sender.identity.redundant_id);
    EXPECT_EQ(replay.sequence, uint32_t{0});
    EXPECT_EQ(replay.tx_gptp_ns, UTC_AT_PAIR + WORST_CASE_LATENCY);
    // One nanosecond short of the shift and the first packet is not old enough.
    Sender early{};
    early.identity.redundant_enabled = true;
    early.identity.temporal_shift_ns = 20 * MILLISECOND;
    auto const early_ctx = early.context();
    udptun::send_packet(early.codec, early_ctx, early.sequence, true, raw_at(RAW_AT_PAIR));
    udptun::send_packet(early.codec, early_ctx, early.sequence, true, raw_at(RAW_AT_PAIR + (20 * MILLISECOND) - 1));
    EXPECT_EQ(early.failures.load(), uint64_t{2});
}

// A datagram from the other end is received at the instant told: its latency is the wire time
// there less its stamp, plus the worst-case latency its sender added.
TEST(owlm_session_told, a_received_packet_is_measured_at_the_instant_told)
{
    Receiver receiver{};
    auto const ctx = receiver.context();
    int64_t const sent_at = UTC_AT_PAIR + (1 * MILLISECOND);
    auto const bytes = receiver.packet(THEIR_MAC, 0, sent_at + WORST_CASE_LATENCY);
    udptun::process_one_rx_datagram(receiver.codec, ctx, bytes, /*synced=*/true, RAW_AT_PAIR + (4 * MILLISECOND));
    EXPECT_EQ(receiver.remote_latency_max(), 3 * MILLISECOND);
    EXPECT_EQ(receiver.last_stamp.load(), sent_at + WORST_CASE_LATENCY);
    EXPECT_EQ(receiver.tracker.dropped_invalid(), uint64_t{0});
}

// The known offset between the two ends' clocks is added to what a remote packet measures.
TEST(owlm_session_told, the_peer_offset_is_added_to_a_remote_packets_latency)
{
    Receiver receiver{};
    auto const ctx = receiver.context(/*peer_tai_offset_ns=*/250'000);
    auto const bytes = receiver.packet(THEIR_MAC, 0, UTC_AT_PAIR + (1 * MILLISECOND) + WORST_CASE_LATENCY);
    udptun::process_one_rx_datagram(receiver.codec, ctx, bytes, true, RAW_AT_PAIR + (4 * MILLISECOND));
    EXPECT_EQ(receiver.remote_latency_max(), (3 * MILLISECOND) + 250'000);
}

// Our own packet coming back measures the round trip, and the peer offset is left out of it.
TEST(owlm_session_told, our_own_packet_coming_back_measures_the_round_trip)
{
    Receiver receiver{};
    auto const ctx = receiver.context(/*peer_tai_offset_ns=*/250'000);
    auto const bytes = receiver.packet(OUR_MAC, 0, UTC_AT_PAIR + WORST_CASE_LATENCY);
    udptun::process_one_rx_datagram(receiver.codec, ctx, bytes, true, RAW_AT_PAIR + (9 * MILLISECOND));
    EXPECT_EQ(receiver.rtt.time_stats.snapshot().max_ns, 9 * MILLISECOND);
    EXPECT_EQ(receiver.remote_latency_max(), INT64_MIN);
}

// A stamp more than five seconds past the instant told is not a real one: the packet is dropped.
TEST(owlm_session_told, a_stamp_far_past_the_instant_told_is_dropped)
{
    Receiver receiver{};
    auto const ctx = receiver.context();
    auto const bytes = receiver.packet(THEIR_MAC, 0, UTC_AT_PAIR + (6 * SECOND));
    udptun::process_one_rx_datagram(receiver.codec, ctx, bytes, true, RAW_AT_PAIR);
    EXPECT_EQ(receiver.tracker.dropped_invalid(), uint64_t{1});
    EXPECT_EQ(receiver.remote_latency_max(), INT64_MIN);
}

// Our own packet, stamped before the wire clock moved to another timeline and still on its way:
// its stamp and its arrival are on different timelines. It is dropped before it reaches the
// round trip figures, the loss tracker or the scan reference. The first packet stamped on the
// new timeline is measured.
TEST(owlm_session_told, our_own_packet_from_before_a_change_of_timeline_is_discarded)
{
    Receiver receiver{};
    auto const ctx = receiver.context();
    (void)receiver.timeline.stamped(6, 0);  // not a change: the first packet
    receiver.wire_moves_to(1);
    udptun::follow_wire_timeline(receiver.timeline, ctx, 7, 1);
    auto const stale = receiver.packet(OUR_MAC, 6, UTC_AT_PAIR + WORST_CASE_LATENCY);
    udptun::process_one_rx_datagram(receiver.codec, ctx, stale, true, RAW_AT_PAIR + (9 * MILLISECOND));
    EXPECT_EQ(receiver.tracker.dropped_invalid(), uint64_t{1});
    EXPECT_EQ(receiver.redundancy.primary_received(), uint64_t{0});
    EXPECT_EQ(receiver.rtt.time_stats.snapshot().count, uint64_t{0});
    EXPECT_EQ(receiver.last_stamp.load(), int64_t{0});
    auto const fresh = receiver.packet(OUR_MAC, 7, UTC_AT_PAIR + WORST_CASE_LATENCY);
    udptun::process_one_rx_datagram(receiver.codec, ctx, fresh, true, RAW_AT_PAIR + (9 * MILLISECOND));
    EXPECT_EQ(receiver.tracker.dropped_invalid(), uint64_t{1});
    EXPECT_EQ(receiver.redundancy.primary_received(), uint64_t{1});
    EXPECT_EQ(receiver.rtt.time_stats.snapshot().max_ns, 9 * MILLISECOND);
}

// The wire clock has moved and we have not stamped on its new timeline yet: every packet of ours
// that arrives was stamped on the old one.
TEST(owlm_session_told, our_own_packet_arriving_before_we_stamp_on_the_new_timeline_is_discarded)
{
    Receiver receiver{};
    auto const ctx = receiver.context();
    (void)receiver.timeline.stamped(6, 0);  // not a change: the first packet
    receiver.wire_moves_to(1);
    auto const bytes = receiver.packet(OUR_MAC, 6, UTC_AT_PAIR + WORST_CASE_LATENCY);
    udptun::process_one_rx_datagram(receiver.codec, ctx, bytes, true, RAW_AT_PAIR + (9 * MILLISECOND));
    EXPECT_EQ(receiver.tracker.dropped_invalid(), uint64_t{1});
    EXPECT_EQ(receiver.redundancy.primary_received(), uint64_t{0});
}

// The other end's packets are stamped from its own clock: our change of timeline does not turn
// them away.
TEST(owlm_session_told, a_remote_packet_is_measured_across_our_change_of_timeline)
{
    Receiver receiver{};
    auto const ctx = receiver.context();
    (void)receiver.timeline.stamped(6, 0);  // not a change: the first packet
    receiver.wire_moves_to(1);
    auto const bytes = receiver.packet(THEIR_MAC, 0, UTC_AT_PAIR + (1 * MILLISECOND) + WORST_CASE_LATENCY);
    udptun::process_one_rx_datagram(receiver.codec, ctx, bytes, true, RAW_AT_PAIR + (4 * MILLISECOND));
    EXPECT_EQ(receiver.remote_latency_max(), 3 * MILLISECOND);
    EXPECT_EQ(receiver.tracker.dropped_invalid(), uint64_t{0});
}

// The first packet stamped on another timeline starts the loss tracker afresh and clears the
// scan reference: both belonged to the old timeline. The counts stay, and a packet stamped on
// the same timeline as the last changes nothing.
TEST(owlm_session_told, the_first_packet_on_another_timeline_starts_the_loss_tracker_afresh)
{
    Receiver receiver{};
    auto const ctx = receiver.context();
    udptun::follow_wire_timeline(receiver.timeline, ctx, 0, 0);
    auto const bytes = receiver.packet(OUR_MAC, 0, UTC_AT_PAIR + WORST_CASE_LATENCY);
    udptun::process_one_rx_datagram(receiver.codec, ctx, bytes, true, RAW_AT_PAIR + (9 * MILLISECOND));
    udptun::follow_wire_timeline(receiver.timeline, ctx, 1, 0);
    EXPECT_EQ(receiver.redundancy.pending_count(), size_t{1});
    EXPECT_EQ(receiver.last_stamp.load(), UTC_AT_PAIR + WORST_CASE_LATENCY);
    udptun::follow_wire_timeline(receiver.timeline, ctx, 2, 1);
    EXPECT_EQ(receiver.redundancy.pending_count(), size_t{0});
    EXPECT_EQ(receiver.redundancy.primary_received(), uint64_t{1});
    EXPECT_EQ(receiver.last_stamp.load(), int64_t{0});
}

TEST_MAIN(statusbar_owlm, owlm_session_told_test)
