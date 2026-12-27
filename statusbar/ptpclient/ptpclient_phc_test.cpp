// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/ptpclient/ptpclient_phc.hpp"

#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <optional>
#include <print>
#include <span>
#include <string>

using namespace statusbar;
using namespace statusbar::ptpclient;

TEST(ptpclient_phc, the_narrowest_bracket_wins)
{
    std::array<PhcBracket, 4> const brackets{{
        {.before_ns = 1000, .phc_ns = 50'000, .after_ns = 1900},
        {.before_ns = 2000, .phc_ns = 51'000, .after_ns = 2300},  // 300 ns: the narrowest
        {.before_ns = 3000, .phc_ns = 52'000, .after_ns = 2000},  // disordered: skipped
        {.before_ns = 4000, .phc_ns = 53'000, .after_ns = 4400},
    }};
    auto const best = narrowest_bracket(brackets);
    EXPECT_TRUE(best.has_value());
    EXPECT_EQ(best->raw_ns, int64_t{2150});
    EXPECT_EQ(best->phc_ns, int64_t{51'000});
    EXPECT_EQ(best->width_ns, int64_t{300});
    // the first of equally narrow brackets
    std::array<PhcBracket, 2> const tie{
        {{.before_ns = 0, .phc_ns = 7, .after_ns = 10}, {.before_ns = 20, .phc_ns = 8, .after_ns = 30}}};
    EXPECT_EQ(narrowest_bracket(tie).value_or(PhcReading{}).phc_ns, int64_t{7});
    EXPECT_FALSE(narrowest_bracket({}).has_value());
    EXPECT_FALSE(narrowest_bracket(std::span{brackets}.subspan(2, 1)).has_value());
}

TEST(ptpclient_phc, phc0_is_interpolated_at_the_phcd_instant)
{
    PhcReading const first0{.raw_ns = 1000, .phc_ns = 5000, .width_ns = 20};
    PhcReading const d{.raw_ns = 1500, .phc_ns = 9000, .width_ns = 30};
    PhcReading const second0{.raw_ns = 2000, .phc_ns = 6000, .width_ns = 40};
    auto const pair = cross_timestamp(first0, d, second0);
    EXPECT_TRUE(pair.has_value());
    EXPECT_EQ(pair->phc0_ns, int64_t{5500});
    EXPECT_EQ(pair->phcd_ns, int64_t{9000});
    EXPECT_EQ(pair->raw_ns, int64_t{1500});
    EXPECT_EQ(pair->uncertainty_ns, int64_t{15 + 15});  // half of 30, plus half the mean of 20 and 40
}

TEST(ptpclient_phc, interpolation_holds_at_tai_times)
{
    int64_t const tai = int64_t{1'800'000'000} * 1'000'000'000;  // 2027, in ns
    PhcReading const first0{.raw_ns = 100, .phc_ns = tai, .width_ns = 0};
    PhcReading const d{.raw_ns = 20'100, .phc_ns = 7, .width_ns = 0};
    PhcReading const second0{.raw_ns = 40'100, .phc_ns = tai + 40'004, .width_ns = 0};
    auto const pair = cross_timestamp(first0, d, second0);
    EXPECT_TRUE(pair.has_value());
    EXPECT_EQ(pair->phc0_ns, tai + 20'002);
}

TEST(ptpclient_phc, a_disordered_triple_is_refused)
{
    PhcReading const a{.raw_ns = 1000, .phc_ns = 1};
    PhcReading const b{.raw_ns = 2000, .phc_ns = 2};
    EXPECT_FALSE(cross_timestamp(b, PhcReading{.raw_ns = 1500}, a).has_value());  // PHC0 reads reversed
    EXPECT_FALSE(cross_timestamp(a, PhcReading{.raw_ns = 2500}, b).has_value());  // PHC_d after both
    EXPECT_FALSE(cross_timestamp(a, PhcReading{.raw_ns = 500}, b).has_value());   // PHC_d before both
    EXPECT_FALSE(cross_timestamp(a, PhcReading{.raw_ns = 1000}, a).has_value());  // no span
    EXPECT_TRUE(cross_timestamp(a, PhcReading{.raw_ns = 2000}, b).has_value());   // the ends are inside
}

// A PHC's time is what its driver reports. A bracket or a reading with a time that is no time, one
// below 0 or at 2^62 ns and later, is not used: its differences would not fit 64 bits.
TEST(ptpclient_phc, a_bracket_with_a_time_that_is_no_time_is_passed_over)
{
    constexpr int64_t MOST = std::numeric_limits<int64_t>::max();
    std::array<PhcBracket, 4> const brackets{{
        {.before_ns = -10, .phc_ns = 50'000, .after_ns = -8},     // ordered, and before 0
        {.before_ns = 2000, .phc_ns = MOST, .after_ns = 2100},    // a PHC time that is no time
        {.before_ns = 3000, .phc_ns = 52'000, .after_ns = MOST},  // an end that is no time
        {.before_ns = 4000, .phc_ns = 53'000, .after_ns = 4400},
    }};
    EXPECT_FALSE(is_phc_bracket(brackets[0]));
    EXPECT_FALSE(is_phc_bracket(brackets[1]));
    EXPECT_FALSE(is_phc_bracket(brackets[2]));
    EXPECT_TRUE(is_phc_bracket(brackets[3]));
    EXPECT_EQ(narrowest_bracket(brackets).value_or(PhcReading{}).phc_ns, int64_t{53'000});
    EXPECT_FALSE(narrowest_bracket(std::span{brackets}.first(3)).has_value());
}

TEST(ptpclient_phc, three_kernel_times_make_a_bracket_only_when_each_is_a_time)
{
    auto const whole = bracket_of(1000, 50'000, 1900);
    EXPECT_EQ(whole.before_ns, int64_t{1000});
    EXPECT_EQ(whole.phc_ns, int64_t{50'000});
    EXPECT_EQ(whole.after_ns, int64_t{1900});
    std::array<PhcBracket, 3> const missing{
        bracket_of(std::nullopt, 50'000, 1900), bracket_of(1000, std::nullopt, 1900), bracket_of(1000, 50'000, std::nullopt)};
    EXPECT_FALSE(narrowest_bracket(missing).has_value());

    auto const pair = reading_of(1500, 9000);
    EXPECT_TRUE(pair.has_value());
    EXPECT_EQ(pair->raw_ns, int64_t{1500});
    EXPECT_EQ(pair->phc_ns, int64_t{9000});
    EXPECT_EQ(pair->width_ns, int64_t{0});
    EXPECT_FALSE(reading_of(std::nullopt, 9000).has_value());
    EXPECT_FALSE(reading_of(1500, std::nullopt).has_value());
}

TEST(ptpclient_phc, a_triple_with_a_reading_that_is_no_reading_is_refused)
{
    constexpr int64_t MOST = std::numeric_limits<int64_t>::max();
    constexpr int64_t LEAST = std::numeric_limits<int64_t>::min();
    PhcReading const first0{.raw_ns = 1000, .phc_ns = 5000, .width_ns = 20};
    PhcReading const d{.raw_ns = 1500, .phc_ns = 9000, .width_ns = 30};
    PhcReading const second0{.raw_ns = 2000, .phc_ns = 6000, .width_ns = 40};
    EXPECT_TRUE(cross_timestamp(first0, d, second0).has_value());
    // PHC0's two times as far apart as 64 bits hold: their difference does not fit.
    EXPECT_FALSE(cross_timestamp({.raw_ns = 1000, .phc_ns = LEAST}, d, {.raw_ns = 2000, .phc_ns = MOST}).has_value());
    EXPECT_FALSE(cross_timestamp({.raw_ns = LEAST, .phc_ns = 5000}, d, second0).has_value());
    EXPECT_FALSE(cross_timestamp(first0, d, {.raw_ns = MOST, .phc_ns = 6000}).has_value());
    EXPECT_FALSE(cross_timestamp(first0, {.raw_ns = 1500, .phc_ns = -1}, second0).has_value());
    EXPECT_FALSE(cross_timestamp(first0, d, {.raw_ns = 2000, .phc_ns = 6000, .width_ns = MOST}).has_value());
    EXPECT_FALSE(cross_timestamp(first0, {.raw_ns = 1500, .phc_ns = 9000, .width_ns = -1}, second0).has_value());
}

TEST(ptpclient_phc, open_refuses_bad_configuration)
{
    EXPECT_FALSE(PhcDevice::open("").has_value());
    EXPECT_FALSE(PhcDevice::open("/dev/ptp0", PhcDeviceConfig{.samples = 0}).has_value());
    EXPECT_FALSE(PhcDevice::open("/dev/ptp0", PhcDeviceConfig{.samples = 26}).has_value());
    EXPECT_FALSE(PhcDevice::open("/nonexistent/ptp").has_value());
}

TEST(ptpclient_phc, a_pair_that_does_not_exist_is_not_opened_writable)
{
    EXPECT_FALSE(PhcCrossTimestamp::open("/nonexistent/ptp", "/nonexistent/ptp", {}, PhcCrossAccess::phcd_writable).has_value());
}

TEST_MAIN(statusbar_ptpclient, ptpclient_phc_test)
