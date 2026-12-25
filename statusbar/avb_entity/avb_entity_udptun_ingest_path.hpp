#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_udptun_ingest_path.hpp
/// @brief UdptunIngestPath — the inter-site tunnel's INGEST concern
/// (refactor phase C, split out of EntityUdptunBridge).
///
/// Local stream audio -> AAF-v1/AnnexJ datagrams to the peer: the codec + the
/// TAI-anchored reframer, the redundant-TX delay line, and the three sources
/// that can feed it (real listener audio with AM824->int32 transcode, the
/// silence filler, and the logarithmic test sweep with its TAI pacing). The
/// tunnel socket is borrowed from UdptunTransport (send()/tx_lock()); the
/// ingest never owns it.

#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_media_rate.hpp"
#include "statusbar/avb_entity/avb_entity_stream_rx_sink.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_format.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_telemetry.hpp"
#include "statusbar/avb_entity/avb_entity_wake_time.hpp"
#include "statusbar/avb_entity/log_sweep_generator.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_atomic_triple_buffer.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/udptun/udptun_aaf_v1_codec.hpp"
#include "statusbar/udptun/udptun_audio_ingest.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

namespace statusbar::avb_entity {

class UdptunTransport;

class UdptunIngestPath
{
  public:
    UdptunIngestPath(
        AvbEntityAudioIOConfig const& config,
        size_t const& channels,
        MediaClockRateTracker const& rate_tracker,
        itc::AtomicTripleBuffer<ptpclient::GpsTaiSnapshot>& tai_snapshot,
        std::atomic<int64_t> const& last_gptp_ns,
        UdptunTransport& transport,
        UdptunTelemetry telemetry) noexcept
        : config_{config}
        , channels_{channels}
        , rate_tracker_{rate_tracker}
        , tai_snapshot_{tai_snapshot}
        , last_gptp_ns_{last_gptp_ns}
        , transport_{transport}
        , telemetry_{std::move(telemetry)}
    {}

    /// The media thread, first thing in each wake: the wake's gPTP time, what ingested audio is timed against.
    void tell_gptp_wake(MediaGptpClock::time_point const wake) noexcept { last_gptp_ns_.tell(wake); }
    /// The wake last told (tell_gptp_wake()); nothing before the first. Safe from any thread at any
    /// time, while the media thread tells: it is one or two loads of a 64-bit atomic and takes no
    /// lock of its own (WakeTime says what a load costs). What it gives is a wake that was told, whole.
    [[nodiscard]] auto last_gptp_wake() const noexcept -> std::optional<MediaGptpClock::time_point> { return last_gptp_ns_.last(); }

    /// The media thread, once in each wake that the tunnel is in use: the wake's instant @p raw, and
    /// @p tai, the entity's time reference at that instant on the tunnel's TAI timeline. Audio taken in
    /// from here on is stamped as seen at @p raw, and anchored at @p tai while the TAI mapping has no
    /// pair, until the next wake tells another. A wake whose reference has no time to give tells none:
    /// the time told before is forgotten, and audio then waits for the mapping or for a later wake.
    void tell_tunnel_time(TunnelInstant const raw, std::optional<realtime::TaiClock::time_point> const tai) noexcept
    {
        tunnel_instant_.tell(raw);
        if (tai.has_value()) {
            tunnel_time_.tell(*tai);
        } else {
            tunnel_time_.forget();
        }
    }
    /// The instant last told (tell_tunnel_time()); nothing before the first. Safe from any thread at
    /// any time, as last_gptp_wake() is.
    [[nodiscard]] auto last_tunnel_instant() const noexcept -> std::optional<TunnelInstant> { return tunnel_instant_.last(); }
    /// The time last told (tell_tunnel_time()); nothing before the first, and nothing after a wake
    /// that told none. Safe from any thread at any time, as last_gptp_wake() is.
    [[nodiscard]] auto last_tunnel_time() const noexcept -> std::optional<realtime::TaiClock::time_point>
    {
        return tunnel_time_.last();
    }

    UdptunIngestPath(UdptunIngestPath const&) = delete;
    auto operator=(UdptunIngestPath const&) -> UdptunIngestPath& = delete;
    UdptunIngestPath(UdptunIngestPath&&) = delete;
    auto operator=(UdptunIngestPath&&) -> UdptunIngestPath& = delete;
    ~UdptunIngestPath() = default;

    /// Inject the main/reactor-thread logger (setup lines).
    void set_ctl_logger(logging::Logger const log) noexcept { ctl_log_ = log; }

    /// Build the codec / reframer / buffer state and arm the ingest. Socket-free
    /// (the punch-worker path builds state long before a socket exists).
    void build_state();
    [[nodiscard]] auto enabled() const noexcept -> bool { return enable_; }
    /// The TAI time of the next frame to be taken in; nothing before any was. For tests and
    /// diagnostics on the thread that takes audio in: the time moves with the audio.
    [[nodiscard]] auto running() const noexcept -> std::optional<realtime::TaiClock::time_point>
    {
        return (ingest_.has_value() && anchored_) ? ingest_->running() : std::nullopt;
    }

    /// Fresh tunnel socket: drop the TAI anchor + sweep pacing state so both
    /// re-anchor on the new stream. Called by the transport's install hook,
    /// inside the tx lock (the anchor is send-visible state).
    void reanchor() noexcept
    {
        anchored_ = false;
        sweep_anchor_.reset();
        sweep_frames_emitted_ = 0;
    }

    /// A listener offers one accepted stream packet's audio (reactor thread).
    /// Ingested only when this is the configured tunnel source stream and the
    /// test sweep is not replacing the source; AM824 MBLA is transcoded to
    /// int32 first (the tunnel transport + far egress are int32).
    void offer_listener_audio(uint16_t stream_index, StreamAudioFormat fmt, std::span<uint8_t const> payload);

    /// Media-thread silence filler: feed @p frames of zero PCM so the entity
    /// transmits silence as if its listener source were sending zeros.
    void ingest_silence(size_t frames);

    /// Media-thread test-sweep source for one packet slot at the TAI time @p packet:
    /// emits however many sweep frames elapsed TAI implies (bounded catch-up),
    /// so the ingest timestamps stay locked to TAI with zero drift (refactor
    /// phase C: this pacing moved here from AvbEntityAudioIO::process_audio).
    void sweep_tick(realtime::TaiClock::time_point packet);
    /// sweep_tick() with the slot's time as a count of TAI nanoseconds; zero is no time and does nothing.
    void sweep_tick(int64_t const pkt_tai_ns)
    {
        if (pkt_tai_ns != 0) {
            sweep_tick(realtime::TaiClock::from_ns(pkt_tai_ns));
        }
    }

    /// Diagnostic: current size of the AM824->int32 transcode scratch (grows on
    /// the first oversized packet; a growth proves the AM824 path ran).
    [[nodiscard]] auto am824_transcode_bytes() const noexcept -> size_t { return am824_transcode_buf_.size(); }

  private:
    /// GPS-TAI mapping for the ingest anchor/discipline, resolved without racing
    /// the single-threaded Kalman. On the media thread (rt_caller) the Kalman is
    /// coherent (same thread as its writer) so read it directly; on the reactor
    /// thread consume the latest published snapshot. Gives TAI at the wake last
    /// told, nothing while the mapping has no pair or no wake was told, and the
    /// media thread's verdict on the system clock behind the mapping.
    struct IngestTai
    {
        std::optional<realtime::TaiClock::time_point> tai;
        bool tai_usable;
    };
    [[nodiscard]] auto ingest_gps_tai(bool rt_caller) -> IngestTai;

    void ingest_audio(std::span<uint8_t const> audio, bool real_source = true, bool rt_caller = false);
    /// Real audio from the source was taken in: stamped with the instant and the time last told, if any were.
    void stamp_real_ingest() noexcept;
    void ingest_am824_as_int32(std::span<uint8_t const> mbla);
    void ingest_sweep(size_t frames);
    void send(int64_t tai_ns, std::span<uint8_t const> pcm);
    void count_sent(bool timestamp_uncertain);
    /// The redundancy delay line: keep this primary, and replay as the
    /// redundant copy the one from redun_depth_ sends ago.
    void store_primary(uint32_t seq, int64_t tai_ns, std::span<uint8_t const> pcm);
    void replay_redundant(size_t pcm_bytes);
    void send_encoded(
        ieee::Eui64 const& stream_id, uint32_t sequence, int64_t tai_ns, std::span<uint8_t const> pcm, bool timestamp_uncertain);

    AvbEntityAudioIOConfig const& config_;
    size_t const& channels_;
    MediaClockRateTracker const& rate_tracker_;
    itc::AtomicTripleBuffer<ptpclient::GpsTaiSnapshot>& tai_snapshot_;
    WakeTime<MediaGptpClock> last_gptp_ns_;
    /// The entity's time reference, on the tunnel's TAI timeline, at the media thread's latest wake.
    WakeTime<realtime::TaiClock> tunnel_time_{WakeTime<realtime::TaiClock>::never_stored()};
    /// The instant of the media thread's latest wake: what elapsed time is measured from.
    WakeTime<realtime::MonotonicRawClock> tunnel_instant_{WakeTime<realtime::MonotonicRawClock>::never_stored()};
    UdptunTransport& transport_;
    UdptunTelemetry telemetry_;
    std::optional<logging::Logger> ctl_log_{};

    bool enable_{false};
    std::optional<udptun::AudioIngest<>> ingest_{};
    std::optional<udptun::AafV1OverAnnexJCodec> codec_{};
    std::vector<uint8_t> txbuf_{};
    ieee::Eui64 stream_id_{};
    uint32_t seq_{0};
    bool anchored_{false};
    /// The tu bit of the packets being made now: set while the system clock the
    /// TAI comes from is outside the limit for vouching for it (or not yet judged).
    /// Written and read under the tunnel's tx lock.
    bool timestamp_uncertain_{true};

    // --- Redundant-TX delay line (optional) -----------------------------------
    ieee::Eui64 redundant_id_{};
    struct RedunSlot
    {
        uint32_t seq{0};
        int64_t tai{0};
        bool valid{false};
        bool timestamp_uncertain{false};  ///< the copy says what its primary said
        std::vector<uint8_t> pcm{};
    };
    std::vector<RedunSlot> redun_ring_{};
    size_t redun_head_{0};
    size_t redun_depth_{0};

    /// Pre-zeroed silence block for the silence source.
    std::vector<uint8_t> silence_buf_{};

    // --- Sweep test source ----------------------------------------------------
    /// The most sweep frames one packet slot brings: a few packets' worth, so that a held-up
    /// media thread catches up in bounded bursts. The sweep's buffer holds this many.
    static constexpr size_t SWEEP_FRAMES_PER_SLOT = static_cast<size_t>(ClassA96k::SAMPLES_PER_PACKET) * 4;
    LogSweepGenerator sweep_gen_{};
    std::vector<uint8_t> sweep_buf_{};
    std::optional<realtime::TaiClock::time_point> sweep_anchor_{};  ///< the first slot's time; none until one
    uint64_t sweep_frames_emitted_{0};

    /// AM824 MBLA -> int32 transcode scratch.
    std::vector<uint8_t> am824_transcode_buf_{};
};

}  // namespace statusbar::avb_entity
