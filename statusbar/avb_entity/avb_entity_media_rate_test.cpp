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

using statusbar::avb_entity::LinkWatch;
using statusbar::avb_entity::MediaClockRateTracker;
namespace ptpclient = statusbar::ptpclient;

namespace {
constexpr uint64_t QUARTER_S = 250'000'000ULL;
constexpr uint64_t FIVE_S = 5'000'000'000ULL;

using statusbar::avb_entity::SystemClockVerdict;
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
    MediaClockRateTracker t;
    EXPECT_TRUE(t.r() == 1.0);
    EXPECT_FALSE(t.has_tai_sample());
}

TEST(media_rate, should_sample_rate_limits_to_quarter_second)
{
    MediaClockRateTracker t;
    EXPECT_TRUE(t.should_sample(1000));  // nothing sampled yet
    (void)t.add_sample(1000, 900);
    EXPECT_FALSE(t.should_sample(1000 + (QUARTER_S - 1)));  // < 0.25 s since last
    EXPECT_TRUE(t.should_sample(1000 + QUARTER_S));         // >= 0.25 s
}

TEST(media_rate, should_log_rate_limits_to_five_seconds)
{
    MediaClockRateTracker t;
    EXPECT_TRUE(t.should_log(7000));  // never logged yet
    t.mark_logged(7000);
    EXPECT_FALSE(t.should_log(7000 + (FIVE_S - 1)));
    EXPECT_TRUE(t.should_log(7000 + FIVE_S));
}

TEST(media_rate, tai_available_after_a_sample)
{
    MediaClockRateTracker t;
    EXPECT_FALSE(t.has_tai_sample());
    (void)t.add_sample(1'000'000'000, 1'000'000'000);
    (void)t.add_sample(1'000'000'000 + QUARTER_S, 1'000'000'000 + QUARTER_S);
    EXPECT_TRUE(t.has_tai_sample());
}

TEST(media_rate, tracks_positive_switch_vs_gps_rate)
{
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
    EXPECT_FALSE(t.tai_usable());  // nothing judged yet
    auto const est = t.observe(1'000'000'000, 1'000'000'000, USABLE);
    EXPECT_TRUE(est.has_value());
    EXPECT_TRUE(t.tai_usable());
    EXPECT_TRUE(t.has_tai_sample());
    EXPECT_TRUE(t.tai_snapshot().tai_usable);
}

TEST(media_rate, outside_the_limit_the_ratio_holds_and_the_snapshot_says_so)
{
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
    (void)t.observe(1000, 900, OUTSIDE);
    EXPECT_FALSE(t.should_sample(1000 + (QUARTER_S - 1)));
    EXPECT_TRUE(t.should_sample(1000 + QUARTER_S));
}

TEST(media_rate, a_media_clock_pinned_to_gptp_judges_the_system_clock_without_following_it)
{
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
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
auto follow_for(MediaClockRateTracker& t, uint64_t const from_ns, uint64_t const pairs, uint64_t const ahead_ns)
    -> ptpclient::RatioEstimate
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
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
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
    MediaClockRateTracker t;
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
