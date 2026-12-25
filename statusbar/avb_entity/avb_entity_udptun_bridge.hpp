#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_udptun_bridge.hpp
/// @brief EntityUdptunBridge — the inter-site WAN tunnel facade.
///
/// Refactor phase C: the former single-class tunnel (45 members, ~16 concerns)
/// is split into three single-concern collaborators the bridge owns and wires:
///
///   - UdptunTransport   — sockets, STUN punch worker, keepalive, RX watchdog
///   - UdptunIngestPath  — local audio -> codec/reframer -> peer (+ sweep/silence)
///   - UdptunEgressPath  — peer -> WCL playout -> local talkers (+ self-heal)
///
/// plus the shared UdptunTelemetry (diagnostics). The owning entity talks only
/// to this facade: establishment selection (start), the per-wake media-thread
/// calls (service / egress drain+fill / source_tick), and the silence-source
/// gate — the tunnel-source pacing that used to live inline in the entity's
/// process_audio. The entity never reaches into tunnel members.

#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_stream_rx_sink.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_egress_path.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_format.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_ingest_path.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_telemetry.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_transport.hpp"
#include "statusbar/logging/logging.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace statusbar::avb_entity {

class EntityUdptunBridge : public StreamRxAudioSink
{
  public:
    /// The constructor below for an entity that tells the bridge each wake's gPTP time
    /// (tell_gptp_wake()) and gives it no count of it.
    EntityUdptunBridge(AvbEntityAudioIOConfig const& config, std::pmr::vector<float>& audio_buffer, size_t const& channels) noexcept
        : EntityUdptunBridge(config, audio_buffer, channels, WakeTime<MediaGptpClock>::never_stored())
    {}

    /// The media thread, first thing in each wake: the wake's instant of the gPTP time the media
    /// clock runs on, what the audio the tunnel takes in is timed against until the next wake. A
    /// bridge made with the constructor that takes a count reads that count until this is first called.
    void tell_gptp_wake(MediaGptpClock::time_point const wake) noexcept { ingest_.tell_gptp_wake(wake); }
    /// The wake last told (tell_gptp_wake()); nothing before the first. Safe from any thread at any
    /// time, while the media thread tells: it is one or two loads of a 64-bit atomic and takes no
    /// lock of its own (WakeTime says what a load costs). What it gives is a wake that was told, whole.
    [[nodiscard]] auto last_gptp_wake() const noexcept -> std::optional<MediaGptpClock::time_point>
    {
        return ingest_.last_gptp_wake();
    }

    EntityUdptunBridge(
        AvbEntityAudioIOConfig const& config,
        std::pmr::vector<float>& audio_buffer,
        size_t const& channels,
        std::atomic<int64_t> const& last_gptp_ns) noexcept
        : config_{config}
        , transport_{config, telemetry_}
        , ingest_{config, channels, last_gptp_ns, transport_, telemetry_}
        , egress_{config, channels, audio_buffer, transport_, telemetry_}
    {
        transport_.set_egress(&egress_);
        // Fresh tunnel socket: re-anchor the ingest TAI + reset the egress playout
        // timeline. Fired by the transport inside the stage+tx locks (see
        // UdptunTransport::set_on_socket_installed).
        transport_.set_on_socket_installed([this](TunnelInstant const now) {
            ingest_.reanchor();
            egress_.on_fresh_tunnel(now);
        });
    }

    /// Inject the main/reactor-thread logger (setup + rendezvous lines).
    void set_ctl_logger(logging::Logger const log) noexcept
    {
        transport_.set_ctl_logger(log);
        ingest_.set_ctl_logger(log);
        egress_.set_ctl_logger(log);
    }
    /// The punch worker's log channel — register with the tool's LogCollector.
    [[nodiscard]] auto worker_log_channel() noexcept -> logging::LogChannelBase& { return transport_.worker_log_channel(); }

    /// Bring up the tunnel per config (any failure is non-fatal — the entity
    /// runs its local AVB streams normally without the tunnel). With a
    /// rendezvous server, the async STUN punch-retry worker yields one shared
    /// socket for both directions; with direct ingest+egress one shared direct
    /// socket hole-punches both pinholes; otherwise each direction opens its
    /// own direct socket.
    void start();
    /// Tear down the worker + commit the optional egress timing recorder.
    void stop();

    // --- Media-thread per-wake calls -------------------------------------------
    //
    // The tunnel is told three times:
    //   - the wake's instant on CLOCK_MONOTONIC_RAW, once in each wake that the tunnel has work
    //     in. All elapsed time is measured between such instants: the punch service's keepalive
    //     and watchdog, the egress self-heal and the silence gate. A step of the system clock
    //     or of gPTP time moves none of them.
    //   - the entity's tunnel clock at that instant, on the tunnel's TAI timeline, and whether
    //     the time reference vouches for it, in the same call. The audio taken in between wakes
    //     is anchored to it and steered toward it; the hole-punch worker works out the rendezvous
    //     window from it. While the reference does not vouch for its time it is the held one
    //     (TunnelHold).
    //   - each packet slot's playout time, which is that same time moved on by the slot's place
    //     in the wake. The egress reads by it and the sweep paces by it.

    /// The tunnel has work in a wake, so the wake tells it the time (tell_tunnel_time()).
    [[nodiscard]] auto wants_tunnel_time() const noexcept -> bool
    {
        return punch_service_active() || egress_active() || ingest_.enabled();
    }
    /// The media thread, in each wake that wants_tunnel_time(), before the other per-wake calls:
    /// @p raw is the wake's instant and @p tai the entity's tunnel clock there, on the tunnel's
    /// TAI timeline; no time while there is none to give. Audio that the reactor takes in from
    /// here on is stamped as seen at @p raw, and is anchored at and steered toward @p tai, until
    /// the next wake tells another. The punch worker carries the last time told forward. Nothing
    /// in the tunnel reads an absolute clock.
    ///
    /// When the media thread was held up for a streaming window or more, audio the reactor took in
    /// meanwhile carries the instant told before that, and looks old at @p raw. If the source was
    /// streaming then, the silence gate stays shut for one window from @p raw: long enough for a
    /// source that still streams to be stamped anew.
    void tell_tunnel_time(TunnelInstant raw, TunnelTai const& tai) noexcept;
    /// The TAI time last told (tell_tunnel_time()); nothing before the first, and nothing after a
    /// wake that told none. Safe from any thread at any time, as last_gptp_wake() is.
    [[nodiscard]] auto last_tunnel_time() const noexcept -> std::optional<realtime::TaiClock::time_point>
    {
        return ingest_.last_tunnel_time();
    }
    /// The TAI of the instant @p raw as the punch worker works it out from the last time told,
    /// vouched for or not; nothing before the first. Safe from any thread at any time.
    [[nodiscard]] auto punch_worker_time_at(TunnelInstant const raw) const noexcept -> std::optional<realtime::TaiClock::time_point>
    {
        return transport_.told_tunnel_time_at(raw);
    }
    /// The instant last told (tell_tunnel_time()); nothing before the first. Safe from any thread
    /// at any time.
    [[nodiscard]] auto last_tunnel_instant() const noexcept -> std::optional<TunnelInstant>
    {
        return ingest_.last_tunnel_instant();
    }

    [[nodiscard]] auto punch_service_active() const noexcept -> bool { return transport_.punch_service_active(); }
    /// Install a socket the punch worker staged, and watch the tunnel, at the wake's instant @p now.
    void punch_service(TunnelInstant const now) { transport_.service(now); }

    [[nodiscard]] auto egress_active() const noexcept -> bool { return egress_.active(); }
    /// The packet slots of a wake need their TAI times: the egress plays by them, and so does the
    /// test sweep that stands in for the tunnel's source, on a node that receives nothing too.
    [[nodiscard]] auto wants_slot_times() const noexcept -> bool
    {
        return egress_active() || (config_.sweep_enable && ingest_.enabled());
    }
    /// Take what has arrived from the peer. @p arrival is the wake's time on the tunnel's TAI
    /// timeline, which the timing recorder writes for each datagram; nothing when the wake has none.
    void egress_drain_rx(std::optional<realtime::TaiClock::time_point> const arrival) { egress_.drain_rx(arrival); }
    /// Play @p samples frames into the entity's audio buffer, for a packet slot whose time by the
    /// entity's tunnel clock is @p slot. A slot with no time plays silence.
    void egress_fill(TunnelTai const& slot, size_t const samples) { egress_.fill(slot, samples); }
    /// Play @p samples frames due at the TAI time @p playout into the entity's audio buffer.
    void egress_fill(realtime::TaiClock::time_point const playout, size_t const samples) { egress_.fill(playout, samples); }
    /// egress_fill() with the time as a count of TAI nanoseconds.
    void egress_fill(int64_t const now_tai_ns, size_t const samples) { egress_.fill(now_tai_ns, samples); }

    /// The ingest silence-source gate, decided once per media wake. The silence
    /// source keeps the tunnel TX (and its NAT pinhole) alive ONLY while no real
    /// AVTP audio is arriving. The instant the listener source delivers packets,
    /// the reactor thread feeds those frames straight into the ingest; the
    /// media-timer thread MUST stand down, or the two threads would both submit
    /// to the same reframer -- double-feeding it (2x frame rate, TAI running
    /// ahead) and racing its non-thread-safe state. Mirrors the keepalive
    /// `streaming` predicate (one shared definition: udptun_source_streaming)
    /// so real audio always wins and is forwarded cleanly to the peer.
    /// @p now is the instant this wake told (tell_tunnel_time()).
    [[nodiscard]] auto should_emit_silence(TunnelInstant now) const -> bool;

    /// The tunnel source for one packet slot at the TAI time @p packet (none =
    /// no time this wake): the TAI-paced test sweep when [sweep] is
    /// enabled, else @p samples of silence when the silence gate is open.
    /// Media thread; replaces the pacing block that lived in process_audio.
    void source_tick(std::optional<realtime::TaiClock::time_point> packet, size_t samples, bool emit_silence);
    /// source_tick() with the slot's time as a count of TAI nanoseconds; zero is no time.
    void source_tick(int64_t const pkt_tai_ns, size_t const samples, bool const emit_silence)
    {
        source_tick(pkt_tai_ns == 0 ? std::nullopt : std::optional{realtime::TaiClock::from_ns(pkt_tai_ns)}, samples, emit_silence);
    }

    /// Tunnel telemetry (print_state).
    [[nodiscard]] auto telemetry() const noexcept -> UdptunTelemetry const& { return telemetry_; }

    /// The ingest path (tests / diagnostics).
    [[nodiscard]] auto ingest() noexcept -> UdptunIngestPath& { return ingest_; }

    /// StreamRxAudioSink: a listener offers one accepted stream packet's audio.
    /// Reactor thread; routed to the ingest path (source-stream + sweep gates).
    void on_listener_audio(
        uint16_t const stream_index, StreamAudioFormat const fmt, std::span<uint8_t const> const payload) override
    {
        ingest_.offer_listener_audio(stream_index, fmt, payload);
    }

  private:
    /// @p now is within a streaming window after the wake that ended a hold-up (tell_tunnel_time()).
    [[nodiscard]] auto just_held_up(TunnelInstant now) const noexcept -> bool;

    AvbEntityAudioIOConfig const& config_;
    /// Tunnel telemetry counters; shared with the entity's print_state.
    UdptunTelemetry telemetry_{};
    UdptunTransport transport_;
    UdptunIngestPath ingest_;
    UdptunEgressPath egress_;
    /// Media thread: the wake that ended the last hold-up during which the source may have streamed.
    std::optional<TunnelInstant> held_up_until_{};
};

}  // namespace statusbar::avb_entity
