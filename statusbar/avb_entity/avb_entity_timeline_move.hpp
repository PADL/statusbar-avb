#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Tells a stream whose timestamps have moved to another place in time from
/// one timestamp that is merely wrong.
///
/// A stream's receiver keeps the last timestamp it took and goes on from it.
/// One far from that is what a stream that stopped and came back has, when
/// the receiver's own clock went on by as much meanwhile: a gap (is_gap).
/// Any other far one, ahead or behind, may be a damaged or stray value: kept
/// as the last, it would make every good one after it look old. So it is
/// treated as if it had never come. Only CONFIRMING of them in a row, each
/// going on from the one before, say that the stream itself has moved (the
/// talker's gPTP time stepped).

#include "statusbar/realtime/realtime_clock.hpp"

#include <cstdint>
#include <optional>

namespace statusbar::avb_entity {

class TimelineMove
{
  public:
    /// Two timestamps further apart than this, either way, do not go on from each other.
    static constexpr int64_t MAX_STEP_NS = 50'000'000;
    /// The far timestamps in a row that make a move.
    static constexpr uint32_t CONFIRMING = 3;
    /// No gPTP time is past this, 2^62 ns (the year 2116), either side of zero. The difference of
    /// two that are not cannot overflow.
    static constexpr int64_t MAX_TIME_NS = (int64_t{1} << 62U) - 1;

    /// Whether @p at_ns can be a gPTP time at all.
    [[nodiscard]] static constexpr auto is_time(int64_t const at_ns) noexcept -> bool
    {
        return (at_ns >= -MAX_TIME_NS) && (at_ns <= MAX_TIME_NS);
    }

    /// How far apart two values are, whatever they are.
    [[nodiscard]] static constexpr auto distance(int64_t const a, int64_t const b) noexcept -> uint64_t
    {
        auto const from = static_cast<uint64_t>(a);
        auto const to = static_cast<uint64_t>(b);
        return (b > a) ? (to - from) : (from - to);
    }

    /// Whether @p at_ns is too far from @p last_ns to go on from it. Any two values.
    [[nodiscard]] static constexpr auto is_far(int64_t const last_ns, int64_t const at_ns) noexcept -> bool
    {
        return distance(last_ns, at_ns) > static_cast<uint64_t>(MAX_STEP_NS);
    }

    /// Whether the time from @p last_ns to @p at_ns is about what the receiver's clock went on by
    /// between receiving the two, from @p last_received_ns to @p received_ns: nothing was received
    /// for that long, and @p at_ns is where the stream is now. The first two are is_time().
    [[nodiscard]] static constexpr auto is_gap(
        int64_t const last_ns, int64_t const at_ns, int64_t const last_received_ns, int64_t const received_ns) noexcept -> bool
    {
        bool const known = is_time(last_received_ns) && is_time(received_ns);
        return known && !is_far(received_ns - last_received_ns, at_ns - last_ns);
    }

    /// Told a timestamp far from the last one taken: whether it completes a move. Until it does
    /// the caller goes on as if the timestamp had not come. One that does not follow the far one
    /// before it begins the row again; one no later than it neither counts nor begins.
    [[nodiscard]] constexpr auto confirms(int64_t const at_ns) noexcept -> bool
    {
        if (!last_ns_.has_value() || is_far(*last_ns_, at_ns)) {
            last_ns_ = at_ns;
            in_a_row_ = 1;
            return false;
        }
        if (at_ns > *last_ns_) {
            last_ns_ = at_ns;
            ++in_a_row_;
        }
        return in_a_row_ >= CONFIRMING;
    }

    /// Whether @p at is taken by a receiver that goes on from the last time it took, @p last, which
    /// is then @p at: the first, one at least @p spacing after the last, or one far from it that is
    /// after a gap or completes a move. Any other leaves @p last as it is. @p received is the
    /// receiver's clock now.
    [[nodiscard]] constexpr auto takes(
        std::optional<realtime::Nanoseconds>& last,
        realtime::Nanoseconds const at,
        realtime::Nanoseconds const spacing,
        realtime::Nanoseconds const received) noexcept -> bool
    {
        if (!is_time(at.count())) {
            return false;
        }
        bool const taken = !last.has_value() || is_next(*last, at, spacing, received);
        if (taken) {
            clear();
            last = at;
            received_ = received;
        }
        return taken;
    }

    /// The row begins again: a timestamp that goes on from the last one taken has come.
    constexpr void clear() noexcept
    {
        last_ns_.reset();
        in_a_row_ = 0;
    }

  private:
    [[nodiscard]] constexpr auto is_next(
        realtime::Nanoseconds const last,
        realtime::Nanoseconds const at,
        realtime::Nanoseconds const spacing,
        realtime::Nanoseconds const received) noexcept -> bool
    {
        if (!is_far(last.count(), at.count())) {
            return at >= last + spacing;
        }
        return is_gap(last.count(), at.count(), received_.count(), received.count()) || confirms(at.count());
    }

    realtime::Nanoseconds received_{0};  ///< the receiver's clock when takes() last took one
    std::optional<int64_t> last_ns_{};   ///< the far timestamp told last
    uint32_t in_a_row_{0};
};

}  // namespace statusbar::avb_entity
