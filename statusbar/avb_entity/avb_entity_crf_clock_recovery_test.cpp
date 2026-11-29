// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// CrfClockRecovery tests (kit phase 3b): feed synthetic CRF timelines and
// check the recovered rate r converges to the remote/local frequency ratio,
// the phase estimate carries the talker's presentation lead, and the lock
// gate holds until min_samples. Pure — no sockets, no threads.

#include "statusbar/avb_entity/avb_entity_crf_clock_recovery.hpp"

#include "statusbar/test/test.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <optional>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

// Milan-ish cadence: one CRF PDU (1 timestamp) every 2 ms of local time.
constexpr int64_t kRxStep = 2'000'000;

/// Drive `n` PDUs of a remote clock running at `ratio` x local, with a fixed
/// presentation lead, starting at local time t0.
void drive(CrfClockRecovery& rec, double const ratio, int64_t const lead_ns, int const n, int64_t const t0 = 1'000'000'000)
{
    for (int i = 0; i < n; ++i) {
        int64_t const rx = t0 + (static_cast<int64_t>(i) * kRxStep);
        auto const remote =
            static_cast<uint64_t>((static_cast<double>(rx - t0) * ratio) + static_cast<double>(t0) + static_cast<double>(lead_ns));
        rec.on_crf_timestamp(remote, rx);
    }
}

}  // namespace

TEST(crf_recovery, converges_to_remote_rate)
{
    // Remote media clock 50 ppm fast, 1 ms presentation lead.
    CrfClockRecovery rec{};
    drive(rec, 1.000050, 1'000'000, 500);
    auto const est = rec.estimate();
    EXPECT_TRUE(est.locked);
    EXPECT_TRUE(est.samples == 500U);
    // Recovered rate within 2 ppm of truth.
    EXPECT_TRUE(std::abs(est.r - 1.000050) < 2e-6);
    // Phase estimate carries the lead (within 100 us of the truth).
    EXPECT_TRUE(std::llabs(est.filtered_offset_ns - 1'000'000) < 100'000);
}

TEST(crf_recovery, nominal_rate_stays_at_unity)
{
    CrfClockRecovery rec{};
    drive(rec, 1.0, 0, 200);
    auto const est = rec.estimate();
    EXPECT_TRUE(est.locked);
    EXPECT_TRUE(std::abs(est.r - 1.0) < 1e-6);
}

TEST(crf_recovery, lock_waits_for_min_samples)
{
    CrfClockRecovery::Config cfg{};
    cfg.min_samples = 16;
    CrfClockRecovery rec{cfg};
    drive(rec, 1.0, 0, 8);
    EXPECT_FALSE(rec.estimate().locked);  // not enough samples yet
    drive(rec, 1.0, 0, 16, 1'000'000'000 + (8 * kRxStep));
    EXPECT_TRUE(rec.estimate().locked);
}

TEST(crf_recovery, repeated_rx_time_adds_no_rate_sample)
{
    // Two timestamps from the same PDU share one receive wake: the second
    // must not feed a zero-dt sample into the filter (but still counts).
    CrfClockRecovery rec{};
    rec.on_crf_timestamp(1'000'000'000, 1'000'000'000);
    rec.on_crf_timestamp(1'000'002'000, 1'000'000'000);  // same rx time
    auto const est = rec.estimate();
    EXPECT_TRUE(est.samples == 2U);
    EXPECT_TRUE(std::abs(est.r - 1.0) < 1e-9);  // no bogus rate from dt=0
}

TEST(crf_recovery, consumer_adapter_feeds_the_filter)
{
    CrfClockRecovery rec{};
    auto consumer = rec.make_consumer();
    for (int i = 0; i < 32; ++i) {
        int64_t const rx = 1'000'000'000 + (static_cast<int64_t>(i) * kRxStep);
        consumer(static_cast<uint64_t>(rx), 0, rx, false, 1);  // via the StreamCrfFn shape
    }
    EXPECT_TRUE(rec.estimate().locked);
    EXPECT_TRUE(rec.estimate().samples == 32U);
}

// IEEE 1722-2016 Clause 10.4.3: a toggled mr is a media clock restart, so the estimate starts
// again; an mr that stays, set or clear, is none.
TEST(crf_recovery, a_toggled_mr_restarts_the_estimate)
{
    CrfClockRecovery rec{};
    auto consumer = rec.make_consumer();
    int64_t rx = 1'000'000'000;
    for (int i = 0; i < 32; ++i, rx += kRxStep) {
        consumer(static_cast<uint64_t>(rx), 0, rx, false, 1);
    }
    EXPECT_TRUE(rec.estimate().locked);
    consumer(static_cast<uint64_t>(rx), 0, rx, true, 1);
    rx += kRxStep;
    EXPECT_FALSE(rec.estimate().locked);
    EXPECT_TRUE(rec.estimate().samples == 1U);
    for (int i = 0; i < 31; ++i, rx += kRxStep) {
        consumer(static_cast<uint64_t>(rx), 0, rx, true, 1);
    }
    EXPECT_TRUE(rec.estimate().locked);
    EXPECT_TRUE(rec.estimate().samples == 32U);
}

// A new source generation (the input connected again, or to another talker) starts the estimate
// again, and so does a second consumer of the same recovery (the recovery moved to another input).
TEST(crf_recovery, a_new_source_or_a_new_consumer_restarts_the_estimate)
{
    CrfClockRecovery rec{};
    auto consumer = rec.make_consumer();
    int64_t rx = 1'000'000'000;
    for (int i = 0; i < 32; ++i, rx += kRxStep) {
        consumer(static_cast<uint64_t>(rx), 0, rx, false, 1);
    }
    EXPECT_TRUE(rec.estimate().locked);
    consumer(static_cast<uint64_t>(rx), 0, rx, false, 2);
    rx += kRxStep;
    EXPECT_FALSE(rec.estimate().locked);
    EXPECT_TRUE(rec.estimate().samples == 1U);

    for (int i = 0; i < 32; ++i, rx += kRxStep) {
        consumer(static_cast<uint64_t>(rx), 0, rx, false, 2);
    }
    EXPECT_TRUE(rec.estimate().locked);
    auto moved = rec.make_consumer();
    moved(static_cast<uint64_t>(rx), 0, rx, false, 2);
    EXPECT_FALSE(rec.estimate().locked);
    EXPECT_TRUE(rec.estimate().samples == 1U);
}

// restart() publishes the unlocked estimate itself, so a host that restarts with no timestamp to
// follow (the talker gone) does not leave the old rate in force.
TEST(crf_recovery, a_restart_publishes_an_unlocked_estimate_at_once)
{
    CrfClockRecovery rec{};
    drive(rec, 1.0 + 50e-6, 0, 32);
    EXPECT_TRUE(rec.estimate().locked);
    rec.restart();
    auto const est = rec.estimate();
    EXPECT_FALSE(est.locked);
    EXPECT_TRUE(est.samples == 0U);
    EXPECT_TRUE(est.r == 1.0);
    drive(rec, 1.0, 0, 15, 2'000'000'000);
    EXPECT_FALSE(rec.estimate().locked);
    EXPECT_TRUE(rec.estimate().samples == 15U);
}

//
// Phase - Milan v1.3 7.6.1: a follower synchronizes "frequency and phase"
//

namespace {

constexpr double NOMINAL_PERIOD_NS = 1e9 / 48000.0;

/// A follower's media clock on its 125 us tick beside a remote media clock that runs `ratio` times
/// as fast and sends a CRF timestamp every 96 samples (2 ms), each read up to `rx_jitter_ns` late.
/// Told the time: the tick steps it.
struct Followed
{
    static constexpr int64_t TICK_NS = 125'000;
    static constexpr int64_t LEAD_NS = 2'000'000;  ///< the remote talker's presentation lead
    static constexpr int64_t REMOTE_T0 = 1'000'000'000;

    double ratio{1.0};
    int64_t now{REMOTE_T0};
    uint32_t rx_jitter_ns{200};
    bool follow_phase{true};
    bool crf_running{true};
    double rate_error{0.0};  ///< how far off the recovered rate handed to the follower is made
    CrfClockRecovery recovery{};
    CrfPhaseFollower follower{};
    ptpclient::MediaClockGenerator clock{{.sample_rate_hz = 48000.0, .presentation_offset_ns = 2'000'000}};
    uint64_t sent{0};          ///< CRF timestamps fed so far
    uint32_t jitter{12345};    ///< a fixed sequence, so every run is the same
    double largest_trim{0.0};  ///< the furthest the rate was moved off the recovered one

    /// The remote clock's event of CRF timestamp @p k on the local gPTP timeline.
    [[nodiscard]] auto remote_event(uint64_t const k) const -> uint64_t
    {
        return static_cast<uint64_t>(REMOTE_T0 + LEAD_NS + std::llround(static_cast<double>(k) * 96.0 * NOMINAL_PERIOD_NS * ratio));
    }

    void feed_due()
    {
        while (crf_running && static_cast<int64_t>(remote_event(sent)) - LEAD_NS <= now) {
            jitter = (jitter * 1664525U) + 1013904223U;
            int64_t const late = rx_jitter_ns != 0 ? static_cast<int64_t>((jitter >> 8U) % rx_jitter_ns) : 0;
            recovery.on_crf_timestamp(remote_event(sent), static_cast<int64_t>(remote_event(sent)) - LEAD_NS + late);
            ++sent;
        }
    }

    void tick()
    {
        now += TICK_NS;
        feed_due();
        auto est = recovery.estimate();
        est.r *= 1.0 + rate_error;
        double const followed = follower.rate(est, 1.0, clock, now);
        double const r = follow_phase ? followed : (est.locked ? est.r : 1.0);
        largest_trim = est.locked ? std::max(largest_trim, std::abs((r / est.r) - 1.0)) : largest_trim;
        (void)clock.advance(static_cast<uint64_t>(now), r, 6);
    }

    void run(double const seconds)
    {
        for (auto left = static_cast<int64_t>(seconds * 1e9) / TICK_NS; left > 0; --left) {
            tick();
        }
    }

    /// How far the clock's next timestamp stands from the remote clock's true events.
    [[nodiscard]] auto error_ns() const -> double
    {
        return crf_phase_error_ns(clock.timestamp_for(clock.samples_emitted()), remote_event(sent - 1), NOMINAL_PERIOD_NS * ratio);
    }
};

}  // namespace

//
// The rate, from PDUs that come at the remote clock's own pace
//

TEST(crf_recovery, a_remote_clock_off_its_nominal_rate_is_followed_at_the_pace_its_pdus_come)
{
    // A talker sends a PDU every 96 of its own events, so the receive times keep step with the
    // timestamps whatever its rate: the rate is in the timestamps and the events between them.
    for (double const off : {20e-6, -50e-6, 0.0}) {
        Followed f{.ratio = 1.0 + off, .follow_phase = false};
        f.run(2.0);
        auto const est = f.recovery.estimate();
        EXPECT_TRUE(est.locked);
        EXPECT_TRUE(std::abs(est.r - f.ratio) < 1e-7);
        // The lead is the gap between a timestamp and when it was read.
        EXPECT_TRUE(std::llabs(est.filtered_offset_ns - Followed::LEAD_NS) < 1000);
    }
}

TEST(crf_recovery, how_late_a_pdu_is_read_does_not_move_the_rate)
{
    Followed prompt{.ratio = 1.0 + 20e-6, .rx_jitter_ns = 0, .follow_phase = false};
    Followed late{.ratio = 1.0 + 20e-6, .rx_jitter_ns = 50'000, .follow_phase = false};
    prompt.run(2.0);
    late.run(2.0);
    EXPECT_TRUE(prompt.recovery.estimate().r == late.recovery.estimate().r);
}

TEST(crf_recovery, pdus_lost_leave_the_count_of_events_right)
{
    Followed f{.ratio = 1.0 + 20e-6, .follow_phase = false};
    f.run(1.0);
    for (int i = 0; i < 20; ++i) {
        f.sent += 5;  // five PDUs lost: the next timestamp is 12 ms after the last
        f.run(0.05);
    }
    auto const est = f.recovery.estimate();
    EXPECT_TRUE(est.locked);
    EXPECT_TRUE(est.samples > 500U);  // never started afresh
    EXPECT_TRUE(std::abs(est.r - f.ratio) < 1e-7);
}

TEST(crf_recovery, timestamps_too_far_apart_to_count_between_start_the_estimate_afresh)
{
    Followed f{.ratio = 1.0 + 20e-6, .follow_phase = false};
    f.run(1.0);
    EXPECT_TRUE(f.recovery.estimate().locked);
    f.crf_running = false;
    f.run(0.2);  // the stream stops for longer than MAX_STEP_NS
    f.sent += 100;
    f.crf_running = true;
    f.tick();
    EXPECT_FALSE(f.recovery.estimate().locked);
    EXPECT_TRUE(f.recovery.estimate().samples == 1U);
    f.run(1.0);
    EXPECT_TRUE(f.recovery.estimate().locked);
    EXPECT_TRUE(std::abs(f.recovery.estimate().r - f.ratio) < 1e-7);
}

TEST(crf_recovery, a_new_event_rate_starts_afresh_and_counts_in_events_of_it)
{
    // The same timestamps, 2 ms apart, are 192 events of a 96 kHz clock.
    Followed f{.ratio = 1.0 + 20e-6, .follow_phase = false};
    f.run(1.0);
    f.recovery.set_event_rate(96'000);
    f.tick();
    f.run(0.002);
    EXPECT_FALSE(f.recovery.estimate().locked);
    f.run(1.0);
    EXPECT_TRUE(f.recovery.estimate().locked);
    EXPECT_TRUE(std::abs(f.recovery.estimate().r - f.ratio) < 1e-7);
}

TEST(crf_recovery, a_rate_whose_events_are_no_whole_nanoseconds_apart_is_counted_exactly)
{
    // 96 events of a 44.1 kHz clock are 2,176,870.748 ns: the part of a nanosecond is carried.
    CrfClockRecovery rec{CrfClockRecovery::Config{.event_rate_hz = 44'100}};
    for (uint64_t k = 0; k < 2000; ++k) {
        auto const event =
            uint64_t{1'000'000'000} + static_cast<uint64_t>(std::llround(static_cast<double>(k) * 96.0 * (1e9 / 44100.0)));
        rec.on_crf_timestamp(event, static_cast<int64_t>(event) - 2'000'000);
    }
    EXPECT_TRUE(rec.estimate().locked);
    EXPECT_TRUE(std::abs(rec.estimate().r - 1.0) < 5e-8);
}

TEST(crf_recovery, the_estimate_carries_the_last_timestamp_and_when_it_was_read)
{
    CrfClockRecovery rec{};
    rec.on_crf_timestamp(1'002'000'000, 1'000'000'123);
    rec.on_crf_timestamp(1'004'000'000, 1'002'000'456);
    auto const est = rec.estimate();
    EXPECT_EQ(est.anchor_timestamp_ns, uint64_t{1'004'000'000});
    EXPECT_EQ(est.anchor_rx_gptp_ns, int64_t{1'002'000'456});
}

//
// The phase
//

TEST(crf_phase, the_error_is_the_way_to_the_nearest_event_of_the_remote_clock)
{
    auto const error_is = [](uint64_t const media, double const want) {
        return std::abs(crf_phase_error_ns(media, 1'000'000'000, 20'000.0) - want) < 1e-6;
    };
    EXPECT_TRUE(error_is(1'000'060'100, 100.0));   // three events on, 100 ns late
    EXPECT_TRUE(error_is(1'000'059'900, -100.0));  // 100 ns early
    EXPECT_TRUE(error_is(999'960'250, 250.0));     // before the timestamp compared with
    EXPECT_TRUE(error_is(1'000'000'000, 0.0));
    EXPECT_TRUE(error_is(1'000'009'000, 9000.0));
    EXPECT_TRUE(error_is(1'000'011'000, -9000.0));  // nearer the next event
}

TEST(crf_phase, a_followed_clock_settles_on_the_remote_clocks_events_wherever_it_began)
{
    for (double const off : {20e-6, -50e-6}) {
        for (int64_t const start : {0, 5'000, 10'000, 15'000, 20'000}) {
            Followed f{.ratio = 1.0 + off, .now = Followed::REMOTE_T0 + start};
            f.run(10.0);
            EXPECT_TRUE(std::abs(f.error_ns()) < 5.0);
            // And stays there.
            double worst = 0.0;
            for (int i = 0; i < 8000; ++i) {
                f.tick();
                worst = std::max(worst, std::abs(f.error_ns()));
            }
            EXPECT_TRUE(worst < 5.0);
            EXPECT_TRUE(f.follower.phase_error_ns().has_value() && std::abs(*f.follower.phase_error_ns()) < 5.0);
        }
    }
}

TEST(crf_phase, a_recovered_rate_that_is_off_is_taken_up_and_the_events_still_meet)
{
    // A rate 2 ppm off would hold a proportional loop 500 ns from the remote clock's events.
    Followed f{.ratio = 1.0 + 20e-6, .now = Followed::REMOTE_T0 + 5'000, .rate_error = 2e-6};
    f.run(20.0);
    EXPECT_TRUE(std::abs(f.error_ns()) < 5.0);
}

TEST(crf_phase, the_rate_alone_leaves_the_events_where_they_began)
{
    Followed f{.ratio = 1.0 + 20e-6, .now = Followed::REMOTE_T0 + 7'000, .follow_phase = false};
    f.run(1.0);
    double const early = f.error_ns();
    f.run(9.0);
    EXPECT_TRUE(std::abs(f.error_ns()) > 1000.0);
    EXPECT_TRUE(std::abs(f.error_ns() - early) < 50.0);  // the rate is right: it neither closes nor drifts
}

TEST(crf_phase, the_rate_is_never_trimmed_past_its_bound)
{
    // Half a period away is the furthest a clock can begin.
    Followed f{.ratio = 1.0 + 20e-6, .now = Followed::REMOTE_T0 + 10'400};
    f.run(10.0);
    EXPECT_TRUE(f.largest_trim > 1e-6);
    EXPECT_TRUE(f.largest_trim <= CrfPhaseFollower::MAX_TRIM * 1.000001);
}

TEST(crf_phase, a_crf_stream_that_stops_leaves_the_clock_on_the_rate_alone_until_it_is_back)
{
    Followed f{.ratio = 1.0 + 20e-6, .now = Followed::REMOTE_T0 + 5'000};
    f.run(10.0);
    f.crf_running = false;
    f.run(0.5);  // the last timestamp is now older than MAX_ANCHOR_AGE_NS
    auto const est = f.recovery.estimate();
    EXPECT_TRUE(est.locked);
    EXPECT_TRUE(f.follower.rate(est, 1.0, f.clock, f.now) == est.r);
    EXPECT_FALSE(f.follower.phase_error_ns().has_value());
}

TEST(crf_phase, an_estimate_that_is_not_locked_gives_the_entitys_own_rate)
{
    Followed f{};
    f.run(0.01);  // a handful of timestamps, under min_samples
    auto const est = f.recovery.estimate();
    EXPECT_FALSE(est.locked);
    EXPECT_TRUE(f.follower.rate(est, 0.99995, f.clock, f.now) == 0.99995);
    EXPECT_FALSE(f.follower.phase_error_ns().has_value());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_crf_clock_recovery_test)
