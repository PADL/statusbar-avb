#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/ptpclient/ptpclient_tai_translator.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_clock_sample.hpp"
#include "statusbar/sg14/inplace_function.h"

#include <cstdint>
#include <optional>

namespace statusbar::gptp {
struct GptpTimeBridge;
}

namespace statusbar::ptpclient {
class PtpTimeBridge;
}

namespace statusbar::udptun {

/// CLOCK_MONOTONIC_RAW in nanoseconds, read with core's reader. The
/// tunnel's own timeline for scheduling, receive stamps and the transmit
/// history; it never goes onto the wire. The counted form of
/// realtime::read_monotonic_raw(), which the library's own code uses.
[[nodiscard]] inline auto monotonic_raw_ns() noexcept -> int64_t
{
    return realtime::read_monotonic_raw_ns();
}

/// The system clock (CLOCK_REALTIME) in nanoseconds, read with core's
/// reader. The counted form of realtime::read_utc().
[[nodiscard]] inline auto realtime_ns() noexcept -> int64_t
{
    return realtime::read_utc_ns();
}

/// The clock a tunnel stamps its packets with: whatever both ends agreed
/// on. It is gPTP time where the ends follow one grandmaster, TAI where
/// each end maps its own time to TAI, and the system clock's UTC where
/// they have nothing else. One type for all of them keeps a time meant
/// for the wire apart from this end's own CLOCK_MONOTONIC_RAW and gPTP
/// times; the fields that carry it in a packet are counts.
struct WireTimelineTag
{};
using WireTimeline = realtime::Clock<WireTimelineTag>;
using WireTime = WireTimeline::time_point;
using BoundedWireTime = realtime::BoundedTime<WireTimeline>;

/// A time on the clock the wire is stamped from, taken as a time on the
/// wire: the same count, the same worst-case error, the same timeline.
/// @param time The time on the clock both ends agreed to stamp with
template <realtime::ClockType ClockT>
[[nodiscard]] constexpr auto as_wire_time(realtime::BoundedTime<ClockT> const& time) noexcept -> BoundedWireTime
{
    return {.time = WireTimeline::from_ns(ClockT::to_ns(time.time)), .accuracy = time.accuracy, .epoch = time.epoch};
}

/// The worst-case error of a time that carries two errors, each of which may
/// be at its worst. UNBOUNDED_ACCURACY when either claims nothing or the sum
/// cannot be held.
/// @param first One worst-case error
/// @param second The other
[[nodiscard]] constexpr auto accuracy_sum(realtime::Nanoseconds const first, realtime::Nanoseconds const second) noexcept
    -> realtime::Nanoseconds
{
    // UNBOUNDED_ACCURACY is the largest count there is: added to anything not negative it stays
    // itself or does not fit, so only the negative "no claim" has to be asked for.
    bool const claimed = (first >= realtime::Nanoseconds::zero()) && (second >= realtime::Nanoseconds::zero());
    return claimed ? realtime::checked_add(first, second).value_or(realtime::UNBOUNDED_ACCURACY) : realtime::UNBOUNDED_ACCURACY;
}

/// The system clock against CLOCK_MONOTONIC_RAW, from the pair of readings
/// its owner last told it. It reads no clock: the loop that owns it reads
/// the two clocks together just before it needs a time, tells the pair, and
/// asks for the time at that pair's RAW instant, so nothing is carried far.
/// An instant away from the pair is answered too, and its error grows with
/// the distance at the fastest the two clocks can move apart.
class SystemClockLine
{
  public:
    /// The fastest the system clock moves against CLOCK_MONOTONIC_RAW, in
    /// parts per billion: 500 ppm of frequency correction and 500 ppm of
    /// slew, the most the kernel applies.
    static constexpr uint32_t RATE_BOUND_PPB = 1'000'000;

    /// A pair of readings, taken together.
    /// @param pair The system clock's reading, its worst-case error, and the RAW instant it belongs to
    constexpr void tell(realtime::ClockSample<realtime::UtcClock> const& pair) noexcept { pair_ = pair; }

    /// Forget the pair: no time is known until the next one.
    constexpr void reset() noexcept { pair_.reset(); }

    /// Whether a pair has been told.
    [[nodiscard]] constexpr auto has_pair() const noexcept -> bool { return pair_.has_value(); }

    /// What the system clock read at @p raw, with its worst-case error. No
    /// pair yet gives time zero and claims nothing. An instant that cannot
    /// be reached from the pair gives the pair's time and claims nothing.
    /// @param raw The CLOCK_MONOTONIC_RAW instant the time is wanted at
    [[nodiscard]] constexpr auto utc(realtime::MonotonicRawClock::time_point const raw) const noexcept
        -> realtime::BoundedTime<realtime::UtcClock>
    {
        if (!pair_.has_value()) {
            return {};
        }
        auto const away = realtime::checked_subtract(raw.time_since_epoch(), pair_->raw.time_since_epoch());
        auto const since_epoch = away ? realtime::checked_add(pair_->reading.time.time_since_epoch(), *away) : std::nullopt;
        if (!since_epoch.has_value()) {
            return {.time = pair_->reading.time, .accuracy = realtime::UNBOUNDED_ACCURACY, .epoch = pair_->reading.epoch};
        }
        return {
            .time = realtime::UtcClock::time_point{*since_epoch}, .accuracy = accuracy_away(*away), .epoch = pair_->reading.epoch};
    }

  private:
    /// The pair's own error and what @p away from it adds. A pair that
    /// claims nothing gives a time that claims nothing.
    [[nodiscard]] constexpr auto accuracy_away(realtime::Nanoseconds const away) const noexcept -> realtime::Nanoseconds
    {
        realtime::Nanoseconds const distance = (away < realtime::Nanoseconds::zero()) ? -away : away;
        if (distance < realtime::Nanoseconds::zero()) {
            return realtime::UNBOUNDED_ACCURACY;  // the most negative count has no positive
        }
        return accuracy_sum(pair_->reading.accuracy, realtime::accumulated_drift(distance, RATE_BOUND_PPB));
    }

    std::optional<realtime::ClockSample<realtime::UtcClock>> pair_{};
};

/// From CLOCK_MONOTONIC_RAW to the time on the wire.
///
/// `line` is told a RAW instant and gives the wire time there with its
/// worst-case error; it reads no clock. The makers below give one for each
/// time source: make_gptp_slave_line(), make_ptp4l_line() and
/// make_system_clock_line().
///
/// `translate` is the counted form that came first, a function from a
/// count to a count. Whichever of the two is set answers both wire() and
/// wire_ns(), `line` first. With neither set both read the system clock
/// themselves, as the counted form always did.
struct WireClock
{
    using Translator = statusbar::sg14::inplace_function<int64_t(int64_t mraw_ns), 64>;
    using Line = statusbar::sg14::inplace_function<BoundedWireTime(realtime::MonotonicRawClock::time_point raw), 64>;

    Translator translate{};
    Line line{};

    /// The time on the wire at @p raw, with its worst-case error. A clock
    /// that has only the counted `translate`, or neither, claims no
    /// accuracy.
    /// @param raw The CLOCK_MONOTONIC_RAW instant the time is wanted at
    [[nodiscard]] auto wire(realtime::MonotonicRawClock::time_point const raw) const noexcept -> BoundedWireTime
    {
        if (line) {
            return line(raw);
        }
        int64_t const counted = translate ? translate(realtime::MonotonicRawClock::to_ns(raw)) : realtime_ns();
        return {.time = WireTimeline::from_ns(counted), .accuracy = realtime::UNBOUNDED_ACCURACY, .epoch = 0};
    }

    [[nodiscard]] auto wire_ns(int64_t mraw_ns) const noexcept -> int64_t
    {
        if (translate) {
            return translate(mraw_ns);
        }
        if (line) {
            return WireTimeline::to_ns(line(realtime::MonotonicRawClock::from_ns(mraw_ns)).time);
        }
        return realtime_ns();
    }
};

/// Default TAI − UTC offset in nanoseconds (37 s; the value in force since the
/// 2017-01-01 leap second). Added to CLOCK_REALTIME to form TAI for the
/// inter-site transport timeline. Configurable per deployment — see
/// `make_realtime_tai_translator`.
inline constexpr int64_t DEFAULT_TAI_OFFSET_NS = 37'000'000'000LL;

/// Build a translator whose wire timeline is **TAI** (International Atomic Time),
/// sourced as `CLOCK_REALTIME + tai_offset_ns`. This is the inter-site transport
/// clock: both endpoints read their NTP-disciplined (GPS-locked) CLOCK_REALTIME
/// and add the same constant leap-second offset, so they share an absolute,
/// leap-immune timeline WITHOUT any PTP/PHC involvement (the local gPTP/PHC is
/// untouched). The closure ignores its CLOCK_MONOTONIC_RAW argument and reads
/// realtime fresh on each call, matching the empty-translator (realtime)
/// semantics but shifted into the TAI epoch. `tai_offset_ns` is applied manually
/// (default `DEFAULT_TAI_OFFSET_NS`) rather than read from the kernel tai_offset,
/// so it works regardless of whether a given box's kernel TAI is configured.
[[nodiscard]] inline auto make_realtime_tai_translator(int64_t const tai_offset_ns = DEFAULT_TAI_OFFSET_NS) -> WireClock::Translator
{
    return [tai_offset_ns](int64_t /*mraw_ns*/) noexcept -> int64_t { return realtime_ns() + tai_offset_ns; };
}

/// The wire time is the system clock's, moved by @p offset: zero for UTC, or
/// TAI minus UTC where the ends stamp with TAI. The closure keeps a pointer
/// to @p system, which must outlive it, and reads no clock.
/// @param system The system clock against RAW, told by the loop that owns it
/// @param offset What is added to the system clock's time to make the wire's
[[nodiscard]] inline auto make_system_clock_line(
    SystemClockLine const& system, realtime::Nanoseconds const offset = realtime::Nanoseconds::zero()) -> WireClock::Line
{
    return [&system, offset](realtime::MonotonicRawClock::time_point const raw) noexcept -> BoundedWireTime {
        BoundedWireTime const utc = as_wire_time(system.utc(raw));
        auto const moved = realtime::checked_add(utc.time.time_since_epoch(), offset);
        if (!moved.has_value()) {
            return {.time = utc.time, .accuracy = realtime::UNBOUNDED_ACCURACY, .epoch = utc.epoch};
        }
        return {.time = WireTime{*moved}, .accuracy = utc.accuracy, .epoch = utc.epoch};
    };
}

/// The wire time is TAI: @p master's time mapped through @p mapping, the
/// GPS-TAI mapping learned from pairs of the master's time and the system
/// clock. The worst-case error is the master's and the mapping's together.
/// Until the mapping has its first pair the time is the master's own and no
/// accuracy is claimed. The closure keeps pointers to both, which must
/// outlive it, and reads no clock.
/// @param master The clock the mapping was learned against
/// @param mapping The mapping from that clock to TAI
[[nodiscard]] inline auto make_gps_tai_line(WireClock const& master, ptpclient::GpsTaiTranslator const& mapping) -> WireClock::Line
{
    return [&master, &mapping](realtime::MonotonicRawClock::time_point const raw) noexcept -> BoundedWireTime {
        BoundedWireTime const on_master = master.wire(raw);
        auto const tai = mapping.tai(on_master.time);
        if (!tai.has_value()) {
            return {.time = on_master.time, .accuracy = realtime::UNBOUNDED_ACCURACY, .epoch = on_master.epoch};
        }
        return {
            .time = WireTimeline::from_ns(realtime::TaiClock::to_ns(tai->time)),
            .accuracy = accuracy_sum(on_master.accuracy, tai->accuracy),
            .epoch = tai->epoch};
    };
}

/// The wire time is the gPTP slave's: @p bridge's offset-only line (the
/// same translation as make_gptp_slave_translator()), with the line's own
/// worst-case error. @p bridge must outlive the closure.
[[nodiscard]] auto make_gptp_slave_line(gptp::GptpTimeBridge const& bridge) -> WireClock::Line;

/// The wire time is the PHC's that ptp4l keeps: @p bridge's PHC line (the
/// same translation as make_ptp4l_translator()), with the line's own
/// worst-case error. @p bridge must outlive the closure.
[[nodiscard]] auto make_ptp4l_line(ptpclient::PtpTimeBridge const& bridge) -> WireClock::Line;

/// Build a translator over a `gptp::GptpTimeBridge`: the closure converts
/// through `bridge.gptp_offset_line()`, the bridge's offset-only line, with
/// no clock read of its own (the same translation as `to_gptp`; it does not
/// follow the fitted rate between Syncs).
[[nodiscard]] auto make_gptp_slave_translator(gptp::GptpTimeBridge const& bridge) -> WireClock::Translator;

/// Build a translator over a `ptpclient::PtpTimeBridge`. The bridge's
/// reference clock is CLOCK_MONOTONIC_RAW, the clock the wire timeline
/// runs on, so the closure converts through `bridge.phc_line()`, the
/// bridge's PHC line, with no clock read of its own.
[[nodiscard]] auto make_ptp4l_translator(ptpclient::PtpTimeBridge const& bridge) -> WireClock::Translator;

}  // namespace statusbar::udptun
