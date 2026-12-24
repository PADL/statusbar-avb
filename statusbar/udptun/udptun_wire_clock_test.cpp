// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_wire_clock.hpp"

#include "statusbar/gptp/gptp_time_bridge.hpp"
#include "statusbar/gptp/gptp_time_bridge_test_support.hpp"
#include "statusbar/ptpclient/ptpclient_bridge.hpp"
#include "statusbar/ptpclient/ptpclient_bridge_test_support.hpp"
#include "statusbar/ptpclient/ptpclient_tai_translator.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_clock_sample.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <cstdlib>

using namespace statusbar;
using namespace statusbar::gptp::test_support;

namespace {

using realtime::MonotonicRawClock;
using realtime::Nanoseconds;
using realtime::UNBOUNDED_ACCURACY;
using realtime::UtcClock;

constexpr int64_t SECOND = 1'000'000'000;

constexpr auto raw_at(int64_t const ns) -> MonotonicRawClock::time_point
{
    return MonotonicRawClock::from_ns(ns);
}

/// The system clock read at RAW @p raw_ns as @p utc_ns, known to @p accuracy_ns.
constexpr auto pair_of(int64_t const raw_ns, int64_t const utc_ns, int64_t const accuracy_ns, uint64_t const epoch = 0)
    -> realtime::ClockSample<UtcClock>
{
    return {
        .raw = raw_at(raw_ns),
        .reading = {.time = UtcClock::from_ns(utc_ns), .accuracy = Nanoseconds{accuracy_ns}, .epoch = epoch}};
}

// Two errors that may each be at their worst add; one that claims nothing leaves nothing claimed.
static_assert(udptun::accuracy_sum(Nanoseconds{300}, Nanoseconds{50}) == Nanoseconds{350});
static_assert(udptun::accuracy_sum(Nanoseconds{0}, Nanoseconds{0}) == Nanoseconds{0});
static_assert(udptun::accuracy_sum(UNBOUNDED_ACCURACY, Nanoseconds{50}) == UNBOUNDED_ACCURACY);
static_assert(udptun::accuracy_sum(Nanoseconds{50}, UNBOUNDED_ACCURACY) == UNBOUNDED_ACCURACY);
static_assert(udptun::accuracy_sum(Nanoseconds{-1}, Nanoseconds{50}) == UNBOUNDED_ACCURACY);
static_assert(udptun::accuracy_sum(Nanoseconds{50}, Nanoseconds{-1}) == UNBOUNDED_ACCURACY);
static_assert(udptun::accuracy_sum(Nanoseconds::max() - Nanoseconds{10}, Nanoseconds{50}) == UNBOUNDED_ACCURACY);
static_assert(udptun::accuracy_sum(UNBOUNDED_ACCURACY, Nanoseconds{0}) == UNBOUNDED_ACCURACY);
static_assert(udptun::accuracy_sum(Nanoseconds{0}, UNBOUNDED_ACCURACY) == UNBOUNDED_ACCURACY);

// A time taken as the wire's keeps its count, its error and its timeline.
static_assert(
    udptun::as_wire_time(realtime::BoundedTime<UtcClock>{.time = UtcClock::from_ns(77), .accuracy = Nanoseconds{5}, .epoch = 9}) ==
    udptun::BoundedWireTime{.time = udptun::WireTimeline::from_ns(77), .accuracy = Nanoseconds{5}, .epoch = 9});

}  // namespace

// Before its owner has told it a pair, the system clock line knows no time and claims nothing.
TEST(wire_system_clock, no_pair_is_no_time_and_no_claim)
{
    udptun::SystemClockLine const line{};
    EXPECT_FALSE(line.has_pair());
    auto const utc = line.utc(raw_at(5 * SECOND));
    EXPECT_EQ(UtcClock::to_ns(utc.time), int64_t{0});
    EXPECT_FALSE(utc.is_bounded());
}

// At the pair's own instant the time is the pair's, with the pair's error and timeline.
TEST(wire_system_clock, at_the_pair_the_time_is_the_pairs)
{
    udptun::SystemClockLine line{};
    line.tell(pair_of(100 * SECOND, 1'700'000'000 * SECOND, 2'500, 4));
    EXPECT_TRUE(line.has_pair());
    auto const utc = line.utc(raw_at(100 * SECOND));
    EXPECT_EQ(UtcClock::to_ns(utc.time), 1'700'000'000 * SECOND);
    EXPECT_EQ(utc.accuracy.count(), int64_t{2'500});
    EXPECT_EQ(utc.epoch, uint64_t{4});
}

// Away from the pair the time moves with RAW, and the error grows at 1000 ppm of the distance,
// the same after the pair and before it.
TEST(wire_system_clock, away_from_the_pair_the_error_grows_with_the_distance)
{
    udptun::SystemClockLine line{};
    line.tell(pair_of(100 * SECOND, 1'700'000'000 * SECOND, 2'500));
    auto const later = line.utc(raw_at((100 * SECOND) + 1'000'000));
    EXPECT_EQ(UtcClock::to_ns(later.time), (1'700'000'000 * SECOND) + 1'000'000);
    EXPECT_EQ(later.accuracy.count(), int64_t{2'500 + 1'000});
    auto const earlier = line.utc(raw_at((100 * SECOND) - 3'000'000));
    EXPECT_EQ(UtcClock::to_ns(earlier.time), (1'700'000'000 * SECOND) - 3'000'000);
    EXPECT_EQ(earlier.accuracy.count(), int64_t{2'500 + 3'000});
}

// A newer pair replaces the older, and reset() forgets it.
TEST(wire_system_clock, a_new_pair_replaces_the_old_and_reset_forgets)
{
    udptun::SystemClockLine line{};
    line.tell(pair_of(100 * SECOND, 1'700'000'000 * SECOND, 2'500));
    line.tell(pair_of(101 * SECOND, (1'700'000'001 * SECOND) + 40'000, 900));
    auto const utc = line.utc(raw_at(101 * SECOND));
    EXPECT_EQ(UtcClock::to_ns(utc.time), (1'700'000'001 * SECOND) + 40'000);
    EXPECT_EQ(utc.accuracy.count(), int64_t{900});
    line.reset();
    EXPECT_FALSE(line.has_pair());
    EXPECT_FALSE(line.utc(raw_at(101 * SECOND)).is_bounded());
}

// A pair that claims nothing gives a time that claims nothing, however near.
TEST(wire_system_clock, a_pair_that_claims_nothing_gives_a_time_that_claims_nothing)
{
    udptun::SystemClockLine line{};
    line.tell(pair_of(100 * SECOND, 1'700'000'000 * SECOND, UNBOUNDED_ACCURACY.count()));
    auto const utc = line.utc(raw_at(100 * SECOND));
    EXPECT_EQ(UtcClock::to_ns(utc.time), 1'700'000'000 * SECOND);
    EXPECT_FALSE(utc.is_bounded());
    // A negative error is no claim either, and what the distance adds does not make it one.
    line.tell(pair_of(100 * SECOND, 1'700'000'000 * SECOND, -1));
    EXPECT_FALSE(line.utc(raw_at(100 * SECOND)).is_bounded());
    EXPECT_FALSE(line.utc(raw_at((100 * SECOND) + 1'000'000)).is_bounded());
}

// An instant that cannot be reached from the pair gives the pair's time and claims nothing.
TEST(wire_system_clock, an_instant_out_of_reach_claims_nothing)
{
    udptun::SystemClockLine line{};
    line.tell(pair_of(INT64_MIN + 10, 1'700'000'000 * SECOND, 2'500));
    auto const too_far = line.utc(raw_at(INT64_MAX - 10));
    EXPECT_EQ(UtcClock::to_ns(too_far.time), 1'700'000'000 * SECOND);
    EXPECT_FALSE(too_far.is_bounded());
    line.tell(pair_of(0, INT64_MAX - 100, 2'500));
    auto const past_the_end = line.utc(raw_at(1'000));
    EXPECT_EQ(UtcClock::to_ns(past_the_end.time), INT64_MAX - 100);
    EXPECT_FALSE(past_the_end.is_bounded());
}

// The system clock line as a wire clock: UTC as it is, or moved by TAI minus UTC, with the error kept.
TEST(wire_system_clock, the_wire_line_is_the_system_clock_moved_by_the_offset)
{
    udptun::SystemClockLine system{};
    udptun::WireClock const utc_wire{.line = udptun::make_system_clock_line(system)};
    udptun::WireClock const tai_wire{.line = udptun::make_system_clock_line(system, Nanoseconds{37 * SECOND})};
    EXPECT_FALSE(utc_wire.wire(raw_at(100 * SECOND)).is_bounded());
    system.tell(pair_of(100 * SECOND, 1'700'000'000 * SECOND, 2'500, 4));
    auto const utc = utc_wire.wire(raw_at((100 * SECOND) + 2'000'000));
    EXPECT_EQ(udptun::WireTimeline::to_ns(utc.time), (1'700'000'000 * SECOND) + 2'000'000);
    EXPECT_EQ(utc.accuracy.count(), int64_t{2'500 + 2'000});
    EXPECT_EQ(utc.epoch, uint64_t{4});
    auto const tai = tai_wire.wire(raw_at(100 * SECOND));
    EXPECT_EQ(udptun::WireTimeline::to_ns(tai.time), 1'700'000'037 * SECOND);
    EXPECT_EQ(tai.accuracy.count(), int64_t{2'500});
    // The counted form answers through the same line.
    EXPECT_EQ(tai_wire.wire_ns(100 * SECOND), 1'700'000'037 * SECOND);
    // An offset that cannot be added leaves the system clock's time and claims nothing.
    udptun::WireClock const broken{.line = udptun::make_system_clock_line(system, Nanoseconds::max())};
    auto const none = broken.wire(raw_at(100 * SECOND));
    EXPECT_EQ(udptun::WireTimeline::to_ns(none.time), 1'700'000'000 * SECOND);
    EXPECT_FALSE(none.is_bounded());
}

// A clock that has only the counted translator answers wire() through it and claims no accuracy.
TEST(wire_clock, a_counted_translator_answers_the_typed_form_with_no_claim)
{
    udptun::WireClock const clock{.translate = [](int64_t const mraw_ns) noexcept -> int64_t { return mraw_ns + 900'000; }};
    auto const wire = clock.wire(raw_at(500'000));
    EXPECT_EQ(udptun::WireTimeline::to_ns(wire.time), int64_t{1'400'000});
    EXPECT_FALSE(wire.is_bounded());
    EXPECT_EQ(clock.wire_ns(500'000), int64_t{1'400'000});
}

// With both set, each form answers through its own.
TEST(wire_clock, with_both_set_each_form_uses_its_own)
{
    udptun::WireClock const clock{
        .translate = [](int64_t const mraw_ns) noexcept -> int64_t { return mraw_ns + 1; },
        .line = [](MonotonicRawClock::time_point const raw) noexcept -> udptun::BoundedWireTime {
            return {
                .time = udptun::WireTimeline::from_ns(MonotonicRawClock::to_ns(raw) + 2), .accuracy = Nanoseconds{7}, .epoch = 3};
        }};
    EXPECT_EQ(clock.wire_ns(100), int64_t{101});
    EXPECT_EQ(udptun::WireTimeline::to_ns(clock.wire(raw_at(100)).time), int64_t{102});
    EXPECT_EQ(clock.wire(raw_at(100)).accuracy.count(), int64_t{7});
    EXPECT_EQ(clock.wire(raw_at(100)).epoch, uint64_t{3});
}

// The gPTP slave's line gives the count the counted translator gives, with the offset line's own
// error and timeline at that instant.
TEST(wire_clock, gptp_slave_line_is_the_translator_with_the_lines_error)
{
    gptp::GptpTimeBridge bridge{};
    int64_t master = 1'000'000'000'000;
    int64_t app = 50'000'000'000;
    for (int i = 0; i < 32; ++i) {
        master += 125'000'000;
        app += 125'006'250;
        anchor(bridge, app, master);
    }
    udptun::WireClock const typed{.line = udptun::make_gptp_slave_line(bridge)};
    auto translator = udptun::make_gptp_slave_translator(bridge);
    int64_t const later = app + 100'000'000;
    auto const on_line = bridge.gptp_offset_line().load().to_other(raw_at(later));
    auto const wire = typed.wire(raw_at(later));
    EXPECT_EQ(udptun::WireTimeline::to_ns(wire.time), translator(later));
    EXPECT_TRUE(wire.accuracy == on_line.accuracy);
    EXPECT_EQ(wire.epoch, on_line.epoch);
    EXPECT_EQ(typed.wire_ns(later), translator(later));
}

// The ptp4l line gives the count the counted translator gives, with the PHC line's own error.
TEST(wire_clock, ptp4l_line_is_the_translator_with_the_lines_error)
{
    namespace told = statusbar::ptpclient::test_support;
    ptpclient::PtpTimeBridge bridge{};
    auto state = bridge.begin_told_sampling(told::told_params());
    told::ToldPhc phc{.ppm = 37};
    told::feed(bridge, state, phc, 64);
    udptun::WireClock const typed{.line = udptun::make_ptp4l_line(bridge)};
    auto translator = udptun::make_ptp4l_translator(bridge);
    auto const on_line = bridge.phc_line().load().to_other(told::raw(phc.raw_ns));
    auto const wire = typed.wire(told::raw(phc.raw_ns));
    EXPECT_EQ(udptun::WireTimeline::to_ns(wire.time), translator(phc.raw_ns));
    EXPECT_TRUE(wire.accuracy == on_line.accuracy);
    EXPECT_TRUE(wire.is_bounded());
    EXPECT_EQ(wire.epoch, on_line.epoch);
}

// The GPS-TAI line: before the mapping has a pair the time is the master's own and nothing is
// claimed. After, the count is the one the counted mapping gives, and the error is the master's
// and the mapping's together.
TEST(wire_clock, gps_tai_line_is_the_mapping_on_the_master_with_both_errors)
{
    constexpr int64_t MASTER_AHEAD = 5'000 * SECOND;
    constexpr int64_t UTC_AT_ZERO = 1'700'000'000 * SECOND;
    udptun::WireClock const master{.line = [](MonotonicRawClock::time_point const raw) noexcept -> udptun::BoundedWireTime {
        return {
            .time = udptun::WireTimeline::from_ns(MonotonicRawClock::to_ns(raw) + MASTER_AHEAD),
            .accuracy = Nanoseconds{400},
            .epoch = 2};
    }};
    ptpclient::GpsTaiTranslator mapping{ptpclient::GpsTaiTranslator::Config{.tai_minus_utc_ns = 37 * SECOND}};
    udptun::WireClock const tai_wire{.line = udptun::make_gps_tai_line(master, mapping)};

    auto const before = tai_wire.wire(raw_at(10 * SECOND));
    EXPECT_EQ(udptun::WireTimeline::to_ns(before.time), (10 * SECOND) + MASTER_AHEAD);
    EXPECT_FALSE(before.is_bounded());
    EXPECT_EQ(before.epoch, uint64_t{2});

    ptpclient::GpsTaiPairQuality const quality{.accuracy = Nanoseconds{50'000}, .drift_bound_ppb = 15'000, .epoch = 6};
    int64_t raw_ns = 10 * SECOND;
    for (int i = 0; i < 40; ++i) {
        raw_ns += 250'000'000;
        auto const fed = mapping.add_sample(master.wire(raw_at(raw_ns)).time, UtcClock::from_ns(UTC_AT_ZERO + raw_ns), quality);
        EXPECT_TRUE(fed.has_value());
    }
    int64_t const asked = raw_ns + 100'000'000;
    auto const tai = mapping.tai(master.wire(raw_at(asked)).time);
    EXPECT_TRUE(tai.has_value() && tai->is_bounded());
    auto const wire = tai_wire.wire(raw_at(asked));
    EXPECT_EQ(udptun::WireTimeline::to_ns(wire.time), mapping.tai_ns(asked + MASTER_AHEAD));
    EXPECT_EQ(udptun::WireTimeline::to_ns(wire.time), UTC_AT_ZERO + asked + (37 * SECOND));
    EXPECT_TRUE(wire.accuracy == (tai->accuracy + Nanoseconds{400}));
    EXPECT_TRUE(wire.accuracy > Nanoseconds{50'400});
    EXPECT_EQ(wire.epoch, uint64_t{6});
}

TEST(wire_clock, empty_translator_falls_back_to_realtime)
{
    udptun::WireClock clock{};
    EXPECT_FALSE(static_cast<bool>(clock.translate));

    int64_t const before = udptun::realtime_ns();
    int64_t const w = clock.wire_ns(/*mraw_ns=*/12345);
    int64_t const after = udptun::realtime_ns();

    EXPECT_TRUE(w >= before);
    EXPECT_TRUE(w <= after);
}

TEST(wire_clock, gptp_slave_translator_forwards_to_to_gptp)
{
    gptp::GptpTimeBridge bridge{};
    constexpr int64_t app_anchor = 100'000;
    constexpr int64_t master_anchor = 1'000'000;
    bridge.get_app_time_ns = []() noexcept { return app_anchor; };
    anchor(bridge, /*sync_rx_app_ns=*/app_anchor, /*tx_master_ns=*/master_anchor);

    constexpr int64_t expected_offset = master_anchor - app_anchor;  // 900'000

    udptun::WireClock clock{.translate = udptun::make_gptp_slave_translator(bridge)};
    EXPECT_TRUE(static_cast<bool>(clock.translate));
    EXPECT_EQ(clock.wire_ns(0), expected_offset);
    EXPECT_EQ(clock.wire_ns(500'000), 500'000 + expected_offset);
    EXPECT_EQ(clock.wire_ns(-1'000'000), -1'000'000 + expected_offset);
}

// The ptp4l translator is the bridge's primary PHC<->RAW line applied to
// the RAW instant it is given, nothing else: with a default-constructed
// PtpTimeBridge (rate=1.0, offset=0) it is the identity, exactly, and it
// reads no clock of its own, so two calls with the same input agree.
// The gPTP slave's translator is the bridge's offset-only line: with a rate
// fitted (an app clock 50 ppm fast of master) it reads what to_gptp() does,
// and not what the rated line reads 100 ms past the last Sync, 5 us away.
TEST(wire_clock, gptp_slave_translator_follows_the_offset_line_not_the_rated_one)
{
    gptp::GptpTimeBridge bridge{};
    int64_t master = 1'000'000'000'000;
    int64_t app = 50'000'000'000;
    for (int i = 0; i < 32; ++i) {
        master += 125'000'000;
        app += 125'006'250;
        anchor(bridge, app, master);
    }
    auto translator = udptun::make_gptp_slave_translator(bridge);
    int64_t const later = app + 100'000'000;
    EXPECT_EQ(translator(later), to_gptp_ns(bridge, later));
    EXPECT_EQ(
        translator(later),
        realtime::GptpClock0::to_ns(bridge.gptp_offset_line().load().to_other(realtime::MonotonicRawClock::from_ns(later)).time));
    EXPECT_TRUE(std::abs(translator(later) - to_gptp_rated_ns(bridge, later)) > 4'000);
}

TEST(wire_clock, ptp4l_translator_is_the_bridge_raw_line)
{
    ptpclient::PtpTimeBridge bridge{};

    auto translator = udptun::make_ptp4l_translator(bridge);

    EXPECT_EQ(translator(0), 0);
    EXPECT_EQ(translator(1'000'000), 1'000'000);
    EXPECT_EQ(translator(1'000'000 + 50'000), 1'050'000);
    EXPECT_EQ(translator(-1'000'000), -1'000'000);

    int64_t const mraw_now = udptun::monotonic_raw_ns();
    EXPECT_EQ(translator(mraw_now), bridge.from_raw_ns(mraw_now));
    EXPECT_EQ(translator(mraw_now), translator(mraw_now));
}

// After a fit the translator reads the bridge's PHC line, and is within a
// nanosecond of the bare conversion, which rounds apart from it by that.
TEST(wire_clock, ptp4l_translator_follows_the_bridges_phc_line)
{
    namespace told = statusbar::ptpclient::test_support;
    ptpclient::PtpTimeBridge bridge{};
    auto state = bridge.begin_told_sampling(told::told_params());
    told::ToldPhc phc{.ppm = 37};
    told::feed(bridge, state, phc, 64);

    auto translator = udptun::make_ptp4l_translator(bridge);
    int64_t const on_line = realtime::GptpClock0::to_ns(bridge.phc_line().load().to_other(told::raw(phc.raw_ns)).time);
    EXPECT_EQ(translator(phc.raw_ns), on_line);
    EXPECT_TRUE(std::abs(translator(phc.raw_ns) - bridge.from_raw_ns(phc.raw_ns)) <= 1);
    EXPECT_TRUE(std::abs(translator(phc.raw_ns) - phc.phc_ns) <= 1);
}

TEST_MAIN(statusbar_udptun, udptun_wire_clock_test)
