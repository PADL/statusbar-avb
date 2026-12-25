#pragma once
// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The time the tunnel's reference last vouched for, held as a line on
/// CLOCK_MONOTONIC_RAW.
///
/// A reference stops vouching for its time while the clock it is made from
/// is on the move, and while its worst-case error is over the tunnel's
/// limit. None of that moves CLOCK_MONOTONIC_RAW, which only runs at its
/// crystal's rate. So the tunnel keeps the last time that was vouched for
/// with the RAW instant it belongs to, and the rate of the reference's time
/// against RAW as it was while the reference vouched, and goes on by that
/// line. The audio then keeps to a clock through such a spell: a wake that
/// is missed is made up at the next one, as with a time of the reference's.
///
/// The rate is measured over stretches of RATE_SPAN on one timeline of the
/// reference, from the vouched time at each end. A stretch that a change of
/// timeline cuts short measures nothing: the rate held stays. Until a first
/// stretch is over the line runs at RAW's own rate.
///
/// The held time's worst-case error is the last vouched time's, growing with
/// the time since by what the crystal may wander: MEASURED_DRIFT_PPB against
/// a measured rate, UNMEASURED_DRIFT_PPB against RAW's own.
///
/// Media thread only. Reads no clock: each call is told its RAW instant.

#include "statusbar/avb_entity/avb_entity_udptun_watch.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_clock_line.hpp"
#include "statusbar/realtime/realtime_scaled_rate.hpp"
#include "statusbar/safe_arith/safe_arith.hpp"

#include <cstdint>
#include <optional>

namespace statusbar::avb_entity {

class TunnelHold
{
  public:
    /// A time on the tunnel's TAI timeline, its worst-case error and the reference's timeline.
    using Reading = realtime::BoundedTime<realtime::TaiClock>;

    /// How long a stretch of one timeline the rate is measured over.
    static constexpr realtime::Nanoseconds RATE_SPAN{30'000'000'000};

    /// The furthest from RAW's own rate that a measured rate is taken, in parts per billion. A
    /// crystal is nowhere near it: a rate beyond it was measured across something that moved.
    static constexpr int64_t MOST_RATE_PPB{500'000};

    /// How fast the held time's error may grow against a measured rate, in parts per billion.
    static constexpr uint32_t MEASURED_DRIFT_PPB{10'000};

    /// The same while the line runs at RAW's own rate: a crystal's tolerance.
    static constexpr uint32_t UNMEASURED_DRIFT_PPB{100'000};

    /// A wake at @p raw whose time @p vouched the reference vouches for: the line is anchored
    /// there. On the timeline of the time kept before, the stretch since the last mark measures
    /// the rate once it is RATE_SPAN long. On another timeline the stretch starts over here.
    void keep(TunnelInstant const raw, Reading const& vouched) noexcept
    {
        if (on_timeline(vouched.epoch)) {
            measure(raw, vouched.time);
        } else {
            mark_ = Mark{.raw = raw, .tai = vouched.time};
        }
        anchor(raw, vouched);
    }

    /// The held time at @p raw with the worst-case error it has grown to. Claims no accuracy
    /// before the first keep(), as a line that was never anchored claims none, and for an
    /// instant too far from the last keep() for the line to reach.
    [[nodiscard]] auto at(TunnelInstant const raw) const noexcept -> Reading { return line_.to_other(raw); }

    /// Whether a time is held.
    [[nodiscard]] auto holding() const noexcept -> bool { return holding_; }

    /// Whether a time is held and @p epoch is the reference's timeline it was kept on.
    [[nodiscard]] auto on_timeline(uint64_t const epoch) const noexcept -> bool
    {
        return holding_ && (line_.quality.epoch == epoch);
    }

    /// The rate the line runs at against RAW, less one, in parts per billion rounded toward zero;
    /// nothing until a stretch has measured one.
    [[nodiscard]] auto rate_ppb() const noexcept -> std::optional<int64_t>
    {
        return measured_ ? std::optional{rate_ppb_} : std::nullopt;
    }

    /// The rate of a clock that moved on by @p moved while RAW moved on by @p span; nothing for
    /// a span that is not positive, and for a rate further from RAW's than MOST_RATE_PPB.
    [[nodiscard]] static constexpr auto rate_ppb_over(realtime::Nanoseconds const span, realtime::Nanoseconds const moved) noexcept
        -> std::optional<int64_t>
    {
        auto const gained = realtime::checked_subtract(moved, span);
        bool const fits = gained.has_value() && (span > realtime::Nanoseconds::zero()) && can_multiply(gained->count(), BILLION);
        if (!fits) {
            return std::nullopt;
        }
        int64_t const ppb = (gained->count() * BILLION) / span.count();
        bool const plausible = (ppb >= -MOST_RATE_PPB) && (ppb <= MOST_RATE_PPB);
        return plausible ? std::optional{ppb} : std::nullopt;
    }

  private:
    using Line = realtime::RawClockToClock<realtime::TaiClock, realtime::RateOffset>;

    static constexpr int64_t BILLION{1'000'000'000};

    /// One end of the stretch the rate is measured over.
    struct Mark
    {
        TunnelInstant raw{};
        realtime::TaiClock::time_point tai{};
    };

    /// The stretch from the mark to @p raw measures the rate when it is long enough, and the
    /// next stretch starts here. A rate that is not plausible leaves the one held.
    void measure(TunnelInstant const raw, realtime::TaiClock::time_point const tai) noexcept
    {
        auto const span = realtime::checked_subtract(raw.time_since_epoch(), mark_.raw.time_since_epoch());
        if ((!span.has_value()) || (*span < RATE_SPAN)) {
            return;
        }
        auto const moved = realtime::checked_subtract(tai.time_since_epoch(), mark_.tai.time_since_epoch());
        auto const ppb = moved.has_value() ? rate_ppb_over(*span, *moved) : std::nullopt;
        take_rate(ppb);
        mark_ = Mark{.raw = raw, .tai = tai};
    }

    /// The line runs at @p ppb from here on, when there is one that the line's rate can hold.
    void take_rate(std::optional<int64_t> const ppb) noexcept
    {
        auto const rate = ppb.has_value() ? realtime::rate_ppb(*ppb) : std::nullopt;
        if (!rate.has_value()) {
            return;
        }
        line_.rate = *rate;
        rate_ppb_ = *ppb;
        measured_ = true;
    }

    /// The line goes through @p vouched at @p raw, known as well as @p vouched is.
    void anchor(TunnelInstant const raw, Reading const& vouched) noexcept
    {
        holding_ = true;
        line_.raw_anchor = raw;
        line_.other_anchor = vouched.time;
        line_.quality = realtime::ClockQuality{
            .synced_at = raw,
            .bound_at_sync = vouched.accuracy,
            .epoch = vouched.epoch,
            .drift_bound_ppb = measured_ ? MEASURED_DRIFT_PPB : UNMEASURED_DRIFT_PPB};
    }

    Line line_{};
    Mark mark_{};
    int64_t rate_ppb_{0};
    bool holding_{false};
    bool measured_{false};
};

}  // namespace statusbar::avb_entity
