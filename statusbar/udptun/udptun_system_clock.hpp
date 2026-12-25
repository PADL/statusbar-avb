#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The system clock as a time reference asks for it: a pair of readings
/// taken together with CLOCK_MONOTONIC_RAW, and what the clock's keeper says
/// of it. KernelSystemClock reads the real clock. A test hands a reference
/// one of its own, and the reference's logic then runs on made-up time.

#include "statusbar/realtime/realtime.hpp"
#include "statusbar/realtime/realtime_clock_quality_tracker.hpp"
#include "statusbar/realtime/realtime_clock_sample.hpp"

namespace statusbar::udptun {

/// Where a reference gets the system clock from.
class SystemClock
{
  public:
    SystemClock() = default;
    virtual ~SystemClock() = default;
    SystemClock(SystemClock const&) = delete;
    auto operator=(SystemClock const&) -> SystemClock& = delete;
    SystemClock(SystemClock&&) = delete;
    auto operator=(SystemClock&&) -> SystemClock& = delete;

    /// The system clock and CLOCK_MONOTONIC_RAW read together.
    /// @param quality How well the system clock is known, which the pair carries
    [[nodiscard]] virtual auto read_pair(realtime::ClockQuality const& quality) noexcept
        -> realtime::ClockSample<realtime::UtcClock> = 0;

    /// What the clock's keeper, the time daemon, says of it now.
    [[nodiscard]] virtual auto read_report() noexcept -> realtime::ClockErrorReport = 0;
};

/// The system clock of the machine the program runs on.
class KernelSystemClock final : public SystemClock
{
  public:
    [[nodiscard]] auto read_pair(realtime::ClockQuality const& quality) noexcept
        -> realtime::ClockSample<realtime::UtcClock> override;
    [[nodiscard]] auto read_report() noexcept -> realtime::ClockErrorReport override;
};

/// A system clock and how well it is known. The keeper's report is asked
/// for once a second, which is as often as the system updates its figure.
/// It reads no clock itself: service() is told the time, and the readings
/// come from the SystemClock it was given.
class SystemClockWatch
{
  public:
    using Tracker = realtime::UtcClockQualityTracker;

    /// How often the keeper is asked.
    static constexpr realtime::Nanoseconds REPORT_INTERVAL{1'000'000'000};

    /// @param clock Where the readings come from; it must outlive the watch
    /// @param config How the clock's error grows between the keeper's updates
    SystemClockWatch(SystemClock& clock, Tracker::Config const& config) noexcept
        : clock_{&clock}
        , tracker_{config}
    {}

    /// Once in each pass of the owner's loop: asks the keeper when a second
    /// has passed since it was last asked, and at the first call.
    /// @param now The CLOCK_MONOTONIC_RAW instant of the pass
    void service(realtime::MonotonicRawClock::time_point const now) noexcept
    {
        if (asked_ && !report_due(now)) {
            return;
        }
        asked_ = true;
        last_asked_ = now;
        tracker_.observe(clock_->read_pair(tracker_.quality()), clock_->read_report());
    }

    /// The system clock and CLOCK_MONOTONIC_RAW read together now, with how
    /// well the clock is known.
    [[nodiscard]] auto read_pair() noexcept -> realtime::ClockSample<realtime::UtcClock>
    {
        return clock_->read_pair(tracker_.quality());
    }

    /// How well the system clock is known.
    [[nodiscard]] auto quality() const noexcept -> realtime::ClockQuality { return tracker_.quality(); }

  private:
    /// Whether REPORT_INTERVAL has passed since the keeper was last asked. A
    /// difference that cannot be held is a long time.
    [[nodiscard]] auto report_due(realtime::MonotonicRawClock::time_point const now) const noexcept -> bool
    {
        auto const since = realtime::checked_subtract(now.time_since_epoch(), last_asked_.time_since_epoch());
        return (!since.has_value()) || (*since >= REPORT_INTERVAL);
    }

    SystemClock* clock_;
    Tracker tracker_;
    realtime::MonotonicRawClock::time_point last_asked_{};
    bool asked_{false};
};

}  // namespace statusbar::udptun
