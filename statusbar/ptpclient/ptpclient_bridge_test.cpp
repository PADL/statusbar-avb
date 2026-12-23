// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/ptpclient/ptpclient.hpp"
#include "statusbar/ptpclient/ptpclient_bridge_test_support.hpp"
#include "statusbar/realtime/realtime_base.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/test/test.hpp"

#include <poll.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <system_error>
#include <vector>

using namespace statusbar::ptpclient;

//
// How these tests tell the time
//
// The bridge is told every reading (begin_told_sampling / observe): the
// times are made up, no thread runs and nothing waits. The sampler thread's
// own start and stop, the sleep on the real clocks and the PtpTimer thread
// are tried in ptpclient_bridge_functional_test.cpp.
//

using namespace statusbar::ptpclient::test_support;

//
// Tests: PtpTimeBridge - Construction and initial state
//

TEST(ptp_bridge_construct, default_state_is_not_running)
{
    PtpTimeBridge bridge;

    EXPECT_FALSE(bridge.is_running());
    EXPECT_FALSE(bridge.is_healthy());
    EXPECT_EQ(bridge.epoch(), 0U);
}

TEST(ptp_bridge_construct, initial_mapping_has_default_values)
{
    PtpTimeBridge bridge;
    auto mapping = bridge.get_mapping();

    EXPECT_TRUE(std::abs(mapping.rate - 1.0) < 1e-9);
    EXPECT_TRUE(std::abs(mapping.offset_ns) < 1e-9);
    EXPECT_EQ(mapping.epoch, 0U);
    EXPECT_FALSE(mapping.healthy);
    EXPECT_EQ(mapping.sample_count, 0);
}

//
// Tests: PtpTimeBridge - Convergence to healthy state
//

TEST(ptp_bridge_health, converges_to_healthy_with_good_data)
{
    PtpTimeBridge bridge;
    auto const params = told_params();
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc;
    feed(bridge, state, phc, 64);

    EXPECT_TRUE(bridge.is_healthy());
    auto mapping = bridge.get_mapping();
    EXPECT_TRUE(mapping.healthy);
    EXPECT_EQ(mapping.sample_count, params.window_size);
    // The readings lie on a line at rate one: the fit is that line.
    EXPECT_TRUE(std::abs(mapping.rate - 1.0) < 1e-9);
    EXPECT_EQ(mapping.offset_ns, ToldPhc::PHC_AHEAD_OF_RAW_NS);
    EXPECT_EQ(mapping.rms_residual_ns, int64_t{0});
    EXPECT_EQ(mapping.worst_bracket_ns, int64_t{400});
}

TEST(ptp_bridge_health, unhealthy_when_reader_fails)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    phc.fails = true;
    feed(bridge, state, phc, 64);

    // Not healthy, since every PHC read failed.
    EXPECT_FALSE(bridge.is_healthy());
    EXPECT_EQ(bridge.get_mapping().sample_count, 0);
}

// A read over the limit is rejected whatever made it long. Where the reading says whether its thread was taken off
// the CPU meanwhile, the reject is sorted: preempted, or a PHC read that was slow by itself.
TEST(ptp_bridge_health, a_rejected_read_is_sorted_by_what_made_it_long)
{
    PtpTimeBridge bridge;
    auto const params = told_params();
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc;
    phc.bracket_ns = params.max_bracket_ns + 2;
    phc.preemptions = 1;
    feed(bridge, state, phc, 5);
    phc.preemptions = 3;  // more than one switch is still one preempted read
    feed(bridge, state, phc, 2);
    phc.preemptions = 0;
    feed(bridge, state, phc, 4);
    phc.preemptions = std::nullopt;  // the platform keeps no count: rejected, not sorted
    feed(bridge, state, phc, 3);
    auto const t = bridge.telemetry();
    EXPECT_EQ(t.reject_count, uint64_t{14});
    EXPECT_EQ(t.long_read_count, uint64_t{14});  // told readings are not read again: each long one is given up
    EXPECT_EQ(t.long_read_preempted, uint64_t{7});
    EXPECT_EQ(t.long_read_slow, uint64_t{4});
    EXPECT_EQ(t.read_again_count, uint64_t{0});
    EXPECT_EQ(t.bracket_limit_ns, params.max_bracket_ns);

    // A read inside the limit is no reject, preempted or not.
    phc.bracket_ns = 400;
    phc.preemptions = 2;
    feed(bridge, state, phc, 8);
    EXPECT_EQ(bridge.telemetry().reject_count, uint64_t{14});
    EXPECT_EQ(bridge.telemetry().long_read_preempted, uint64_t{7});
}

// The usual way with a read something got in the way of: read again at once, and give the reading up only when
// the second try is spoiled too.
TEST(ptp_bridge_health, a_read_that_took_too_long_is_read_again_at_once_and_given_up_only_if_that_fails_too)
{
    PtpTimeBridge bridge;
    auto const params = told_params();
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc;
    int asked = 0;
    // The brackets of the tries to come, in order; a made-up reader hands them out.
    std::vector<int64_t> brackets;
    auto const take = [&] {
        phc.bracket_ns = brackets.at(static_cast<size_t>(asked));
        phc.preemptions = phc.bracket_ns > params.max_bracket_ns ? 1 : 0;
        ++asked;
        return phc.next();
    };
    int64_t const fine = 400;
    int64_t const spoiled = params.max_bracket_ns + 5'000;

    // A clean first try is the reading: nothing is read twice.
    brackets = {fine};
    EXPECT_TRUE(bridge.observe(state, bridge.reading_read_again_once(take)));
    EXPECT_EQ(asked, 1);
    EXPECT_EQ(bridge.telemetry().read_again_count, uint64_t{0});

    // A spoiled first try: read again at once, and the clean second try is used.
    asked = 0;
    brackets = {spoiled, fine};
    auto const second = bridge.reading_read_again_once(take);
    EXPECT_EQ(asked, 2);
    EXPECT_FALSE(bridge.phc_read_too_long(second));
    (void)bridge.observe(state, second);
    auto t = bridge.telemetry();
    EXPECT_EQ(t.read_again_count, uint64_t{1});
    EXPECT_EQ(t.reject_count, uint64_t{0});  // nothing given up
    EXPECT_EQ(t.long_read_count, uint64_t{1});
    EXPECT_EQ(t.long_read_preempted, uint64_t{1});
    EXPECT_EQ(t.bracket_count, uint64_t{3});  // the spoiled try is in the read times too

    // Both tries spoiled: only now is the reading given up, and there is no third try.
    asked = 0;
    brackets = {spoiled, spoiled, fine};
    (void)bridge.observe(state, bridge.reading_read_again_once(take));
    EXPECT_EQ(asked, 2);
    t = bridge.telemetry();
    EXPECT_EQ(t.read_again_count, uint64_t{2});
    EXPECT_EQ(t.reject_count, uint64_t{1});
    EXPECT_EQ(t.long_read_count, uint64_t{3});
}

// A PHC read that failed is no interfered read: it is not tried again.
TEST(ptp_bridge_health, a_failed_phc_read_is_not_read_again)
{
    PtpTimeBridge bridge;
    auto const params = told_params();
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc;
    phc.fails = true;
    phc.bracket_ns = params.max_bracket_ns + 5'000;
    int asked = 0;
    auto const reading = bridge.reading_read_again_once([&] {
        ++asked;
        return phc.next();
    });
    EXPECT_EQ(asked, 1);
    EXPECT_FALSE(bridge.phc_read_too_long(reading));
    EXPECT_FALSE(bridge.observe(state, reading));
    EXPECT_EQ(bridge.telemetry().read_again_count, uint64_t{0});
}

TEST(ptp_bridge_health, every_read_is_counted_in_the_class_of_its_bracket)
{
    static_assert(bracket_class(0) == 0);
    static_assert(bracket_class(5'000) == 0);  // a bound belongs to its own class
    static_assert(bracket_class(5'001) == 1);
    static_assert(bracket_class(30'000) == 3);
    static_assert(bracket_class(30'001) == 4);
    static_assert(bracket_class(500'000) == 6);
    static_assert(bracket_class(500'001) == 7);
    static_assert(bracket_class(INT64_MAX) == (BRACKET_CLASSES - 1));

    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    phc.bracket_ns = 400;
    feed(bridge, state, phc, 10);
    phc.bracket_ns = 12'000;
    feed(bridge, state, phc, 3);
    phc.bracket_ns = 45'000;  // over the limit: rejected, and still counted here
    feed(bridge, state, phc, 2);
    phc.bracket_ns = 2'000'000;
    feed(bridge, state, phc, 1);
    auto const t = bridge.telemetry();
    EXPECT_EQ(t.bracket_classes[0], uint64_t{10});
    EXPECT_EQ(t.bracket_classes[2], uint64_t{3});
    EXPECT_EQ(t.bracket_classes[4], uint64_t{2});
    EXPECT_EQ(t.bracket_classes[7], uint64_t{1});
    EXPECT_EQ(t.bracket_classes[1] + t.bracket_classes[3] + t.bracket_classes[5] + t.bracket_classes[6], uint64_t{0});
    EXPECT_EQ(t.bracket_count, uint64_t{16});
    EXPECT_EQ(t.reject_count, uint64_t{3});
}

TEST(ptp_bridge_health, the_report_of_the_read_times_names_the_classes_and_the_causes)
{
    EXPECT_TRUE(format_bracket_report(BridgeTelemetry{}).empty());  // no read: nothing to say

    PtpTimeBridge bridge;
    auto const params = told_params();
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc;
    feed(bridge, state, phc, 10);
    phc.bracket_ns = 45'000;
    phc.preemptions = 1;
    feed(bridge, state, phc, 2);
    phc.preemptions = 0;
    feed(bridge, state, phc, 1);
    phc.preemptions = std::nullopt;
    feed(bridge, state, phc, 4);
    auto const report = format_bracket_report(bridge.telemetry());
    EXPECT_TRUE(report.find("--- PHC read time (clock bridge sampler) ---") != std::string::npos);
    EXPECT_TRUE(report.find("Reads:           17 (") != std::string::npos);
    EXPECT_TRUE(report.find("     <= 5000 ns: 10\n") != std::string::npos);
    EXPECT_TRUE(report.find("    <= 60000 ns: 7\n") != std::string::npos);
    EXPECT_TRUE(report.find("    > 500000 ns: 0\n") != std::string::npos);
    EXPECT_TRUE(report.find("Over the 30000 ns limit: 7 reads (preempted 2, slow read 1, cause not known 4)") != std::string::npos);
    EXPECT_TRUE(report.find("Read again at once: 0; given up after that: 7") != std::string::npos);
}

TEST(ptp_bridge_health, a_read_that_took_too_long_is_not_a_sample)
{
    PtpTimeBridge bridge;
    auto const params = told_params();
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc;
    // Every read preempted for longer than the bracket limit: none is used.
    phc.bracket_ns = params.max_bracket_ns + 2;
    feed(bridge, state, phc, 64);
    EXPECT_FALSE(bridge.is_healthy());
    EXPECT_EQ(bridge.telemetry().reject_count, uint64_t{64});

    phc.bracket_ns = 400;
    feed(bridge, state, phc, 8);
    EXPECT_TRUE(bridge.is_healthy());
    EXPECT_EQ(bridge.telemetry().reject_count, uint64_t{64});
}

//
// Tests: PtpTimeBridge - Time conversion
//

TEST(ptp_bridge_convert, before_any_sample_the_lines_are_identity_and_nothing_is_vouched_for)
{
    PtpTimeBridge bridge;

    EXPECT_TRUE(bridge.to_monotonic(ptp(1'000'000'000LL)) == mono(1'000'000'000LL));
    EXPECT_TRUE(bridge.from_monotonic(mono(1'000'000'000LL)) == ptp(1'000'000'000LL));
    EXPECT_EQ(bridge.epoch(), 0U);
    EXPECT_FALSE(bridge.is_healthy());
    EXPECT_FALSE(bridge.quality().is_bounded());  // the bound a caller judges a conversion by
}

TEST(ptp_bridge_convert, conversion_after_convergence)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);
    EXPECT_TRUE(bridge.is_healthy());
    EXPECT_TRUE(bridge.quality().is_bounded());

    // The instant the next reading would start at, on all three clocks.
    EXPECT_TRUE(bridge.from_monotonic(mono(phc.mono_ns)) == ptp(phc.phc_ns));
    EXPECT_TRUE(bridge.to_monotonic(ptp(phc.phc_ns)) == mono(phc.mono_ns));
    EXPECT_EQ(bridge.from_raw_ns(phc.raw_ns), phc.phc_ns);
    EXPECT_EQ(bridge.to_raw_ns(phc.phc_ns), phc.raw_ns);

    // The same through the adapter, which is how a caller holds typed time.
    statusbar::realtime::ClockAdapter<GptpClock0, PtpTimeBridge> const adapter{bridge};
    EXPECT_TRUE(adapter.to_raw(ptp(phc.phc_ns)) == raw(phc.raw_ns));
    EXPECT_TRUE(adapter.from_raw(raw(phc.raw_ns)) == ptp(phc.phc_ns));
}

//
// Tests: PtpTimeBridge - reset_epoch()
//

TEST(ptp_bridge_epoch, reset_epoch_increments_epoch)
{
    PtpTimeBridge bridge;

    EXPECT_EQ(bridge.epoch(), 0U);

    bridge.reset_epoch();

    EXPECT_EQ(bridge.epoch(), 1U);

    bridge.reset_epoch();

    EXPECT_EQ(bridge.epoch(), 2U);
}

TEST(ptp_bridge_epoch, reset_epoch_marks_unhealthy)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);
    EXPECT_TRUE(bridge.is_healthy());

    bridge.reset_epoch();

    EXPECT_FALSE(bridge.is_healthy());
}

//
// Tests: PtpTimeBridge - quality(): how well the PHC line is known
//

static_assert(statusbar::realtime::QualifiedClockSource<PtpTimeBridge>);

TEST(ptp_bridge_quality, no_bound_is_claimed_before_the_first_healthy_fit)
{
    PtpTimeBridge bridge;
    EXPECT_FALSE(bridge.quality().is_bounded());

    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    // A PHC that cannot be read teaches nothing.
    phc.fails = true;
    feed(bridge, state, phc, 20);
    EXPECT_FALSE(bridge.quality().is_bounded());

    // Seven readings are one short of a fit; the eighth makes it.
    phc.fails = false;
    feed(bridge, state, phc, 7);
    EXPECT_FALSE(bridge.quality().is_bounded());
    EXPECT_FALSE(bridge.is_healthy());
    feed(bridge, state, phc, 1);
    EXPECT_TRUE(bridge.is_healthy());
    EXPECT_TRUE(bridge.quality().is_bounded());
}

TEST(ptp_bridge_quality, a_fit_is_bounded_by_its_worst_residual_and_half_its_longest_read)
{
    PtpTimeBridge bridge;
    auto const params = told_params();
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc{.ppm = 30};
    feed(bridge, state, phc, 64);

    // Readings that lie on a line, each taken in 400 ns: known to 200 ns.
    auto quality = bridge.quality();
    EXPECT_TRUE(quality.is_bounded());
    EXPECT_TRUE((quality.bound_at_sync >= Nanoseconds{200}) && (quality.bound_at_sync <= Nanoseconds{202}));
    // As of the newest sample, on this timeline, from a PTP clock.
    EXPECT_EQ(MonotonicRawClock::to_ns(quality.synced_at), phc.last_sample_raw_ns());
    EXPECT_EQ(quality.epoch, bridge.epoch());
    EXPECT_TRUE(quality.time_source == statusbar::realtime::TimeSource::ptp);
    // The configured drift, plus the rounding of the rate the line is published with.
    EXPECT_EQ(quality.drift_bound_ppb, params.holdover_drift_ppb + 500);

    // PHC reads that scatter 3 us either side of the line widen the bound
    // by that. The pattern (+ - - +) has no slope of its own to tilt the fit.
    constexpr int64_t SCATTER_NS[4] = {3'000, -3'000, -3'000, 3'000};
    for (int i = 0; i < 64; ++i) {
        (void)bridge.observe(state, phc.next(SCATTER_NS[i % 4]));
    }
    quality = bridge.quality();
    EXPECT_TRUE((quality.bound_at_sync >= Nanoseconds{3'200}) && (quality.bound_at_sync <= Nanoseconds{3'210}));

    // And slower reads by half their length: 2 us brackets, 800 ns more.
    phc.bracket_ns = 2'000;
    for (int i = 0; i < 64; ++i) {
        (void)bridge.observe(state, phc.next(SCATTER_NS[i % 4]));
    }
    quality = bridge.quality();
    EXPECT_TRUE((quality.bound_at_sync >= Nanoseconds{4'000}) && (quality.bound_at_sync <= Nanoseconds{4'010}));
}

TEST(ptp_bridge_quality, the_hardwares_own_error_is_added_to_every_bound)
{
    // The same readings through two bridges: one told nothing of its
    // hardware, one told that a PHC reading may be 150 ns from true for
    // reasons no fit can see.
    PtpTimeBridge plain;
    auto plain_state = plain.begin_told_sampling(told_params());
    ToldPhc plain_phc{.ppm = 30};
    feed(plain, plain_state, plain_phc, 64);

    PtpTimeBridge told;
    auto told_state = told.begin_told_sampling(told_params().with_fixed_error_ns(150));
    ToldPhc told_phc{.ppm = 30};
    feed(told, told_state, told_phc, 64);

    EXPECT_TRUE(told.quality().is_bounded());
    EXPECT_EQ((told.quality().bound_at_sync - plain.quality().bound_at_sync).count(), int64_t{150});
    // Nothing else of the quality moves.
    EXPECT_EQ(told.quality().drift_bound_ppb, plain.quality().drift_bound_ppb);

    // A negative figure is no figure.
    PtpTimeBridge negative;
    auto negative_state = negative.begin_told_sampling(told_params().with_fixed_error_ns(-150));
    ToldPhc negative_phc{.ppm = 30};
    feed(negative, negative_state, negative_phc, 64);
    EXPECT_TRUE(negative.quality().bound_at_sync == plain.quality().bound_at_sync);
}

TEST(ptp_bridge_quality, when_the_phc_cannot_be_read_the_line_coasts)
{
    PtpTimeBridge bridge;
    auto const params = told_params();
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc{.ppm = 30};
    feed(bridge, state, phc, 64);
    auto const at_loss = bridge.quality();
    EXPECT_TRUE(at_loss.is_bounded());

    // Thirty seconds in which the PHC does not answer. The sampler keeps
    // trying; nothing is fitted and nothing is withdrawn.
    phc.fails = true;
    feed(bridge, state, phc, 15'000);
    EXPECT_TRUE(bridge.quality() == at_loss);
    EXPECT_TRUE(bridge.quality().is_bounded());

    // Only the age has grown, and the uncertainty with it: 30 s at 15.5 ppm.
    auto const later = at_loss.synced_at + std::chrono::seconds{30};
    EXPECT_EQ(at_loss.uncertainty(later).count(), at_loss.bound_at_sync.count() + 465'000);
    // The line still converts with the rate and offset it had: a PHC that
    // held its rate is where the line says, far inside the bound.
    EXPECT_TRUE(std::abs(bridge.from_raw_ns(phc.raw_ns) - phc.phc_ns) <= 5);
    EXPECT_TRUE(std::abs(bridge.to_raw_ns(phc.phc_ns) - phc.raw_ns) <= 5);

    // The PHC answers again: the anchor moves on to the new readings.
    phc.fails = false;
    feed(bridge, state, phc, 4);
    EXPECT_EQ(MonotonicRawClock::to_ns(bridge.quality().synced_at), phc.last_sample_raw_ns());
    EXPECT_EQ(bridge.quality().epoch, at_loss.epoch);
}

TEST(ptp_bridge_quality, a_new_epoch_claims_nothing_until_the_fit_is_healthy_again)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);
    EXPECT_TRUE(bridge.quality().is_bounded());
    uint64_t const epoch_before = bridge.epoch();

    bridge.reset_epoch();
    EXPECT_EQ(bridge.quality().epoch, epoch_before + 1);
    EXPECT_FALSE(bridge.quality().is_bounded());

    // The window starts again: seven readings are not enough, eight are.
    feed(bridge, state, phc, 7);
    EXPECT_FALSE(bridge.quality().is_bounded());
    feed(bridge, state, phc, 1);
    EXPECT_TRUE(bridge.quality().is_bounded());
    EXPECT_EQ(bridge.quality().epoch, epoch_before + 1);
}

TEST(ptp_bridge_quality, a_step_of_the_phc_is_a_new_epoch)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);
    uint64_t const epoch_before = bridge.epoch();

    // The PHC is stepped a second ahead between two readings.
    phc.phc_ns += 1'000'000'000;
    feed(bridge, state, phc, 1);
    EXPECT_EQ(bridge.quality().epoch, epoch_before + 1);
    EXPECT_FALSE(bridge.quality().is_bounded());
    EXPECT_FALSE(bridge.is_healthy());

    // Fitted afresh on the new timeline, and bounded on it.
    feed(bridge, state, phc, 8);
    EXPECT_TRUE(bridge.quality().is_bounded());
    EXPECT_EQ(bridge.quality().epoch, epoch_before + 1);
    EXPECT_TRUE(std::abs(bridge.from_raw_ns(phc.raw_ns) - phc.phc_ns) <= 5);
}

TEST(ptp_bridge_quality, a_phc_slewed_past_the_rate_window_is_not_vouched_for)
{
    PtpTimeBridge bridge;
    auto const params = told_params();
    auto state = bridge.begin_told_sampling(params);
    // A servo slewing the PHC 300 ppm against RAW, past the 200 ppm the
    // published rate is held within.
    EXPECT_TRUE(params.max_rate_ppm < 300.0);
    ToldPhc phc{.ppm = 300};
    feed(bridge, state, phc, 64);

    // The readings lie on a clean line, so the fit is healthy and a timer
    // on the bridge keeps running. The line that is published is not that
    // line: it is held at the edge of the window and runs away from the
    // PHC at 100 ppm, microseconds across the window. No bound is claimed.
    EXPECT_TRUE(bridge.is_healthy());
    EXPECT_FALSE(bridge.quality().is_bounded());
    EXPECT_TRUE(std::abs(bridge.from_raw_ns(phc.raw_ns) - phc.phc_ns) >= 2'000);

    // The servo settles inside the window: bounded again, on the same epoch.
    uint64_t const epoch = bridge.epoch();
    phc.ppm = 150;
    feed(bridge, state, phc, 96);
    EXPECT_TRUE(bridge.quality().is_bounded());
    EXPECT_EQ(bridge.quality().epoch, epoch);
    EXPECT_TRUE(std::abs(bridge.from_raw_ns(phc.raw_ns) - phc.phc_ns) <= 5);
}

TEST(ptp_bridge_quality, the_bound_is_measured_against_the_line_the_conversions_use)
{
    // What quality() claims must cover what a conversion really does: at
    // every sample of the window the published line is within the bound.
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc{.ppm = 97};
    constexpr int64_t SCATTER_NS[4] = {700, -700, -700, 700};
    for (int i = 0; i < 64; ++i) {
        int64_t const truth = phc.phc_ns + (phc.bracket_ns / 2);
        (void)bridge.observe(state, phc.next(SCATTER_NS[i % 4]));
        if (i >= 32) {
            int64_t const converted = bridge.from_raw_ns(phc.last_sample_raw_ns());
            EXPECT_TRUE(std::abs(converted - truth) <= bridge.quality().bound_at_sync.count());
        }
    }
}

TEST(ptp_bridge_quality, a_rate_seen_moving_raises_the_drift_bound)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.holdover_drift_ppb = 1'000;  // a good oscillator in a steady room
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc{.ppm = 10};
    feed(bridge, state, phc, 96);
    EXPECT_EQ(bridge.quality().drift_bound_ppb, uint32_t{1'000 + 500});

    // The servo pulls the PHC 50 ppm: the rate the line holds was seen to
    // move by that much within a window, so it may be that far out again.
    phc.ppm = 60;
    feed(bridge, state, phc, 48);
    EXPECT_TRUE(bridge.quality().drift_bound_ppb > uint32_t{40'000});
    EXPECT_TRUE(bridge.quality().drift_bound_ppb <= uint32_t{51'000});

    // Steady again for a few windows, the configured figure stands.
    feed(bridge, state, phc, 160);
    EXPECT_EQ(bridge.quality().drift_bound_ppb, uint32_t{1'000 + 500});
}

//
// Tests: PtpTimeBridge - sleep_until_ptp
//

TEST(ptp_bridge_sleep, sleep_fails_when_not_running)
{
    PtpTimeBridge bridge;

    auto result = bridge.sleep_until_ptp(ptp(1'000'000'000LL));

    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(result.error().value(), static_cast<int>(PtpError::bridge_not_running));
}

TEST(ptp_bridge_sleep, sleep_fails_when_unhealthy)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    phc.fails = true;  // never healthy
    feed(bridge, state, phc, 16);

    // Refused in the plan, before any clock is read or anything waits.
    auto result = bridge.sleep_until_ptp(ptp(phc.phc_ns + 1'000'000LL));

    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(result.error().value(), static_cast<int>(PtpError::bridge_not_healthy));
    EXPECT_EQ(bridge.prepare_sleep(ptp(phc.phc_ns + 1'000'000LL)).error().value(), static_cast<int>(PtpError::bridge_not_healthy));
}

TEST(ptp_bridge_sleep, sleep_bails_when_the_caller_stops)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);
    EXPECT_TRUE(bridge.is_healthy());

    // A caller that has already been told to stop does not sleep at all:
    // bridge_not_running instead of a wake time, whatever the deadline.
    std::atomic<bool> const keep_going{false};
    auto result = bridge.sleep_until_ptp(ptp(phc.phc_ns + 10'000'000LL), &keep_going);

    EXPECT_FALSE(result.has_value());
    EXPECT_EQ(result.error().value(), static_cast<int>(PtpError::bridge_not_running));
}

TEST(ptp_bridge_sleep, the_plan_is_the_deadline_on_both_local_clocks)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);

    // 10 ms after the instant the next reading would start at.
    auto const plan = bridge.prepare_sleep(ptp(phc.phc_ns + 10'000'000LL));
    EXPECT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->raw_deadline == raw(phc.raw_ns + 10'000'000LL));
    EXPECT_TRUE(plan->mono_deadline == mono(phc.mono_ns + 10'000'000LL));
    EXPECT_TRUE(plan->mono_deadline == bridge.raw_line().to_monotonic(plan->raw_deadline));
    EXPECT_TRUE(std::abs(plan->mono_per_raw_slope - 1.0) < 1e-9);
    EXPECT_EQ(plan->before.epoch, bridge.epoch());
}

TEST(ptp_bridge_sleep, the_coarse_sleep_ends_a_guard_before_the_deadline)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.wake_refine_spin_ns = 50'000;
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc;
    feed(bridge, state, phc, 64);

    // CLOCK_MONOTONIC at rate one against RAW: only the wakeup guard.
    auto const plan = bridge.prepare_sleep(ptp(phc.phc_ns + 10'000'000LL));
    EXPECT_TRUE(plan.has_value());
    EXPECT_TRUE(bridge.early_wake_monotonic(*plan, raw(phc.raw_ns)) == (plan->mono_deadline - 50us));
    // Told a RAW time already past the deadline, the slew term is nothing.
    EXPECT_TRUE(bridge.early_wake_monotonic(*plan, plan->raw_deadline + 1ns) == (plan->mono_deadline - 50us));
}

TEST(ptp_bridge_sleep, a_slewed_monotonic_clock_widens_the_guard_by_what_the_sleep_could_accrue)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.wake_refine_spin_ns = 50'000;
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc{.mono_ppm = 1'000};  // CLOCK_MONOTONIC slewed 1000 ppm fast
    feed(bridge, state, phc, 64);

    auto const plan = bridge.prepare_sleep(ptp(phc.phc_ns + 10'000'000LL));
    EXPECT_TRUE(plan.has_value());
    EXPECT_TRUE(std::abs(plan->mono_per_raw_slope - 1.001) < 1e-6);
    // 10 ms of sleep at 1000 ppm could diverge by 10 us: that much earlier.
    int64_t const guard = (plan->mono_deadline - bridge.early_wake_monotonic(*plan, raw(phc.raw_ns))).count();
    EXPECT_TRUE((guard >= (50'000 + 9'950)) && (guard <= (50'000 + 10'050)));
}

TEST(ptp_bridge_sleep, the_wake_is_told_in_ptp_through_the_mapping_it_slept_under)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);
    auto const plan = bridge.prepare_sleep(ptp(phc.phc_ns + 10'000'000LL));
    EXPECT_TRUE(plan.has_value());

    // Woken 150 ns after the RAW deadline: 150 ns after the PTP one.
    auto const wake = bridge.finalize_wake(plan->raw_deadline + 150ns, plan->before);
    EXPECT_TRUE(wake.has_value());
    EXPECT_TRUE(*wake == ptp(phc.phc_ns + 10'000'000LL + 150));

    // A new epoch while it slept: the wake belongs to no timeline.
    bridge.reset_epoch();
    auto const stale = bridge.finalize_wake(plan->raw_deadline + 150ns, plan->before);
    EXPECT_FALSE(stale.has_value());
    EXPECT_EQ(stale.error().value(), static_cast<int>(PtpError::bridge_epoch_changed));
}

TEST(ptp_bridge_sleep, the_headroom_is_the_spin_window_less_how_late_the_kernel_woke_the_thread)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.wake_refine_spin_ns = 50'000;
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc;
    feed(bridge, state, phc, 64);

    auto const plan = bridge.prepare_sleep(ptp(phc.phc_ns + 10'000'000LL));
    EXPECT_TRUE(plan.has_value());
    auto const mono_wake = bridge.early_wake_monotonic(*plan, raw(phc.raw_ns));
    // CLOCK_MONOTONIC at rate one: the early wake is the window before the deadline.
    auto const on_time = plan->raw_deadline - 50us;

    EXPECT_TRUE(bridge.spin_headroom(*plan, mono_wake, on_time) == 50us);          // woken on time: all of it
    EXPECT_TRUE(bridge.spin_headroom(*plan, mono_wake, on_time + 20us) == 30us);   // 20 us late
    EXPECT_TRUE(bridge.spin_headroom(*plan, mono_wake, on_time + 50us) == 0us);    // at the deadline
    EXPECT_TRUE(bridge.spin_headroom(*plan, mono_wake, on_time + 80us) == -30us);  // overran it
}

TEST(ptp_bridge_sleep, the_slew_term_of_the_early_wake_is_not_counted_as_headroom)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.wake_refine_spin_ns = 50'000;
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc{.mono_ppm = 1'000};  // CLOCK_MONOTONIC slewed 1000 ppm fast
    feed(bridge, state, phc, 64);

    auto const plan = bridge.prepare_sleep(ptp(phc.phc_ns + 10'000'000LL));
    EXPECT_TRUE(plan.has_value());
    // The early wake is about 60 us ahead: the window and 10 us for the slew.
    auto const mono_wake = bridge.early_wake_monotonic(*plan, raw(phc.raw_ns));
    auto const raw_at_wake = bridge.raw_line().from_monotonic(mono_wake);

    // Woken on time, the thread has the window, not the window and the slew term.
    EXPECT_TRUE(abs_ns(bridge.spin_headroom(*plan, mono_wake, raw_at_wake) - 50us) <= 100);
    EXPECT_TRUE(abs_ns(bridge.spin_headroom(*plan, mono_wake, raw_at_wake + 20us) - 30us) <= 100);
}

TEST(ptp_bridge_sleep, the_plan_carries_the_configured_spin_window)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.wake_refine_spin_ns = 50'000;
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc;
    feed(bridge, state, phc, 64);

    auto const plan = bridge.prepare_sleep(ptp(phc.phc_ns + 10'000'000LL));
    EXPECT_TRUE(plan.has_value());
    EXPECT_TRUE(plan->spin_window == 50us);
}

TEST(ptp_bridge_sleep, a_spin_window_is_no_longer_than_its_caller_allows_and_never_negative)
{
    EXPECT_TRUE(PtpTimeBridge::spin_window_within(50us, Nanoseconds::max()) == 50us);
    EXPECT_TRUE(PtpTimeBridge::spin_window_within(50us, 25us) == 25us);
    EXPECT_TRUE(PtpTimeBridge::spin_window_within(15us, 25us) == 15us);
    EXPECT_TRUE(PtpTimeBridge::spin_window_within(50us, 0us) == 0us);
    EXPECT_TRUE(PtpTimeBridge::spin_window_within(50us, -1us) == 0us);
    EXPECT_TRUE(PtpTimeBridge::spin_window_within(-5us, 25us) == 0us);
}

TEST(ptp_bridge_sleep, a_shorter_spin_window_moves_the_early_wake_and_the_headroom_with_it)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.wake_refine_spin_ns = 50'000;
    auto state = bridge.begin_told_sampling(params);
    ToldPhc phc;
    feed(bridge, state, phc, 64);

    auto plan = bridge.prepare_sleep(ptp(phc.phc_ns + 10'000'000LL));
    EXPECT_TRUE(plan.has_value());
    plan->spin_window = PtpTimeBridge::spin_window_within(plan->spin_window, 25us);

    auto const mono_wake = bridge.early_wake_monotonic(*plan, raw(phc.raw_ns));
    EXPECT_TRUE(mono_wake == (plan->mono_deadline - 25us));
    auto const on_time = plan->raw_deadline - 25us;
    EXPECT_TRUE(bridge.spin_headroom(*plan, mono_wake, on_time) == 25us);
    EXPECT_TRUE(bridge.spin_headroom(*plan, mono_wake, on_time + 10us) == 15us);
    EXPECT_TRUE(bridge.spin_headroom(*plan, mono_wake, on_time + 40us) == -15us);
}

TEST(ptp_timer, a_timer_spins_for_no_more_than_half_its_period)
{
    EXPECT_TRUE(longest_timer_spin(50us) == 25us);
    EXPECT_TRUE(longest_timer_spin(125us) == 62'500ns);
    // The 50 us window is left whole from a period of 100 us up, and halved at 50 us.
    EXPECT_TRUE(PtpTimeBridge::spin_window_within(50us, longest_timer_spin(125us)) == 50us);
    EXPECT_TRUE(PtpTimeBridge::spin_window_within(50us, longest_timer_spin(100us)) == 50us);
    EXPECT_TRUE(PtpTimeBridge::spin_window_within(50us, longest_timer_spin(50us)) == 25us);
}

//
// Main test runner
//

//
// Tests: PtpTimeBridge - the reference clock is CLOCK_MONOTONIC_RAW
//

static_assert(statusbar::realtime::ClockSource<PtpTimeBridge>);
static_assert(
    statusbar::realtime::ClockAdapterType<statusbar::realtime::ClockAdapter<statusbar::realtime::GptpClock0, PtpTimeBridge>>);

TEST(ptp_bridge_raw, the_raw_conversions_are_the_primary_line_and_the_mono_line_starts_as_identity)
{
    PtpTimeBridge bridge;

    EXPECT_EQ(bridge.to_raw_ns(1'000'000'000LL), 1'000'000'000LL);
    EXPECT_EQ(bridge.from_raw_ns(1'000'000'000LL), 1'000'000'000LL);
    EXPECT_TRUE(bridge.to_monotonic(ptp(1'000'000'000LL)) == mono(1'000'000'000LL));
    EXPECT_TRUE(bridge.from_monotonic(mono(1'000'000'000LL)) == ptp(1'000'000'000LL));
    EXPECT_EQ(bridge.raw_line().consume().rate, 1.0);
    EXPECT_EQ(bridge.raw_line().consume().offset_ns, 0);
    EXPECT_FALSE(bridge.is_healthy());
    EXPECT_EQ(bridge.from_raw_ns(5), 5);
}

TEST(ptp_bridge_raw, after_sampling_each_conversion_names_the_clock_it_returns)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc{.ppm = 30, .mono_ppm = -200};  // three clocks at three rates
    feed(bridge, state, phc, 64);
    EXPECT_TRUE(bridge.is_healthy());

    // The same instant on each clock: to_raw_ns gives the RAW one,
    // to_monotonic the CLOCK_MONOTONIC one, through the line the sampler keeps.
    EXPECT_TRUE(std::abs(bridge.to_raw_ns(phc.phc_ns) - phc.raw_ns) <= 2);
    EXPECT_TRUE(abs_ns(bridge.to_monotonic(ptp(phc.phc_ns)) - mono(phc.mono_ns)) <= 2);
    EXPECT_TRUE(std::abs(bridge.raw_line().to_monotonic_ns(phc.raw_ns) - phc.mono_ns) <= 2);

    // Both pairs round-trip, and the two pairs compose the same way.
    EXPECT_TRUE(std::abs(bridge.from_raw_ns(bridge.to_raw_ns(phc.phc_ns)) - phc.phc_ns) <= 2);
    EXPECT_TRUE(abs_ns(bridge.from_monotonic(bridge.to_monotonic(ptp(phc.phc_ns))) - ptp(phc.phc_ns)) <= 2);
    EXPECT_TRUE(bridge.to_monotonic(ptp(phc.phc_ns)) == bridge.raw_line().to_monotonic(raw(bridge.to_raw_ns(phc.phc_ns))));
}

//
// Tests: the yields of the spin before a wake
//

namespace {

/// The turns of a spin of @p spin_ns at which spin_to() gives the CPU up, one
/// turn every @p step_ns from its start, @p interval_ns the least time between
/// two yields. Made-up times: nothing reads a clock or waits.
auto spin_yields(int64_t const spin_ns, int64_t const step_ns, int64_t const interval_ns) -> std::vector<int64_t>
{
    std::vector<int64_t> yields;
    int64_t last_yield = 0;
    for (int64_t now = 0; now < spin_ns; now += step_ns) {
        if (spin_yields_now(
                std::chrono::nanoseconds{now - last_yield},
                std::chrono::nanoseconds{spin_ns - now},
                std::chrono::nanoseconds{interval_ns})) {
            yields.push_back(now);
            last_yield = now;
        }
    }
    return yields;
}

}  // namespace

// The default 50 us spin window leaves about 45 us after the kernel wake. The
// default interval gives that one yield, at the first turn past 20 us; the
// next would fall in the last 10 us.
TEST(ptp_bridge_spin, the_default_interval_yields_once_in_a_45_us_spin_about_20_us_in)
{
    auto const yields = spin_yields(45'000, 100, BridgeSamplingParams{}.spin_yield_interval_ns);
    EXPECT_EQ(yields.size(), size_t{1});
    EXPECT_EQ(yields.at(0), int64_t{20'100});
}

TEST(ptp_bridge_spin, an_interval_of_zero_never_yields)
{
    EXPECT_TRUE(spin_yields(45'000, 100, 0).empty());
    EXPECT_TRUE(spin_yields(1'000'000, 100, 0).empty());
    EXPECT_FALSE(spin_yields_now(1s, 1s, 0ns));
}

TEST(ptp_bridge_spin, no_yield_in_the_last_10_us_before_the_deadline)
{
    auto const yields = spin_yields(45'000, 100, 1'000);  // an interval that yields every 1 us
    EXPECT_EQ(yields.size(), size_t{31});                 // every 1.1 us to 34.1 us, 10.9 us before the end
    EXPECT_TRUE(std::ranges::all_of(yields, [](int64_t const at) { return (45'000 - at) > 10'000; }));
    EXPECT_FALSE(spin_yields_now(30us, 10us, 20us));
    EXPECT_TRUE(spin_yields_now(30us, 10'001ns, 20us));
}

//
// Step reports - BridgeSamplingParams::step_report_ns
//

namespace {

/// The steps the bridge has queued, in order.
auto steps_of_bridge(PtpTimeBridge& bridge) -> std::vector<PtpTimeBridge::PhcStep>
{
    std::vector<PtpTimeBridge::PhcStep> steps;
    bridge.for_each_step([&steps](PtpTimeBridge::PhcStep const& step) { steps.push_back(step); });
    return steps;
}

constexpr int64_t REPORT_NS = 20'000;

}  // namespace

// ptp4l stepping the PHC by 50 us (which the fit only slews), 500 us and 1 s (which reset its epoch), either way: each
// is queued once, confirmed by the next sample, its size within the PHC's rate over a sample and its instant the PHC's
// time at the first sample on the stepped timescale; step_fd() is readable while one is queued
TEST(ptp_bridge_steps, each_step_of_the_phc_is_reported_with_its_size_and_instant)
{
    for (int64_t const step : {int64_t{50'000}, int64_t{-500'000}, int64_t{1'000'000'017}}) {
        PtpTimeBridge bridge;
        auto state = bridge.begin_told_sampling(told_params().with_step_report_ns(REPORT_NS));
        ToldPhc phc;
        phc.ppm = 20;
        feed(bridge, state, phc, 64);
        EXPECT_TRUE(steps_of_bridge(bridge).empty());
        phc.phc_ns += step;
        int64_t const at = phc.reading_now(0).phc.value_or(0);
        feed(bridge, state, phc, 64);
        EXPECT_TRUE(bridge.step_fd() >= 0);
        pollfd ready{.fd = bridge.step_fd(), .events = POLLIN, .revents = 0};
        EXPECT_EQ(::poll(&ready, 1, 0), 1);
        auto const steps = steps_of_bridge(bridge);
        EXPECT_EQ(steps.size(), size_t{1});
        EXPECT_TRUE((!steps.empty()) && (std::abs(steps[0].step_ns - step) < 100));
        EXPECT_TRUE((!steps.empty()) && (steps[0].at_ns == at));
        EXPECT_TRUE(steps_of_bridge(bridge).empty());
        EXPECT_EQ(::poll(&ready, 1, 0), 0);  // read, the steps leave step_fd() quiet
    }
}

// A grandmaster lost and regained (a step and its reverse 10 ms apart) is two steps with their own instants, never one
// summed; one bad read and the PHC's rate are no step
TEST(ptp_bridge_steps, a_flap_is_two_steps_and_a_bad_read_is_none)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params().with_step_report_ns(REPORT_NS));
    ToldPhc phc;
    phc.ppm = -40;
    feed(bridge, state, phc, 64);
    (void)bridge.observe(state, phc.next(REPORT_NS * 3));  // one read far off
    feed(bridge, state, phc, 40);                          // out of the fit's window again
    EXPECT_TRUE(steps_of_bridge(bridge).empty());
    phc.phc_ns += 400'000'000;
    feed(bridge, state, phc, 5);
    phc.phc_ns -= 400'000'000;
    int64_t const back_at = phc.reading_now(0).phc.value_or(0);
    feed(bridge, state, phc, 5);
    auto const steps = steps_of_bridge(bridge);
    EXPECT_EQ(steps.size(), size_t{2});
    EXPECT_TRUE((steps.size() == 2) && (std::abs(steps[0].step_ns - 400'000'000) < 100));
    EXPECT_TRUE((steps.size() == 2) && (std::abs(steps[1].step_ns + 400'000'000) < 100) && (steps[1].at_ns == back_at));
}

// Reads with brackets over a quarter of the report threshold, the PHC caught anywhere in them, place no step; nor does
// a gap of 10 s without a reading over which the PHC's rate moved 2 ppm (the sample after it is a new base)
TEST(ptp_bridge_steps, loose_reads_and_a_long_gap_are_no_step)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params().with_step_report_ns(REPORT_NS));
    ToldPhc phc;
    feed(bridge, state, phc, 64);
    phc.bracket_ns = REPORT_NS;
    for (int i = 0; i < 64; ++i) {
        (void)bridge.observe(state, phc.next(((i % 3) - 1) * (REPORT_NS / 2)));
    }
    phc.bracket_ns = 400;
    feed(bridge, state, phc, 64);
    EXPECT_TRUE(steps_of_bridge(bridge).empty());
    phc.raw_ns += 10'000'000'000;
    phc.phc_ns += 10'000'000'000 + 20'000;  // 2 ppm over the gap
    feed(bridge, state, phc, 64);
    EXPECT_TRUE(steps_of_bridge(bridge).empty());
}

// A step the line would slew over its window moves the published time at once: its report begins a new epoch, and the
// line refitted on the stepped samples gives the PHC's time, at its rate
TEST(ptp_bridge_steps, the_published_time_moves_with_a_reported_step)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params().with_step_report_ns(REPORT_NS));
    ToldPhc phc;
    phc.ppm = 25;
    feed(bridge, state, phc, 64);
    uint64_t const epoch = bridge.epoch();
    phc.phc_ns += 50'000;
    feed(bridge, state, phc, 2);
    EXPECT_EQ(steps_of_bridge(bridge).size(), size_t{1});
    EXPECT_TRUE(bridge.epoch() > epoch);
    feed(bridge, state, phc, 10);  // the healthy minimum on the stepped samples alone
    int64_t const raw = phc.last_sample_raw_ns();
    int64_t const truth =
        phc.phc_ns - ToldPhc::SAMPLE_INTERVAL_NS - ((ToldPhc::SAMPLE_INTERVAL_NS * phc.ppm) / 1'000'000) + (phc.bracket_ns / 2);
    EXPECT_TRUE(std::abs(bridge.from_raw_ns(raw) - truth) < 200);
    int64_t const later = bridge.from_raw_ns(raw + 1'000'000'000) - bridge.from_raw_ns(raw);
    EXPECT_TRUE(std::abs(later - 1'000'025'000) < 2'000);  // 25 ppm, undistorted
}

// A consumer woken by a step reads the line in the step's epoch with no bound. The second of a step and its reverse
// 10 ms apart is confirmed while the window, cleared at the first, is too short for a fit: only the report itself can
// tell the line.
TEST(ptp_bridge_steps, a_step_reported_is_on_the_line_when_it_is_read)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params().with_step_report_ns(REPORT_NS));
    ToldPhc phc;
    phc.ppm = 20;
    feed(bridge, state, phc, 64);
    EXPECT_TRUE(bridge.phc_line().load().quality.is_bounded());
    size_t seen = 0;
    for (int64_t const step : {int64_t{400'000'000}, int64_t{-400'000'000}}) {
        phc.phc_ns += step;
        for (int i = 0; i < 5; ++i) {
            (void)bridge.observe(state, phc.next());
            if (!steps_of_bridge(bridge).empty()) {
                ++seen;
                auto const line = bridge.phc_line().load();
                EXPECT_EQ(line.quality.epoch, bridge.telemetry().epoch);
                EXPECT_FALSE(line.quality.is_bounded());
            }
        }
    }
    EXPECT_EQ(seen, size_t{2});
}

// The pass that confirms a step fits nothing, so the line has no bound and the bridge no health when the step is read.
// Steps of 50 us and 150 us are under the fit's 200 us residual threshold: a fit across them would pass for a good one.
TEST(ptp_bridge_steps, the_pass_that_reports_a_step_fits_nothing)
{
    for (int64_t const step : {int64_t{50'000}, int64_t{150'000}, int64_t{1'000'000'000}}) {
        PtpTimeBridge bridge;
        auto state = bridge.begin_told_sampling(told_params().with_step_report_ns(REPORT_NS));
        ToldPhc phc;
        phc.ppm = 20;
        feed(bridge, state, phc, 64);
        uint64_t const before = bridge.phc_line().load().quality.epoch;
        EXPECT_TRUE(bridge.phc_line().load().quality.is_bounded());
        phc.phc_ns += step;
        size_t reports = 0;
        for (int i = 0; i < 8; ++i) {
            (void)bridge.observe(state, phc.next());
            bridge.for_each_step([&](PtpTimeBridge::PhcStep const& /*step*/) {
                auto const line = bridge.phc_line().load();
                EXPECT_TRUE(line.quality.epoch > before);
                EXPECT_EQ(line.quality.epoch, bridge.epoch());
                EXPECT_FALSE(line.quality.is_bounded());
                EXPECT_FALSE(bridge.is_healthy());
                ++reports;
            });
        }
        EXPECT_EQ(reports, size_t{1});
    }
}

// step_fd() wakes once more, with no step queued, when the line has a bound again after a withdrawal: a reported step's
// or an outside reset's. With nothing withdrawn it stays quiet.
TEST(ptp_bridge_steps, step_fd_wakes_once_the_line_has_a_bound_again)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params().with_step_report_ns(REPORT_NS));
    ToldPhc phc;
    feed(bridge, state, phc, 64);
    auto const wakes_with_a_bound = [&] {
        int wakes = 0;
        for (int i = 0; i < 64; ++i) {
            (void)bridge.observe(state, phc.next());
            pollfd ready{.fd = bridge.step_fd(), .events = POLLIN, .revents = 0};
            if (::poll(&ready, 1, 0) == 1) {
                bool const bounded = bridge.phc_line().load().quality.is_bounded();
                wakes += (steps_of_bridge(bridge).empty() && bounded) ? 1 : 0;
            }
        }
        return wakes;
    };
    EXPECT_EQ(wakes_with_a_bound(), 0);
    phc.phc_ns += 500'000;
    EXPECT_EQ(wakes_with_a_bound(), 1);
    bridge.reset_epoch();
    EXPECT_EQ(wakes_with_a_bound(), 1);
    EXPECT_EQ(wakes_with_a_bound(), 0);
    phc.ppm = 300;  // past max_rate_ppm: the line is published, but with no bound
    bridge.reset_epoch();
    EXPECT_EQ(wakes_with_a_bound(), 0);
    EXPECT_FALSE(bridge.phc_line().load().quality.is_bounded());
    phc.ppm = 0;
    EXPECT_EQ(wakes_with_a_bound(), 1);
}

// With wake_at_first_bound, step_fd() also wakes once, with no step queued, at the sampling's first line with a bound
// and at no other; without step reports the switch opens no step_fd(). Without it the first bound wakes nothing, as
// the test before shows.
TEST(ptp_bridge_steps, step_fd_wakes_at_the_first_bound_when_asked)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params().with_step_report_ns(REPORT_NS).with_wake_at_first_bound(true));
    ToldPhc phc;
    int wakes = 0;
    int first_bounded = -1;
    int woken_at = -2;
    for (int i = 0; i < 128; ++i) {
        (void)bridge.observe(state, phc.next());
        if (first_bounded < 0 && bridge.phc_line().load().quality.is_bounded()) {
            first_bounded = i;
        }
        pollfd ready{.fd = bridge.step_fd(), .events = POLLIN, .revents = 0};
        if (::poll(&ready, 1, 0) == 1) {
            ++wakes;
            woken_at = i;
            EXPECT_TRUE(steps_of_bridge(bridge).empty());  // read: step_fd() is quiet again
        }
    }
    EXPECT_EQ(wakes, 1);
    EXPECT_TRUE(first_bounded >= 0);
    EXPECT_EQ(woken_at, first_bounded);

    PtpTimeBridge quiet;
    auto quiet_state = quiet.begin_told_sampling(told_params().with_wake_at_first_bound(true));
    feed(quiet, quiet_state, phc, 64);
    EXPECT_EQ(quiet.step_fd(), -1);
}

// Step reports are off by default: nothing is queued and there is no step_fd()
TEST(ptp_bridge_steps, step_reports_are_off_by_default)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc;
    feed(bridge, state, phc, 64);
    phc.phc_ns += 1'000'000'000;
    feed(bridge, state, phc, 64);
    EXPECT_EQ(bridge.step_fd(), -1);
    EXPECT_TRUE(steps_of_bridge(bridge).empty());
}

TEST_MAIN(statusbar_ptpclient, ptpclient_bridge_test)