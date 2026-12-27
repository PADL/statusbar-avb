#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_udptun_egress.hpp
/// @brief Pure helpers for the inter-site tunnel egress -> local-talker path.
///
/// First seam of the EntityUdptunBridge extraction (god-object phase 2): the
/// egress fill used to write de-tunneled PCM straight into AvbEntityAudioIO's
/// shared audio_buffer_. This pulls the int32-network-byte-order -> float
/// conversion into a buffer-agnostic, unit-testable function that takes the
/// destination as an out-span, so the later egress move doesn't reach into
/// entity state directly.

#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/udptun/udptun_audio_egress.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

namespace statusbar::avb_entity {

/// The frames in a tunnel packet the egress looks for when its configuration names none (0).
inline constexpr uint16_t UDPTUN_EGRESS_DEFAULT_FRAMES = 44;

/// The frames in each tunnel packet the egress looks for: @p configured, or the default for 0.
[[nodiscard]] constexpr auto udptun_egress_frames(uint16_t const configured) noexcept -> uint16_t
{
    return (configured > 0) ? configured : UDPTUN_EGRESS_DEFAULT_FRAMES;
}

/// What an egress is made from: the packets it keeps, the rate they play at and the playout delay.
struct UdptunEgressNeeds
{
    size_t channels;
    uint16_t frames;
    uint32_t sample_rate_hz;
    int64_t wcl_ns;
};

/// The egress's configuration for tunnel packets of @p needs.frames frames of @p needs.channels
/// channels of int32. Nothing when the count of channels is more than 16 bits hold, or when such a
/// packet does not fit a slot of the egress (udptun::AudioEgress::fits()). The egress and its codec
/// are made only from what this gives, so the channel count they hold is the entity's own.
[[nodiscard]] constexpr auto udptun_egress_config(UdptunEgressNeeds const& needs) noexcept
    -> std::optional<udptun::AudioEgress<>::Config>
{
    if (needs.channels > std::numeric_limits<uint16_t>::max()) {
        return std::nullopt;
    }
    udptun::AudioEgress<>::Config const ec{
        .channels = static_cast<uint16_t>(needs.channels),
        .sample_rate_hz = needs.sample_rate_hz,
        .bytes_per_sample = 4,
        .frames_per_packet = needs.frames,
        .wcl_ns = needs.wcl_ns};
    return udptun::AudioEgress<>::fits(ec) ? std::optional{ec} : std::nullopt;
}

/// De-interleave `samples` frames of interleaved 32-bit big-endian (network
/// byte order) PCM from `pcm_be` into normalized float in `out`, channel-major
/// interleaved. Each int32 maps to [-1, 1) via /2^31.
///
/// `pcm_be` must hold at least samples*channels*4 bytes and `out` at least
/// samples*channels floats (the egress fill guarantees both); on a short span
/// it writes nothing rather than reading/writing out of bounds.
inline void udptun_egress_deinterleave_to_float(
    std::span<uint8_t const> pcm_be, std::span<float> out, size_t const channels, size_t const samples)
{
    size_t const count = samples * channels;
    if ((pcm_be.size() < (count * 4)) || (out.size() < count)) {
        return;
    }
    for (size_t n = 0; n < count; ++n) {
        ieee::quadlet_t sample{0};
        span_load(sample, pcm_be.subspan(n * 4, 4));
        out[n] = static_cast<float>(static_cast<int32_t>(sample.get())) / 2147483648.0F;
    }
}

}  // namespace statusbar::avb_entity
