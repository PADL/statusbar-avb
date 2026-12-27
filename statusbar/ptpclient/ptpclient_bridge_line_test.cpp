// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/ptpclient/ptpclient.hpp"
#include "statusbar/ptpclient/ptpclient_bridge_test_support.hpp"
#include "statusbar/ptpclient/ptpclient_setup.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_clock_line.hpp"
#include "statusbar/realtime/realtime_monotonic_line.hpp"
#include "statusbar/realtime/realtime_monotonic_raw_line.hpp"
#include "statusbar/realtime/realtime_scaled_rate.hpp"
#include "statusbar/realtime/realtime_timer_schedule.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>

using namespace statusbar::ptpclient;
using namespace statusbar::ptpclient::test_support;
using statusbar::realtime::BoundedTime;
using statusbar::realtime::ClockQuality;
using statusbar::realtime::LineClock;
using statusbar::realtime::MonotonicLine;
using statusbar::realtime::rate_ppb;
using statusbar::realtime::RateOffset;

//
// How these tests tell the time
//
// As in ptpclient_bridge_test.cpp: the bridge is told every reading
// (begin_told_sampling / observe), the times are made up and nothing waits.
//

namespace {

/// How far the line and the old conversion are apart at @p raw_ns; the
/// most an int64_t holds when the line cannot answer.
auto apart_ns(PtpTimeBridge const& bridge, int64_t const raw_ns) -> int64_t
{
    std::optional<Nanoseconds> const at = bridge.phc_line().load().other_ns(raw(raw_ns));
    return at ? std::abs(at->count() - bridge.from_raw_ns(raw_ns)) : std::numeric_limits<int64_t>::max();
}

/// How far the line is from @p phc_ns at @p raw_ns; the most an int64_t
/// holds when the line cannot answer.
auto off_phc_ns(PtpTimeBridge const& bridge, int64_t const raw_ns, int64_t const phc_ns) -> int64_t
{
    std::optional<Nanoseconds> const at = bridge.phc_line().load().other_ns(raw(raw_ns));
    return at ? std::abs(at->count() - phc_ns) : std::numeric_limits<int64_t>::max();
}

/// How many steps of a RateOffset two rates are apart.
auto steps_apart(RateOffset const a, RateOffset const b) -> int64_t
{
    return std::abs(int64_t{a.scaled()} - int64_t{b.scaled()});
}

}  // namespace

//
// Tests: PtpTimeBridge::phc_line(), the PHC as a published line
//

TEST(ptp_bridge_phc_line, before_any_fit_both_lines_are_identity_and_claim_nothing)
{
    PtpTimeBridge bridge;

    EXPECT_TRUE(bridge.phc_line().load() == PtpTimeBridge::Line{});
    EXPECT_FALSE(bridge.phc_line().load().quality.is_bounded());
    EXPECT_TRUE(bridge.monotonic_line().load() == MonotonicLine{});
}

TEST(ptp_bridge_phc_line, at_a_whole_ppm_it_is_anchored_at_the_newest_sample_and_reads_as_the_old_forms_do)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc{.ppm = 37};
    feed(bridge, state, phc, 64);

    PtpTimeBridge::Line const line = bridge.phc_line().load();
    EXPECT_TRUE(line.raw_anchor == raw(phc.last_sample_raw_ns()));
    EXPECT_TRUE(std::abs(GptpClock0::to_ns(line.other_anchor) - bridge.from_raw_ns(phc.last_sample_raw_ns())) <= 1);
    EXPECT_TRUE(steps_apart(line.rate, rate_ppb(37'000).value_or(RateOffset{})) <= 1);
    // At the anchor, at the next reading, a window back and a second on.
    std::array<int64_t, 4> const instants{
        phc.last_sample_raw_ns(), phc.raw_ns, phc.raw_ns - 64'000'000, phc.raw_ns + 1'000'000'000};
    for (int64_t const at : instants) {
        EXPECT_TRUE(apart_ns(bridge, at) <= 1);
    }
}

TEST(ptp_bridge_phc_line, it_carries_the_fitted_rate_where_the_old_forms_round_it_to_a_ppm)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    // A PHC 37.5 ppm fast of RAW: 37 ppm, and a nanosecond more in each
    // 2 ms. Half a part per million from a whole one is the most the old
    // conversions' rounding leaves out.
    ToldPhc phc{.ppm = 37};
    for (int i = 0; i < 64; ++i) {
        (void)bridge.observe(state, phc.next());
        phc.phc_ns += 1;
    }

    EXPECT_TRUE(steps_apart(bridge.phc_line().load().rate, rate_ppb(37'500).value_or(RateOffset{})) <= 2);
    // The next reading's instant through the line is the PHC's to a
    // nanosecond. The old conversions, through the middle of the 62 ms
    // window at a whole ppm, miss it by half a ppm of about 33 ms.
    EXPECT_TRUE(off_phc_ns(bridge, phc.raw_ns, phc.phc_ns) <= 1);
    EXPECT_TRUE(std::abs(bridge.from_raw_ns(phc.raw_ns) - phc.phc_ns) >= 12);
    // Each bound is measured against its own line: the line's is tighter
    // by what the rounding costs at the window's ends.
    EXPECT_TRUE((bridge.phc_line().load().quality.bound_at_sync + Nanoseconds{10}) <= bridge.quality().bound_at_sync);
}

// The fixed error is a setting: one that 64 bits do not hold together with what was measured
// leaves the bridge and its line with no bound, which no accuracy limit takes.
TEST(ptp_bridge_phc_line, a_fixed_error_that_cannot_be_added_to_what_was_measured_leaves_no_bound)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params().with_fixed_error_ns(std::numeric_limits<int64_t>::max()));
    ToldPhc phc{.ppm = 37};
    feed(bridge, state, phc, 64);
    EXPECT_TRUE(bridge.quality().bound_at_sync == statusbar::realtime::UNBOUNDED_ACCURACY);
    EXPECT_TRUE(bridge.phc_line().load().quality.bound_at_sync == statusbar::realtime::UNBOUNDED_ACCURACY);
}

TEST(ptp_bridge_phc_line, its_quality_is_the_bridges_measured_against_the_line)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params().with_fixed_error_ns(150));
    ToldPhc phc{.ppm = 37};
    feed(bridge, state, phc, 64);

    ClockQuality const of_line = bridge.phc_line().load().quality;
    ClockQuality const of_bridge = bridge.quality();
    EXPECT_TRUE(of_line.is_bounded());
    EXPECT_TRUE(of_line.synced_at == of_bridge.synced_at);
    EXPECT_EQ(of_line.epoch, of_bridge.epoch);
    // The bridge's drift bound carries 500 ppb for the old conversions'
    // rounding of the rate; the line's carries 1 for its own.
    EXPECT_EQ(of_line.drift_bound_ppb + 500, of_bridge.drift_bound_ppb + 1);
    EXPECT_TRUE(of_line.time_source == of_bridge.time_source);
    // The two lines round apart by a nanosecond at most, and so do their
    // misses; the hardware's own error is in both.
    EXPECT_TRUE(abs_ns(of_line.bound_at_sync - of_bridge.bound_at_sync) <= 1);
    EXPECT_TRUE(of_line.bound_at_sync >= Nanoseconds{150});
}

TEST(ptp_bridge_phc_line, a_line_clock_reads_the_phc_through_it_with_the_bound_and_the_epoch)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);

    LineClock<GptpClock0> const clock{bridge.phc_line()};
    BoundedTime<GptpClock0> const now = clock.from_raw(raw(phc.raw_ns));
    EXPECT_TRUE(abs_ns(now.time - ptp(phc.phc_ns)) <= 1);
    EXPECT_EQ(now.epoch, bridge.epoch());
    EXPECT_TRUE(now.accuracy < statusbar::realtime::UNBOUNDED_ACCURACY);
    EXPECT_TRUE(abs_ns(clock.to_raw(now.time).time - raw(phc.raw_ns)) <= 1);
}

TEST(ptp_bridge_phc_line, a_step_publishes_the_new_epoch_with_no_bound_at_once)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);
    uint64_t const before = bridge.phc_line().load().quality.epoch;

    // The PHC is stepped a second ahead between two readings.
    phc.phc_ns += 1'000'000'000;
    feed(bridge, state, phc, 1);
    EXPECT_EQ(bridge.phc_line().load().quality.epoch, before + 1);
    EXPECT_FALSE(bridge.phc_line().load().quality.is_bounded());

    // Fitted afresh on the new timeline, and bounded on it.
    feed(bridge, state, phc, 8);
    EXPECT_TRUE(bridge.phc_line().load().quality.is_bounded());
    EXPECT_EQ(bridge.phc_line().load().quality.epoch, before + 1);
    EXPECT_TRUE(apart_ns(bridge, phc.raw_ns) <= 1);
}

TEST(ptp_bridge_phc_line, a_reset_asked_from_outside_is_published_at_the_next_reading)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);

    // The health goes at once. The line has one writer, the sampler, so it
    // stands on the old epoch until the sampler's next pass.
    bridge.reset_epoch();
    EXPECT_FALSE(bridge.is_healthy());
    EXPECT_EQ(bridge.phc_line().load().quality.epoch + 1, bridge.epoch());

    feed(bridge, state, phc, 1);
    EXPECT_EQ(bridge.phc_line().load().quality.epoch, bridge.epoch());
    EXPECT_FALSE(bridge.phc_line().load().quality.is_bounded());
}

TEST(ptp_bridge_phc_line, a_rate_past_what_the_line_holds_claims_nothing)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.max_rate_ppm = 2'000.0;
    auto state = bridge.begin_told_sampling(params);
    // A PHC slewed 1500 ppm against RAW: inside the window this bridge is
    // told to allow, past the 976 ppm a RateOffset holds.
    ToldPhc phc{.ppm = 1'500};
    feed(bridge, state, phc, 64);

    EXPECT_TRUE(bridge.quality().is_bounded());
    EXPECT_FALSE(bridge.phc_line().load().quality.is_bounded());
    EXPECT_EQ(bridge.phc_line().load().rate.scaled(), RateOffset::MAX_SCALED);
}

// A gPTP context of domain 0 offers its bridge's line as a timer's clock;
// the line is on GptpClock0, so another domain's context does not.
template <int DomainId>
concept OffersLineClock = requires(GptpContext<DomainId> const& context) {
    { context.line_clock() } -> statusbar::realtime::TimerClockType;
};
static_assert(OffersLineClock<0>);
static_assert(!OffersLineClock<1>);

//
// Tests: PtpTimeBridge::monotonic_line(), the line the sleeps go by
//

TEST(ptp_bridge_monotonic_line, it_follows_the_readings_as_the_retiring_line_does)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc{.ppm = 30, .mono_ppm = -200};
    feed(bridge, state, phc, 64);

    MonotonicLine const line = bridge.monotonic_line().load();
    std::optional<Nanoseconds> const at = line.other_ns(raw(phc.raw_ns));
    EXPECT_TRUE(line.quality.is_bounded());
    EXPECT_TRUE(at.has_value() && (std::abs(at->count() - phc.mono_ns) <= 2));
    EXPECT_TRUE(at.has_value() && (std::abs(at->count() - bridge.raw_line().to_monotonic_ns(phc.raw_ns)) <= 2));
}

TEST(ptp_bridge_monotonic_line, the_sleep_goes_by_it)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    // CLOCK_MONOTONIC 15 % fast of RAW: past what the line the sleeps go by
    // takes (11 %), inside what the retiring line takes (20 %). Only the
    // retiring line follows it. The other keeps what the first reading
    // gave it: rate one, CLOCK_MONOTONIC 7 s ahead of RAW.
    ToldPhc phc{.mono_ppm = 150'000};
    feed(bridge, state, phc, 64);
    EXPECT_TRUE(bridge.monotonic_line().load().rate == statusbar::realtime::WideRateOffset{});
    EXPECT_TRUE(std::abs(bridge.raw_line().consume().rate - 1.15) < 1e-6);

    auto const plan = bridge.prepare_sleep(ptp(phc.phc_ns + 10'000'000LL));
    EXPECT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->raw_deadline == raw(phc.raw_ns + 10'000'000LL));
    EXPECT_TRUE(plan->mono_deadline == mono(phc.raw_ns + 10'000'000LL + 7'000'000'000LL));
    EXPECT_TRUE(plan->mono_deadline != bridge.raw_line().to_monotonic(plan->raw_deadline));
    EXPECT_EQ(plan->mono_per_raw_slope, 1.0);
}

//
// Tests: the retiring sampler state
//

TEST(ptp_bridge_retiring, a_sampler_state_made_with_the_old_line_alone_leaves_the_monotonic_line_standing)
{
    PtpTimeBridge bridge;
    // For the parameters and the running flag; the state used is made below.
    (void)bridge.begin_told_sampling(told_params());
    statusbar::realtime::MonotonicRawLine old_line;
    PtpTimeBridge::SamplerState state{old_line, 32};
    state.epoch = bridge.epoch();
    ToldPhc phc{.mono_ppm = -200};
    feed(bridge, state, phc, 64);

    EXPECT_TRUE(bridge.is_healthy());
    EXPECT_TRUE(bridge.monotonic_line().load() == MonotonicLine{});
    EXPECT_TRUE(std::abs(old_line.to_monotonic_ns(phc.raw_ns) - phc.mono_ns) <= 2);
}

TEST_MAIN(statusbar_ptpclient, ptpclient_bridge_line_test)
