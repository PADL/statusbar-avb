// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file udptun_time_setting_test.cpp
/// @brief Lengths of time given as settings, turned into nanoseconds: the plain cases, and what a
/// count too large to hold gives.

#include "statusbar/udptun/udptun_time_setting.hpp"

#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

using namespace statusbar;

namespace {

using realtime::Nanoseconds;
using udptun::TimeSetting;

constexpr int64_t NS_PER_MS = 1'000'000;
constexpr int64_t NS_PER_US = 1'000;
constexpr int64_t MOST = std::numeric_limits<int64_t>::max();
constexpr int64_t LEAST = std::numeric_limits<int64_t>::min();

}  // namespace

TEST(time_setting, a_count_of_a_unit_is_that_many_nanoseconds)
{
    static_assert(udptun::setting_ns(60, NS_PER_MS) == 60'000'000);
    static_assert(udptun::setting_ns(250, NS_PER_US) == 250'000);
    static_assert(udptun::setting_ns(0, NS_PER_MS) == 0);
    static_assert(udptun::setting_ns(-10, NS_PER_MS) == -10'000'000);
    static_assert(udptun::setting_ns_held(60, NS_PER_MS) == 60'000'000);
    static_assert(udptun::setting_ns_held(-10, NS_PER_MS) == -10'000'000);
}

TEST(time_setting, the_largest_count_that_fits_is_held_and_one_more_is_not)
{
    constexpr int64_t LAST_MS = MOST / NS_PER_MS;
    static_assert(udptun::setting_ns(LAST_MS, NS_PER_MS) == LAST_MS * NS_PER_MS);
    static_assert(!udptun::setting_ns(LAST_MS + 1, NS_PER_MS).has_value());
    static_assert(!udptun::setting_ns(-LAST_MS - 2, NS_PER_MS).has_value());
    static_assert(!udptun::setting_ns(MOST, NS_PER_US).has_value());
}

TEST(time_setting, a_count_that_does_not_fit_is_held_at_the_end_on_its_side_of_zero)
{
    static_assert(udptun::setting_ns_held(MOST, NS_PER_MS) == MOST);
    static_assert(udptun::setting_ns_held(LEAST, NS_PER_MS) == LEAST);
    static_assert(udptun::setting_ns_held(LEAST, -NS_PER_MS) == MOST);
    static_assert(udptun::setting_ns_held(MOST, -NS_PER_MS) == LEAST);
}

TEST(time_setting, milliseconds_as_microseconds_stop_at_the_largest_count)
{
    constexpr uint64_t LARGEST = std::numeric_limits<uint64_t>::max();
    static_assert(udptun::microseconds_from_ms(1'000) == 1'000'000);
    static_assert(udptun::microseconds_from_ms(0) == 0);
    static_assert(udptun::microseconds_from_ms(LARGEST / 1'000) == (LARGEST / 1'000) * 1'000);
    static_assert(udptun::microseconds_from_ms((LARGEST / 1'000) + 1) == LARGEST);
    static_assert(udptun::microseconds_from_ms(LARGEST) == LARGEST);
}

TEST(time_setting, a_count_with_no_sign_becomes_one_with_a_sign)
{
    static_assert(udptun::signed_count(0) == 0);
    static_assert(udptun::signed_count(100'000) == 100'000);
    static_assert(udptun::signed_count(static_cast<uint64_t>(MOST)) == MOST);
    static_assert(udptun::signed_count(static_cast<uint64_t>(MOST) + 1) == MOST);
    static_assert(udptun::signed_count(std::numeric_limits<uint64_t>::max()) == MOST);
}

TEST(time_setting, seconds_as_a_real_number_are_nanoseconds)
{
    static_assert(udptun::setting_from_seconds(0.0) == Nanoseconds{0});
    static_assert(udptun::setting_from_seconds(0.5) == Nanoseconds{500'000'000});
    static_assert(udptun::setting_from_seconds(3600.0) == Nanoseconds{3'600'000'000'000});
    static_assert(udptun::setting_from_seconds(9.2e9).has_value());
}

TEST(time_setting, seconds_that_cannot_be_a_length_of_time_are_nothing)
{
    static_assert(!udptun::setting_from_seconds(-0.001).has_value());
    static_assert(!udptun::setting_from_seconds(9.3e9).has_value());
    static_assert(!udptun::setting_from_seconds(1e300).has_value());
    static_assert(!udptun::setting_from_seconds(std::numeric_limits<double>::infinity()).has_value());
    static_assert(!udptun::setting_from_seconds(std::numeric_limits<double>::quiet_NaN()).has_value());
}

TEST(time_setting, settings_that_all_fit_name_nothing)
{
    std::array<TimeSetting, 3> const settings{{
        {.name = "worst-case-latency-ms", .count = 60, .ns_per_unit = NS_PER_MS},
        {.name = "max-clock-error-us", .count = -1, .ns_per_unit = NS_PER_US},
        {.name = "tx-interval-us", .count = 0, .ns_per_unit = NS_PER_US},
    }};
    EXPECT_FALSE(udptun::first_time_setting_out_of_range(settings).has_value());
    EXPECT_FALSE(udptun::first_time_setting_out_of_range({}).has_value());
}

TEST(time_setting, the_first_setting_that_does_not_fit_is_named)
{
    std::array<TimeSetting, 4> const settings{{
        {.name = "first", .count = 60, .ns_per_unit = NS_PER_MS},
        {.name = "second", .count = (MOST / NS_PER_MS) + 1, .ns_per_unit = NS_PER_MS},
        {.name = "third", .count = MOST, .ns_per_unit = NS_PER_US},
        {.name = "fourth", .count = 1, .ns_per_unit = NS_PER_US},
    }};
    auto const named = udptun::first_time_setting_out_of_range(settings);
    EXPECT_TRUE(named.has_value());
    EXPECT_EQ(named.value_or(std::string_view{}), std::string_view{"second"});
}

TEST_MAIN(statusbar_udptun, udptun_time_setting_test)
