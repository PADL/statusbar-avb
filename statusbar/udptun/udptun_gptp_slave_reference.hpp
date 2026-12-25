#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The time reference that is this program's own gPTP slave: the wire time
/// is the grandmaster's, read through the slave's bridge from
/// CLOCK_MONOTONIC_RAW. For builds that have the gPTP slave.
///
/// offer_gptp_slave_reference() is in one of two source files, and the
/// build option STATUSBAR_AVB_UDPTUN_GPTP_SLAVE_REFERENCE picks which: the
/// one that offers the reference, or the one that offers nothing.

#include "statusbar/gptp/gptp_slave_session_config.hpp"
#include "statusbar/udptun/udptun_time_reference.hpp"

#include <cstdint>

namespace statusbar::udptun {

struct GptpSlaveReferenceSettings
{
    /// The slave itself. It must keep its bridge: the wire time is read
    /// through it.
    gptp::SlaveSessionConfig slave{};

    /// The reference is ready once this many of the bridge's anchors in a
    /// row have rates within stable_rate_ppm of each other and offsets
    /// within stable_offset_ns. During the servo's pull-in the bridge's rate
    /// swings by tens of ppm from one anchor to the next, and a time made
    /// through it then is wrong by far more than a measurement can stand.
    int stable_samples{16};
    double stable_rate_ppm{3.0};
    int64_t stable_offset_ns{100'000};
};

/// The name the reference is offered under.
inline constexpr std::string_view GPTP_SLAVE_REFERENCE_NAME{"gptp-slave"};

/// Offer the gPTP slave under GPTP_SLAVE_REFERENCE_NAME, in a build that has
/// the reference. Making it starts the slave.
/// @param settings The slave and the warm-up rule; it must outlive @p menu
void offer_gptp_slave_reference(TimeReferenceMenu& menu, GptpSlaveReferenceSettings const& settings);

}  // namespace statusbar::udptun
