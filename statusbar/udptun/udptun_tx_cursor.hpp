#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/realtime/realtime_clock.hpp"

#include <optional>

namespace statusbar::udptun {

/// When the next packet is due, on a clock that may step.
///
/// Packets are due at the multiples of an interval on @p ClockT, so two ends
/// that share the clock send at the same instants. The cursor is told the
/// time and reads no clock.
///
/// A clock that steps does not leave the cursor behind. After a step forward,
/// or any stall, one packet is due and the cursor moves to the first multiple
/// after now: the times that passed meanwhile are skipped, not sent in a
/// burst. After a step back the cursor would be more than one interval ahead,
/// which a clock that only runs forward never shows; it moves to the first
/// multiple after now, and nothing is due until then.
/// @tparam ClockT The clock the packets are scheduled on
template <realtime::ClockType ClockT>
class TxCursor
{
  public:
    using time_point = typename ClockT::time_point;

    /// Start the cadence: the first packet is due at the first multiple of
    /// @p interval after @p now. With an interval of zero or less nothing is
    /// ever due.
    /// @param now The time on the clock now
    /// @param interval The time from one packet to the next
    constexpr void start(time_point const now, realtime::Nanoseconds const interval) noexcept
    {
        interval_ = interval;
        next_ = multiple_after(now);
    }

    /// Whether a packet is due at @p now. A yes moves the cursor on, so each
    /// due time is answered once.
    /// @param now The time on the clock now
    [[nodiscard]] constexpr auto due(time_point const now) noexcept -> bool
    {
        if (!next_.has_value()) {
            return false;
        }
        if (now < *next_) {
            if (stepped_back(now)) {
                next_ = multiple_after(now);
            }
            return false;
        }
        next_ = multiple_after(now);
        return true;
    }

    /// When the next packet is due: nothing before start(), with an interval
    /// of zero or less, or when the time cannot be held.
    [[nodiscard]] constexpr auto next() const noexcept -> std::optional<time_point> { return next_; }

  private:
    /// The cursor is more than one interval after @p now. It is never set
    /// further ahead than that, so the clock went back.
    [[nodiscard]] constexpr auto stepped_back(time_point const now) const noexcept -> bool
    {
        auto const ahead = realtime::checked_subtract(next_->time_since_epoch(), now.time_since_epoch());
        return !ahead.has_value() || (*ahead > interval_);
    }

    /// The first multiple of the interval after @p now.
    [[nodiscard]] constexpr auto multiple_after(time_point const now) const noexcept -> std::optional<time_point>
    {
        if (interval_ <= realtime::Nanoseconds::zero()) {
            return std::nullopt;
        }
        realtime::Nanoseconds const since = now.time_since_epoch();
        auto const at = realtime::checked_subtract(since, past_multiple(since));
        auto const after = at ? realtime::checked_add(*at, interval_) : std::nullopt;
        return after ? std::optional<time_point>{time_point{*after}} : std::nullopt;
    }

    /// How far @p since is past the last multiple of the interval at or
    /// before it. The interval is more than zero.
    [[nodiscard]] constexpr auto past_multiple(realtime::Nanoseconds const since) const noexcept -> realtime::Nanoseconds
    {
        realtime::Nanoseconds const over = since % interval_;
        // The remainder takes the sign of the time: before the epoch it is negative.
        return (over < realtime::Nanoseconds::zero()) ? (over + interval_) : over;
    }

    realtime::Nanoseconds interval_{0};
    std::optional<time_point> next_{};
};

}  // namespace statusbar::udptun
