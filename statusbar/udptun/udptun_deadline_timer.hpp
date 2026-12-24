#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Portable periodic-deadline timer. Replaces Linux-only `timerfd_*` use
/// in the udptun session loop. Holds no kernel resources — the next
/// firing time is computed from a baseline and an interval, and the
/// owning poll loop uses `next_deadline_ns - now` as its `poll()`
/// timeout. After `poll()` returns, the loop calls `consume_due` to
/// retire any pending ticks.

#include "statusbar/realtime/realtime_clock.hpp"

#include <algorithm>
#include <cstdint>
#include <limits>
#include <optional>

namespace statusbar::udptun {

/// A periodic deadline driven by monotonic time. Construct disabled by
/// default; call `arm` to set the interval and starting time.
///
/// The times are CLOCK_MONOTONIC_RAW instants and the timer is told them:
/// it reads no clock. The forms that take counts of nanoseconds came first
/// and do the same.
class DeadlineTimer
{
  public:
    using time_point = realtime::MonotonicRawClock::time_point;

    constexpr DeadlineTimer() noexcept = default;

    /// Set the period and the time of the first firing. An interval of
    /// zero or less leaves the timer disarmed.
    /// @param first_fire When the timer first fires
    /// @param interval The time from one firing to the next
    constexpr void arm(time_point const first_fire, realtime::Nanoseconds const interval) noexcept
    {
        arm(realtime::MonotonicRawClock::to_ns(first_fire), interval.count());
    }

    /// When the timer fires next: nothing while it is disarmed.
    [[nodiscard]] constexpr auto next_deadline() const noexcept -> std::optional<time_point>
    {
        return armed() ? std::optional<time_point>{realtime::MonotonicRawClock::from_ns(next_ns_)} : std::nullopt;
    }

    /// When @p now is at or past the deadline, move the deadline on by as
    /// many intervals as have passed and say how many. Otherwise 0, and
    /// nothing changes.
    /// @param now The time now
    [[nodiscard]] constexpr auto consume_due(time_point const now) noexcept -> int
    {
        return consume_due(realtime::MonotonicRawClock::to_ns(now));
    }

    /// Set the period (in nanoseconds) and the wall time of the first
    /// firing. interval_ns == 0 leaves the timer disabled. After arm,
    /// `next_deadline_ns()` returns `first_fire_ns`.
    constexpr void arm(int64_t first_fire_ns, int64_t interval_ns) noexcept
    {
        interval_ns_ = interval_ns;
        next_ns_ = (interval_ns > 0) ? first_fire_ns : disabled_value;
    }

    /// True iff the timer is armed (interval_ns > 0).
    [[nodiscard]] constexpr auto armed() const noexcept -> bool { return interval_ns_ > 0; }

    /// Next deadline in monotonic-clock-ns. Returns disabled_value when
    /// disarmed.
    [[nodiscard]] constexpr auto next_deadline_ns() const noexcept -> int64_t { return next_ns_; }

    /// If `now_ns >= next_deadline_ns`, advance the deadline by one or
    /// more intervals (catching up if we missed several) and return the
    /// number of ticks consumed. Otherwise returns 0 without changes.
    [[nodiscard]] constexpr auto consume_due(int64_t now_ns) noexcept -> int
    {
        if (!armed() || now_ns < next_ns_) {
            return 0;
        }
        int64_t const overdue_ns = now_ns - next_ns_;
        int64_t const extra_ticks = overdue_ns / interval_ns_;
        int const total_ticks = static_cast<int>(extra_ticks) + 1;
        next_ns_ += interval_ns_ * static_cast<int64_t>(total_ticks);
        return total_ticks;
    }

    /// Disarm. consume_due / next_deadline_ns will report no work.
    constexpr void disarm() noexcept
    {
        interval_ns_ = 0;
        next_ns_ = disabled_value;
    }

    /// Sentinel returned by `next_deadline_ns` when disarmed.
    static constexpr int64_t disabled_value = INT64_MAX;

  private:
    int64_t interval_ns_{0};
    int64_t next_ns_{disabled_value};
};

/// A length of time of zero or more in whole milliseconds, rounded up,
/// without a sum that might not fit.
[[nodiscard]] constexpr auto whole_milliseconds_up(realtime::Nanoseconds const length) noexcept -> int64_t
{
    return (length.count() / 1'000'000) + (((length.count() % 1'000'000) != 0) ? 1 : 0);
}

/// Compute the `poll()` timeout in milliseconds that fires the soonest
/// among an arbitrary set of deadlines, clamped to `[0, max_ms]`. Pass
/// each timer's `next_deadline_ns()` plus a default ceiling. Returns
/// max_ms when there are no live deadlines.
[[nodiscard]] inline auto deadline_to_poll_timeout_ms(int64_t now_ns, int64_t earliest_deadline_ns, int max_ms) noexcept -> int
{
    if (earliest_deadline_ns >= DeadlineTimer::disabled_value) {
        return max_ms;
    }
    if (earliest_deadline_ns <= now_ns) {
        return 0;
    }
    // The deadline is after now. A distance too long to hold is longer than any wait.
    auto const remaining = realtime::checked_subtract(realtime::Nanoseconds{earliest_deadline_ns}, realtime::Nanoseconds{now_ns});
    int64_t const remaining_ms = remaining ? whole_milliseconds_up(*remaining) : std::numeric_limits<int64_t>::max();
    return static_cast<int>(std::min(remaining_ms, static_cast<int64_t>(max_ms)));
}

/// The earlier of two deadlines, where either may be none (a disarmed
/// timer's): none only when both are.
[[nodiscard]] constexpr auto earlier_deadline(
    std::optional<DeadlineTimer::time_point> const a, std::optional<DeadlineTimer::time_point> const b) noexcept
    -> std::optional<DeadlineTimer::time_point>
{
    if (!a.has_value() || !b.has_value()) {
        return a.has_value() ? a : b;
    }
    return std::min(*a, *b);
}

/// The `poll()` timeout in milliseconds that ends at @p earliest_deadline,
/// rounded up and clamped to `[0, max_ms]`. With no deadline it is
/// @p max_ms.
/// @param now The time now
/// @param earliest_deadline The soonest deadline among the timers, or none
/// @param max_ms The longest wait
[[nodiscard]] inline auto deadline_to_poll_timeout_ms(
    DeadlineTimer::time_point const now,
    std::optional<DeadlineTimer::time_point> const earliest_deadline,
    int const max_ms) noexcept -> int
{
    using realtime::MonotonicRawClock;
    int64_t const deadline_ns = earliest_deadline ? MonotonicRawClock::to_ns(*earliest_deadline) : DeadlineTimer::disabled_value;
    return deadline_to_poll_timeout_ms(MonotonicRawClock::to_ns(now), deadline_ns, max_ms);
}

}  // namespace statusbar::udptun
