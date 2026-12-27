// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/gptp/gptp_time_bridge.hpp"

#include "statusbar/gptp/gptp_slave_session_config.hpp"
#include "statusbar/gptp/gptp_time_bridge_test_support.hpp"
#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>

using namespace statusbar;
using statusbar::gptp::GptpTimeBridge;
using namespace statusbar::gptp::test_support;

namespace {

constexpr int64_t SYNC_INTERVAL_NS = 125'000'000;  // 8 Syncs a second
constexpr int64_t MASTER_EPOCH_NS = 1'700'000'000'000'000'000;
constexpr int64_t APP_EPOCH_NS = 50'000'000'000;

/// The app clock of a machine whose crystal runs @p app_ppm fast of master: the
/// app instant at which master reads @p master_ns.
auto app_at(int64_t master_ns, double app_ppm) -> int64_t
{
    double const elapsed = static_cast<double>(master_ns - MASTER_EPOCH_NS);
    return APP_EPOCH_NS + static_cast<int64_t>(elapsed * (1.0 + app_ppm * 1e-6));
}

/// Feed @p count Sync pairings at the gPTP rate to @p bridge; the app stamp is
/// the true arrival plus @p jitter_ns(i), the user-space read's lateness. Returns
/// the master time of the last anchor.
template <typename Jitter>
auto run_syncs(GptpTimeBridge& bridge, int count, double app_ppm, Jitter jitter_ns) -> int64_t
{
    int64_t master = MASTER_EPOCH_NS;
    for (int i = 0; i < count; ++i) {
        master += SYNC_INTERVAL_NS;
        anchor(bridge, app_at(master, app_ppm) + jitter_ns(i), master);
    }
    return master;
}

auto abs_ns(int64_t v) -> int64_t
{
    return v < 0 ? -v : v;
}

}  // namespace

// The rated conversion between anchors extrapolates with the master rate against
// the bridge's own app clock. An app clock 30 ppm fast of master used to be
// converted with the servo's master/PHC ratio of 1.0: at the next Sync that is a
// 3.75 us sawtooth every anchor. With the rate fitted over the anchors the
// conversion one Sync interval past the last anchor is within a few ns.
TEST(gptp_time_bridge, rated_conversion_follows_the_app_clock_rate_not_the_servo_ratio)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = 30.0;
    int64_t const last_master = run_syncs(bridge, 20 * 8, app_ppm, [](int) { return int64_t{0}; });

    int64_t const next_master = last_master + SYNC_INTERVAL_NS;
    int64_t const true_app = app_at(next_master, app_ppm);
    int64_t const error_from = from_gptp_rated_ns(bridge, next_master) - true_app;
    int64_t const error_to = to_gptp_rated_ns(bridge, true_app) - next_master;
    EXPECT_TRUE(abs_ns(error_from) <= 10);
    EXPECT_TRUE(abs_ns(error_to) <= 10);
    // The unrated conversion is the one that still sawtooths, by ppm x interval.
    int64_t const unrated = from_gptp_ns(bridge, next_master) - true_app;
    EXPECT_TRUE(abs_ns(unrated) > 3'000);
    // 30 ppm is 30'000'000 ppt.
    EXPECT_TRUE(abs_ns(bridge.rate_offset_ppt() - (-30'000'000)) < 100'000);
}

// The app stamp is a user-space read, late by a scheduling delay that varies by
// tens of us. Fitted over one Sync interval that would be hundreds of ppm of
// rate noise; over the anchor window it stays within a few ppm.
TEST(gptp_time_bridge, app_stamp_jitter_does_not_reach_the_rate)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = 30.0;
    // Deterministic lateness in [0, 40) us.
    auto jitter = [](int i) { return static_cast<int64_t>((static_cast<uint64_t>(i) * 2654435761ULL) % 40'000); };
    (void)run_syncs(bridge, 20 * 8, app_ppm, jitter);

    int64_t const ppm_error = abs_ns(bridge.rate_offset_ppt() - (-30'000'000)) / 1'000'000;
    EXPECT_TRUE(ppm_error <= 3);
}

// Fewer anchors than the shortest baseline: the rate stands at its last value
// (none yet, so 1.0) rather than being fitted over a noisy short interval; the
// offset still follows the latest anchor.
TEST(gptp_time_bridge, the_rate_waits_for_a_baseline)
{
    GptpTimeBridge bridge{};
    int64_t const last_master = run_syncs(bridge, 4, 30.0, [](int) { return int64_t{0}; });
    EXPECT_EQ(bridge.rate_offset_ppt(), 0);
    EXPECT_EQ(bridge.last_anchor_gptp_ns(), last_master);
    EXPECT_EQ(from_gptp_ns(bridge, last_master), app_at(last_master, 30.0));
}

// A grandmaster change steps master time. The window restarts at that anchor
// and the fitted rate is held, not blown up by the step; the offset follows the
// new master at once.
TEST(gptp_time_bridge, a_master_step_restarts_the_window_and_holds_the_rate)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = 30.0;
    int64_t const last_master = run_syncs(bridge, 20 * 8, app_ppm, [](int) { return int64_t{0}; });
    int64_t const rate_before = bridge.rate_offset_ppt();

    constexpr int64_t step_ns = 2'000'000'000;  // the new grandmaster is 2 s ahead
    int64_t const stepped_master = last_master + SYNC_INTERVAL_NS + step_ns;
    int64_t const app_now = app_at(last_master + SYNC_INTERVAL_NS, app_ppm);
    anchor(bridge, app_now, stepped_master);

    EXPECT_EQ(bridge.rate_offset_ppt(), rate_before);
    EXPECT_EQ(from_gptp_ns(bridge, stepped_master), app_now);
}

//
// Quality: how well the line is known, and coasting when Syncs stop
//

namespace {

using statusbar::realtime::MonotonicRawClock;
using statusbar::realtime::Nanoseconds;

/// Deterministic user-space lateness of the app stamp, in [0, 40) us.
auto stamp_jitter(int i) -> int64_t
{
    return static_cast<int64_t>((static_cast<uint64_t>(i) * 2654435761ULL) % 40'000);
}

}  // namespace

TEST(gptp_time_bridge_quality, no_bound_is_claimed_before_the_rate_is_fitted)
{
    GptpTimeBridge bridge{};
    EXPECT_FALSE(bridge.quality().is_bounded());
    // Half a second of Syncs: an offset, but no baseline for a rate yet.
    (void)run_syncs(bridge, 4, 30.0, [](int) { return int64_t{0}; });
    EXPECT_FALSE(bridge.quality().is_bounded());
    EXPECT_TRUE(bridge.quality().time_source == realtime::TimeSource::ptp);
}

TEST(gptp_time_bridge_quality, the_bound_is_the_furthest_an_anchor_landed_from_the_line)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = 30.0;
    int64_t const last_master = run_syncs(bridge, 20 * 8, app_ppm, stamp_jitter);

    auto const quality = bridge.quality();
    EXPECT_TRUE(quality.is_bounded());
    // Anchored on the app (RAW) instant of the last Sync.
    EXPECT_EQ(MonotonicRawClock::to_ns(quality.synced_at), bridge.last_anchor_app_ns());
    // Stamps up to 40 us late: the line misses an anchor by no more than
    // that, and by a good part of it.
    EXPECT_TRUE(quality.bound_at_sync > Nanoseconds{10'000});
    EXPECT_TRUE(quality.bound_at_sync <= Nanoseconds{45'000});
    EXPECT_EQ(quality.epoch, uint64_t{0});
    // And it does bound the truth: the line one Sync on is within it.
    int64_t const next_master = last_master + SYNC_INTERVAL_NS;
    int64_t const error = to_gptp_rated_ns(bridge, app_at(next_master, app_ppm)) - next_master;
    EXPECT_TRUE(abs_ns(error) <= quality.uncertainty(MonotonicRawClock::from_ns(app_at(next_master, app_ppm))).count());
}

TEST(gptp_time_bridge_quality, when_syncs_stop_the_line_coasts_and_the_uncertainty_grows)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = 30.0;
    int64_t const last_master = run_syncs(bridge, 20 * 8, app_ppm, [](int) { return int64_t{0}; });
    auto const at_loss = bridge.quality();
    EXPECT_TRUE(at_loss.is_bounded());
    EXPECT_EQ(at_loss.drift_bound_ppb, realtime::DEFAULT_HOLDOVER_DRIFT_PPB);

    // The master is gone. Nothing is told to the bridge; it is only asked.
    // Three missed Syncs later, and thirty seconds later:
    auto const raw_after = [&](int64_t master_elapsed_ns) {
        return MonotonicRawClock::from_ns(app_at(last_master + master_elapsed_ns, app_ppm));
    };
    int64_t const after_three = at_loss.uncertainty(raw_after(3 * SYNC_INTERVAL_NS)).count();
    int64_t const after_thirty_s = at_loss.uncertainty(raw_after(30'000'000'000)).count();
    EXPECT_TRUE(bridge.quality() == at_loss);
    // 15 ppm for 375 ms is 5.6 us; for 30 s, 450 us.
    EXPECT_TRUE((after_three >= 5'600) && (after_three <= (5'700 + at_loss.bound_at_sync.count())));
    EXPECT_TRUE((after_thirty_s >= 450'000) && (after_thirty_s <= (451'000 + at_loss.bound_at_sync.count())));

    // The line itself still converts, with the rate and offset it had: a
    // crystal that really held its 30 ppm is converted to within a few ns
    // thirty seconds on, far inside the bound.
    int64_t const master_later = last_master + 30'000'000'000;
    EXPECT_TRUE(abs_ns(to_gptp_rated_ns(bridge, app_at(master_later, app_ppm)) - master_later) <= 50);

    // An application that tolerates 100 us rides out the three Syncs and
    // six seconds more; one that tolerates a millisecond, the half minute.
    EXPECT_TRUE(at_loss.within(std::chrono::microseconds{100}, raw_after(6'000'000'000)));
    EXPECT_FALSE(at_loss.within(std::chrono::microseconds{100}, raw_after(30'000'000'000)));
    EXPECT_TRUE(at_loss.within(std::chrono::milliseconds{1}, raw_after(30'000'000'000)));
}

TEST(gptp_time_bridge_quality, the_hardwares_own_error_is_added_to_both_bounds)
{
    auto const no_jitter = [](int) { return int64_t{0}; };
    GptpTimeBridge plain{};
    (void)run_syncs(plain, 20 * 8, 30.0, no_jitter);

    GptpTimeBridge told{};
    told.fixed_error_ns = 80;  // PHY asymmetry and timestamp granularity of this port
    (void)run_syncs(told, 20 * 8, 30.0, no_jitter);

    EXPECT_EQ((told.quality().bound_at_sync - plain.quality().bound_at_sync).count(), int64_t{80});
    EXPECT_EQ((told.offset_quality().bound_at_sync - plain.offset_quality().bound_at_sync).count(), int64_t{80});
    EXPECT_EQ(told.quality().drift_bound_ppb, plain.quality().drift_bound_ppb);

    // A negative figure is no figure.
    GptpTimeBridge negative{};
    negative.fixed_error_ns = -80;
    (void)run_syncs(negative, 20 * 8, 30.0, no_jitter);
    EXPECT_TRUE(negative.quality().bound_at_sync == plain.quality().bound_at_sync);
}

// The fixed error is a setting: one that 64 bits do not hold together with a miss leaves the lines
// with no bound, which no accuracy limit takes.
TEST(gptp_time_bridge_quality, a_fixed_error_that_cannot_be_added_to_a_miss_leaves_no_bound)
{
    GptpTimeBridge bridge{};
    bridge.fixed_error_ns = std::numeric_limits<int64_t>::max();
    (void)run_syncs(bridge, 20 * 8, 30.0, [](int const i) { return int64_t{(i % 2) * 100}; });
    EXPECT_TRUE(bridge.quality().bound_at_sync == realtime::UNBOUNDED_ACCURACY);
    EXPECT_TRUE(bridge.offset_quality().bound_at_sync == realtime::UNBOUNDED_ACCURACY);
}

TEST(gptp_slave_session_config, a_fixed_error_and_a_manual_peer_delay_are_no_more_than_a_second)
{
    EXPECT_TRUE(gptp::fixed_error_in_range(0));
    EXPECT_TRUE(gptp::fixed_error_in_range(-80));  // counts as none
    EXPECT_TRUE(gptp::fixed_error_in_range(gptp::MAX_FIXED_ERROR_NS));
    EXPECT_FALSE(gptp::fixed_error_in_range(gptp::MAX_FIXED_ERROR_NS + 1));
    EXPECT_FALSE(gptp::fixed_error_in_range(std::numeric_limits<int64_t>::max()));

    EXPECT_TRUE(gptp::manual_peer_delay_in_range(-1));  // the measured delay
    EXPECT_TRUE(gptp::manual_peer_delay_in_range(500'000));
    EXPECT_TRUE(gptp::manual_peer_delay_in_range(gptp::MAX_MANUAL_PEER_DELAY_NS));
    EXPECT_FALSE(gptp::manual_peer_delay_in_range(gptp::MAX_MANUAL_PEER_DELAY_NS + 1));
    EXPECT_FALSE(gptp::manual_peer_delay_in_range(std::numeric_limits<int64_t>::max()));
}

TEST(gptp_time_bridge_quality, the_deployment_sets_the_drift_it_coasts_at)
{
    GptpTimeBridge bridge{};
    bridge.holdover_drift_ppb = 1'000;  // a good oscillator in a steady room
    (void)run_syncs(bridge, 20 * 8, 30.0, [](int) { return int64_t{0}; });
    EXPECT_EQ(bridge.quality().drift_bound_ppb, uint32_t{1'000});
}

TEST(gptp_time_bridge_quality, a_rate_seen_moving_raises_the_drift_bound)
{
    GptpTimeBridge bridge{};
    bridge.holdover_drift_ppb = 1'000;
    // Ten seconds at 30 ppm, then the crystal warms and runs at 34 ppm.
    int64_t master = MASTER_EPOCH_NS;
    int64_t app = APP_EPOCH_NS;
    for (int i = 0; i < (20 * 8); ++i) {
        master += SYNC_INTERVAL_NS;
        app += SYNC_INTERVAL_NS + (SYNC_INTERVAL_NS * (i < (10 * 8) ? 30 : 34) / 1'000'000);
        anchor(bridge, app, master);
    }
    // The fitted rate moved by a few ppm inside the window: the held rate
    // may be that far out, which is more than the configured 1 ppm.
    EXPECT_TRUE(bridge.quality().drift_bound_ppb > uint32_t{1'000});
    EXPECT_TRUE(bridge.quality().drift_bound_ppb < uint32_t{6'000});
}

TEST(gptp_time_bridge_quality, a_master_step_is_a_new_timeline)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = 30.0;
    int64_t const last_master = run_syncs(bridge, 20 * 8, app_ppm, [](int) { return int64_t{0}; });
    EXPECT_TRUE(bridge.quality().is_bounded());

    constexpr int64_t step_ns = 2'000'000'000;
    int64_t master = last_master + SYNC_INTERVAL_NS;
    anchor(bridge, app_at(master, app_ppm), master + step_ns);
    // The epoch changed, and one anchor of the new timeline proves nothing yet.
    EXPECT_EQ(bridge.quality().epoch, uint64_t{1});
    EXPECT_FALSE(bridge.quality().is_bounded());
    EXPECT_EQ(bridge.offset_quality().epoch, uint64_t{1});
    EXPECT_FALSE(bridge.offset_quality().is_bounded());

    // Nor does the next one: the rate the line holds was fitted to the old
    // timeline. A bound waits for a rate fitted to this one, a second of
    // Syncs from the step.
    for (int i = 0; i < 7; ++i) {
        master += SYNC_INTERVAL_NS;
        anchor(bridge, app_at(master, app_ppm), master + step_ns);
        EXPECT_FALSE(bridge.quality().is_bounded());
    }
    master += SYNC_INTERVAL_NS;
    anchor(bridge, app_at(master, app_ppm), master + step_ns);
    EXPECT_TRUE(bridge.quality().is_bounded());
    EXPECT_TRUE(bridge.offset_quality().is_bounded());
    EXPECT_EQ(bridge.quality().epoch, uint64_t{1});
    EXPECT_TRUE(bridge.quality().bound_at_sync <= Nanoseconds{50});
}

TEST(gptp_time_bridge_quality, the_owner_can_declare_a_new_timeline)
{
    GptpTimeBridge bridge{};
    int64_t master = run_syncs(bridge, 20 * 8, 30.0, [](int) { return int64_t{0}; });
    int64_t const rate_before = bridge.rate_offset_ppt();

    bridge.time_source = realtime::TimeSource::gnss;  // the new grandmaster is a GPS receiver
    bridge.restart_timeline();
    EXPECT_EQ(bridge.quality().epoch, uint64_t{1});
    EXPECT_FALSE(bridge.quality().is_bounded());
    EXPECT_TRUE(bridge.quality().time_source == realtime::TimeSource::gnss);
    EXPECT_EQ(bridge.rate_offset_ppt(), rate_before);

    // Two Syncs of the new grandmaster are not enough: the rate held is
    // the old grandmaster's.
    for (int i = 0; i < 2; ++i) {
        master += SYNC_INTERVAL_NS;
        anchor(bridge, app_at(master, 30.0), master);
    }
    EXPECT_FALSE(bridge.quality().is_bounded());
    // A second of them is: the rate has been fitted again.
    for (int i = 0; i < 7; ++i) {
        master += SYNC_INTERVAL_NS;
        anchor(bridge, app_at(master, 30.0), master);
    }
    EXPECT_TRUE(bridge.quality().is_bounded());
    EXPECT_TRUE(bridge.quality().time_source == realtime::TimeSource::gnss);
}

TEST(gptp_time_bridge_quality, a_new_grandmaster_at_another_rate_is_not_vouched_for_with_the_old_rate)
{
    GptpTimeBridge bridge{};
    // Twenty seconds behind a grandmaster the app clock runs 30 ppm fast of.
    int64_t master = run_syncs(bridge, 20 * 8, 30.0, [](int) { return int64_t{0}; });
    int64_t app = app_at(master, 30.0);
    bridge.restart_timeline();

    // The new one runs 50 ppm the other way. Its Syncs stop after half a
    // second: no rate was fitted to it, so nothing is claimed about it.
    for (int i = 0; i < 4; ++i) {
        master += SYNC_INTERVAL_NS;
        app += SYNC_INTERVAL_NS - (SYNC_INTERVAL_NS * 50 / 1'000'000);
        anchor(bridge, app, master);
    }
    EXPECT_FALSE(bridge.quality().is_bounded());
    EXPECT_FALSE(bridge.offset_quality().is_bounded());
}

//
// The offset-only line: to_gptp() and from_gptp()
//

TEST(gptp_time_bridge_quality, the_offset_only_line_is_known_to_the_rate_offset_over_a_sync_interval)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = 30.0;
    (void)run_syncs(bridge, 20 * 8, app_ppm, [](int) { return int64_t{0}; });

    auto const rated = bridge.quality();
    auto const offset_only = bridge.offset_quality();
    EXPECT_TRUE(offset_only.is_bounded());
    EXPECT_TRUE(offset_only.synced_at == rated.synced_at);
    EXPECT_EQ(offset_only.epoch, rated.epoch);
    // The rated line lands on each anchor. The offset alone is 30 ppm of a
    // Sync interval out by the time the next anchor comes: 3.75 us.
    EXPECT_TRUE(rated.bound_at_sync <= Nanoseconds{50});
    EXPECT_TRUE(offset_only.bound_at_sync >= Nanoseconds{3'700});
    EXPECT_TRUE(offset_only.bound_at_sync <= Nanoseconds{3'800});
    // And it drifts at the whole rate offset on top of the holdover figure.
    EXPECT_TRUE(offset_only.drift_bound_ppb >= (realtime::DEFAULT_HOLDOVER_DRIFT_PPB + uint32_t{29'900}));
    EXPECT_TRUE(offset_only.drift_bound_ppb <= (realtime::DEFAULT_HOLDOVER_DRIFT_PPB + uint32_t{30'100}));
}

TEST(gptp_time_bridge_quality, when_syncs_stop_the_offset_only_bound_covers_what_that_line_really_does)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = 40.0;
    int64_t const last_master = run_syncs(bridge, 20 * 8, app_ppm, [](int) { return int64_t{0}; });
    auto const rated = bridge.quality();
    auto const offset_only = bridge.offset_quality();

    // Five seconds without a Sync. The crystal holds its 40 ppm, so the
    // rated line is still right, and the offset alone is 200 us out.
    int64_t const master_later = last_master + 5'000'000'000;
    int64_t const app_later = app_at(master_later, app_ppm);
    auto const raw_later = MonotonicRawClock::from_ns(app_later);
    int64_t const offset_error = abs_ns(to_gptp_ns(bridge, app_later) - master_later);
    EXPECT_TRUE((offset_error >= 199'000) && (offset_error <= 201'000));

    // The rated line's bound says 75 us and would pass a 100 us limit. It
    // is not that line's error a user of to_gptp() has.
    EXPECT_TRUE(rated.within(std::chrono::microseconds{100}, raw_later));
    // The offset-only bound covers the real error, and fails that limit.
    EXPECT_TRUE(offset_only.uncertainty(raw_later).count() >= offset_error);
    EXPECT_FALSE(offset_only.within(std::chrono::microseconds{100}, raw_later));
    // While Syncs arrived it was well inside it.
    EXPECT_TRUE(offset_only.within(std::chrono::microseconds{100}, offset_only.synced_at + std::chrono::milliseconds{125}));
}

//
// The lines as values: gptp_line() and gptp_offset_line()
//

namespace {

using statusbar::realtime::GptpClock0;
using statusbar::realtime::RateOffset;
using Line = GptpTimeBridge::Line;

/// The master time @p line gives at RAW @p raw_ns; the most an int64_t holds
/// when it cannot answer.
auto line_at(Line const& line, int64_t const raw_ns) -> int64_t
{
    std::optional<Nanoseconds> const at = line.other_ns(MonotonicRawClock::from_ns(raw_ns));
    return at ? at->count() : std::numeric_limits<int64_t>::max();
}

/// The two qualities say the same.
auto same_quality(realtime::ClockQuality const& a, realtime::ClockQuality const& b) -> bool
{
    return (a.synced_at == b.synced_at) && (a.bound_at_sync == b.bound_at_sync) && (a.epoch == b.epoch) &&
        (a.drift_bound_ppb == b.drift_bound_ppb) && (a.time_source == b.time_source);
}

/// Clocks the bridge reads through its hooks, for update() and refresh_offset().
struct HookClocks
{
    int64_t app_ns{1'000'000'000};
    int64_t gptp_ns{5'000'000'000};
};

void hook(GptpTimeBridge& bridge, HookClocks& clocks)
{
    bridge.get_app_time_ns = [&clocks]() { return clocks.app_ns; };
    bridge.get_gptp_time_ns = [&clocks]() { return clocks.gptp_ns; };
}

}  // namespace

TEST(gptp_time_bridge_lines, before_anything_both_lines_are_the_identity_and_claim_nothing)
{
    GptpTimeBridge const bridge{};
    for (Line const& line : {bridge.gptp_line().load(), bridge.gptp_offset_line().load()}) {
        EXPECT_EQ(line_at(line, 123'456'789), 123'456'789);
        EXPECT_FALSE(line.quality.is_bounded());
        EXPECT_EQ(line.quality.epoch, uint64_t{0});
    }
}

TEST(gptp_time_bridge_lines, each_anchor_publishes_both_lines_through_it_with_their_qualities)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = 30.0;
    int64_t const last_master = run_syncs(bridge, 20 * 8, app_ppm, [](int) { return int64_t{0}; });
    int64_t const last_app = app_at(last_master, app_ppm);

    Line const rated = bridge.gptp_line().load();
    Line const offset = bridge.gptp_offset_line().load();
    for (Line const& line : {rated, offset}) {
        EXPECT_TRUE(line.raw_anchor == MonotonicRawClock::from_ns(last_app));
        EXPECT_TRUE(line.other_anchor == GptpClock0::from_ns(last_master));
    }
    EXPECT_TRUE(rated.quality.is_bounded());
    EXPECT_TRUE(same_quality(rated.quality, bridge.quality()));
    EXPECT_TRUE(same_quality(offset.quality, bridge.offset_quality()));
    EXPECT_TRUE(offset.rate == RateOffset{});
}

TEST(gptp_time_bridge_lines, the_rated_line_reads_as_the_rated_conversions_do)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = -45.0;
    int64_t const last_master = run_syncs(bridge, 20 * 8, app_ppm, [](int) { return int64_t{0}; });
    int64_t const last_app = app_at(last_master, app_ppm);
    Line const line = bridge.gptp_line().load();
    realtime::LineClock<GptpClock0> const gptp{bridge.gptp_line()};
    for (int64_t const from_anchor : {int64_t{-500'000'000}, int64_t{0}, int64_t{62'500'000}, int64_t{500'000'000}}) {
        int64_t const raw_ns = last_app + from_anchor;
        EXPECT_TRUE(abs_ns(line_at(line, raw_ns) - to_gptp_rated_ns(bridge, raw_ns)) <= 1);
        int64_t const master_ns = last_master + from_anchor;
        int64_t const back = MonotonicRawClock::to_ns(gptp.to_raw(GptpClock0::from_ns(master_ns)).time);
        EXPECT_TRUE(abs_ns(back - from_gptp_rated_ns(bridge, master_ns)) <= 2);
    }
}

TEST(gptp_time_bridge_lines, the_offset_line_is_the_offset_only_conversion)
{
    GptpTimeBridge bridge{};
    int64_t const last_master = run_syncs(bridge, 20 * 8, 30.0, [](int) { return int64_t{0}; });
    Line const line = bridge.gptp_offset_line().load();
    for (int64_t const raw_ns : {int64_t{0}, app_at(last_master, 30.0), app_at(last_master, 30.0) + 5'000'000'000}) {
        EXPECT_EQ(line_at(line, raw_ns), to_gptp_ns(bridge, raw_ns));
    }
}

TEST(gptp_time_bridge_lines, the_rate_is_the_fitted_rate_to_a_step)
{
    // update() twice, a second apart with 30 us more master time: exactly
    // 30 ppm, 30'000'000 ppt, which is 30e6 x 2^41 / 10^12 = 65'970'697.67
    // steps of a RateOffset.
    GptpTimeBridge bridge{};
    HookClocks clocks{};
    hook(bridge, clocks);
    bridge.update();
    clocks.app_ns += 1'000'000'000;
    clocks.gptp_ns += 1'000'030'000;
    bridge.update();
    EXPECT_EQ(bridge.rate_offset_ppt(), 30'000'000);
    EXPECT_EQ(bridge.gptp_line().load().rate.scaled(), 65'970'698);
    EXPECT_EQ(line_at(bridge.gptp_line().load(), clocks.app_ns), clocks.gptp_ns);

    // And below one: -12'345'678 ppt over 1000 s is -27'148'432.6 steps.
    clocks.app_ns += 1'000'000'000'000;
    clocks.gptp_ns += 1'000'000'000'000 - 12'345'678;
    bridge.update();
    EXPECT_EQ(bridge.rate_offset_ppt(), -12'345'678);
    EXPECT_EQ(bridge.gptp_line().load().rate.scaled(), -27'148'433);
}

TEST(gptp_time_bridge_lines, a_rate_past_what_the_line_holds_is_held_at_its_edge_and_claims_nothing)
{
    // A crystal 1200 ppm slow of master: the rate is fitted and quality()
    // vouches for it, but a RateOffset holds 976 ppm.
    GptpTimeBridge bridge{};
    (void)run_syncs(bridge, 20 * 8, -1200.0, [](int) { return int64_t{0}; });
    EXPECT_TRUE(bridge.rate_offset_ppt() > 1'100'000'000);
    EXPECT_TRUE(bridge.quality().is_bounded());
    Line const line = bridge.gptp_line().load();
    EXPECT_EQ(line.rate.scaled(), RateOffset::MAX_SCALED);
    EXPECT_FALSE(line.quality.is_bounded());
    EXPECT_EQ(line.quality.epoch, bridge.quality().epoch);
    EXPECT_TRUE(bridge.gptp_offset_line().load().quality.is_bounded());  // the offset line's rate is one
}

TEST(gptp_time_bridge_lines, a_new_timeline_is_published_at_once_and_claims_nothing)
{
    GptpTimeBridge bridge{};
    (void)run_syncs(bridge, 20 * 8, 30.0, [](int) { return int64_t{0}; });
    uint64_t const before = bridge.gptp_line().load().quality.epoch;
    bridge.restart_timeline();
    for (Line const& line : {bridge.gptp_line().load(), bridge.gptp_offset_line().load()}) {
        EXPECT_EQ(line.quality.epoch, before + 1);
        EXPECT_FALSE(line.quality.is_bounded());
    }
}

TEST(gptp_time_bridge_lines, update_publishes_both_lines_through_the_reads_it_made)
{
    GptpTimeBridge bridge{};
    HookClocks clocks{};
    hook(bridge, clocks);
    bridge.update();
    for (Line const& line : {bridge.gptp_line().load(), bridge.gptp_offset_line().load()}) {
        EXPECT_TRUE(line.raw_anchor == MonotonicRawClock::from_ns(clocks.app_ns));
        EXPECT_TRUE(line.other_anchor == GptpClock0::from_ns(clocks.gptp_ns));
    }
}

TEST(gptp_time_bridge_lines, refresh_offset_moves_the_offset_line_and_leaves_the_rated_one)
{
    GptpTimeBridge bridge{};
    int64_t const last_master = run_syncs(bridge, 20 * 8, 30.0, [](int) { return int64_t{0}; });
    Line const rated_before = bridge.gptp_line().load();
    HookClocks clocks{.app_ns = app_at(last_master, 30.0) + 700'000'000, .gptp_ns = last_master + 700'000'000};
    hook(bridge, clocks);
    bridge.refresh_offset();
    Line const offset = bridge.gptp_offset_line().load();
    EXPECT_TRUE(offset.raw_anchor == MonotonicRawClock::from_ns(clocks.app_ns));
    EXPECT_TRUE(offset.other_anchor == GptpClock0::from_ns(clocks.gptp_ns));
    EXPECT_EQ(line_at(offset, clocks.app_ns + 1'000), to_gptp_ns(bridge, clocks.app_ns + 1'000));
    Line const rated = bridge.gptp_line().load();
    EXPECT_TRUE(rated.raw_anchor == rated_before.raw_anchor);
    EXPECT_TRUE(rated.other_anchor == rated_before.other_anchor);
    EXPECT_TRUE(rated.rate == rated_before.rate);
}

TEST(gptp_time_bridge_lines, a_line_clock_reads_master_time_with_its_bound)
{
    GptpTimeBridge bridge{};
    constexpr double app_ppm = 30.0;
    int64_t const last_master = run_syncs(bridge, 20 * 8, app_ppm, [](int) { return int64_t{0}; });
    realtime::LineClock<GptpClock0> const gptp{bridge.gptp_line()};
    auto const raw = MonotonicRawClock::from_ns(app_at(last_master + SYNC_INTERVAL_NS, app_ppm));
    auto const now = gptp.from_raw(raw);
    EXPECT_TRUE(abs_ns(GptpClock0::to_ns(now.time) - (last_master + SYNC_INTERVAL_NS)) <= 10);
    EXPECT_TRUE(now.accuracy == bridge.quality().uncertainty(raw));
    EXPECT_EQ(now.epoch, bridge.quality().epoch);
}

TEST_MAIN(statusbar_gptp, gptp_time_bridge_test)
