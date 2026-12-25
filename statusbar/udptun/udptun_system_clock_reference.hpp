#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The time reference that is the system clock: the wire time is UTC as the
/// operating system keeps it. Both ends are then as close as their time
/// daemons hold them. It has no master link, so a session on it runs its
/// polling loop.

#include "statusbar/udptun/udptun_system_clock.hpp"
#include "statusbar/udptun/udptun_time_reference.hpp"
#include "statusbar/udptun/udptun_wire_clock.hpp"

#include <memory>

namespace statusbar::udptun {

/// How the system clock's error is taken to grow.
struct SystemClockReferenceSettings
{
    /// How fast the clock's worst-case error grows from its time daemon's
    /// last update, in parts per billion.
    uint32_t holdover_drift_ppb{realtime::DEFAULT_HOLDOVER_DRIFT_PPB};

    /// An error the daemon's own report does not show, added to its bound
    /// at every update.
    realtime::Nanoseconds fixed_error{0};
};

class SystemClockReference final : public TimeReference
{
  public:
    /// The name the reference is offered under.
    static constexpr std::string_view NAME{"realtime"};

    /// @param clock Where the system clock is read
    /// @param settings How its error grows
    SystemClockReference(std::unique_ptr<SystemClock> clock, SystemClockReferenceSettings const& settings) noexcept;

    [[nodiscard]] auto name() const noexcept -> std::string_view override { return NAME; }

    /// Reads the two clocks together and answers for @p raw from that pair,
    /// so the answer is carried a few hundred nanoseconds at most.
    [[nodiscard]] auto wire(realtime::MonotonicRawClock::time_point raw) noexcept -> BoundedWireTime override;

    void service(realtime::MonotonicRawClock::time_point raw) noexcept override { watch_.service(raw); }
    [[nodiscard]] auto ready() const noexcept -> bool override { return true; }
    [[nodiscard]] auto quality() const noexcept -> TimeReferenceQuality override;
    [[nodiscard]] auto wait_on() const noexcept -> std::span<int const> override { return {}; }
    void stop() noexcept override {}
    [[nodiscard]] auto timer_line() const noexcept -> TimerLine const* override { return nullptr; }

  private:
    std::unique_ptr<SystemClock> clock_;
    SystemClockWatch watch_;
    SystemClockLine line_{};
};

/// Offer the system clock under SystemClockReference::NAME.
/// @param settings How its error grows; it must outlive @p menu
void offer_system_clock_reference(TimeReferenceMenu& menu, SystemClockReferenceSettings const& settings);

}  // namespace statusbar::udptun
