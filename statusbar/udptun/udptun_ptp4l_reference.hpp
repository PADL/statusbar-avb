#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The time reference that is a PHC kept by ptp4l: the wire time is the
/// PHC's, read through a regression bridge from CLOCK_MONOTONIC_RAW. For
/// builds that have the PHC client.
///
/// offer_ptp4l_reference() is in one of two source files, and the build
/// option STATUSBAR_AVB_UDPTUN_PHC_REFERENCE picks which: the one that
/// offers the reference, or the one that offers nothing.

#include "statusbar/ptpclient/ptpclient_setup.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/udptun/udptun_time_reference.hpp"

namespace statusbar::udptun {

struct Ptp4lReferenceSettings
{
    /// The PHC client, its bridge and its sampling.
    ptpclient::PtpAppConfig app{};

    /// How long making the reference waits for the bridge to be healthy. A
    /// PHC that ptp4l is not disciplining never is, and the wait must end.
    realtime::Nanoseconds healthy_within{30'000'000'000LL};
};

/// The name the reference is offered under.
inline constexpr std::string_view PTP4L_REFERENCE_NAME{"ptp4l"};

/// Whether a realtime timer's thread locks the process's memory when it
/// starts (realtime::TimerConfig::lock_memory), in a program whose time
/// reference is the PHC. Memory locking is the PHC setup's there: it locks
/// the whole process once unless told not to (ptp.no-mlock), and a timer
/// that locked again behind that flag would undo it, so the flag rules.
/// @param settings The PHC reference's settings
/// @param timer_lock_memory The timer's own setting
[[nodiscard]] constexpr auto timer_locks_memory_beside_ptp4l(
    Ptp4lReferenceSettings const& settings, bool const timer_lock_memory) noexcept -> bool
{
    return timer_lock_memory && settings.app.lock_memory;
}

/// Offer the PHC under PTP4L_REFERENCE_NAME, in a build that has the
/// reference. Making it blocks until the bridge is healthy, for
/// healthy_within at most.
/// @param settings The client and the wait; it must outlive @p menu
void offer_ptp4l_reference(TimeReferenceMenu& menu, Ptp4lReferenceSettings const& settings);

}  // namespace statusbar::udptun
