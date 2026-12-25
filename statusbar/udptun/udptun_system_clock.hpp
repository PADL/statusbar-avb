#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The system clock as a time reference asks for it: a pair of readings
/// taken together with CLOCK_MONOTONIC_RAW, and what the clock's keeper says
/// of it. KernelSystemClock reads the real clock. A test hands a reference
/// one of its own, and the reference's logic then runs on made-up time.
///
/// Also the tuning of a filter that learns a mapping from such pairs.

#include "statusbar/realtime/realtime.hpp"
#include "statusbar/realtime/realtime_clock_quality_tracker.hpp"
#include "statusbar/realtime/realtime_clock_sample.hpp"

namespace statusbar::udptun {

/// The tuning of a filter that learns a mapping to the system clock from
/// pairs. A time daemon corrects the system clock every few seconds to a
/// minute, and each correction moves the clock by microseconds to tens of
/// microseconds. The clock the pairs are taken against, a gPTP master or
/// CLOCK_MONOTONIC_RAW, is steadier than that over the same span. So one
/// pair counts for little, a measurement noise of 20 us, and the rate of the
/// offset is slow to change: the mapping then takes from the system clock
/// where it sits over about five minutes and keeps the other clock's
/// steadiness inside that. The filter's own defaults follow the system
/// clock within about ten seconds, which carries each correction of the
/// time daemon into the wire time.
inline constexpr double MAPPING_MEAS_NOISE_NS{20'000.0};
inline constexpr double MAPPING_JERK_PSD{1e-7};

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

    /// The system clock and CLOCK_MONOTONIC_RAW read together: what the
    /// system clock read, and the RAW instant that belongs to, known to
    /// half the bracket of the read.
    [[nodiscard]] virtual auto read_pair() noexcept -> realtime::RawSample<realtime::UtcClock::time_point> = 0;

    /// What the clock's keeper, the time daemon, says of it now.
    [[nodiscard]] virtual auto read_report() noexcept -> realtime::ClockErrorReport = 0;
};

/// The system clock of the machine the program runs on.
class KernelSystemClock final : public SystemClock
{
  public:
    /// @param tries How many readings of the system clock a pair is chosen
    /// from: the one with the narrowest bracket is the pair
    explicit KernelSystemClock(uint32_t const tries = 1) noexcept
        : tries_{tries}
    {}

    [[nodiscard]] auto read_pair() noexcept -> realtime::RawSample<realtime::UtcClock::time_point> override;
    [[nodiscard]] auto read_report() noexcept -> realtime::ClockErrorReport override;

  private:
    uint32_t tries_;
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
        tracker_.observe(read_pair(), clock_->read_report());
    }

    /// The system clock and CLOCK_MONOTONIC_RAW read together now, with how
    /// well the clock is known.
    [[nodiscard]] auto read_pair() noexcept -> realtime::ClockSample<realtime::UtcClock>
    {
        return realtime::clock_sample_of(clock_->read_pair(), tracker_.quality());
    }

    /// The pair as it was read, with nothing said of how well the clock is
    /// known: for an owner that judges the read apart from the clock.
    [[nodiscard]] auto read_sample() noexcept -> realtime::RawSample<realtime::UtcClock::time_point> { return clock_->read_pair(); }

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
