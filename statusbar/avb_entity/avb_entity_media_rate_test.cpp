// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for MediaClockRateTracker (avb_entity_media_rate.hpp): the
// entity-level glue that turns (gPTP-master, GPS CLOCK_REALTIME) samples into
// r = switch/GPS plus the gPTP->GPS-TAI mapping, with the GPS-sample and
// telemetry rate-limits. (The Kalman filter and TAI translator it wraps have
// their own ptpclient tests; this covers the offset/dt/r and rate-limit glue.)

#include "statusbar/avb_entity/avb_entity_media_rate.hpp"

#include "statusbar/test/test.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <vector>

using statusbar::avb_entity::LinkWatch;
using statusbar::avb_entity::MediaClockRateTracker;
using statusbar::avb_entity::MediaGptpClock;
using statusbar::realtime::UtcClock;
namespace ptpclient = statusbar::ptpclient;

namespace {
constexpr uint64_t QUARTER_S = 250'000'000ULL;
constexpr uint64_t FIVE_S = 5'000'000'000ULL;

using statusbar::avb_entity::SystemClockVerdict;

constexpr auto gptp_time(uint64_t const ns) -> MediaClockRateTracker::GptpTime
{
    return MediaGptpClock::from_ns(static_cast<int64_t>(ns));
}
constexpr auto utc_time(uint64_t const ns) -> MediaClockRateTracker::UtcTime
{
    return UtcClock::from_ns(static_cast<int64_t>(ns));
}

/// The tracker as these tests drive it: they say their times as counts of nanoseconds, and each
/// is handed on as the time point it stands for. The forms of the tracker that take counts are
/// tested as themselves under media_rate_counts.
class Tracker : public MediaClockRateTracker
{
  public:
    [[nodiscard]] auto should_sample(uint64_t const gptp_ns) const -> bool
    {
        return MediaClockRateTracker::should_sample(gptp_time(gptp_ns));
    }
    auto observe(uint64_t const gptp_ns, uint64_t const utc_ns, SystemClockVerdict const& clock, bool const follow = true)
    {
        return MediaClockRateTracker::observe(gptp_time(gptp_ns), utc_time(utc_ns), clock, follow);
    }
    auto add_sample(uint64_t const gptp_ns, uint64_t const utc_ns)
    {
        return MediaClockRateTracker::add_sample(gptp_time(gptp_ns), utc_time(utc_ns));
    }
    [[nodiscard]] auto should_log(uint64_t const gptp_ns) const -> bool
    {
        return MediaClockRateTracker::should_log(gptp_time(gptp_ns));
    }
    void mark_logged(uint64_t const gptp_ns) { MediaClockRateTracker::mark_logged(gptp_time(gptp_ns)); }
};
/// Disciplined and freshly rated: followed, and its TAI vouched for.
constexpr SystemClockVerdict USABLE{
    .follow = {.usable = true, .timeline_changed = false, .accuracy = std::chrono::microseconds{1500}}, .tai_usable = true};
/// Disciplined, but the system's figure has grown since the last update:
/// still followed for its rate, its TAI not vouched for.
constexpr SystemClockVerdict FOLLOWED_ONLY{
    .follow = {.usable = true, .timeline_changed = false, .accuracy = std::chrono::milliseconds{25}}, .tai_usable = false};
/// Never synchronized, or left without a server for most of a day.
constexpr SystemClockVerdict OUTSIDE{
    .follow = {.usable = false, .timeline_changed = false, .accuracy = std::chrono::seconds{3}}, .tai_usable = false};
constexpr SystemClockVerdict STEPPED{
    .follow = {.usable = true, .timeline_changed = true, .accuracy = std::chrono::microseconds{1500}}, .tai_usable = true};
}  // namespace

TEST(media_rate, defaults_to_unity_and_no_tai)
{
    Tracker t;
    EXPECT_TRUE(t.r() == 1.0);
    EXPECT_FALSE(t.has_tai_sample());
}

TEST(media_rate, should_sample_rate_limits_to_quarter_second)
{
    Tracker t;
    EXPECT_TRUE(t.should_sample(1000));  // nothing sampled yet
    (void)t.add_sample(1000, 900);
    EXPECT_FALSE(t.should_sample(1000 + (QUARTER_S - 1)));  // < 0.25 s since last
    EXPECT_TRUE(t.should_sample(1000 + QUARTER_S));         // >= 0.25 s
}

TEST(media_rate, should_log_rate_limits_to_five_seconds)
{
    Tracker t;
    EXPECT_TRUE(t.should_log(7000));  // never logged yet
    t.mark_logged(7000);
    EXPECT_FALSE(t.should_log(7000 + (FIVE_S - 1)));
    EXPECT_TRUE(t.should_log(7000 + FIVE_S));
}

TEST(media_rate, tai_available_after_a_sample)
{
    Tracker t;
    EXPECT_FALSE(t.has_tai_sample());
    (void)t.add_sample(1'000'000'000, 1'000'000'000);
    (void)t.add_sample(1'000'000'000 + QUARTER_S, 1'000'000'000 + QUARTER_S);
    EXPECT_TRUE(t.has_tai_sample());
}

TEST(media_rate, tracks_positive_switch_vs_gps_rate)
{
    Tracker t;
    // gPTP (switch) runs ~50 ppm FASTER than GPS: the gptp-gps offset grows
    // 12500 ns each 0.25 s sample (= 50 us/s = 50 ppm), so r should settle just
    // above 1.0. We assert direction + a sane band, not the exact Kalman value.
    ptpclient::RatioEstimate est{};
    for (uint64_t i = 0; i < 60; ++i) {
        uint64_t const gptp = i * QUARTER_S;
        uint64_t const gps = gptp - (i * 12'500ULL);  // offset = +12500 ns/sample
        est = t.add_sample(gptp, gps);
    }
    EXPECT_TRUE(est.valid);
    EXPECT_TRUE(t.r() > 1.0);
    EXPECT_TRUE(t.r() < 1.001);  // ~1.00005 expected
}

// rate() is r() to the nearest step of 2^-34, and exactly one before the first estimate
TEST(media_rate, the_typed_rate_is_the_ratio_to_the_nearest_step)
{
    Tracker t;
    EXPECT_EQ(t.rate().scaled(), 0);
    uint64_t gps = 1'000'000'000ULL;
    uint64_t gptp = 5'000'000'000ULL;
    for (int i = 0; i < 200; ++i) {
        (void)t.add_sample(gptp, gps);
        gps += QUARTER_S;
        gptp += QUARTER_S + 5'000;  // the switch runs 20 ppm fast
    }
    double const step = 1.0 / static_cast<double>(int64_t{1} << 34);
    EXPECT_TRUE(t.rate().scaled() > 300'000);  // 20 ppm is 343'597 steps
    EXPECT_TRUE(std::abs((static_cast<double>(t.rate().scaled()) * step) - (t.r() - 1.0)) <= step / 2);
}

TEST(media_rate, configure_resets_running_state)
{
    Tracker t;
    for (uint64_t i = 0; i < 30; ++i) {
        (void)t.add_sample(i * QUARTER_S, (i * QUARTER_S) - (i * 12'500ULL));
    }
    EXPECT_TRUE(t.r() != 1.0);

    t.configure(ptpclient::KalmanRatioTracker::Config{.meas_noise_ns = 1000.0, .jerk_psd = 1e-3});
    EXPECT_TRUE(t.r() == 1.0);
    EXPECT_TRUE(t.should_sample(1));  // last-sample timestamp cleared
}

// The verdict on the system clock decides whether a pair is followed. The
// verdicts here are made up, as the readings are.

TEST(media_rate, a_pair_from_a_usable_system_clock_is_fed)
{
    Tracker t;
    EXPECT_FALSE(t.tai_usable());  // nothing judged yet
    auto const est = t.observe(1'000'000'000, 1'000'000'000, USABLE);
    EXPECT_TRUE(est.has_value());
    EXPECT_TRUE(t.tai_usable());
    EXPECT_TRUE(t.has_tai_sample());
    EXPECT_TRUE(t.tai_snapshot().tai_usable);
}

TEST(media_rate, outside_the_limit_the_ratio_holds_and_the_snapshot_says_so)
{
    Tracker t;
    for (uint64_t i = 0; i < 60; ++i) {
        (void)t.observe(i * QUARTER_S, (i * QUARTER_S) - (i * 12'500ULL), USABLE);
    }
    double const r_followed = t.r();
    EXPECT_TRUE(r_followed > 1.0);

    // The time server is lost for long enough that the clock leaves the limit.
    // The system clock now wanders the other way; none of it is followed.
    for (uint64_t i = 60; i < 120; ++i) {
        auto const est = t.observe(i * QUARTER_S, (i * QUARTER_S) + (i * 50'000ULL), OUTSIDE);
        EXPECT_FALSE(est.has_value());
    }
    EXPECT_TRUE(t.r() == r_followed);
    EXPECT_FALSE(t.tai_usable());
    EXPECT_FALSE(t.tai_snapshot().tai_usable);
    EXPECT_TRUE(t.has_tai_sample());  // the mapping it had is kept
}

TEST(media_rate, a_clock_good_enough_for_its_rate_is_followed_though_its_tai_is_not_vouched_for)
{
    // What an entity sees for up to a poll interval after it starts: the
    // system's figure has grown past the tight limit since the daemon's last
    // update, but the clock is disciplined and its rate is as good as ever.
    Tracker t;
    for (uint64_t i = 0; i < 60; ++i) {
        auto const est = t.observe(i * QUARTER_S, (i * QUARTER_S) - (i * 12'500ULL), FOLLOWED_ONLY);
        EXPECT_TRUE(est.has_value());
    }
    EXPECT_TRUE(t.r() > 1.0);
    EXPECT_TRUE(t.has_tai_sample());
    EXPECT_FALSE(t.tai_usable());
    EXPECT_FALSE(t.tai_snapshot().tai_usable);

    // The daemon updates: the same clock, now vouched for.
    (void)t.observe(60 * QUARTER_S, (60 * QUARTER_S) - (60 * 12'500ULL), USABLE);
    EXPECT_TRUE(t.tai_snapshot().tai_usable);
}

TEST(media_rate, a_pair_not_fed_still_holds_off_the_next_read)
{
    Tracker t;
    (void)t.observe(1000, 900, OUTSIDE);
    EXPECT_FALSE(t.should_sample(1000 + (QUARTER_S - 1)));
    EXPECT_TRUE(t.should_sample(1000 + QUARTER_S));
}

TEST(media_rate, a_media_clock_pinned_to_gptp_judges_the_system_clock_without_following_it)
{
    Tracker t;
    for (uint64_t i = 0; i < 60; ++i) {
        auto const est = t.observe(i * QUARTER_S, (i * QUARTER_S) - (i * 12'500ULL), USABLE, /*follow=*/false);
        EXPECT_FALSE(est.has_value());
    }
    EXPECT_TRUE(t.r() == 1.0);
    EXPECT_FALSE(t.has_tai_sample());
    EXPECT_TRUE(t.tai_usable());  // the tunnel's timestamps may still say so
}

TEST(media_rate, a_step_of_the_system_clock_restarts_the_filters_and_keeps_the_ratio)
{
    Tracker t;
    for (uint64_t i = 0; i < 60; ++i) {
        (void)t.observe(i * QUARTER_S, (i * QUARTER_S) - (i * 12'500ULL), USABLE);
    }
    double const r_before = t.r();
    EXPECT_TRUE(r_before > 1.0);

    // The system clock is stepped by 3 s: a new timeline. One pair on it is
    // not an estimate yet, so r stays where it was instead of returning to 1.
    constexpr uint64_t STEP_NS = 3'000'000'000ULL;
    uint64_t const gptp = 60 * QUARTER_S;
    auto const first = t.observe(gptp, gptp + STEP_NS, STEPPED);
    EXPECT_TRUE(first.has_value());
    EXPECT_FALSE(first->valid);
    EXPECT_TRUE(t.r() == r_before);

    // The mapping follows the new timeline at once: TAI is the stepped clock plus 37 s.
    EXPECT_EQ(t.tai_ns(static_cast<std::int64_t>(gptp)), static_cast<std::int64_t>(gptp + STEP_NS) + 37'000'000'000LL);
}

//
// Pairs out of order: a gPTP time that is not after the last pair fed
//

namespace {

/// @p t fed @p pairs pairs a quarter second apart from gPTP time @p from_ns on, the switch 50 ppm
/// fast against a system clock @p ahead_ns ahead of gPTP time. The last estimate.
auto follow_for(Tracker& t, uint64_t const from_ns, uint64_t const pairs, uint64_t const ahead_ns) -> ptpclient::RatioEstimate
{
    ptpclient::RatioEstimate est{};
    for (uint64_t i = 0; i < pairs; ++i) {
        uint64_t const gptp = from_ns + (i * QUARTER_S);
        est = t.add_sample(gptp, (gptp + ahead_ns) - (i * 12'500ULL));
    }
    return est;
}

constexpr uint64_t HOUR = 3'600'000'000'000ULL;
constexpr uint64_t AHEAD = 1'000 * HOUR;

}  // namespace

// One pair whose gPTP time is before the last pair fed did not happen: nothing it says is
// taken, and the pairs after it are followed as before.
TEST(media_rate_order, a_lone_pair_before_the_last_is_left_out)
{
    Tracker t;
    (void)follow_for(t, HOUR, 60, AHEAD);
    double const r_before = t.r();
    uint64_t const next = HOUR + (60 * QUARTER_S);
    auto const tai_before = t.tai_ns(static_cast<int64_t>(next));
    EXPECT_EQ(t.pairs_left_out(), uint64_t{0});

    // A reading 20 minutes back, against a system clock that says something else entirely.
    auto const stray = t.observe(next - (HOUR / 3), 5, USABLE);
    EXPECT_FALSE(stray.has_value());
    EXPECT_EQ(t.pairs_left_out(), uint64_t{1});
    EXPECT_TRUE(t.r() == r_before);
    EXPECT_EQ(t.tai_ns(static_cast<int64_t>(next)), tai_before);

    auto const after = t.observe(next, (next + AHEAD) - (60 * 12'500ULL), USABLE);
    EXPECT_TRUE(after.has_value());
    EXPECT_TRUE(after->valid);
    EXPECT_TRUE(std::abs(t.r() - r_before) < 1e-7);
}

// A pair at the very time of the last one is not after it.
TEST(media_rate_order, a_pair_at_the_time_of_the_last_is_left_out)
{
    Tracker t;
    (void)t.add_sample(HOUR, HOUR + AHEAD);
    (void)t.add_sample(HOUR, HOUR + AHEAD + 40);
    EXPECT_EQ(t.pairs_left_out(), uint64_t{1});
    (void)t.add_sample(HOUR + QUARTER_S, HOUR + AHEAD + QUARTER_S);
    EXPECT_EQ(t.pairs_left_out(), uint64_t{1});
}

// Stray pairs with a good one between them are each alone: the run never completes and the
// filters keep what they have.
TEST(media_rate_order, stray_pairs_apart_do_not_make_a_run)
{
    Tracker t;
    (void)follow_for(t, HOUR, 60, AHEAD);
    for (uint64_t i = 60; i < 70; ++i) {
        uint64_t const gptp = HOUR + (i * QUARTER_S);
        EXPECT_FALSE(t.observe(gptp - HOUR, 7, USABLE).has_value());
        auto const good = t.observe(gptp, (gptp + AHEAD) - (i * 12'500ULL), USABLE);
        EXPECT_TRUE(good.has_value() && good->valid);  // never started over
    }
    EXPECT_EQ(t.pairs_left_out(), uint64_t{10});
    EXPECT_TRUE(t.r() > 1.00004);
}

// gPTP time went back and nobody said so: the pairs of the new timeline are left out until
// there is a run of them, and on the last of the run the filters start over on it, r held.
TEST(media_rate_order, a_run_of_pairs_before_the_last_is_a_new_timeline)
{
    Tracker t;
    (void)follow_for(t, 100 * HOUR, 60, AHEAD);
    double const r_before = t.r();
    EXPECT_TRUE(r_before > 1.00004);

    uint64_t const back = 2 * HOUR;  // the new grandmaster's time: 98 hours earlier
    for (uint32_t i = 0; i + 1 < MediaClockRateTracker::NEW_TIMELINE_PAIRS; ++i) {
        uint64_t const gptp = back + (i * QUARTER_S);
        EXPECT_FALSE(t.observe(gptp, gptp + AHEAD, USABLE).has_value());
        EXPECT_TRUE(t.r() == r_before);
    }
    uint64_t const last = back + ((MediaClockRateTracker::NEW_TIMELINE_PAIRS - 1) * QUARTER_S);
    auto const first = t.observe(last, last + AHEAD, USABLE);
    EXPECT_TRUE(first.has_value());
    EXPECT_FALSE(first->valid);  // one pair of the new timeline is no estimate yet
    EXPECT_TRUE(t.r() == r_before);
    EXPECT_EQ(t.pairs_left_out(), uint64_t{MediaClockRateTracker::NEW_TIMELINE_PAIRS});
    // The mapping is the new timeline's at once.
    EXPECT_EQ(t.tai_ns(static_cast<int64_t>(last)), static_cast<int64_t>(last + AHEAD) + 37'000'000'000LL);

    // And the new timeline is followed: the switch is now 50 ppm slow.
    ptpclient::RatioEstimate est{};
    for (uint64_t i = 1; i < 60; ++i) {
        uint64_t const gptp = last + (i * QUARTER_S);
        est = t.add_sample(gptp, gptp + AHEAD + (i * 12'500ULL));
    }
    EXPECT_TRUE(est.valid);
    EXPECT_TRUE(t.r() < 0.99996);
    EXPECT_EQ(t.pairs_left_out(), uint64_t{MediaClockRateTracker::NEW_TIMELINE_PAIRS});
}

// The rate limit is measured from the last pair read, fed or left out. A time before that is
// due, and after a pair is left out the next read is a quarter second after it.
TEST(media_rate_order, the_next_read_is_a_quarter_second_after_a_pair_left_out)
{
    Tracker t;
    (void)follow_for(t, 100 * HOUR, 4, AHEAD);
    uint64_t const back = 2 * HOUR;
    EXPECT_TRUE(t.should_sample(back));
    (void)t.observe(back, back + AHEAD, USABLE);
    EXPECT_EQ(t.pairs_left_out(), uint64_t{1});
    EXPECT_FALSE(t.should_sample(back + (QUARTER_S - 1)));
    EXPECT_TRUE(t.should_sample(back + QUARTER_S));
}

// configure() begins the count again, and a restart ends a run.
TEST(media_rate_order, configure_clears_the_count_and_a_restart_ends_a_run)
{
    Tracker t;
    (void)follow_for(t, 100 * HOUR, 4, AHEAD);
    (void)t.add_sample(HOUR, HOUR + AHEAD);
    (void)t.add_sample(HOUR + QUARTER_S, HOUR + AHEAD);
    EXPECT_EQ(t.pairs_left_out(), uint64_t{2});
    t.restart();  // an announced timeline: the next pair is its first, whatever its time
    EXPECT_TRUE(t.observe(HOUR + (2 * QUARTER_S), HOUR + AHEAD, USABLE).has_value());
    EXPECT_EQ(t.pairs_left_out(), uint64_t{2});
    t.configure(ptpclient::KalmanRatioTracker::Config{});
    EXPECT_EQ(t.pairs_left_out(), uint64_t{0});
}

// A pair whose two times are too far apart for their difference to be held is left out and
// counted, and is no part of a run.
TEST(media_rate_order, a_pair_whose_times_cannot_be_subtracted_is_left_out)
{
    MediaClockRateTracker t;
    (void)t.add_sample(gptp_time(HOUR), utc_time(HOUR + AHEAD));
    auto const far = t.observe(MediaClockRateTracker::GptpTime::min(), MediaClockRateTracker::UtcTime::max(), USABLE);
    EXPECT_FALSE(far.has_value());
    EXPECT_EQ(t.pairs_left_out(), uint64_t{1});
    for (uint32_t i = 0; i < MediaClockRateTracker::NEW_TIMELINE_PAIRS; ++i) {
        EXPECT_FALSE(t.observe(MediaClockRateTracker::GptpTime::min(), MediaClockRateTracker::UtcTime::max(), USABLE).has_value());
    }
    // Still the first timeline: the pair after HOUR is its second, and its mapping stands.
    (void)t.add_sample(gptp_time(HOUR + QUARTER_S), utc_time(HOUR + AHEAD + QUARTER_S));
    EXPECT_TRUE(t.has_tai_sample());
    EXPECT_EQ(t.pairs_left_out(), uint64_t{1} + MediaClockRateTracker::NEW_TIMELINE_PAIRS);
}

// A gPTP time further after the last pair than can be held is no more right than one before it.
TEST(media_rate_order, a_pair_further_after_the_last_than_can_be_held_is_left_out)
{
    MediaClockRateTracker t;
    auto const first = MediaClockRateTracker::GptpTime::min() + std::chrono::seconds{1};
    (void)t.add_sample(first, UtcClock::from_ns(0) + (first.time_since_epoch() / 2));
    // The rate limit takes such a time as due, and the pair read then is left out.
    EXPECT_TRUE(t.should_sample(MediaClockRateTracker::GptpTime::max()));
    auto const far = t.observe(MediaClockRateTracker::GptpTime::max(), UtcClock::from_ns(0), USABLE);
    EXPECT_FALSE(far.has_value());
    EXPECT_EQ(t.pairs_left_out(), uint64_t{1});
}

//
// The gPTP to TAI mapping with its worst-case error
//

namespace {

using statusbar::realtime::TaiClock;

/// What an error may grow by over @p apart_ns at 15 ppm and three of the deviations @p t's filter
/// gives its own rate, rounded up to a whole part in 10^9.
auto grown(MediaClockRateTracker const& t, int64_t const apart_ns) -> int64_t
{
    auto const rate = static_cast<uint32_t>(std::ceil(15'000 + (3.0 * t.tai_snapshot().freq_uncertainty_ppb)));
    return statusbar::realtime::accumulated_drift(statusbar::realtime::Nanoseconds{apart_ns}, rate).count();
}

/// @p verdict with the system clock's reading known to 1.5 ms, drifting no faster than 15 ppm, on timeline 4.
constexpr auto read_well(SystemClockVerdict verdict) -> SystemClockVerdict
{
    verdict.reading = {.accuracy = std::chrono::microseconds{1500}, .drift_bound_ppb = 15'000, .epoch = 4};
    return verdict;
}

}  // namespace

// Nothing before the first pair; then the time tai_ns() gives, with the error told with the pair.
TEST(media_rate_tai, tai_is_the_counted_time_with_the_error_told_with_the_pair)
{
    Tracker t;
    EXPECT_FALSE(t.tai(gptp_time(HOUR)).has_value());
    for (uint64_t i = 0; i < 40; ++i) {
        uint64_t const gptp = HOUR + (i * QUARTER_S);
        (void)t.observe(gptp, (gptp + AHEAD) - (i * 12'500ULL), read_well(USABLE));
    }
    uint64_t const last = HOUR + (39 * QUARTER_S);
    auto const at_pair = t.tai(gptp_time(last));
    EXPECT_TRUE(at_pair.has_value());
    EXPECT_EQ(TaiClock::to_ns(at_pair->time), t.tai_ns(static_cast<int64_t>(last)));
    // The reading's 1.5 ms, and how far the filter's offset is from that pair's own.
    auto const read_tai = static_cast<int64_t>(((last + AHEAD) - (39 * 12'500ULL)) + 37'000'000'000ULL);
    int64_t const off_the_pair = std::llabs(TaiClock::to_ns(at_pair->time) - read_tai);
    EXPECT_EQ(at_pair->accuracy.count(), 1'500'000 + off_the_pair);
    EXPECT_TRUE((off_the_pair) < (int64_t{100'000}));
    EXPECT_EQ(at_pair->epoch, uint64_t{4});
    // Two seconds on: 30 us more for the clock's drift, and the filter's doubt of its rate.
    auto const later = t.tai(gptp_time(last + (8 * QUARTER_S)));
    EXPECT_EQ(TaiClock::to_ns(later->time), t.tai_ns(static_cast<int64_t>(last + (8 * QUARTER_S))));
    EXPECT_EQ(later->accuracy.count(), at_pair->accuracy.count() + grown(t, 2'000'000'000));
    EXPECT_TRUE(grown(t, 2'000'000'000) >= 30'000);
}

// While the system clock is outside the limit no pair is fed: the error goes on growing from the
// last pair that was, whatever the readings not fed say of themselves.
TEST(media_rate_tai, the_error_grows_from_the_last_pair_fed_while_none_is)
{
    Tracker t;
    for (uint64_t i = 0; i < 40; ++i) {
        uint64_t const gptp = HOUR + (i * QUARTER_S);
        (void)t.observe(gptp, gptp + AHEAD, read_well(USABLE));
    }
    uint64_t const last = HOUR + (39 * QUARTER_S);
    int64_t const at_pair = t.tai(gptp_time(last))->accuracy.count();
    EXPECT_TRUE((at_pair) < (int64_t{1'500'000 + 1'000}));
    SystemClockVerdict lost = OUTSIDE;
    lost.reading = {.accuracy = std::chrono::microseconds{1}, .drift_bound_ppb = 0, .epoch = 4};
    for (uint64_t i = 40; i < 440; ++i) {
        uint64_t const gptp = HOUR + (i * QUARTER_S);
        EXPECT_FALSE(t.observe(gptp, gptp + AHEAD, lost).has_value());
    }
    // 100 s after the last pair fed: 1.5 ms more.
    auto const now = t.tai(gptp_time(last + (400 * QUARTER_S)));
    EXPECT_EQ(now->accuracy.count(), at_pair + grown(t, 100'000'000'000));
    EXPECT_TRUE(grown(t, 100'000'000'000) >= 1'500'000);
}

// A caller that says nothing of its readings gets the time and no claim, by either form.
TEST(media_rate_tai, a_pair_with_no_word_on_its_quality_claims_no_accuracy)
{
    MediaClockRateTracker counts;
    (void)counts.observe(HOUR, HOUR + AHEAD, USABLE);
    auto const from_counts = counts.tai(gptp_time(HOUR));
    EXPECT_TRUE(from_counts.has_value());
    EXPECT_FALSE(from_counts->is_bounded());

    MediaClockRateTracker points;
    (void)points.add_sample(gptp_time(HOUR), utc_time(HOUR + AHEAD));
    EXPECT_FALSE(points.tai(gptp_time(HOUR))->is_bounded());
    (void)points.add_sample(gptp_time(HOUR + QUARTER_S), utc_time(HOUR + AHEAD + QUARTER_S), read_well(USABLE).reading);
    EXPECT_TRUE(points.tai(gptp_time(HOUR + QUARTER_S))->within(std::chrono::milliseconds{2}));
}

// What the reactor thread evaluates from the published snapshot is what the media thread gets
// from the tracker, and a restart leaves nothing until the next pair.
TEST(media_rate_tai, the_snapshot_gives_what_the_tracker_gives)
{
    Tracker t;
    for (uint64_t i = 0; i < 40; ++i) {
        uint64_t const gptp = HOUR + (i * QUARTER_S);
        (void)t.observe(gptp, (gptp + AHEAD) + (i * 9'000ULL), read_well(USABLE));
    }
    auto const at = gptp_time(HOUR + (41 * QUARTER_S));
    auto const snapshot = t.tai_snapshot();
    EXPECT_TRUE(ptpclient::tai(snapshot, at) == t.tai(at));
    EXPECT_TRUE(snapshot.tai_usable);
    EXPECT_TRUE(snapshot.pair.is_bounded());
    t.restart();
    EXPECT_FALSE(t.tai(at).has_value());
    EXPECT_FALSE(ptpclient::tai(t.tai_snapshot(), at).has_value());
}

// The verdict made for a reading carries the entity's two answers as given, and the clock's
// error at the instant read, its drift bound and its timeline.
TEST(media_rate_tai, a_verdict_carries_the_quality_of_the_reading_it_is_on)
{
    using statusbar::realtime::MonotonicRawClock;
    statusbar::realtime::ClockQuality const clock{
        .synced_at = MonotonicRawClock::from_ns(50'000'000'000),
        .bound_at_sync = statusbar::realtime::Nanoseconds{600'000},
        .epoch = 9,
        .drift_bound_ppb = 20'000,
        .time_source = statusbar::realtime::TimeSource::ntp};
    auto const verdict = SystemClockVerdict::of(USABLE.follow, true, clock, MonotonicRawClock::from_ns(51'000'000'000));
    EXPECT_TRUE(verdict.follow.usable == USABLE.follow.usable);
    EXPECT_TRUE(verdict.tai_usable);
    EXPECT_EQ(verdict.reading.accuracy.count(), int64_t{600'000 + 20'000});
    EXPECT_EQ(verdict.reading.drift_bound_ppb, clock.drift_bound_ppb);
    EXPECT_EQ(verdict.reading.epoch, uint64_t{9});
    // The two answers are each the caller's own: following is no vouching, nor the other way round.
    EXPECT_FALSE(SystemClockVerdict::of(USABLE.follow, false, clock, MonotonicRawClock::from_ns(51'000'000'000)).tai_usable);
    auto const vouched = SystemClockVerdict::of(OUTSIDE.follow, true, clock, MonotonicRawClock::from_ns(51'000'000'000));
    EXPECT_TRUE(vouched.tai_usable && (vouched.follow.usable == OUTSIDE.follow.usable));
    EXPECT_TRUE(USABLE.follow.usable != OUTSIDE.follow.usable);
    EXPECT_FALSE(SystemClockVerdict::of(OUTSIDE.follow, false, {}, MonotonicRawClock::from_ns(0)).reading.is_bounded());
}

//
// The forms that take counts of nanoseconds: what a caller that holds counts is given
//

namespace {

/// What a tracker shows after a run of pairs.
struct Shown
{
    double r;
    int64_t tai_ns;
    uint64_t left_out;
    bool sample_due;
    bool log_due;
    uint64_t fed;
    auto operator==(Shown const&) const -> bool = default;
};

/// One run for both forms: a start, a stray pair, the system clock leaving its limit, a step of
/// it, and gPTP time going back without a word.
struct Step
{
    uint64_t gptp_ns;
    uint64_t utc_ns;
    SystemClockVerdict verdict;
};

auto the_run() -> std::vector<Step>
{
    std::vector<Step> run;
    for (uint64_t i = 0; i < 40; ++i) {
        run.push_back({(100 * HOUR) + (i * QUARTER_S), ((100 * HOUR) + AHEAD + (i * QUARTER_S)) - (i * 12'500ULL), USABLE});
    }
    run.push_back({50 * HOUR, 5, USABLE});
    run.push_back({(100 * HOUR) + (40 * QUARTER_S), (100 * HOUR) + AHEAD + (40 * QUARTER_S), OUTSIDE});
    run.push_back({(100 * HOUR) + (41 * QUARTER_S), (100 * HOUR) + (2 * AHEAD), STEPPED});
    for (uint64_t i = 0; i < 20; ++i) {
        run.push_back({(2 * HOUR) + (i * QUARTER_S), (2 * HOUR) + AHEAD + (i * QUARTER_S) + (i * 9'000ULL), USABLE});
    }
    return run;
}

auto shown(MediaClockRateTracker const& t, uint64_t const fed, uint64_t const at_ns) -> Shown
{
    return {
        .r = t.r(),
        .tai_ns = t.tai_ns(static_cast<int64_t>(at_ns)),
        .left_out = t.pairs_left_out(),
        .sample_due = t.should_sample(gptp_time(at_ns)),
        .log_due = t.should_log(gptp_time(at_ns)),
        .fed = fed};
}

}  // namespace

// Step for step, a tracker handed counts shows what one handed the time points shows.
TEST(media_rate_counts, a_tracker_handed_counts_does_what_one_handed_time_points_does)
{
    MediaClockRateTracker counts;
    MediaClockRateTracker points;
    uint64_t fed_counts = 0;
    uint64_t fed_points = 0;
    for (auto const& step : the_run()) {
        EXPECT_EQ(counts.should_sample(step.gptp_ns), points.should_sample(gptp_time(step.gptp_ns)));
        EXPECT_EQ(counts.should_log(step.gptp_ns), points.should_log(gptp_time(step.gptp_ns)));
        fed_counts += counts.observe(step.gptp_ns, step.utc_ns, step.verdict).has_value() ? 1U : 0U;
        fed_points += points.observe(gptp_time(step.gptp_ns), utc_time(step.utc_ns), step.verdict).has_value() ? 1U : 0U;
        counts.mark_logged(step.gptp_ns);
        points.mark_logged(gptp_time(step.gptp_ns));
        uint64_t const next = step.gptp_ns + (QUARTER_S / 2);
        EXPECT_TRUE(shown(counts, fed_counts, next) == shown(points, fed_points, next));
    }
    EXPECT_TRUE(fed_points > 50);
    EXPECT_TRUE(points.pairs_left_out() >= 3);
    EXPECT_TRUE(points.r() != 1.0);
}

// add_sample() with counts is add_sample() with the time points, estimate for estimate.
TEST(media_rate_counts, add_sample_with_counts_gives_the_same_estimates)
{
    MediaClockRateTracker counts;
    MediaClockRateTracker points;
    for (auto const& step : the_run()) {
        auto const a = counts.add_sample(step.gptp_ns, step.utc_ns);
        auto const b = points.add_sample(gptp_time(step.gptp_ns), utc_time(step.utc_ns));
        EXPECT_TRUE((a.valid == b.valid) && (a.r == b.r) && (a.offset_ns == b.offset_ns));
    }
    EXPECT_TRUE(counts.r() == points.r());
    EXPECT_EQ(counts.pairs_left_out(), points.pairs_left_out());
}

//
// LinkWatch: the media timer's clock link as the entity is told it
//

namespace {

using statusbar::realtime::ClockQuality;
using statusbar::realtime::MonotonicRawClock;
using statusbar::realtime::Nanoseconds;

/// A link last fitted at RAW @p synced_s seconds, good to 800 ns then and
/// drifting no faster than 15.5 ppm.
constexpr auto link_of(uint64_t epoch, int64_t synced_s) -> ClockQuality
{
    return {
        .synced_at = MonotonicRawClock::from_ns(synced_s * 1'000'000'000),
        .bound_at_sync = Nanoseconds{800},
        .epoch = epoch,
        .drift_bound_ppb = 15'500,
        .time_source = statusbar::realtime::TimeSource::ptp};
}

}  // namespace

TEST(media_rate_link, an_entity_told_of_no_link_accounts_for_none)
{
    LinkWatch link;
    EXPECT_EQ(link.accuracy(MonotonicRawClock::from_ns(5'000'000'000)).count(), int64_t{0});
    EXPECT_FALSE(link.take_timeline_change());
}

TEST(media_rate_link, the_error_of_the_link_grows_from_its_last_fit)
{
    LinkWatch link;
    link.tell(link_of(3, 10));
    EXPECT_EQ(link.accuracy(MonotonicRawClock::from_ns(10'000'000'000)).count(), int64_t{800});
    // Two seconds without a fit: 31 us more.
    EXPECT_EQ(link.accuracy(MonotonicRawClock::from_ns(12'000'000'000)).count(), int64_t{800 + 31'000});
    // The first link told is not a change of timeline, whatever its epoch.
    EXPECT_FALSE(link.take_timeline_change());

    // A link that claims no bound leaves none: added to anything it is unbounded.
    link.tell(ClockQuality{.epoch = 3});
    EXPECT_TRUE(link.accuracy(MonotonicRawClock::from_ns(12'000'000'000)) == statusbar::realtime::UNBOUNDED_ACCURACY);
    auto const utc = link_of(0, 10).widened_by(link.accuracy(MonotonicRawClock::from_ns(12'000'000'000)));
    EXPECT_FALSE(utc.is_bounded());
}

TEST(media_rate_link, a_new_timeline_of_the_link_is_told_once)
{
    LinkWatch link;
    link.tell(link_of(3, 10));
    link.tell(link_of(3, 11));
    EXPECT_FALSE(link.take_timeline_change());

    // The PHC was stepped: epoch 4, nothing known of it, then fitted again.
    // Told every wake and asked a few times a second, the change is not lost.
    link.tell(ClockQuality{.epoch = 4});
    link.tell(link_of(4, 12));
    link.tell(link_of(4, 13));
    EXPECT_TRUE(link.take_timeline_change());
    EXPECT_FALSE(link.take_timeline_change());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_media_rate_test)
