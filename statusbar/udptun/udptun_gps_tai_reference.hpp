#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The time reference whose wire time is TAI: another reference's time, the
/// master's, mapped through what was learned from pairs of the master's
/// time and the system clock, which the site's time daemon holds to GPS.
/// Two sites that both do this stamp on one absolute timeline, whatever
/// epoch each site's own master runs on.
///
/// The master keeps its short-term stability. The mapping is learned four
/// times a second, only while the master's link is inside the limit the
/// session measures by, and it is dropped when the link moves to a new
/// timeline: a new grandmaster has a new offset from the system clock.

#include "statusbar/ptpclient/ptpclient_tai_translator.hpp"
#include "statusbar/realtime/realtime_accuracy_limit.hpp"
#include "statusbar/udptun/udptun_system_clock.hpp"
#include "statusbar/udptun/udptun_time_reference.hpp"
#include "statusbar/udptun/udptun_wire_clock.hpp"

#include <memory>
#include <string>

namespace statusbar::udptun {

/// The tuning of the filter that learns the mapping. A time daemon corrects
/// the system clock every few seconds to a minute, and each correction moves
/// the clock by microseconds to tens of microseconds. The master's time is
/// steadier than that over the same span. So one pair counts for little, a
/// measurement noise of 20 us, and the rate of the offset is slow to
/// change: the mapping then takes from the system clock where it sits over
/// about five minutes and keeps the master's steadiness inside that. The
/// filter's own defaults follow the system clock within about ten seconds,
/// which carries each correction of the time daemon into the wire time.
inline constexpr double MAPPING_MEAS_NOISE_NS{20'000.0};
inline constexpr double MAPPING_JERK_PSD{1e-7};

struct GpsTaiReferenceSettings
{
    /// TAI minus UTC, applied by hand: 37 s since 2017-01-01.
    realtime::Nanoseconds tai_minus_utc{37'000'000'000LL};

    /// The largest worst-case error of the master's link the mapping learns
    /// from: the limit the session itself measures by.
    realtime::Nanoseconds max_link_error{realtime::AccuracyLimit::ANY_BOUNDED};

    /// How fast the system clock's worst-case error grows from its time
    /// daemon's last update, in parts per billion.
    uint32_t utc_holdover_drift_ppb{realtime::DEFAULT_HOLDOVER_DRIFT_PPB};

    /// An error of the system clock that the daemon's own report does not
    /// show, added to its bound at every update.
    realtime::Nanoseconds utc_fixed_error{0};
    /// The tuning of the filter that learns the mapping.
    ptpclient::KalmanRatioTracker::Config mapping_filter{.meas_noise_ns = MAPPING_MEAS_NOISE_NS, .jerk_psd = MAPPING_JERK_PSD};
};

class GpsTaiReference final : public TimeReference
{
  public:
    /// How often a pair is taken.
    static constexpr realtime::Nanoseconds PAIR_INTERVAL{250'000'000};

    /// @param master The reference whose time is mapped
    /// @param clock Where the system clock is read
    /// @param settings The offset, the limit and the system clock's growth
    GpsTaiReference(
        std::unique_ptr<TimeReference> master, std::unique_ptr<SystemClock> clock, GpsTaiReferenceSettings const& settings);

    [[nodiscard]] auto name() const noexcept -> std::string_view override { return name_; }

    /// The master's time at @p raw mapped to TAI, with the master's error
    /// and the mapping's together. Before the first pair it is the master's
    /// own time and no accuracy is claimed.
    [[nodiscard]] auto wire(realtime::MonotonicRawClock::time_point const raw) noexcept -> BoundedWireTime override
    {
        return line_(raw);
    }

    /// Serves the master, asks after the system clock, and takes a pair
    /// when one is due and the master's link is inside the limit.
    void service(realtime::MonotonicRawClock::time_point raw) noexcept override;

    [[nodiscard]] auto ready() const noexcept -> bool override { return master_->ready(); }
    [[nodiscard]] auto quality() const noexcept -> TimeReferenceQuality override;
    [[nodiscard]] auto wait_on() const noexcept -> std::span<int const> override { return master_->wait_on(); }
    void stop() noexcept override { master_->stop(); }
    [[nodiscard]] auto timer_line() const noexcept -> TimerLine const* override { return master_->timer_line(); }

  private:
    /// The verdict on a master with no link: there is nothing to wait for.
    static constexpr realtime::AccuracyVerdict NO_LINK{
        .usable = true, .timeline_changed = false, .accuracy = realtime::Nanoseconds::zero()};

    [[nodiscard]] auto judge_link(realtime::MonotonicRawClock::time_point now) noexcept -> realtime::AccuracyVerdict;
    [[nodiscard]] auto pair_due(realtime::MonotonicRawClock::time_point now) const noexcept -> bool;
    void take_pair(realtime::MonotonicRawClock::time_point now) noexcept;
    void learn(realtime::ClockSample<realtime::UtcClock> const& pair) noexcept;
    [[nodiscard]] auto master_at(realtime::ClockSample<realtime::UtcClock> const& pair) noexcept -> BoundedWireTime;

    std::unique_ptr<TimeReference> master_;
    std::unique_ptr<SystemClock> clock_;
    SystemClockWatch watch_;
    std::string name_;
    realtime::AccuracyLimit link_limit_;
    ptpclient::GpsTaiTranslator mapping_;
    /// The master as the mapping's line reads it, and that line.
    WireClock master_clock_;
    WireClock::Line line_{make_gps_tai_line(master_clock_, mapping_)};
    realtime::MonotonicRawClock::time_point last_pair_at_{};
    realtime::Nanoseconds shift_{0};
    bool has_link_;
};

}  // namespace statusbar::udptun
