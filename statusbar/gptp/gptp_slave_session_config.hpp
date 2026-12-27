#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The settings of a gPTP SlaveSession. They are apart from the session so
/// that code which only carries them builds where the session itself does
/// not.

#include "statusbar/gptp/gptp_config.hpp"
#include "statusbar/realtime/realtime.hpp"

#include <cstdint>
#include <string>

namespace statusbar::gptp {

/// The largest fixed error and the largest manual peer delay an option gives a session: one second
/// each, far past any link's, and small enough that a sum with a time or a measured error is in range.
inline constexpr int64_t MAX_FIXED_ERROR_NS = 1'000'000'000;
inline constexpr int64_t MAX_MANUAL_PEER_DELAY_NS = 1'000'000'000;

/// Whether @p ns is a fixed error an option may give. One below zero counts as none, as before.
[[nodiscard]] constexpr auto fixed_error_in_range(int64_t const ns) noexcept -> bool
{
    return ns <= MAX_FIXED_ERROR_NS;
}

/// Whether @p ns is a manual peer delay an option may give. One below zero asks for the measured
/// delay, as before.
[[nodiscard]] constexpr auto manual_peer_delay_in_range(int64_t const ns) noexcept -> bool
{
    return ns <= MAX_MANUAL_PEER_DELAY_NS;
}

struct SlaveSessionConfig
{
    std::string interface{"eth0"};
    Profile profile{Profile::Standard};
    bool software_timestamping{false};
    int64_t manual_peer_delay_ns{-1};
    int64_t phase_jump_threshold_ns{-1};
    double servo_kp{-1.0};  // <0 → use profile default
    double servo_ki{-1.0};  // <0 → use profile default
    /// Keep a gPTP <-> CLOCK_MONOTONIC_RAW bridge. RAW is the one clock the
    /// bridge is kept against: it is the application's only timing reference.
    bool bridge{false};
    bool verbose{false};

    /// How fast the bridge's line may go wrong while no Sync arrives, in
    /// parts per billion: the deployment's oscillator and temperature
    /// figure. See GptpTimeBridge::holdover_drift_ppb.
    uint32_t holdover_drift_ppb{realtime::DEFAULT_HOLDOVER_DRIFT_PPB};

    /// An error of the link to the master that no anchor shows, in
    /// nanoseconds: this machine's hardware figure. See
    /// GptpTimeBridge::fixed_error_ns.
    int64_t fixed_error_ns{0};

    /// When true (and software_timestamping is false), use the
    /// hardware-timestamping passthrough path: PHC is read for time
    /// and used for SO_TIMESTAMPING, but the servo's phase / frequency
    /// corrections accumulate in a SoftClock instead of being applied
    /// to the PHC via clock_adjtime / clock_settime. The application
    /// reads master time through the bridge's line (`bridge.gptp_line()`),
    /// anchored at each Sync on the master time the Sync carried.
    ///
    /// Use this mode when master-time consumption is contained inside
    /// the process and the system PHC must not be modified — e.g.
    /// owlm with self-contained gPTP, no ptp4l-style discipline.
    bool phc_passthrough{false};
};

}  // namespace statusbar::gptp
