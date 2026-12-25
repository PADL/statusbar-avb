#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_udptun_egress_path.hpp
/// @brief UdptunEgressPath — the inter-site tunnel's EGRESS concern
/// (refactor phase C, split out of EntityUdptunBridge).
///
/// Peer datagrams -> local AVB talkers: decode AAF-v1/AnnexJ, submit into the
/// WCL-buffered AudioEgress, play out onto the entity's audio buffer at the
/// TAI playout clock, record per-packet timing to the optional colbin, and
/// self-heal a stale playout anchor. The RX socket is borrowed from
/// UdptunTransport (rx_fd()); the egress never owns it. Media-thread only
/// (drain + fill + self-heal all run on the media timer).

#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_telemetry.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_told_tai.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_watch.hpp"
#include "statusbar/colbin/colbin_writer.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_clock_quality_tracker.hpp"
#include "statusbar/udptun/udptun_aaf_v1_codec.hpp"
#include "statusbar/udptun/udptun_audio_egress.hpp"

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <utility>
#include <vector>

namespace statusbar::avb_entity {

class UdptunTransport;

class UdptunEgressPath
{
  public:
    UdptunEgressPath(
        AvbEntityAudioIOConfig const& config,
        size_t const& channels,
        std::pmr::vector<float>& audio_buffer,
        UdptunTransport& transport,
        UdptunTelemetry telemetry) noexcept
        : config_{config}
        , channels_{channels}
        , audio_buffer_{audio_buffer}
        , transport_{transport}
        , telemetry_{std::move(telemetry)}
    {}

    UdptunEgressPath(UdptunEgressPath const&) = delete;
    auto operator=(UdptunEgressPath const&) -> UdptunEgressPath& = delete;
    UdptunEgressPath(UdptunEgressPath&&) = delete;
    auto operator=(UdptunEgressPath&&) -> UdptunEgressPath& = delete;
    ~UdptunEgressPath() = default;

    /// Inject the main/reactor-thread logger (setup lines).
    void set_ctl_logger(logging::Logger const log) noexcept { ctl_log_ = log; }

    /// Build the codec / egress / buffer state (+ optional colbin) and arm the
    /// egress. Socket-free (the punch-worker path builds state long before a
    /// socket exists).
    void build_state();
    [[nodiscard]] auto active() const noexcept -> bool { return active_; }

    /// Drain the tunnel RX socket: decode each datagram and submit its PCM into
    /// the WCL playout buffer; tally liveness + timing telemetry. @p arrival is
    /// the time of the wake that drains, on the tunnel's TAI timeline: the
    /// timing recorder writes it for each datagram of the drain, which is as
    /// near as a datagram's arrival is known. With none, nothing is recorded.
    void drain_rx(std::optional<realtime::TaiClock::time_point> arrival);
    /// Play out @p samples frames into the entity's float audio buffer, for a packet slot whose
    /// time by the entity's tunnel clock is @p slot (missing frames become silence). A slot with
    /// no time is all silence, and the egress keeps the place it has.
    void fill(TunnelTai const& slot, size_t samples);
    /// Play out @p samples frames due at the TAI time @p playout into the entity's
    /// float audio buffer (missing frames become silence).
    void fill(realtime::TaiClock::time_point playout, size_t samples);
    /// fill() with the time as a count of TAI nanoseconds.
    void fill(int64_t const now_tai_ns, size_t const samples) { fill(realtime::TaiClock::from_ns(now_tai_ns), samples); }

    /// Fresh tunnel socket (transport install hook): drop any stale playout
    /// timeline so a re-punch never leaves the egress stuck emitting silence
    /// (it re-anchors on the first packet of the new stream), and reset the
    /// egress-silence watchdog baselines. @p now is the instant of the wake that installed it.
    void on_fresh_tunnel(TunnelInstant const now) noexcept
    {
        if (egress_) {
            egress_->reset();
        }
        heal_.fresh_tunnel(now, real_frames_);
    }

    /// Egress-anchor self-heal, run per media wake by the transport service at
    /// the wake's instant @p now. Detects DECODED tunnel AUDIO arriving while
    /// the egress emits no real audio for a sustained window — a stale playout
    /// timeline (the punch->egress startup race that can leave a node silent
    /// until a 2nd restart) — and reset()s it so it re-anchors on the next
    /// packet. Returns true to ESCALATE: several resets did not recover while
    /// audio kept arriving, so only a fresh tunnel can fix it (@p allow_escalate
    /// is false on a DIRECT-SHARED socket, which has no punch worker to
    /// re-create one). The rule and its times are UdptunEgressHeal's.
    [[nodiscard]] auto self_heal(TunnelInstant now, bool allow_escalate) -> bool;

    /// Commit + close the optional per-packet timing recorder (entity stop()).
    void commit_colbin();

  private:
    /// There is a socket to drain and state to drain it into.
    [[nodiscard]] auto drain_ready(size_t frame_bytes) const noexcept -> bool;
    /// Take one datagram off the socket into the scratch buffer, without waiting.
    /// @return Its length; nothing when none waits
    [[nodiscard]] auto receive_one() -> std::optional<size_t>;
    /// One received datagram: counted, decoded, queued for playout, and
    /// written to the timing recorder when one is open and @p received says
    /// when the datagram came.
    void take_datagram(size_t len, size_t frame_bytes, std::optional<realtime::TaiClock::time_point> received);
    /// @return The whole frames the datagram carried
    auto queue_for_playout(udptun::AafV1OverAnnexJCodec::DecodedPacket const& dec, size_t frame_bytes) -> uint16_t;
    void count_received(udptun::AafV1OverAnnexJCodec::DecodedPacket const& dec);
    void record_timing(
        udptun::AafV1OverAnnexJCodec::DecodedPacket const& dec,
        uint16_t nf,
        std::optional<realtime::TaiClock::time_point> received);
    /// The recording's row for one packet. The packet's time is off the wire: one so far from
    /// @p received that the time between them does not fit is no timing sample, and has no row.
    [[nodiscard]] auto timing_record(
        udptun::AafV1OverAnnexJCodec::DecodedPacket const& dec, realtime::TaiClock::time_point received, uint16_t nf) const
        -> std::optional<udptun::UdpTunCsvRecord>;
    [[nodiscard]] auto role_of(uint64_t stream_id) const noexcept -> udptun::PacketRole;
    /// The bytes @p samples frames take in the egress's buffer; zero while the egress is off or
    /// the buffer has no room for them.
    [[nodiscard]] auto fill_bytes(size_t samples) const noexcept -> size_t;
    /// Read @p samples frames, @p need bytes, for the packet slot @p slot into the egress's buffer:
    /// at the slot's time, or silence for a slot with none (fill()).
    /// @return How many of the frames are real audio
    [[nodiscard]] auto read_slot(TunnelTai const& slot, size_t need, size_t samples) -> size_t;
    /// A read of @p samples frames brought @p real frames of real audio into the egress's buffer:
    /// count it, and hand the frames to the entity's audio buffer.
    void played(bool was_locked, size_t real, size_t samples);

    AvbEntityAudioIOConfig const& config_;
    size_t const& channels_;
    std::pmr::vector<float>& audio_buffer_;
    UdptunTransport& transport_;
    UdptunTelemetry telemetry_;
    std::optional<logging::Logger> ctl_log_{};

    bool active_{false};
    std::optional<udptun::AudioEgress<>> egress_{};
    std::optional<udptun::AafV1OverAnnexJCodec> egress_codec_{};
    std::vector<uint8_t> rxbuf_{};       ///< one-datagram recv scratch
    std::vector<uint8_t> egress_pcm_{};  ///< per-tick playout scratch (int32)
    std::optional<statusbar::colbin::Writer> egress_colbin_{};

    // --- Watchdog state (media thread) -----------------------------------------
    uint64_t real_frames_{0};  ///< cumulative real (non-concealed) egress frames
    UdptunEgressHeal heal_{};  ///< the self-heal's marks
};

}  // namespace statusbar::avb_entity
