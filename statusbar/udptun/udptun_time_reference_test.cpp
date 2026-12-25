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

// The system clock reference has no master link and no line for a timer, is ready at once, and
// its wire time is the system clock's at the instant asked for.
TEST(system_clock_reference, the_wire_time_is_the_system_clock_carried_to_the_instant_asked_for)
{
    SystemUnderTest sut{};
    sut.clock->raw = raw_at(100 * SECOND);
    sut.reference->service(raw_at(100 * SECOND));

    EXPECT_EQ(sut.reference->name(), std::string_view{"realtime"});
    EXPECT_TRUE(sut.reference->ready());
    EXPECT_TRUE(sut.reference->timer_line() == nullptr);
    EXPECT_TRUE(sut.reference->wait_on().empty());

    int const pairs_before = sut.clock->pairs_read;
    auto const at_pair = sut.reference->wire(raw_at(100 * SECOND));
    EXPECT_EQ(sut.clock->pairs_read, pairs_before + 1);
    EXPECT_EQ(udptun::WireTimeline::to_ns(at_pair.time), UTC_AHEAD + (100 * SECOND));

    // An instant a little before the pair is that much before on the wire.
    auto const earlier = sut.reference->wire(raw_at((100 * SECOND) - 250'000));
    EXPECT_EQ(udptun::WireTimeline::to_ns(earlier.time), UTC_AHEAD + (100 * SECOND) - 250'000);
    EXPECT_TRUE(earlier.accuracy >= at_pair.accuracy);
}

TEST(system_clock_reference, its_quality_is_the_system_clocks_and_it_has_no_link)
{
    SystemUnderTest sut{{.holdover_drift_ppb = 2'000, .fixed_error = Nanoseconds{300}}};
    sut.clock->raw = raw_at(100 * SECOND);
    sut.clock->report = {.synchronized = true, .max_error = Nanoseconds{5'000}};
    sut.reference->service(raw_at(100 * SECOND));

    auto const quality = sut.reference->quality();
    EXPECT_FALSE(quality.has_link);
    EXPECT_TRUE(quality.tracks_utc);
    EXPECT_FALSE(quality.line_overruns.has_value());
    EXPECT_EQ(quality.mapping_self_corrections, uint64_t{0});
    EXPECT_EQ(quality.utc.bound_at_sync.count(), int64_t{5'300});
    EXPECT_EQ(quality.utc.drift_bound_ppb, uint32_t{2'000});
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
