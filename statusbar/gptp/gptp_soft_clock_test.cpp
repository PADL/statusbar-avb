// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for SoftClock, the virtual PTP clock, on values it is told.

#include "statusbar/gptp/gptp_soft_clock.hpp"

#include "statusbar/gptp/gptp_time_util.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>

using namespace statusbar::gptp;

namespace {

constexpr int64_t SEC = 1'000'000'000LL;

}  // namespace

TEST(gptp_soft_clock, a_fresh_clock_returns_the_raw_time)
{
    SoftClock clock{};
    EXPECT_EQ(clock.correct_timestamp(5 * SEC), 5 * SEC);
    EXPECT_EQ(clock.get_ptp_time_ns(7 * SEC), 7 * SEC);
}

TEST(gptp_soft_clock, a_step_and_a_rate_are_applied)
{
    SoftClock clock{};
    clock.adjust_phase(1000, 10 * SEC);
    EXPECT_EQ(clock.correct_timestamp(10 * SEC), (10 * SEC) + 1000);
    // 1000 ppb over one second is 1000 ns.
    clock.adjust_frequency(1000.0, 10 * SEC);
    EXPECT_EQ(clock.correct_timestamp(11 * SEC), (11 * SEC) + 2000);
    // A new rate keeps what the old one gathered.
    clock.adjust_frequency(0.0, 11 * SEC);
    EXPECT_EQ(clock.correct_timestamp(20 * SEC), (20 * SEC) + 2000);
    EXPECT_EQ(clock.offset_ns(), 2000);
}

// A corrected time that does not fit 64 bits is no timestamp, 0, and not a wrapped one.
TEST(gptp_soft_clock, a_corrected_time_that_cannot_be_formed_is_no_timestamp)
{
    SoftClock stepped{};
    stepped.adjust_phase(TIME_LIMIT_NS, 0);
    EXPECT_EQ(stepped.correct_timestamp(TIME_LIMIT_NS - 1), INT64_MAX);
    EXPECT_EQ(stepped.correct_timestamp(TIME_LIMIT_NS), 0);
    EXPECT_EQ(stepped.correct_timestamp(INT64_MAX), 0);

    SoftClock back{};
    back.adjust_phase(-TIME_LIMIT_NS, 0);
    EXPECT_EQ(back.correct_timestamp(-TIME_LIMIT_NS), INT64_MIN);
    EXPECT_EQ(back.correct_timestamp((-TIME_LIMIT_NS) - 1), 0);

    // The raw time's distance from the rate's base does not fit.
    SoftClock based{};
    based.adjust_frequency(1.0, -TIME_LIMIT_NS);
    EXPECT_EQ(based.correct_timestamp(INT64_MAX), 0);

    // The rate's part is no number, or is past what 64 bits hold.
    SoftClock fast{};
    fast.adjust_frequency(1e30, 0);
    EXPECT_EQ(fast.correct_timestamp(SEC), 0);
    EXPECT_EQ(fast.correct_timestamp(0), 0);
    SoftClock nan{};
    nan.adjust_frequency(std::numeric_limits<double>::quiet_NaN(), 0);
    EXPECT_EQ(nan.correct_timestamp(SEC), 0);
}

// A step or a rate change that cannot be formed leaves the clock as it was.
TEST(gptp_soft_clock, an_adjustment_that_cannot_be_formed_changes_nothing)
{
    SoftClock clock{};
    clock.adjust_phase(INT64_MAX - 10, 0);
    EXPECT_EQ(clock.offset_ns(), INT64_MAX - 10);
    clock.adjust_phase(11, 0);
    EXPECT_EQ(clock.offset_ns(), INT64_MAX - 10);
    clock.adjust_phase(10, 0);
    EXPECT_EQ(clock.offset_ns(), INT64_MAX);

    // The rate gathered since the base cannot be added to the offset: the rate stays.
    SoftClock rated{};
    rated.adjust_phase(INT64_MAX - 10, 0);
    rated.adjust_frequency(1000.0, 0);
    rated.adjust_frequency(5.0, SEC);
    EXPECT_EQ(rated.rate_ppb(), 1000.0);
    EXPECT_EQ(rated.offset_ns(), INT64_MAX - 10);
    rated.adjust_phase(-5, SEC);
    EXPECT_EQ(rated.offset_ns(), INT64_MAX - 10);

    // The told time's distance from the base does not fit.
    SoftClock based{};
    based.adjust_frequency(1.0, -TIME_LIMIT_NS);
    based.adjust_frequency(2.0, INT64_MAX);
    EXPECT_EQ(based.rate_ppb(), 1.0);
    based.adjust_phase(7, INT64_MAX);
    EXPECT_EQ(based.offset_ns(), 0);
}

TEST_MAIN(statusbar_gptp, gptp_soft_clock_test)
