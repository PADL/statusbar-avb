// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file udptun_time_reference_test.cpp
/// @brief The menu of time references a program offers, and the system clock as one of them, on
/// made-up time.

#include "statusbar/udptun/udptun_time_reference.hpp"

#include "statusbar/realtime/realtime.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/udptun/udptun_ptp4l_reference.hpp"
#include "statusbar/udptun/udptun_system_clock_reference.hpp"
#include "statusbar/udptun/udptun_time_reference_test_support.hpp"

#include <cstdint>
#include <memory>
#include <system_error>
#include <utility>

using namespace statusbar;

namespace {

using realtime::MonotonicRawClock;
using realtime::Nanoseconds;

constexpr int64_t SECOND = 1'000'000'000;
constexpr int64_t MILLISECOND = 1'000'000;
constexpr int64_t UTC_AHEAD = 1'700'000'000 * SECOND;

constexpr auto raw_at(int64_t const ns) -> MonotonicRawClock::time_point
{
    return MonotonicRawClock::from_ns(ns);
}

/// A maker of a made-up reference whose wire time is @p ahead ns ahead of RAW.
auto maker_of(int64_t const ahead) -> udptun::TimeReferenceMenu::Maker
{
    return [ahead]() -> StatusValue<std::unique_ptr<udptun::TimeReference>> {
        auto reference = std::make_unique<udptun::MadeUpReference>();
        reference->ahead_of_raw = Nanoseconds{ahead};
        return reference;
    };
}

/// A system clock reference over a made-up clock, with the clock kept in reach.
struct SystemUnderTest
{
    udptun::MadeUpSystemClock* clock{nullptr};
    std::unique_ptr<udptun::SystemClockReference> reference{};

    explicit SystemUnderTest(udptun::SystemClockReferenceSettings const& settings = {})
    {
        auto made_up = std::make_unique<udptun::MadeUpSystemClock>();
        clock = made_up.get();
        clock->utc_ahead_of_raw = Nanoseconds{UTC_AHEAD};
        reference = std::make_unique<udptun::SystemClockReference>(std::move(made_up), settings);
    }
};

}  // namespace

TEST(time_reference_menu, a_name_that_was_offered_makes_its_reference)
{
    udptun::TimeReferenceMenu menu{};
    menu.offer("first", maker_of(10));
    menu.offer("second", maker_of(20));
    EXPECT_TRUE(menu.offers("first"));
    EXPECT_TRUE(menu.offers("second"));
    auto made = menu.make("second");
    EXPECT_TRUE(made.has_value());
    EXPECT_EQ(udptun::WireTimeline::to_ns((*made)->wire(raw_at(5)).time), int64_t{25});
}

TEST(time_reference_menu, a_name_that_was_not_offered_is_not_supported_and_the_names_say_what_is)
{
    udptun::TimeReferenceMenu menu{};
    EXPECT_EQ(menu.names(), std::string{});
    menu.offer("first", maker_of(10));
    menu.offer("second", maker_of(20));
    EXPECT_FALSE(menu.offers("third"));
    EXPECT_FALSE(menu.offers("firs"));
    EXPECT_FALSE(menu.offers(""));
    auto made = menu.make("third");
    EXPECT_FALSE(made.has_value());
    EXPECT_TRUE(made.error() == std::make_error_code(std::errc::not_supported));
    EXPECT_EQ(menu.names(), std::string{"first, second"});
}

TEST(time_reference_menu, a_name_offered_twice_keeps_its_first_maker)
{
    udptun::TimeReferenceMenu menu{};
    menu.offer("first", maker_of(10));
    menu.offer("first", maker_of(99));
    EXPECT_EQ(menu.names(), std::string{"first"});
    auto made = menu.make("first");
    EXPECT_TRUE(made.has_value());
    EXPECT_EQ(udptun::WireTimeline::to_ns((*made)->wire(raw_at(0)).time), int64_t{10});
}

TEST(time_reference_menu, a_makers_error_is_the_menus)
{
    udptun::TimeReferenceMenu menu{};
    menu.offer("broken", []() -> StatusValue<std::unique_ptr<udptun::TimeReference>> {
        return std::unexpected{std::make_error_code(std::errc::io_error)};
    });
    auto made = menu.make("broken");
    EXPECT_FALSE(made.has_value());
    EXPECT_TRUE(made.error() == std::make_error_code(std::errc::io_error));
}

TEST(time_reference_menu, the_system_clock_is_offered_as_realtime)
{
    udptun::TimeReferenceMenu menu{};
    udptun::SystemClockReferenceSettings const settings{};
    udptun::offer_system_clock_reference(menu, settings);
    EXPECT_TRUE(menu.offers("realtime"));
    EXPECT_EQ(menu.names(), std::string{"realtime"});
}

// One pass of the loop that owns the reference, at RAW instant @p ns: the made-up clock reads
// that instant, and the reference is served there.
void pass_at(SystemUnderTest& sut, int64_t const ns)
{
    sut.clock->raw = raw_at(ns);
    sut.reference->service(raw_at(ns));
}

// Passes every 50 ms from @p from_ns up to and not including @p to_ns.
void passes(SystemUnderTest& sut, int64_t const from_ns, int64_t const to_ns)
{
    for (int64_t ns = from_ns; ns < to_ns; ns += 50 * MILLISECOND) {
        pass_at(sut, ns);
    }
}

// The system clock reference has no master link. It takes a pair at its first pass and then one
// every quarter second, and is ready with the third.
TEST(system_clock_reference, it_is_ready_after_three_pairs_a_quarter_second_apart)
{
    SystemUnderTest sut{};
    EXPECT_EQ(sut.reference->name(), std::string_view{"realtime"});
    EXPECT_TRUE(sut.reference->wait_on().empty());
    EXPECT_FALSE(sut.reference->ready());
    EXPECT_FALSE(sut.reference->quality().mapping_settled);

    pass_at(sut, 100 * SECOND);
    EXPECT_FALSE(sut.reference->ready());
    int const read_at_first = sut.clock->pairs_read;
    pass_at(sut, (100 * SECOND) + (249 * MILLISECOND));
    EXPECT_EQ(sut.clock->pairs_read, read_at_first);
    pass_at(sut, (100 * SECOND) + (250 * MILLISECOND));
    EXPECT_EQ(sut.clock->pairs_read, read_at_first + 1);
    EXPECT_FALSE(sut.reference->ready());
    EXPECT_TRUE(sut.reference->quality().mapping_settled);
    pass_at(sut, (100 * SECOND) + (499 * MILLISECOND));
    EXPECT_FALSE(sut.reference->ready());
    pass_at(sut, (100 * SECOND) + (500 * MILLISECOND));
    EXPECT_TRUE(sut.reference->ready());
}

// The wire time is the system clock's at the instant asked for, carried there from what the
// pairs taught: asking for it reads no clock.
TEST(system_clock_reference, the_wire_time_is_the_system_clocks_and_asking_reads_no_clock)
{
    SystemUnderTest sut{};
    passes(sut, 100 * SECOND, 110 * SECOND);
    int const read_before = sut.clock->pairs_read;

    auto const now = sut.reference->wire(raw_at(110 * SECOND));
    EXPECT_EQ(udptun::WireTimeline::to_ns(now.time), UTC_AHEAD + (110 * SECOND));
    EXPECT_FALSE(now.accuracy == realtime::UNBOUNDED_ACCURACY);
    EXPECT_EQ(now.epoch, uint64_t{0});
    auto const earlier = sut.reference->wire(raw_at((110 * SECOND) - 250'000));
    EXPECT_EQ(udptun::WireTimeline::to_ns(earlier.time), UTC_AHEAD + (110 * SECOND) - 250'000);
    EXPECT_EQ(sut.clock->pairs_read, read_before);
}

TEST(system_clock_reference, its_quality_is_the_system_clocks_and_it_has_no_link)
{
    SystemUnderTest sut{{.holdover_drift_ppb = 2'000, .fixed_error = Nanoseconds{300}}};
    sut.clock->report = {.synchronized = true, .max_error = Nanoseconds{5'000}};
    passes(sut, 100 * SECOND, 101 * SECOND);

    auto const quality = sut.reference->quality();
    EXPECT_FALSE(quality.has_link);
    EXPECT_TRUE(quality.tracks_utc);
    EXPECT_FALSE(quality.line_overruns.has_value());
    EXPECT_EQ(quality.mapping_self_corrections, uint64_t{0});
    EXPECT_EQ(quality.mapping_steps, uint64_t{0});
    EXPECT_EQ(quality.mapping_far_pairs, uint64_t{0});
    EXPECT_TRUE(quality.mapping_settled);
    EXPECT_EQ(quality.utc.bound_at_sync.count(), int64_t{5'300});
    EXPECT_EQ(quality.utc.drift_bound_ppb, uint32_t{2'000});
    EXPECT_EQ(quality.utc.epoch, uint64_t{0});
}

// A system clock set 5 ms ahead: two pairs change nothing, and the third makes the step. The
// wire time is then on a new timeline, which the quality names too, and 5 ms ahead.
TEST(system_clock_reference, a_step_of_the_system_clock_is_a_new_timeline)
{
    SystemUnderTest sut{};
    passes(sut, 100 * SECOND, 110 * SECOND);
    sut.clock->utc_ahead_of_raw = Nanoseconds{UTC_AHEAD + (5 * MILLISECOND)};

    passes(sut, 110 * SECOND, (110 * SECOND) + (500 * MILLISECOND));
    auto const coasting = sut.reference->wire(raw_at((110 * SECOND) + (400 * MILLISECOND)));
    EXPECT_EQ(coasting.epoch, uint64_t{0});
    EXPECT_EQ(udptun::WireTimeline::to_ns(coasting.time), UTC_AHEAD + (110 * SECOND) + (400 * MILLISECOND));
    EXPECT_EQ(sut.reference->quality().mapping_far_pairs, uint64_t{2});
    EXPECT_TRUE(sut.reference->quality().mapping_settled);

    passes(sut, (110 * SECOND) + (500 * MILLISECOND), 111 * SECOND);
    auto const stepped = sut.reference->wire(raw_at(111 * SECOND));
    EXPECT_EQ(stepped.epoch, uint64_t{1});
    EXPECT_EQ(udptun::WireTimeline::to_ns(stepped.time), UTC_AHEAD + (5 * MILLISECOND) + (111 * SECOND));
    auto const quality = sut.reference->quality();
    EXPECT_EQ(quality.mapping_steps, uint64_t{1});
    EXPECT_EQ(quality.utc.epoch, uint64_t{1});
    EXPECT_TRUE(quality.mapping_settled);
}

// A system clock on the move, 20 ms further off at each pair: from the third pair the reference
// says its mapping is not settled, and its wire time claims nothing.
TEST(system_clock_reference, a_system_clock_on_the_move_is_not_settled)
{
    SystemUnderTest sut{};
    passes(sut, 100 * SECOND, 110 * SECOND);
    for (int pair = 1; pair <= 6; ++pair) {
        sut.clock->utc_ahead_of_raw = Nanoseconds{UTC_AHEAD + ((20 * MILLISECOND) * pair)};
        pass_at(sut, (110 * SECOND) + ((250 * MILLISECOND) * (pair - 1)));
        EXPECT_EQ(sut.reference->quality().mapping_settled, pair < 3);
    }
    EXPECT_TRUE(sut.reference->wire(raw_at(112 * SECOND)).accuracy == realtime::UNBOUNDED_ACCURACY);
    EXPECT_EQ(sut.reference->quality().mapping_steps, uint64_t{0});
}

// With an offset the wire time is the system clock's moved by it, as TAI is, and the name says so.
TEST(system_clock_reference, with_an_offset_the_wire_time_is_moved_and_the_name_says_so)
{
    SystemUnderTest sut{{.wire_offset = Nanoseconds{37 * SECOND}}};
    EXPECT_EQ(sut.reference->name(), std::string_view{"gps-tai over realtime"});
    passes(sut, 100 * SECOND, 110 * SECOND);
    auto const now = sut.reference->wire(raw_at(110 * SECOND));
    EXPECT_EQ(udptun::WireTimeline::to_ns(now.time), UTC_AHEAD + (37 * SECOND) + (110 * SECOND));
}

// How far the last pair was from the mapping is part of what the reference says of the clock.
TEST(system_clock_reference, a_pair_off_the_mapping_widens_what_it_says_of_the_clock)
{
    SystemUnderTest sut{};
    sut.clock->report = {.synchronized = true, .max_error = Nanoseconds{5'000}};
    passes(sut, 100 * SECOND, 110 * SECOND);
    EXPECT_EQ(sut.reference->quality().utc.bound_at_sync.count(), int64_t{5'000});
    sut.clock->utc_ahead_of_raw = Nanoseconds{UTC_AHEAD + 200'000};
    pass_at(sut, 110 * SECOND);
    EXPECT_TRUE(sut.reference->quality().utc.bound_at_sync.count() >= int64_t{5'000 + 190'000});
    EXPECT_EQ(sut.reference->quality().mapping_far_pairs, uint64_t{0});
}

// The keeper updates its figure once a second, so that is how often it is asked: at the first
// pass, and then at the first pass a second or more after the last time.
TEST(system_clock_watch, the_keeper_is_asked_at_the_first_pass_and_once_a_second_after)
{
    udptun::MadeUpSystemClock clock{};
    udptun::SystemClockWatch watch{clock, {}};
    EXPECT_EQ(clock.reports_read, 0);

    watch.service(raw_at(10 * SECOND));
    EXPECT_EQ(clock.reports_read, 1);
    watch.service(raw_at((10 * SECOND) + MILLISECOND));
    watch.service(raw_at((11 * SECOND) - 1));
    EXPECT_EQ(clock.reports_read, 1);
    watch.service(raw_at(11 * SECOND));
    EXPECT_EQ(clock.reports_read, 2);
    watch.service(raw_at((11 * SECOND) + (999 * MILLISECOND)));
    EXPECT_EQ(clock.reports_read, 2);
    watch.service(raw_at(14 * SECOND));
    EXPECT_EQ(clock.reports_read, 3);
}

TEST(system_clock_watch, a_first_pass_at_the_clocks_first_instant_still_asks)
{
    udptun::MadeUpSystemClock clock{};
    udptun::SystemClockWatch watch{clock, {}};
    watch.service(raw_at(0));
    EXPECT_EQ(clock.reports_read, 1);
    watch.service(raw_at(1));
    EXPECT_EQ(clock.reports_read, 1);
}

TEST(system_clock_watch, a_time_since_the_last_ask_that_cannot_be_held_is_a_long_time)
{
    udptun::MadeUpSystemClock clock{};
    udptun::SystemClockWatch watch{clock, {}};
    watch.service(MonotonicRawClock::time_point::min());
    EXPECT_EQ(clock.reports_read, 1);
    watch.service(MonotonicRawClock::time_point::max());
    EXPECT_EQ(clock.reports_read, 2);
}

TEST(system_clock_watch, an_unsynchronized_keeper_claims_nothing)
{
    udptun::MadeUpSystemClock clock{};
    clock.report = {.synchronized = false};
    udptun::SystemClockWatch watch{clock, {}};
    watch.service(raw_at(10 * SECOND));
    EXPECT_TRUE(watch.quality().uncertainty(raw_at(10 * SECOND)) == realtime::UNBOUNDED_ACCURACY);
}

// With the PHC reference, the PHC setup's ptp.no-mlock rules the timer's memory locking too.
TEST(ptp4l_reference, the_timer_locks_memory_only_when_the_phc_setup_does)
{
    udptun::Ptp4lReferenceSettings settings{};
    settings.app.lock_memory = true;
    EXPECT_TRUE(udptun::timer_locks_memory_beside_ptp4l(settings, true));
    EXPECT_FALSE(udptun::timer_locks_memory_beside_ptp4l(settings, false));
    settings.app.lock_memory = false;
    EXPECT_FALSE(udptun::timer_locks_memory_beside_ptp4l(settings, true));
    EXPECT_FALSE(udptun::timer_locks_memory_beside_ptp4l(settings, false));
}

TEST_MAIN(statusbar_udptun, udptun_time_reference_test)
