#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file
/// The counters of a BridgeLane as the text a tool's telemetry prints once a second.

#include "statusbar/avb_entity/avb_entity_bridge_lane.hpp"

#include <chrono>
#include <format>
#include <string>

namespace statusbar::avb_entity {

/// What @p lane counted since it was made, the frames waiting in it now, and how late the latest
/// block of its last run of late ones was. For the main loop: it allocates.
[[nodiscard]] inline auto lane_report(BridgeLane const& lane) -> std::string
{
    return std::format(
        "under={} under_frames={} over={} over_frames={} fill={} late={} latest={}us dropped={} out_of_time={}",
        lane.underruns(),
        lane.underrun_frames(),
        lane.overruns(),
        lane.overrun_frames(),
        lane.fill_frames(),
        lane.late_blocks(),
        std::chrono::duration_cast<std::chrono::microseconds>(lane.latest_block()).count(),
        lane.blocks_dropped(),
        lane.blocks_out_of_time());
}

}  // namespace statusbar::avb_entity
