// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avtp/avtp_option_check.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>

using namespace statusbar::avtp;

// A number an index of 16 or 8 bits holds is taken as it is.
TEST(avtp_option_check, a_number_the_type_holds_is_taken)
{
    OptionCheck check;
    EXPECT_EQ(check.narrow<uint16_t>("index", 0), 0U);
    EXPECT_EQ(check.narrow<uint16_t>("index", 65535), 65535U);
    EXPECT_EQ(check.narrow<uint8_t>("instance", 255), 255U);
    EXPECT_EQ(check.within<int64_t>("timeout-ms", 5000, 0, OPTION_MS_MAX), 5000);
    EXPECT_EQ(check.within<int64_t>("timeout-ms", OPTION_MS_MAX, 0, OPTION_MS_MAX), OPTION_MS_MAX);
    EXPECT_EQ(check.within<double>("secs", 1.5, 0.0, OPTION_SECONDS_MAX), 1.5);
    EXPECT_TRUE(check.refused().empty());
}

// A number the type cannot hold is not cut to it: the option is noted, and the first one noted
// is the one named.
TEST(avtp_option_check, a_number_the_type_cannot_hold_is_refused_by_name)
{
    OptionCheck check;
    EXPECT_EQ(check.narrow<uint16_t>("clock-domain-index", 65536), 0U);
    EXPECT_TRUE(check.refused() == "clock-domain-index");
    EXPECT_EQ(check.narrow<uint16_t>("clock-source-index", -1), 0U);
    EXPECT_EQ(check.narrow<uint8_t>("instance", 256), 0U);
    EXPECT_EQ(check.narrow<uint16_t>("index", std::numeric_limits<int64_t>::min()), 0U);
    EXPECT_TRUE(check.refused() == "clock-domain-index");

    OptionCheck negative;
    EXPECT_EQ(negative.narrow<uint16_t>("stream-input", -1), 0U);
    EXPECT_TRUE(negative.refused() == "stream-input");
}

// A time outside what the tool takes is refused before it is scaled: the largest one taken, in
// nanoseconds, is far inside 64 bits.
TEST(avtp_option_check, a_time_outside_its_range_is_refused)
{
    EXPECT_TRUE(OPTION_MS_MAX < (std::numeric_limits<int64_t>::max() / 1'000'000 / 100));
    OptionCheck high;
    EXPECT_EQ(high.within<int64_t>("timeout-ms", 9223372036855, 0, OPTION_MS_MAX), 0);
    EXPECT_TRUE(high.refused() == "timeout-ms");
    OptionCheck low;
    EXPECT_EQ(low.within<int64_t>("interval-ms", -1, 0, OPTION_MS_MAX), 0);
    EXPECT_TRUE(low.refused() == "interval-ms");
}

// A seconds option that is too long, negative, infinite or not a number is refused.
TEST(avtp_option_check, a_double_outside_its_range_or_not_a_number_is_refused)
{
    for (double const bad : {1e10, -1.0, std::numeric_limits<double>::infinity(), std::numeric_limits<double>::quiet_NaN()}) {
        OptionCheck check;
        EXPECT_EQ(check.within<double>("enumerate-secs", bad, 0.0, OPTION_SECONDS_MAX), 0.0);
        EXPECT_TRUE(check.refused() == "enumerate-secs");
    }
}

TEST_MAIN(statusbar_avtp, avtp_option_check_test)
