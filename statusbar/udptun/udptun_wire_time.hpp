#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/realtime/realtime_clock.hpp"

namespace statusbar::udptun {

/// The clock a tunnel stamps its packets with: whatever both ends agreed
/// on. It is gPTP time where the ends follow one grandmaster, TAI where
/// each end maps its own time to TAI, and the system clock's UTC where
/// they have nothing else. One type for all of them keeps a time meant
/// for the wire apart from this end's own CLOCK_MONOTONIC_RAW and gPTP
/// times; the fields that carry it in a packet are counts.
struct WireTimelineTag
{};
using WireTimeline = realtime::Clock<WireTimelineTag>;
using WireTime = WireTimeline::time_point;
using BoundedWireTime = realtime::BoundedTime<WireTimeline>;

}  // namespace statusbar::udptun
