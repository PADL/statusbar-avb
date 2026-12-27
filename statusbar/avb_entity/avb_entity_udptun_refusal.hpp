#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_udptun_refusal.hpp
/// @brief Whether the tunnel a configuration asks for can be made for a model, asked by the kind of
/// entity that has a tunnel before it makes one. The plan of an entity (avb_entity_audio_plan.hpp)
/// is shared with kinds that have none and with builds that have no tunnel code, and does not ask.

#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_egress.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_ingest.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <system_error>

namespace statusbar::avb_entity {

/// Whether the tunnel @p config asks for can carry an entity of @p channels channels at
/// @p sample_rate_hz: the packets its ingest makes fit the ingest's buffer when the ingest is asked for
/// (udptun_enable, udptun_ingest_config()), and the packets its egress looks for fit a slot when the
/// egress is (udptun_egress, udptun_egress_config()). A tunnel that is not asked for fits any entity.
[[nodiscard]] inline auto udptun_packets_fit(
    AvbEntityAudioIOConfig const& config, size_t const channels, uint32_t const sample_rate_hz) noexcept -> bool
{
    auto const ingest = udptun_ingest_config(channels, udptun_ingest_frames(config.udptun_frames_per_packet), sample_rate_hz);
    auto const egress = udptun_egress_config(
        {.channels = channels,
         .frames = udptun_egress_frames(config.udptun_frames_per_packet),
         .sample_rate_hz = sample_rate_hz,
         .wcl_ns = config.udptun_wcl_ns});
    bool const ingest_fits = (!config.udptun_enable) || ingest.has_value();
    bool const egress_fits = (!config.udptun_egress) || egress.has_value();
    return ingest_fits && egress_fits;
}

/// Whether the redundant copy @p config asks of the tunnel's ingest can be sent: none is asked for, or
/// udptun_temporal_shift_ms is a time a copy can be held back by (udptun_redundant_depth()).
[[nodiscard]] inline auto udptun_redundancy_fits(AvbEntityAudioIOConfig const& config) noexcept -> bool
{
    bool const asked_for = config.udptun_enable && config.udptun_redundant;
    return (!asked_for) || udptun_redundant_depth(config.udptun_temporal_shift_ms, 1).has_value();
}

/// Why the tunnel @p config asks for cannot be made for a model of @p channels channels at
/// @p sample_rate_hz: message_size when its packets do not fit (udptun_packets_fit), invalid_argument
/// when its redundant copy cannot be sent (udptun_redundancy_fits). Nothing when it can be made, and
/// when no tunnel is asked for.
[[nodiscard]] inline auto udptun_refusal(
    AvbEntityAudioIOConfig const& config, size_t const channels, uint32_t const sample_rate_hz) noexcept -> std::optional<std::errc>
{
    if (!udptun_packets_fit(config, channels, sample_rate_hz)) {
        return std::errc::message_size;
    }
    return udptun_redundancy_fits(config) ? std::nullopt : std::optional{std::errc::invalid_argument};
}

}  // namespace statusbar::avb_entity
