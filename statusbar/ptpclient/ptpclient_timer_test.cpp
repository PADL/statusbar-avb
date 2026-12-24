// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file ptpclient_timer_test.cpp
/// @brief What a PtpTimer is made with. No timer is started here: the thread, the sleep and the
/// wakes are tried in ptpclient_bridge_functional_test.cpp.

#include "statusbar/ptpclient/ptpclient_timer.hpp"

#include "statusbar/ptpclient/ptpclient_base.hpp"
#include "statusbar/ptpclient/ptpclient_bridge.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <type_traits>

using namespace statusbar::ptpclient;
using statusbar::realtime::Nanoseconds;

namespace {

constexpr auto NO_WAKE = [](statusbar::StatusValue<TimerWakeInfo> const&) {};

template <typename T>
concept MadeWithoutAPeriod = requires { T{.compensation = Nanoseconds{0}}; };
template <typename T>
concept MadeWithAPeriod = requires { T{.period = Nanoseconds{1'000'000}}; };
template <typename T>
concept MadeWithACountForAPeriod = requires { T{.period = 1'000'000}; };

// The period has to be given, and as a length of time: a bare count is not one.
static_assert(MadeWithAPeriod<PtpTimerParams>);
static_assert(!MadeWithoutAPeriod<PtpTimerParams>);
static_assert(!MadeWithACountForAPeriod<PtpTimerParams>);
static_assert(!std::is_default_constructible_v<PtpTimerParams>);

}  // namespace

// A timer made with its period alone compensates nothing, runs at realtime priority and is pinned
// to no CPU.
TEST(ptp_timer_params, a_period_alone_leaves_the_rest_at_what_the_struct_says)
{
    PtpTimeBridge bridge;
    auto const timer = make_ptp_timer(bridge, {.period = std::chrono::microseconds{125}}, NO_WAKE);
    EXPECT_EQ(timer.period().count(), int64_t{125'000});
    EXPECT_EQ(timer.period_ns(), int64_t{125'000});
    EXPECT_EQ(timer.compensation().count(), int64_t{0});
    EXPECT_TRUE(timer.realtime_enabled());
    EXPECT_FALSE(timer.cpu().has_value());
    EXPECT_FALSE(timer.is_running());
}

// Each value given by name is the one the timer has.
TEST(ptp_timer_params, each_value_given_is_the_one_the_timer_has)
{
    PtpTimeBridge bridge;
    auto const timer = make_ptp_timer(
        bridge,
        {.period = Nanoseconds{1'000'000}, .compensation = Nanoseconds{-40'000}, .realtime_priority = false, .cpu = 2},
        NO_WAKE);
    EXPECT_EQ(timer.period().count(), int64_t{1'000'000});
    EXPECT_EQ(timer.compensation().count(), int64_t{-40'000});
    EXPECT_EQ(timer.compensation_ns(), int64_t{-40'000});
    EXPECT_FALSE(timer.realtime_enabled());
    EXPECT_TRUE(timer.cpu() == 2);
}

// A CPU below zero is none, as a configuration writes it, and CPU 0 is a CPU.
TEST(ptp_timer_params, a_cpu_below_zero_is_none_and_cpu_zero_is_a_cpu)
{
    PtpTimeBridge bridge;
    int const from_config = -1;
    EXPECT_FALSE(make_ptp_timer(bridge, {.period = Nanoseconds{1'000'000}, .cpu = from_config}, NO_WAKE).cpu().has_value());
    EXPECT_TRUE(make_ptp_timer(bridge, {.period = Nanoseconds{1'000'000}, .cpu = 0}, NO_WAKE).cpu() == 0);
    EXPECT_FALSE(make_ptp_timer(bridge, {.period = Nanoseconds{1'000'000}, .cpu = std::nullopt}, NO_WAKE).cpu().has_value());
}

// The form that takes its values in a row makes the same timer.
TEST(ptp_timer_params, the_form_with_values_in_a_row_makes_the_same_timer)
{
    PtpTimeBridge bridge;
    auto const in_a_row = make_ptp_timer(bridge, 250'000, NO_WAKE, -5'000, false, 1);
    auto const by_name = make_ptp_timer(
        bridge,
        {.period = Nanoseconds{250'000}, .compensation = Nanoseconds{-5'000}, .realtime_priority = false, .cpu = 1},
        NO_WAKE);
    EXPECT_TRUE(in_a_row.period() == by_name.period());
    EXPECT_TRUE(in_a_row.compensation() == by_name.compensation());
    EXPECT_TRUE(in_a_row.realtime_enabled() == by_name.realtime_enabled());
    EXPECT_TRUE(in_a_row.cpu() == by_name.cpu());
    // The old form pins to CPU 3 unless told; the new one pins nowhere unless told.
    EXPECT_TRUE(make_ptp_timer(bridge, 250'000, NO_WAKE).cpu() == 3);
}

// A period of zero or below is refused at start(), and no thread is made.
TEST(ptp_timer_params, a_period_not_above_zero_is_refused_at_start)
{
    PtpTimeBridge bridge;
    for (int64_t const period : {int64_t{0}, int64_t{-1'000'000}}) {
        auto timer = make_ptp_timer(bridge, {.period = Nanoseconds{period}}, NO_WAKE);
        auto const started = timer.start();
        EXPECT_TRUE(!started.has_value() && (started.error() == PtpError::invalid_period));
        EXPECT_FALSE(timer.is_running());
    }
}

TEST_MAIN(statusbar_ptpclient, ptpclient_timer_test)
