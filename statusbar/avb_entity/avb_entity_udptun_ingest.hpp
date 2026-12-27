#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_udptun_ingest.hpp
/// @brief Pure helpers for the local-stream -> inter-site tunnel ingest path.
///
/// Companion to avb_entity_udptun_egress.hpp in the EntityUdptunBridge
/// extraction (god-object phase 2): the buffer-agnostic, unit-testable byte
/// conversions the ingest path uses, kept out of AvbEntityAudioIO.

#include "statusbar/avb_entity/avb_entity_udptun_watch.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/udptun/udptun_audio_ingest.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <type_traits>

namespace statusbar::avb_entity {

/// The longest a redundant copy is held back after its primary, in milliseconds.
inline constexpr int64_t UDPTUN_MAX_TEMPORAL_SHIFT_MS = 10'000;

/// The most that is added to the system clock to make the tunnel's TAI timeline, in nanoseconds.
/// TAI is 37 seconds ahead of UTC and gains a second at each leap second; a system clock's time plus
/// this is still a time.
inline constexpr int64_t UDPTUN_MAX_TAI_OFFSET_NS = 1'000'000'000'000;

/// The packets a redundant copy is held back by: @p shift_ms milliseconds of packets @p interval_us
/// microseconds apart, at least one. Nothing when @p shift_ms is below zero or above
/// UDPTUN_MAX_TEMPORAL_SHIFT_MS: within them the count of microseconds fits.
[[nodiscard]] constexpr auto udptun_redundant_depth(int64_t const shift_ms, uint32_t const interval_us) noexcept
    -> std::optional<size_t>
{
    if ((shift_ms < 0) || (shift_ms > UDPTUN_MAX_TEMPORAL_SHIFT_MS)) {
        return std::nullopt;
    }
    int64_t const packets = (shift_ms * 1000) / std::max<int64_t>(1, int64_t{interval_us});
    return std::max<size_t>(1, static_cast<size_t>(packets));
}

/// The frames in a tunnel packet the ingest makes when its configuration names none (0).
inline constexpr uint16_t UDPTUN_INGEST_DEFAULT_FRAMES = 48;

/// The frames in each tunnel packet the ingest makes: @p configured, or the default for 0.
[[nodiscard]] constexpr auto udptun_ingest_frames(uint16_t const configured) noexcept -> uint16_t
{
    return (configured > 0) ? configured : UDPTUN_INGEST_DEFAULT_FRAMES;
}

/// The ingest's configuration for tunnel packets of @p frames frames of @p channels channels of
/// int32 at @p sample_rate_hz. Nothing when the count of channels is more than 16 bits hold, or when
/// such a packet does not fit the ingest's buffer (udptun::AudioIngest::fits()). The ingest and its
/// codec are made only from what this gives, so the channel count they hold is the entity's own.
[[nodiscard]] constexpr auto udptun_ingest_config(
    size_t const channels, uint16_t const frames, uint32_t const sample_rate_hz) noexcept
    -> std::optional<udptun::AudioIngest<>::Config>
{
    if (channels > std::numeric_limits<uint16_t>::max()) {
        return std::nullopt;
    }
    udptun::AudioIngest<>::Config const ic{
        .channels = static_cast<uint16_t>(channels),
        .sample_rate_hz = sample_rate_hz,
        .bytes_per_sample = 4,
        .tunnel_frames_per_packet = frames};
    return udptun::AudioIngest<>::fits(ic) ? std::optional{ic} : std::nullopt;
}

/// Transcode AM824 MBLA data blocks to AAF-style int32 PCM into `out`.
///
/// Each MBLA quadlet is [label:8][audio:24] big-endian. The inter-site tunnel
/// and the far egress are AAF int32, so we drop the label and MSB-align the
/// 24-bit audio into an int32 ([a23:16][a15:8][a7:0][0x00] = audio << 8) — which
/// is exactly what stops the far end from reading the 0x40 label as the sample's
/// MSB. Lossless for 24-bit audio.
///
/// Processes floor(min(mbla, out)/4) quadlets and returns the bytes written.
inline auto udptun_am824_mbla_to_int32(std::span<uint8_t const> mbla, std::span<uint8_t> out) -> size_t
{
    size_t const quads = std::min(mbla.size(), out.size()) / 4;
    for (size_t q = 0; q < quads; ++q) {
        size_t const i = q * 4;
        out[i + 0] = mbla[i + 1];  // audio[23:16]
        out[i + 1] = mbla[i + 2];  // audio[15:8]
        out[i + 2] = mbla[i + 3];  // audio[7:0]
        out[i + 3] = 0x00;         // int32 low byte (24-bit MSB-aligned)
    }
    return quads * 4;
}

/// True while real (listener-sourced) tunnel audio is flowing: the last real
/// ingest happened within @p window_ns of @p now_tai_ns. Shared by the punch
/// keepalive (stands down while streaming) and the media thread's
/// silence-source gate (which MUST mirror the keepalive so real audio always
/// wins) — one definition so the two predicates can never drift apart. A zero
/// last/now (no sample yet / no clock) reads as not streaming.
[[nodiscard]] constexpr auto udptun_source_streaming(
    int64_t const last_real_ingest_tai_ns, int64_t const now_tai_ns, int64_t const window_ns = 100'000'000) noexcept -> bool
{
    return (last_real_ingest_tai_ns != 0) && (now_tai_ns != 0) && ((now_tai_ns - last_real_ingest_tai_ns) < window_ns);
}

/// How long after the last real tunnel audio the source still counts as streaming.
inline constexpr realtime::Nanoseconds UDPTUN_STREAMING_WINDOW{100'000'000};

/// The same rule for times of one clock: real tunnel audio was last taken in at
/// @p last_real_ingest, less than @p window before @p now. Nothing taken in yet reads as not
/// streaming, and so does a pair of times too far apart for their difference to fit. The
/// tunnel asks it of instants of the clock it measures elapsed time on (TunnelInstant).
template <UdptunTimePoint TimePoint>
[[nodiscard]] constexpr auto udptun_source_streaming(
    std::optional<std::type_identity_t<TimePoint>> const last_real_ingest,
    TimePoint const now,
    realtime::Nanoseconds const window = UDPTUN_STREAMING_WINDOW) noexcept -> bool
{
    return udptun_within(last_real_ingest, now, window);
}

/// Sweep pacing: how many frames to emit this tick so the cumulative emitted
/// count tracks elapsed TAI at @p sample_rate exactly — the ingest
/// avtp_timestamp stays locked to TAI with zero drift and the far egress
/// (playing on the same GPS-TAI clock) never under/over-runs. Bounded by
/// @p cap per call so a stall never bursts unbounded catch-up.
[[nodiscard]] constexpr auto udptun_sweep_frames_due(
    int64_t const elapsed_ns, uint64_t const frames_emitted, uint32_t const sample_rate, size_t const cap) noexcept -> size_t
{
    // Taken wide: in 64 bits the product overflows after about 27 hours at 96 kHz.
    auto const target =
        (elapsed_ns > 0) ? static_cast<uint64_t>((static_cast<__int128>(elapsed_ns) * sample_rate) / 1'000'000'000) : uint64_t{0};
    if (target <= frames_emitted) {
        return 0;
    }
    auto const n = static_cast<size_t>(target - frames_emitted);
    return (n > cap) ? cap : n;
}

}  // namespace statusbar::avb_entity
