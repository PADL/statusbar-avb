// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// GPS-TAI translator over a local master clock (ptp4l-fed PHC or gPTP slave
// timeline). Since the site GMs became free-running switches (the
// boundary-clock fixes), the local master timeline has an arbitrary epoch —
// it is NOT TAI. Absolute GPS time reaches each node only as NTP-disciplined
// CLOCK_REALTIME (chrony <- the GPS grandmaster). This class recovers an absolute TAI
// timeline by combining the two:
//
//   TAI(master) = master - offset_predicted(master) + tai_minus_utc
//
// where offset = master - CLOCK_REALTIME is tracked by the 3-state
// KalmanRatioTracker (phase / frequency / drift — see GPS_MEDIA_CLOCK.md).
// The master clock provides the short-term stability (ns-class, hardware
// timestamped); the long-time-constant filter provides the absolute epoch
// and the frequency relationship (the free-running switch GM is tens of ppm
// off GPS), without re-injecting per-sample NTP jitter: the translation uses
// the *filtered* phase, propagated with the filtered frequency + drift
// between sampling updates.
//
// The leap-second offset is applied manually (default 37 s, in force since
// 2017-01-01) — neither ptp4l, the PHC, nor the kernel TAI offset is
// consulted or modified, per the deployment's "manual second offset" rule.
//
// Pure (no I/O, no platform deps), single-threaded by design: feed
// add_sample() and call tai_ns() from the same thread (the wan-timer / poll
// loop). The Linux sampling (bracketed CLOCK_REALTIME reads around a master
// read) lives with the caller.
//
// The mapping crosses clock domains, so its typed form gives TAI with a
// worst-case error: tai() returns a realtime::BoundedTime<TaiClock>. The
// translator does not judge the system clock. Whoever reads a pair says how
// well the system clock's reading was known (GpsTaiPairQuality), and TAI is
// no better known than the last pair was, less what that clock may have
// drifted over the master time between the pair and the time asked for.
// A pair fed as bare counts says nothing of its quality, and TAI from it
// claims no accuracy. tai_ns() gives the same time as tai() and no bound.

#pragma once

#include "statusbar/ptpclient/ptpclient_freq_ratio.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/status/status.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <limits>
#include <optional>

namespace statusbar::ptpclient {

/// How well the system clock's reading of one pair was known, as whoever read the pair judged it.
struct GpsTaiPairQuality
{
    /// The worst-case error of the reading, with the master clock's own where its owner adds it.
    realtime::Nanoseconds accuracy{realtime::UNBOUNDED_ACCURACY};

    /// How fast that error may grow from the reading on, in nanoseconds per second.
    decltype(realtime::ClockQuality::drift_bound_ppb) drift_bound_ppb{0};

    /// The system clock's timeline the reading is on (realtime::ClockQuality::epoch).
    std::uint64_t epoch{0};

    /// The quality of a reading taken at @p at from a clock known as @p clock says.
    [[nodiscard]] static constexpr auto of(
        realtime::ClockQuality const& clock, realtime::MonotonicRawClock::time_point const at) noexcept -> GpsTaiPairQuality
    {
        return {.accuracy = clock.uncertainty(at), .drift_bound_ppb = clock.drift_bound_ppb, .epoch = clock.epoch};
    }

    /// Whether any accuracy is claimed at all.
    [[nodiscard]] constexpr auto is_bounded() const noexcept -> bool
    {
        return (accuracy >= realtime::Nanoseconds::zero()) && (accuracy != realtime::UNBOUNDED_ACCURACY);
    }

    auto operator==(GpsTaiPairQuality const&) const noexcept -> bool = default;
};

/// Immutable snapshot of the translator state needed to evaluate tai_ns() for
/// an arbitrary master-timeline reading. Trivially copyable so it can be
/// published across threads via itc::AtomicTripleBuffer: the thread that owns
/// the Kalman (the media-timer thread) publishes a snapshot after each
/// add_sample(); other threads evaluate tai_ns() from the snapshot without ever
/// touching the live filter (which is single-threaded by contract).
struct GpsTaiSnapshot
{
    bool have_sample = false;
    bool valid = false;
    std::int64_t filtered_offset_ns = 0;
    double r = 1.0;
    double drift_ppm_per_hr = 0.0;
    std::int64_t last_master_ns = 0;
    std::int64_t tai_minus_utc_ns = 37'000'000'000LL;
    /// The owner's verdict on the TAI this mapping gives: the system clock
    /// it is trained from was within the owner's limit for vouching for a
    /// timestamp when this snapshot was taken. The translator makes no such
    /// judgement itself and leaves this false; an owner that judges the
    /// clock sets it.
    bool tai_usable = false;
    /// How well the last pair's system clock reading was known. Unbounded for a pair fed as counts.
    GpsTaiPairQuality pair{};
    /// The filter's own standard deviation on r, in parts in 10^9.
    double freq_uncertainty_ppb = 0.0;
};

/// The filter's rate is taken to be within this many of its own standard deviations of the rate
/// its pairs have. That is the filter's word on itself and not a worst case.
inline constexpr double GPS_TAI_RATE_SIGMAS = 3.0;

/// Pure evaluation of the GPS-TAI mapping from a snapshot. Identical formula to
/// GpsTaiTranslator::tai_ns() (see that method for the derivation); the member
/// delegates here so the two can never diverge.
[[nodiscard]] inline auto tai_ns(GpsTaiSnapshot const& snap, std::int64_t master_ns) noexcept -> std::int64_t
{
    if (!snap.have_sample) {
        return master_ns;
    }
    // Keep the base offset in int64: filtered_offset_ns is ~1.77e18 (GPS-TAI vs
    // master epoch), which loses ~128-256 ns of resolution if routed through
    // double. Only the small propagation term (freq*dt + 0.5*drift*dt^2) needs
    // floating point, and double is exact for a value that small.
    std::int64_t offset_pred_ns = snap.filtered_offset_ns;
    if (snap.valid) {
        double const dt_s = static_cast<double>(master_ns - snap.last_master_ns) * 1e-9;
        double const freq_ns_per_s = (snap.r - 1.0) * 1e9;
        double const drift_ns_per_s2 = snap.drift_ppm_per_hr / 3.6;
        double const propagation_ns = (freq_ns_per_s * dt_s) + (0.5 * drift_ns_per_s2 * dt_s * dt_s);
        offset_pred_ns += static_cast<std::int64_t>(std::llround(propagation_ns));
    }
    return master_ns - offset_pred_ns + snap.tai_minus_utc_ns;
}

/// How far apart @p a and @p b are, whichever is the later. Nothing where that cannot be held.
[[nodiscard]] constexpr auto time_apart(realtime::Nanoseconds const a, realtime::Nanoseconds const b) noexcept
    -> std::optional<realtime::Nanoseconds>
{
    auto const forward = realtime::checked_subtract(a, b);
    if (!forward.has_value() || (*forward >= realtime::Nanoseconds::zero())) {
        return forward;
    }
    return realtime::checked_subtract(realtime::Nanoseconds::zero(), *forward);
}

/// How fast the error of the TAI a snapshot gives may grow away from its last pair, in parts in
/// 10^9: the pair's drift bound, since the filter's rate is against a system clock that may drift
/// that fast, and GPS_TAI_RATE_SIGMAS of the filter's own deviation on that rate, rounded up.
[[nodiscard]] constexpr auto tai_growth_ppb(GpsTaiSnapshot const& snap) noexcept -> decltype(GpsTaiPairQuality::drift_bound_ppb)
{
    using Ppb = decltype(GpsTaiPairQuality::drift_bound_ppb);
    constexpr double MOST = static_cast<double>(std::numeric_limits<Ppb>::max());
    double const told = static_cast<double>(snap.pair.drift_bound_ppb) + (GPS_TAI_RATE_SIGMAS * snap.freq_uncertainty_ppb);
    if (!((told >= 0.0) && (told < MOST))) {
        return std::numeric_limits<Ppb>::max();
    }
    auto const whole = static_cast<Ppb>(told);
    return (static_cast<double>(whole) < told) ? static_cast<Ppb>(whole + 1) : whole;
}

/// The worst-case error of the TAI a snapshot gives for @p master_ns: the last pair's, grown at
/// tai_growth_ppb() over the master time between the pair and @p master_ns, either way round.
/// UNBOUNDED_ACCURACY where the pair claimed none, where the filter has no rate yet (its first
/// pair: the mapping then holds the offset still, and the clocks do not), or where the sum cannot
/// be held.
[[nodiscard]] constexpr auto tai_accuracy(GpsTaiSnapshot const& snap, std::int64_t const master_ns) noexcept
    -> realtime::Nanoseconds
{
    auto const apart = time_apart(realtime::Nanoseconds{master_ns}, realtime::Nanoseconds{snap.last_master_ns});
    if (!snap.valid || !snap.pair.is_bounded() || !apart.has_value()) {
        return realtime::UNBOUNDED_ACCURACY;
    }
    auto const drifted = realtime::accumulated_drift(*apart, tai_growth_ppb(snap));
    return realtime::checked_add(snap.pair.accuracy, drifted).value_or(realtime::UNBOUNDED_ACCURACY);
}

template <realtime::ClockType MasterClockT>
[[nodiscard]] auto tai(
    GpsTaiSnapshot const& snap, std::chrono::time_point<MasterClockT, realtime::Nanoseconds> const master) noexcept
    -> std::optional<realtime::BoundedTime<realtime::TaiClock>>
{
    if (!snap.have_sample) {
        return std::nullopt;
    }
    std::int64_t const master_ns = master.time_since_epoch().count();
    return realtime::BoundedTime<realtime::TaiClock>{
        .time = realtime::TaiClock::from_ns(tai_ns(snap, master_ns)),
        .accuracy = tai_accuracy(snap, master_ns),
        .epoch = snap.pair.epoch};
}

class GpsTaiTranslator
{
  public:
    struct Config
    {
        /// TAI - UTC in ns, applied manually (37 s since 2017-01-01).
        std::int64_t tai_minus_utc_ns = 37'000'000'000LL;

        /// Filter tuning. Defaults match the media-clock deployment of
        /// KalmanRatioTracker (same physical sample pair: chrony-disciplined
        /// CLOCK_REALTIME vs the local PHC/gPTP timeline).
        KalmanRatioTracker::Config kalman{};
    };

    GpsTaiTranslator()
        : GpsTaiTranslator(Config{})
    {}

    explicit GpsTaiTranslator(Config c)
        : cfg_{c}
        , kalman_{c.kalman}
    {}

    /// Feed one paired reading: `master_ns` (PHC/gPTP timeline) and
    /// `utc_ns` (CLOCK_REALTIME) captured at the same instant — bracket the
    /// master read with two realtime reads and pass the midpoint.
    /// Nothing is said of how well the pair is known: TAI from it claims no accuracy.
    void add_sample(std::int64_t master_ns, std::int64_t utc_ns)
    {
        feed(master_ns, utc_ns);
        pair_ = {};
    }

    /// add_sample() with the pair as the time points it is, and how well its system clock reading
    /// was known. Every pair of one translator is on the same master clock. A pair whose two times
    /// are too far apart to subtract, or whose system clock time is too far from the last pair's,
    /// is refused and changes nothing.
    template <realtime::ClockType MasterClockT>
    [[nodiscard]] auto add_sample(
        std::chrono::time_point<MasterClockT, realtime::Nanoseconds> const master,
        realtime::UtcClock::time_point const utc,
        GpsTaiPairQuality const& quality) -> Status
    {
        auto const offset = realtime::checked_subtract(master.time_since_epoch(), utc.time_since_epoch());
        auto const since = realtime::checked_subtract(utc.time_since_epoch(), realtime::Nanoseconds{last_utc_ns_});
        if (!offset.has_value() || !since.has_value()) {
            return failure(std::errc::result_out_of_range);
        }
        feed(master.time_since_epoch().count(), realtime::UtcClock::to_ns(utc));
        pair_ = claimed(quality, *offset);
        return success();
    }

    /// TAI at @p master with its worst-case error; nothing before the first pair. See ptpclient::tai().
    template <realtime::ClockType MasterClockT>
    [[nodiscard]] auto tai(std::chrono::time_point<MasterClockT, realtime::Nanoseconds> const master) const noexcept
        -> std::optional<realtime::BoundedTime<realtime::TaiClock>>
    {
        return ptpclient::tai(snapshot(), master);
    }

    /// Translate a master-timeline reading to TAI.
    ///
    /// Quality tiers, in order of acquisition:
    ///   - no samples yet: identity (master_ns unchanged) — callers should
    ///     gate on has_sample() before stamping anything that leaves the box;
    ///   - 1 sample: raw offset (NTP-quality, jittery but absolutely sane);
    ///   - >= 2 samples: filtered phase propagated with filtered frequency
    ///     (+ drift) from the last update epoch. Converges in ~5 s of
    ///     samples; long-run accuracy is bounded by chrony's absolute
    ///     accuracy, not by per-sample jitter.
    //
    // Propagates the filtered phase from the last update epoch; dt is measured
    // on the master timeline, differing from GPS time by the ppm-level ratio (a
    // second-order error over the sub-second horizon — negligible).
    [[nodiscard]] std::int64_t tai_ns(std::int64_t master_ns) const noexcept { return ptpclient::tai_ns(snapshot(), master_ns); }

    /// Capture the current state as a trivially-copyable snapshot for
    /// cross-thread publication. Evaluating tai_ns(snapshot(), m) equals
    /// tai_ns(m) exactly.
    [[nodiscard]] auto snapshot() const noexcept -> GpsTaiSnapshot
    {
        auto const est = kalman_.estimate();
        return GpsTaiSnapshot{
            .have_sample = have_sample_,
            .valid = est.valid,
            .filtered_offset_ns = est.filtered_offset_ns,
            .r = est.r,
            .drift_ppm_per_hr = est.drift_ppm_per_hr,
            .last_master_ns = last_master_ns_,
            .tai_minus_utc_ns = cfg_.tai_minus_utc_ns,
            .pair = pair_,
            .freq_uncertainty_ppb = est.freq_uncertainty_ppb,
        };
    }

    [[nodiscard]] bool has_sample() const noexcept { return have_sample_; }

    /// Filter diagnostics (ratio, uncertainty, drift) for reporting.
    [[nodiscard]] RatioEstimate estimate() const { return kalman_.estimate(); }

    /// Times the filter found its samples persistently outside its gate and
    /// widened itself to follow them (KalmanRatioTracker::self_corrections).
    /// Not zero means one of the two clocks moved in a way the filter had
    /// not allowed for. Counted since construction or the last reset().
    [[nodiscard]] std::uint64_t self_corrections() const noexcept { return kalman_.self_corrections(); }

    void reset()
    {
        kalman_.reset();
        have_sample_ = false;
        last_master_ns_ = 0;
        last_utc_ns_ = 0;
        pair_ = {};
    }

  private:
    /// What the mapping can claim of the pair just fed, @p offset its master time less its system
    /// clock time, told @p quality of its reading. TAI at the pair is given from the filter's offset
    /// and not from the pair's own, so how far the one is from the other is error too: a filter
    /// still following a change in the system clock says so.
    [[nodiscard]] auto claimed(GpsTaiPairQuality quality, realtime::Nanoseconds const offset) const noexcept -> GpsTaiPairQuality
    {
        auto const off = time_apart(realtime::Nanoseconds{kalman_.estimate().filtered_offset_ns}, offset);
        auto const sum = off.has_value() ? realtime::checked_add(quality.accuracy, *off) : std::nullopt;
        quality.accuracy = (quality.is_bounded() && sum.has_value()) ? *sum : realtime::UNBOUNDED_ACCURACY;
        return quality;
    }

    void feed(std::int64_t const master_ns, std::int64_t const utc_ns)
    {
        double const dt_s = have_sample_ ? static_cast<double>(utc_ns - last_utc_ns_) * 1e-9 : 0.0;
        kalman_.add(master_ns - utc_ns, dt_s);
        last_master_ns_ = master_ns;
        last_utc_ns_ = utc_ns;
        have_sample_ = true;
    }

    Config cfg_{};
    KalmanRatioTracker kalman_;
    std::int64_t last_master_ns_{0};
    std::int64_t last_utc_ns_{0};
    bool have_sample_{false};
    GpsTaiPairQuality pair_{};
};

}  // namespace statusbar::ptpclient
