// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// CrfClockRecovery tests (kit phase 3b): feed synthetic CRF timelines and
// check the recovered rate r converges to the remote/local frequency ratio,
// the phase estimate carries the talker's presentation lead, and the lock
// gate holds until min_samples. Pure — no sockets, no threads.

#include "statusbar/avb_entity/avb_entity_crf_clock_recovery.hpp"

#include "statusbar/test/test.hpp"
#include "statusbar/test/test_seed.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <random>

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

namespace {

/// The far timestamps a stray may be: 10 s and a year either way, just past the step, and values that
/// are no gPTP time at all.
constexpr std::array<uint64_t, 8> STRAY_OFFSETS{
    10'000'000'000ULL,
    0ULL - 10'000'000'000ULL,
    31'536'000'000'000'000ULL,
    0ULL - 31'536'000'000'000'000ULL,
    55'000'000ULL,
    0ULL - 55'000'000ULL,
    1ULL << 63U,
    (1ULL << 63U) - 1U};

/// As CrfClockEstimate, field for field.
[[nodiscard]] auto same_estimate(CrfClockEstimate const& a, CrfClockEstimate const& b) -> bool
{
    bool const rate = (a.r == b.r) && (a.locked == b.locked) && (a.samples == b.samples);
    return rate && (a.filtered_offset_ns == b.filtered_offset_ns) && (a.anchor_timestamp_ns == b.anchor_timestamp_ns);
}

}  // namespace

// One wrong timestamp, or two, is as if it had not come: the estimate is, bit for bit, the one of a
// recovery that never saw it, then and ever after.
TEST(crf_recovery, a_stray_timestamp_is_as_if_it_had_not_come)
{
    for (uint64_t const offset : STRAY_OFFSETS) {
        CrfClockRecovery with{};
        CrfClockRecovery without{};
        int64_t rx = 1'795'000'000'000'000'000;
        for (int i = 0; i < 2000; ++i, rx += kRxStep) {
            auto const event = static_cast<uint64_t>(rx + 1'000'000 + ((rx % 1'000'000'000) / 20'000));
            if (i % 100 == 50 || i % 100 == 51) {
                with.on_crf_timestamp(event + offset, rx);
                EXPECT_TRUE(same_estimate(with.estimate(), without.estimate()));
                continue;
            }
            with.on_crf_timestamp(event, rx);
            without.on_crf_timestamp(event, rx);
        }
        auto const est = with.estimate();
        EXPECT_TRUE(est.locked);
        EXPECT_TRUE(same_estimate(est, without.estimate()));
    }
}

// Strays that agree with each other are still strays while good timestamps come between them.
TEST(crf_recovery, wrong_timestamps_between_good_ones_are_no_move)
{
    CrfClockRecovery rec{};
    drive(rec, 1.0, 1'000'000, 100);
    for (int i = 0; i < 200; ++i) {
        int64_t const rx = 1'000'000'000 + ((100 + int64_t{i}) * kRxStep);
        rec.on_crf_timestamp(static_cast<uint64_t>(rx + 10'000'000'000), rx);
        rec.on_crf_timestamp(static_cast<uint64_t>(rx + 1'000'000), rx + 1);
        EXPECT_TRUE(rec.estimate().locked);
    }
    EXPECT_EQ(rec.estimate().samples, 300U);
}

// The timestamps of one AVTPDU are one packet's word: however many it carries, it makes no move.
TEST(crf_recovery, one_avtpdu_of_wrong_timestamps_is_no_move)
{
    CrfClockRecovery rec{};
    drive(rec, 1.0, 1'000'000, 100);
    auto const before = rec.estimate();
    for (int i = 0; i < 12; ++i) {
        rec.on_crf_timestamp(static_cast<uint64_t>(60'000'000'000 + (int64_t{i} * 2'000)), 1'200'000'000);
    }
    EXPECT_TRUE(same_estimate(rec.estimate(), before));
    drive(rec, 1.0, 1'000'000, 1, 1'000'000'000 + (101 * kRxStep));
    EXPECT_TRUE(rec.estimate().locked);
    EXPECT_EQ(rec.estimate().samples, before.samples + 1);
}

// A talker whose gPTP time steps, ahead or back, and stays there is followed from its third timestamp
// there, at the rate it has there.
TEST(crf_recovery, a_timeline_that_steps_and_stays_is_followed)
{
    for (int64_t const step : {int64_t{10'000'000'000}, int64_t{-10'000'000'000}, int64_t{-31'536'000'000'000'000}}) {
        CrfClockRecovery rec{};
        constexpr int64_t T0 = 1'795'000'000'000'000'000;
        drive(rec, 1.0, 1'000'000, 500, T0);
        EXPECT_TRUE(rec.estimate().locked);
        for (int64_t i = 0; i < 1000; ++i) {
            int64_t const rx = T0 + ((500 + i) * kRxStep);
            int64_t const fast = (i * kRxStep * 80) / 1'000'000;  // 80 ppm fast from here on
            rec.on_crf_timestamp(static_cast<uint64_t>(rx + 1'000'000 + step - fast), rx);
        }
        EXPECT_TRUE(rec.estimate().locked);
        EXPECT_EQ(rec.estimate().samples, 998U);  // from the third on
        EXPECT_TRUE(std::abs(rec.estimate().r - (1.0 - 80e-6)) < 1e-6);
    }
}

// Milan v1.3 4.4.2.3: while a stream's timestamps are uncertain the listener's media clock free-wheels.
// A recovery told to hold keeps the estimate it has published, locked at the rate recovered, through any
// length of time with nothing fed, and goes on from the next timestamp without starting afresh. The same
// gap with no hold starts it afresh (timestamps_too_far_apart_to_count_between_start_the_estimate_afresh).
TEST(crf_recovery, a_hold_free_wheels_at_the_rate_recovered_and_goes_on_without_starting_afresh)
{
    Followed f{.ratio = 1.0 + 20e-6, .follow_phase = true};
    f.run(3.0);
    auto const before = f.recovery.estimate();
    EXPECT_TRUE(before.locked);
    EXPECT_TRUE(std::abs(before.r - f.ratio) < 1e-7);

    f.crf_running = false;  // its timestamps are uncertain: none is fed
    f.recovery.hold();
    f.recovery.hold();  // told again for each one kept back: the same
    f.largest_trim = 0.0;
    f.run(1.0);  // twenty times MAX_STEP_NS
    auto const held = f.recovery.estimate();
    EXPECT_TRUE(held.locked);
    EXPECT_TRUE(held.r == before.r);
    EXPECT_TRUE(held.samples == before.samples);
    // The follower stops trimming once the last timestamp is stale: the clock runs at the recovered rate.
    EXPECT_FALSE(f.follower.phase_error_ns().has_value());

    f.sent += 500;  // the remote clock's events that went by meanwhile
    f.crf_running = true;
    f.tick();
    auto const after = f.recovery.estimate();
    EXPECT_TRUE(after.locked);
    EXPECT_TRUE(after.samples == before.samples + 1);
    EXPECT_TRUE(after.r == before.r);  // the time between is left out of the rate
    f.run(1.0);
    EXPECT_TRUE(f.recovery.estimate().locked);
    EXPECT_TRUE(std::abs(f.recovery.estimate().r - f.ratio) < 1e-7);
}

// After a grandmaster change the remote clock's rate against the new gPTP time is another: the recovery
// that held goes on to it, locked all the way.
TEST(crf_recovery, after_a_hold_a_changed_rate_is_followed_without_a_loss_of_lock)
{
    Followed f{.ratio = 1.0 + 20e-6, .follow_phase = false};
    f.run(3.0);
    f.crf_running = false;
    f.recovery.hold();
    f.run(0.5);
    f.ratio = 1.0 - 30e-6;
    f.sent =
        static_cast<uint64_t>(std::ceil(static_cast<double>(f.now - Followed::REMOTE_T0) / (96.0 * NOMINAL_PERIOD_NS * f.ratio)));
    f.crf_running = true;
    bool locked_throughout = true;
    for (int i = 0; i < 40'000; ++i) {  // 5 s of ticks
        f.tick();
        locked_throughout = locked_throughout && f.recovery.estimate().locked;
    }
    EXPECT_TRUE(locked_throughout);
    EXPECT_TRUE(std::abs(f.recovery.estimate().r - f.ratio) < 1e-6);
}

// A stream that counts its own samples: after a hold the count may stand anywhere (the talker may have
// begun it again) and is taken as it comes, where with no hold a count that disagrees with the time
// is a stray at first and starts the estimate afresh the third time.
TEST(crf_recovery, a_hold_takes_a_counted_streams_next_count_as_it_comes)
{
    auto const feed = [](CrfClockRecovery& rec, int64_t const t0, uint32_t const first_index, int const n) {
        for (int i = 0; i < n; ++i) {
            int64_t const at = t0 + (static_cast<int64_t>(i) * 2'000'000);
            rec.on_counted_timestamp(static_cast<uint64_t>(at + 2'000'000), first_index + (static_cast<uint32_t>(i) * 96U), at);
        }
    };
    CrfClockRecovery held{};
    CrfClockRecovery not_held{};
    feed(held, 1'000'000'000, 0, 200);
    feed(not_held, 1'000'000'000, 0, 200);
    EXPECT_TRUE(held.estimate().locked);
    held.hold();
    feed(held, 1'410'000'000, 7, 1);  // 10 ms on, its count begun again
    feed(not_held, 1'410'000'000, 7, 1);
    EXPECT_TRUE(held.estimate().locked);
    EXPECT_EQ(held.estimate().samples, 201U);
    EXPECT_EQ(not_held.estimate().samples, 200U);
    feed(not_held, 1'412'000'000, 7 + 96, 2);
    EXPECT_FALSE(not_held.estimate().locked);
    EXPECT_EQ(not_held.estimate().samples, 1U);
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

namespace {

/// An AM824 talker's timestamps at 96 kHz: one every SYT_INTERVAL (16) samples of a media clock
/// running at @p ratio of nominal (r, gPTP nanoseconds per nominal nanosecond), the first of
/// sample @p first_index, each received 1 ms before the time it gives. send() adds a jitter that
/// changes sign every 32 timestamps (5.3 ms).
struct CountedTalker
{
    static constexpr uint32_t RATE_HZ = 96'000;
    static constexpr uint32_t SYT_INTERVAL = 16;
    static constexpr int64_t LEAD_NS = 1'000'000;
    double ratio{1.0};
    uint32_t first_index{0};
    int64_t t0{1'000'000'000};
    uint64_t sent{0};

    /// The timestamp and sample index of timestamp @p k.
    [[nodiscard]] auto timestamp(uint64_t const k, int64_t const jitter_ns = 0) const -> std::pair<uint64_t, uint32_t>
    {
        double const nominal_ns = static_cast<double>(k * SYT_INTERVAL) * 1e9 / RATE_HZ;
        auto const ts = static_cast<uint64_t>(t0 + LEAD_NS + jitter_ns + std::llround(nominal_ns * ratio));
        return {ts, static_cast<uint32_t>(first_index + (k * SYT_INTERVAL))};
    }

    /// The next @p n timestamps into @p rec, each @p jitter_ns early or late: the sign changes every
    /// @p run timestamps.
    void send(CrfClockRecovery& rec, uint64_t const n, int64_t const jitter_ns = 0, uint64_t const run = 32)
    {
        for (uint64_t i = 0; i < n; ++i, ++sent) {
            int64_t const jitter = ((sent / run) % 2 == 0) ? jitter_ns : -jitter_ns;
            auto const [ts, index] = timestamp(sent, jitter);
            rec.on_counted_timestamp(ts, index, static_cast<int64_t>(ts) - LEAD_NS);
        }
    }
};

[[nodiscard]] auto recovery_at_96k() -> CrfClockRecovery
{
    CrfClockRecovery::Config cfg{};
    cfg.event_rate_hz = CountedTalker::RATE_HZ;
    return CrfClockRecovery{cfg};
}

}  // namespace

// An AM824 talker's timestamps recover its media clock: the samples between two are counted
// from the data block count, and the rate comes out of the gPTP time they span.
TEST(counted_recovery, an_am824_talkers_timestamps_recover_its_media_clock)
{
    for (double const off : {30e-6, -45e-6, 0.0}) {
        auto rec = recovery_at_96k();
        CountedTalker talker{.ratio = 1.0 + off};
        talker.send(rec, 6000);  // a second
        auto const est = rec.estimate();
        EXPECT_TRUE(est.locked);
        EXPECT_EQ(est.samples, 6000U);
        EXPECT_TRUE(std::abs(est.r - talker.ratio) < 1e-7);
        EXPECT_TRUE(std::llabs(est.filtered_offset_ns - CountedTalker::LEAD_NS) < 1000);
    }
}

// Timestamps that stray by more than half a sample (5.2 us at 96 kHz) are followed: the samples
// between two are counted, so the stray never asks how many there were, and the count never
// disagrees with the time enough to start afresh. The filter is told that much noise.
TEST(counted_recovery, timestamps_that_stray_by_more_than_half_a_sample_are_followed)
{
    CrfClockRecovery::Config cfg{};
    cfg.event_rate_hz = CountedTalker::RATE_HZ;
    cfg.meas_noise_ns = 6'000.0;
    CrfClockRecovery rec{cfg};
    CountedTalker talker{.ratio = 1.0 + 20e-6};
    talker.send(rec, 12'000, 6'000);  // two seconds, timestamps 6 us early or late in runs of 32
    auto const est = rec.estimate();
    EXPECT_EQ(est.samples, 12'000U);  // never started afresh: every count agreed with its time
    EXPECT_TRUE(est.locked);
    EXPECT_TRUE(std::abs(est.r - talker.ratio) < 1e-5);
}

// A timestamp every 167 us that strays by a microsecond either way would show the filter's first
// step as a frequency error of 12000 ppm, past what it takes as a clock, and it would never lock.
// Fed a step of 2 ms or more, the same stray is a thousandth of the step.
TEST(counted_recovery, a_microsecond_of_jitter_on_every_timestamp_still_locks)
{
    auto rec = recovery_at_96k();
    CountedTalker talker{.ratio = 1.0 + 20e-6};
    talker.send(rec, 6000, 1'000, 1);  // a second, alternately 1 us early and late
    auto const est = rec.estimate();
    EXPECT_TRUE(est.locked);
    EXPECT_TRUE(std::abs(est.r - talker.ratio) < 1e-6);
}

TEST(counted_recovery, timestamps_lost_leave_the_count_right)
{
    auto rec = recovery_at_96k();
    CountedTalker talker{.ratio = 1.0 + 20e-6};
    talker.send(rec, 3000);
    for (int i = 0; i < 20; ++i) {
        talker.sent += 7;  // seven timestamps lost, 1.2 ms
        talker.send(rec, 100);
    }
    auto const est = rec.estimate();
    EXPECT_TRUE(est.locked);
    EXPECT_EQ(est.samples, 5000U);
    EXPECT_TRUE(std::abs(est.r - talker.ratio) < 1e-7);
}

// The count is free-running and 32 bits wide: across its wrap it goes on as before.
TEST(counted_recovery, the_count_goes_on_across_its_wrap)
{
    auto rec = recovery_at_96k();
    CountedTalker talker{.ratio = 1.0 + 20e-6, .first_index = 0xFFFF'F000U};
    talker.send(rec, 6000);  // the index wraps after 256 timestamps
    auto const est = rec.estimate();
    EXPECT_TRUE(est.locked);
    EXPECT_EQ(est.samples, 6000U);
    EXPECT_TRUE(std::abs(est.r - talker.ratio) < 1e-7);
}

// A talker that begins its count again mid-stream gives a count that disagrees with the time
// between two timestamps: the estimate starts afresh rather than take a wrong rate.
TEST(counted_recovery, a_count_begun_again_starts_the_estimate_afresh)
{
    auto rec = recovery_at_96k();
    CountedTalker talker{.ratio = 1.0 + 20e-6};
    talker.send(rec, 3000);
    EXPECT_TRUE(rec.estimate().locked);
    talker.first_index += 1000;  // the count jumps; the time does not
    talker.send(rec, 2);
    EXPECT_TRUE(rec.estimate().locked);  // two may be strays
    talker.send(rec, 1);
    EXPECT_FALSE(rec.estimate().locked);
    EXPECT_EQ(rec.estimate().samples, 1U);
    talker.send(rec, 3000);
    EXPECT_TRUE(rec.estimate().locked);
    EXPECT_TRUE(std::abs(rec.estimate().r - talker.ratio) < 1e-7);
}

// A stray timestamp or a stray count of a counted stream is as if it had not come, too.
TEST(counted_recovery, a_stray_timestamp_or_count_is_as_if_it_had_not_come)
{
    for (uint64_t const offset : STRAY_OFFSETS) {
        auto with = recovery_at_96k();
        auto without = recovery_at_96k();
        CountedTalker talker{.ratio = 1.0 + 20e-6};
        talker.send(with, 3000);
        talker.sent = 0;
        talker.send(without, 3000);
        auto const [ts, index] = talker.timestamp(talker.sent);
        auto const rx = static_cast<int64_t>(ts) - CountedTalker::LEAD_NS;
        with.on_counted_timestamp(ts + offset, index, rx);
        with.on_counted_timestamp(ts, index + 1000, rx + 1);
        EXPECT_TRUE(same_estimate(with.estimate(), without.estimate()));
        talker.send(with, 3000);
        talker.sent = 3000;
        talker.send(without, 3000);
        EXPECT_TRUE(with.estimate().locked);
        EXPECT_TRUE(same_estimate(with.estimate(), without.estimate()));
    }
}

// Through the listener's media timestamp consumer: a toggled mr (IEEE 1722-2016 Clause 10.4.3)
// and a new source generation each start the estimate again.
TEST(counted_recovery, the_counted_consumer_restarts_on_a_toggled_mr_and_a_new_source)
{
    auto rec = recovery_at_96k();
    auto consumer = rec.make_counted_consumer();
    CountedTalker talker{.ratio = 1.0 + 20e-6};
    auto feed = [&](int const n, bool const mr, uint32_t const source) {
        for (int i = 0; i < n; ++i, ++talker.sent) {
            auto const [ts, index] = talker.timestamp(talker.sent);
            consumer(ts, index, static_cast<int64_t>(ts) - CountedTalker::LEAD_NS, mr, source);
        }
    };
    feed(100, false, 1);
    EXPECT_TRUE(rec.estimate().locked);
    feed(1, true, 1);
    EXPECT_FALSE(rec.estimate().locked);
    EXPECT_EQ(rec.estimate().samples, 1U);
    feed(99, true, 1);
    EXPECT_TRUE(rec.estimate().locked);
    feed(1, true, 2);
    EXPECT_EQ(rec.estimate().samples, 1U);
}

//
// The typed forms: time points in, the estimate's own readers out
//

namespace {

/// @p told through a consumer of either form, as ListenerStreams tells it.
void tell(StreamClockFn& typed, StreamCrfFn& crf, StreamMediaTimestampFn& counted, StreamClockTimestamp const& told)
{
    auto const event = static_cast<uint64_t>(realtime::GptpClock0::to_ns(told.event));
    int64_t const received = realtime::GptpClock0::to_ns(told.received);
    typed(told);
    if (crf) {
        crf(event, static_cast<uint16_t>(told.index), received, told.mr, told.source);
    }
    if (counted) {
        counted(event, told.index, received, told.mr, told.source);
    }
}

/// A 48 kHz talker's timestamp @p k, one each 96 samples, now and then a stray, a repeat, a toggled mr, a
/// new source or a stream that stopped for a second.
auto told_of(int64_t const k, std::mt19937_64& random) -> StreamClockTimestamp
{
    int64_t const at = 1'000'000'000 + (k * 2'000'037) + ((k / 400) * 1'000'000'000) + static_cast<int64_t>(random() % 500);
    int64_t const stray = ((random() % 50) == 0) ? 700'000'000 : 0;
    int64_t const again = ((random() % 50) == 0) ? 2'000'037 : 0;
    return {
        .event = realtime::GptpClock0::from_ns(at + 2'000'000 + stray - again),
        .received = realtime::GptpClock0::from_ns(at),
        .index = static_cast<uint32_t>(k * 96) - ((again != 0) ? 96U : 0U),
        .mr = ((k / 700) % 2) != 0,
        .source = 1 + static_cast<uint32_t>(k / 1100)};
}

}  // namespace

// Bit for bit: the typed consumer's estimate is the older one's after every timestamp, whatever comes.
TEST(typed_recovery, the_typed_consumers_give_the_estimates_the_older_ones_do)
{
    for (bool const is_counted : {false, true}) {
        std::mt19937_64 random{statusbar::test::seed()};
        CrfClockRecovery typed{};
        CrfClockRecovery old{};
        auto to_typed = is_counted ? typed.make_counted_clock_consumer() : typed.make_clock_consumer();
        auto to_crf = is_counted ? StreamCrfFn{} : old.make_consumer();
        auto to_counted = is_counted ? old.make_counted_consumer() : StreamMediaTimestampFn{};
        bool same = true;
        int locked = 0;
        for (int64_t k = 0; k < 3000; ++k) {
            tell(to_typed, to_crf, to_counted, told_of(k, random));
            auto const est = typed.estimate();
            same = same && same_estimate(est, old.estimate());
            locked += est.locked ? 1 : 0;
        }
        EXPECT_TRUE(same);
        EXPECT_TRUE((locked > 2000) && (locked < 3000));  // it was lost on the way, and found again
    }
}

// An AM824 consumer counts by the samples: a count that does not fit the time is a stray, which a CRF
// consumer, whose index is a place in the AVTPDU, takes no notice of.
TEST(typed_recovery, only_the_counted_consumer_reads_the_index)
{
    CrfClockRecovery crf{};
    CrfClockRecovery counted{};
    auto to_crf = crf.make_clock_consumer();
    auto to_counted = counted.make_counted_clock_consumer();
    for (int64_t k = 0; k < 2; ++k) {
        auto const at = realtime::GptpClock0::from_ns(1'000'000'000 + (k * 2'000'000));
        StreamClockTimestamp const told{.event = at, .received = at, .index = 0, .source = 1};
        to_crf(told);
        to_counted(told);
    }
    EXPECT_EQ(crf.estimate().samples, uint64_t{2});
    EXPECT_EQ(counted.estimate().samples, uint64_t{1});
}

TEST(typed_recovery, the_readers_give_the_estimates_fields)
{
    CrfClockRecovery rec{};
    auto const at = [](int64_t const ns) { return realtime::GptpClock0::from_ns(ns); };
    double const ratio = 1.0 - 30e-6;
    for (int64_t k = 0; k < 500; ++k) {
        int64_t const rx = 1'000'000'000 + std::llround(static_cast<double>(k) * 2e6 * ratio);
        rec.on_crf_timestamp(at(rx + 1'500'000), at(rx));
        EXPECT_TRUE(rec.estimate().rate().has_value() == rec.estimate().locked);
    }
    auto const est = rec.estimate();
    EXPECT_TRUE(est.locked && est.rate().has_value());
    double const rate = static_cast<double>(est.rate().value_or(realtime::WideRateOffset{}).scaled()) / 0x1p34;
    EXPECT_TRUE(std::abs(rate - (est.r - 1.0)) <= 0x1p-35);
    EXPECT_TRUE(std::abs(rate - (ratio - 1.0)) < 1e-8);
    int64_t const last_rx = 1'000'000'000 + std::llround(499.0 * 2e6 * ratio);
    EXPECT_TRUE((est.anchor() == at(last_rx + 1'500'000)) && (est.anchor_received() == at(last_rx)));
    EXPECT_TRUE(est.lead() == realtime::Nanoseconds{1'500'000});
}

TEST(typed_recovery, a_rate_the_typed_form_cannot_hold_is_none)
{
    EXPECT_FALSE((CrfClockEstimate{.r = 1.5, .locked = true}.rate().has_value()));
    EXPECT_TRUE((CrfClockEstimate{.r = 1.0, .locked = true}.rate() == realtime::WideRateOffset{}));
    EXPECT_FALSE((CrfClockEstimate{.r = 1.0, .locked = false}.rate().has_value()));
}

namespace {

/// @p rate as a ratio.
auto ratio_of(CrfPhaseFollower::Rate const rate) -> double
{
    return 1.0 + (static_cast<double>(rate.scaled()) / 0x1p34);
}

}  // namespace

// The typed rate() is the older one's to the nearest step, trim and all, tick for tick; and it leaves the
// follower in the same state, or the two would part.
TEST(typed_phase, the_typed_rate_is_the_ratio_to_the_nearest_step)
{
    Followed f{.ratio = 1.0 + 20e-6, .now = Followed::REMOTE_T0 + 5'000};
    CrfPhaseFollower typed{};
    CrfPhaseFollower old{};
    auto const own = CrfPhaseFollower::Rate::from_scaled(-12'345).value_or(CrfPhaseFollower::Rate{});
    double furthest = 0.0;
    int trimmed = 0;
    for (int k = 0; k < 40'000; ++k) {  // five seconds
        f.tick();
        auto const est = f.recovery.estimate();
        double const ratio = old.rate(est, ratio_of(own), f.clock, f.now);
        auto const rate = typed.rate(est, own, f.clock, realtime::GptpClock0::from_ns(f.now));
        furthest = std::max(furthest, std::abs(ratio_of(rate) - ratio));
        trimmed += (est.locked && (ratio != est.r)) ? 1 : 0;
    }
    EXPECT_TRUE(furthest <= 0x1p-35);
    EXPECT_TRUE(trimmed > 30'000);
    EXPECT_TRUE(typed.phase_error_ns() == old.phase_error_ns());
}

TEST(typed_phase, with_no_rate_to_follow_the_entitys_own_comes_back_as_it_was)
{
    Followed f{};
    f.run(0.01);
    auto const own = CrfPhaseFollower::Rate::from_scaled(-12'345).value_or(CrfPhaseFollower::Rate{});
    auto const tick = realtime::GptpClock0::from_ns(f.now);
    EXPECT_TRUE(f.follower.rate(CrfClockEstimate{.r = 1.01, .locked = false}, own, f.clock, tick) == own);
    EXPECT_TRUE(f.follower.rate(CrfClockEstimate{.r = 1.5, .locked = true}, own, f.clock, tick) == own);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_crf_clock_recovery_test)
