#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_media_rate.hpp
/// @brief MediaClockRateTracker — pins the media-clock rate to GPS, and keeps
/// a gPTP -> GPS-TAI mapping from the same pairs.
///
/// Samples the gPTP-master vs CLOCK_REALTIME(GPS) pair a few times a second and
/// turns the offset slope into r = switch_rate / GPS_rate (which pins the media
/// clock), while feeding the same pair to a GPS-TAI translator. The entity's
/// tunnel does not run by that translator: its times come from its own time
/// reference. The CLOCK_REALTIME read and the telemetry print stay in the caller
/// (I/O); this class is the pure numeric core + rate-limit bookkeeping, pulled
/// out of AvbEntityAudioIO so it is unit-testable. The Kalman ratio filter and
/// the TAI translator are themselves separately tested ptpclient units.
///
/// The system clock is only worth following while it knows the time. The
/// caller judges it (the operating system's own worst-case error, coasted
/// through a loss of the time server) against two limits of the entity's and
/// tells observe() both verdicts with each pair:
///   - the limit for following its rate. This one is loose: a rate is as good
///     from a clock that is 30 ms off as from one that is exact, so the limit
///     only has to tell a disciplined clock from one that never was or has
///     been left alone for hours. Outside it no pair is fed and r holds the
///     value it had, so the media clock coasts on the last ratio it trusted.
///   - the tighter limit for vouching for a TAI timestamp made from it. The
///     entity shows how often the clock was outside it; the tunnel's tu bit
///     comes from the tunnel's own time reference.
/// A step of the system clock is a different timeline; the filters start over
/// on it and r again holds until they have an estimate.
///
/// The pairs come in the order of their gPTP times. One whose gPTP time is not
/// after the last pair fed cannot be right, and is treated as if it had not
/// been read: left out and counted. A run of them is gPTP time on a new
/// timeline that nobody announced, and on the last of the run the filters
/// start over, as they do on an announced one.
///
/// The times of a pair are time points of their clocks: gPTP time on the media
/// clock's own gPTP clock, the system clock's on UtcClock. Each function that
/// takes one has a form beside it for a caller that holds counts of
/// nanoseconds.
///
/// The gPTP to TAI mapping crosses clock domains: tai() gives TAI with its
/// worst-case error, which is that of the last pair fed (told with the pair,
/// SystemClockVerdict::reading) grown at that clock's drift bound over the
/// gPTP time since. A pair handed in with no word on its quality leaves TAI
/// claiming no accuracy. tai_ns() gives the same time as a count and no
/// bound; tai_usable() is the entity's own verdict and does not come from
/// the bound.
///
/// The other clock of each pair is the media timer's: gPTP as the timer's
/// clock link (the PHC bridge) maps it. LinkWatch holds what the entity is
/// told of that link. Its worst-case error is added to the system clock's
/// before either limit is applied, since a TAI timestamp is made from both,
/// and a change of its timeline restarts the filters as a step of the system
/// clock does.

#include "statusbar/avb_entity/avb_entity_wake_time.hpp"     // MediaGptpClock
#include "statusbar/ptpclient/ptpclient_freq_ratio.hpp"      // KalmanRatioTracker, RatioEstimate
#include "statusbar/ptpclient/ptpclient_tai_translator.hpp"  // GpsTaiTranslator
#include "statusbar/realtime/realtime_accuracy_limit.hpp"    // AccuracyVerdict
#include "statusbar/realtime/realtime_clock.hpp"             // ClockQuality
#include "statusbar/realtime/realtime_scaled_rate.hpp"       // WideRateOffset

#include <cstdint>
#include <optional>
#include <utility>

namespace statusbar::avb_entity {

/// The entity's two questions about the system clock at one reading.
struct SystemClockVerdict
{
    /// Against the limit for following the clock's rate and training the TAI
    /// mapping from it.
    realtime::AccuracyVerdict follow{};

    /// Against the tighter limit for vouching for a TAI timestamp made from it.
    bool tai_usable{false};

    /// How well the reading itself was known, the link's error included: what the TAI mapping
    /// trained from the pair carries as its bound. Unbounded when the caller says nothing.
    ptpclient::GpsTaiPairQuality reading{};

    /// The verdict on a reading of a system clock of quality @p clock taken at @p raw, with the
    /// entity's two answers @p follow_it and @p vouch_for_tai.
    [[nodiscard]] static constexpr auto of(
        realtime::AccuracyVerdict const& follow_it,
        bool const vouch_for_tai,
        realtime::ClockQuality const& clock,
        realtime::MonotonicRawClock::time_point const raw) noexcept -> SystemClockVerdict;
};

constexpr auto SystemClockVerdict::of(
    realtime::AccuracyVerdict const& follow_it,
    bool const vouch_for_tai,
    realtime::ClockQuality const& clock,
    realtime::MonotonicRawClock::time_point const raw) noexcept -> SystemClockVerdict
{
    return {.follow = follow_it, .tai_usable = vouch_for_tai, .reading = ptpclient::GpsTaiPairQuality::of(clock, raw)};
}

/// The media timer's clock link as the entity was last told it. Told the
/// quality, told the time, single-threaded (the media thread).
class LinkWatch
{
  public:
    /// The link's quality now, from whoever owns the link.
    void tell(realtime::ClockQuality const& link) noexcept
    {
        changed_ = changed_ || (told_ && link.epoch != quality_.epoch);
        quality_ = link;
        told_ = true;
    }

    /// The link's worst-case error at @p now. Zero until a link has been
    /// told: an entity that is told of none has none to account for.
    [[nodiscard]] auto accuracy(realtime::MonotonicRawClock::time_point const now) const noexcept -> realtime::Nanoseconds
    {
        return told_ ? quality_.uncertainty(now) : realtime::Nanoseconds::zero();
    }

    /// Whether the link moved to another timeline since this was last
    /// asked. True once for each run of changes.
    [[nodiscard]] auto take_timeline_change() noexcept -> bool { return std::exchange(changed_, false); }

  private:
    realtime::ClockQuality quality_{};
    bool told_{false};
    bool changed_{false};
};

class MediaClockRateTracker
{
  public:
    /// gPTP time as the media thread is told it.
    using GptpTime = MediaGptpClock::time_point;
    /// The system clock's reading of a pair.
    using UtcTime = realtime::UtcClock::time_point;

    MediaClockRateTracker() = default;

    /// (Re)configure the ratio Kalman and reset the running state.
    void configure(ptpclient::KalmanRatioTracker::Config const& cfg)
    {
        ratio_ = ptpclient::KalmanRatioTracker{cfg};
        r_ = 1.0;
        last_sample_.reset();
        last_read_.reset();
        last_log_.reset();
        order_ = {};
    }

    /// r = switch_rate / GPS_rate. 1.0 until the first valid estimate — also the
    /// value when GPS sampling is disabled (media_lock_to_gptp), since add_sample
    /// is then never called.
    [[nodiscard]] double r() const noexcept { return r_; }

    /// r() for MediaClockGenerator::advance(), to the nearest step of 0.058 ppb. A rate of one for an r the type
    /// cannot hold (beyond 11 %), which the ratio filter never gives.
    [[nodiscard]] auto rate() const noexcept -> realtime::WideRateOffset
    {
        return realtime::rate_from_ratio<34>(r_).value_or(realtime::WideRateOffset{});
    }

    /// True once there are enough GPS samples to map gPTP -> GPS-TAI for the tunnel.
    [[nodiscard]] bool has_tai_sample() const noexcept { return tai_.has_sample(); }
    [[nodiscard]] auto tai_ns(std::int64_t gptp_ns) const noexcept -> std::int64_t { return tai_.tai_ns(gptp_ns); }

    /// TAI at @p gptp with its worst-case error and the system clock's timeline; nothing until
    /// a pair has been fed. The time is tai_ns()'s.
    [[nodiscard]] auto tai(GptpTime const gptp) const noexcept -> std::optional<realtime::BoundedTime<realtime::TaiClock>>
    {
        return tai_.tai(gptp);
    }

    /// Trivially-copyable snapshot of the GPS-TAI translator state for
    /// cross-thread publication (itc). A consumer thread evaluates
    /// ptpclient::tai_ns(snapshot, gptp_ns) instead of touching the live
    /// translator, which is single-threaded by contract.
    [[nodiscard]] auto tai_snapshot() const noexcept -> ptpclient::GpsTaiSnapshot
    {
        auto snapshot = tai_.snapshot();
        snapshot.tai_usable = tai_usable_;
        return snapshot;
    }

    /// The last verdict told to observe(): whether a TAI timestamp made from
    /// the system clock can be vouched for. False until the first.
    [[nodiscard]] bool tai_usable() const noexcept { return tai_usable_; }

    /// Rate-limit the GPS sampling to at most once per SAMPLE_INTERVAL so the
    /// CLOCK_REALTIME syscall stays off the per-packet hot path.
    /// Measured from the last pair read, fed or not. gPTP time that went back is not waited for.
    [[nodiscard]] bool should_sample(GptpTime const gptp_now) const noexcept
    {
        return is_due(last_read_, gptp_now, SAMPLE_INTERVAL);
    }
    /// should_sample() for a time held as a count of nanoseconds.
    [[nodiscard]] bool should_sample(std::uint64_t const gptp_now_ns) const noexcept { return should_sample(gptp_at(gptp_now_ns)); }

    /// One paired reading together with the caller's verdicts on the system
    /// clock it was read from. The pair is fed only when the clock is inside
    /// the limit for following it and @p follow is set; otherwise r and the
    /// TAI mapping stay as they are. A change of the system clock's timeline
    /// restarts the filters.
    /// @param follow False when the media clock is pinned to gPTP: the system
    ///        clock is still judged, for the tunnel's timestamps, but not followed
    /// @return The estimate when the pair was fed
    auto observe(GptpTime const gptp_now, UtcTime const utc_now, SystemClockVerdict const& clock, bool const follow = true)
        -> std::optional<ptpclient::RatioEstimate>
    {
        if (clock.follow.timeline_changed) {
            restart();
        }
        tai_usable_ = clock.tai_usable;
        if (!clock.follow.usable || !follow) {
            last_read_ = gptp_now;
            return std::nullopt;
        }
        return feed({.gptp = gptp_now, .utc = utc_now, .quality = clock.reading});
    }
    /// observe() for a pair held as counts of nanoseconds.
    auto observe(
        std::uint64_t const gptp_now_ns, std::uint64_t const utc_now_ns, SystemClockVerdict const& clock, bool const follow = true)
        -> std::optional<ptpclient::RatioEstimate>
    {
        return observe(gptp_at(gptp_now_ns), utc_at(utc_now_ns), clock, follow);
    }

    /// Start the filters over, as on a new timeline of the system clock. r
    /// keeps its value until the filters have a new estimate, so the media
    /// clock does not jump back to the uncorrected rate.
    void restart()
    {
        ratio_.reset();
        tai_.reset();
        last_sample_.reset();
        order_.run = 0;
    }

    /// Feed one (gPTP-master, GPS CLOCK_REALTIME) pair: updates the ratio Kalman
    /// (offset = gptp - gps), the TAI translator, r_, and the sample timestamp.
    /// A pair whose gPTP time is not after the last pair fed is left out
    /// (pairs_left_out), unless it is the last of a run of NEW_TIMELINE_PAIRS,
    /// on which the filters start over.
    /// Returns the resulting estimate; the one there was when the pair is left out.
    /// @param quality How well the system clock's reading was known; nothing claimed by default
    auto add_sample(GptpTime const gptp_now, UtcTime const utc_now, ptpclient::GpsTaiPairQuality const& quality = {})
        -> ptpclient::RatioEstimate
    {
        auto const fed = feed({.gptp = gptp_now, .utc = utc_now, .quality = quality});
        return fed.has_value() ? *fed : ratio_.estimate();
    }
    /// add_sample() for a pair held as counts of nanoseconds.
    auto add_sample(std::uint64_t const gptp_now_ns, std::uint64_t const gps_now_ns) -> ptpclient::RatioEstimate
    {
        return add_sample(gptp_at(gptp_now_ns), utc_at(gps_now_ns));
    }

    /// Pairs left out since the tracker was last configured because they could
    /// not be right: a gPTP time not after the last pair fed, or two times too
    /// far apart for their difference to be held. Not zero means gPTP time, as
    /// the media thread is told it, went back.
    [[nodiscard]] auto pairs_left_out() const noexcept -> std::uint64_t { return order_.left_out; }

    /// How many pairs in a row, each with a gPTP time not after the last pair
    /// fed, are taken as a new timeline of gPTP time.
    static constexpr std::uint32_t NEW_TIMELINE_PAIRS = 3;

    /// Times either filter (the ratio's, the TAI mapping's) found its samples
    /// persistently outside its gate and widened itself to follow them,
    /// since the filters were last started. Not zero means one of the two
    /// clocks moved in a way the filters had not allowed for.
    [[nodiscard]] auto self_corrections() const noexcept -> std::uint64_t
    {
        return ratio_.self_corrections() + tai_.self_corrections();
    }

    /// Telemetry rate-limit (5 s) for the [media-clock] r/offset-slope line.
    [[nodiscard]] bool should_log(GptpTime const gptp_now) const noexcept { return is_due(last_log_, gptp_now, LOG_INTERVAL); }
    void mark_logged(GptpTime const gptp_now) noexcept { last_log_ = gptp_now; }
    /// should_log() and mark_logged() for a time held as a count of nanoseconds.
    [[nodiscard]] bool should_log(std::uint64_t const gptp_now_ns) const noexcept { return should_log(gptp_at(gptp_now_ns)); }
    void mark_logged(std::uint64_t const gptp_now_ns) noexcept { mark_logged(gptp_at(gptp_now_ns)); }

  private:
    /// One reading of the two clocks and how well the system clock's was known.
    struct Pair
    {
        GptpTime gptp;
        UtcTime utc;
        ptpclient::GpsTaiPairQuality quality;
    };

    [[nodiscard]] static constexpr auto gptp_at(std::uint64_t const ns) noexcept -> GptpTime
    {
        return MediaGptpClock::from_ns(static_cast<std::int64_t>(ns));
    }
    [[nodiscard]] static constexpr auto utc_at(std::uint64_t const ns) noexcept -> UtcTime
    {
        return realtime::UtcClock::from_ns(static_cast<std::int64_t>(ns));
    }

    /// The time from @p last to @p now; nothing where the two are too far apart for it to be held.
    [[nodiscard]] static constexpr auto time_between(GptpTime const last, GptpTime const now) noexcept
        -> std::optional<realtime::Nanoseconds>
    {
        return realtime::checked_subtract(now.time_since_epoch(), last.time_since_epoch());
    }

    /// Whether @p interval has passed at @p now since @p last. Due when there is no last, and when
    /// @p now is before it or further from it than can be held.
    [[nodiscard]] static constexpr auto is_due(
        std::optional<GptpTime> const last, GptpTime const now, realtime::Nanoseconds const interval) noexcept -> bool
    {
        if (!last.has_value()) {
            return true;
        }
        auto const since = time_between(*last, now);
        return !since.has_value() || (*since < realtime::Nanoseconds::zero()) || (*since >= interval);
    }

    /// Whether @p gptp_now is after the last pair fed, by a time that can be held.
    [[nodiscard]] auto is_after_last(GptpTime const gptp_now) const noexcept -> bool
    {
        if (!last_sample_.has_value()) {
            return true;
        }
        auto const since = time_between(*last_sample_, gptp_now);
        return since.has_value() && (*since > realtime::Nanoseconds::zero());
    }

    /// Whether a pair read at @p gptp_now is in order, or the last of a run
    /// that is not, on which the filters have been started over.
    [[nodiscard]] auto takes_in_order(GptpTime const gptp_now) -> bool
    {
        if (is_after_last(gptp_now)) {
            order_.run = 0;
            return true;
        }
        ++order_.left_out;
        ++order_.run;
        if (order_.run < NEW_TIMELINE_PAIRS) {
            return false;
        }
        restart();
        return true;
    }

    /// add_sample(), with nothing where the pair was left out.
    auto feed(Pair const& pair) -> std::optional<ptpclient::RatioEstimate>
    {
        last_read_ = pair.gptp;
        auto const offset = realtime::checked_subtract(pair.gptp.time_since_epoch(), pair.utc.time_since_epoch());
        if (!offset.has_value()) {
            ++order_.left_out;
            return std::nullopt;
        }
        if (!takes_in_order(pair.gptp)) {
            return std::nullopt;
        }
        return take(pair, *offset);
    }

    /// The pair, @p offset its gPTP time less its system clock time, goes to both filters, and r
    /// follows the ratio's estimate once it has one.
    auto take(Pair const& pair, realtime::Nanoseconds const offset) -> ptpclient::RatioEstimate
    {
        ratio_.add(offset.count(), seconds_since_last(pair.gptp));
        // A pair the mapping cannot hold is left out of it, and TAI goes on from the pairs before
        // with its error growing.
        (void)tai_.add_sample(pair.gptp, pair.utc, pair.quality);
        last_sample_ = pair.gptp;
        return adopt(ratio_.estimate());
    }

    /// The interval the ratio filter is given with a pair at @p gptp_now, which is_after_last()
    /// has let through: zero for the first pair of a timeline.
    [[nodiscard]] auto seconds_since_last(GptpTime const gptp_now) const noexcept -> double
    {
        return last_sample_.has_value() ? (static_cast<double>((gptp_now - *last_sample_).count()) * 1e-9) : 0.0;
    }

    auto adopt(ptpclient::RatioEstimate const& est) noexcept -> ptpclient::RatioEstimate
    {
        if (est.valid) {
            r_ = est.r;
        }
        return est;
    }

    static constexpr realtime::Nanoseconds SAMPLE_INTERVAL{250'000'000};  // 0.25 s
    static constexpr realtime::Nanoseconds LOG_INTERVAL{5'000'000'000};   // 5 s

    ptpclient::KalmanRatioTracker ratio_{};
    ptpclient::GpsTaiTranslator tai_{};
    double r_{1.0};
    std::optional<GptpTime> last_sample_{};  ///< the last pair fed
    std::optional<GptpTime> last_read_{};    ///< the last pair read, fed or not
    std::optional<GptpTime> last_log_{};
    /// Pairs whose gPTP time was not after the last pair fed.
    struct OutOfOrder
    {
        std::uint32_t run{0};       ///< in a row, up to now
        std::uint64_t left_out{0};  ///< since the tracker was configured
    };
    OutOfOrder order_{};
    bool tai_usable_{false};
};

}  // namespace statusbar::avb_entity
