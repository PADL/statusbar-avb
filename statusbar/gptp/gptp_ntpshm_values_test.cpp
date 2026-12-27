// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/gptp/gptp_ntpshm_values.hpp"

#include "statusbar/gptp/gptp_time_util.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>

using namespace statusbar::gptp;

namespace {

constexpr int64_t SEC = 1'000'000'000LL;
constexpr int64_t MOST = std::numeric_limits<int64_t>::max();
constexpr int64_t LEAST = std::numeric_limits<int64_t>::min();

}  // namespace

TEST(gptp_ntpshm_values, a_segment_is_an_index_from_0_to_the_last)
{
    EXPECT_TRUE(is_ntpshm_segment(0));
    EXPECT_TRUE(is_ntpshm_segment(NTPSHM_MAX_SEGMENT));
    EXPECT_FALSE(is_ntpshm_segment(NTPSHM_MAX_SEGMENT + 1));
    EXPECT_FALSE(is_ntpshm_segment(-1));
    // With the key of segment 0 this one is past what an int holds.
    EXPECT_FALSE(is_ntpshm_segment(900'000'000));
}

TEST(gptp_ntpshm_values, a_segment_is_named_by_digits_alone)
{
    EXPECT_TRUE(ntpshm_segment_of("0") == 0);
    EXPECT_TRUE(ntpshm_segment_of("2") == 2);
    EXPECT_TRUE(ntpshm_segment_of("255") == 255);
    EXPECT_FALSE(ntpshm_segment_of("256").has_value());
    EXPECT_FALSE(ntpshm_segment_of("900000000").has_value());
    EXPECT_FALSE(ntpshm_segment_of("99999999999999999999").has_value());
    EXPECT_FALSE(ntpshm_segment_of("-1").has_value());
    EXPECT_FALSE(ntpshm_segment_of("").has_value());
    EXPECT_FALSE(ntpshm_segment_of("1x").has_value());
    EXPECT_FALSE(ntpshm_segment_of("ntp0").has_value());
}

TEST(gptp_ntpshm_values, the_time_now_is_the_local_time_moved_by_the_pairs_offset)
{
    // The reference 37 s ahead of the local clock when the pair was taken, and 2 s later.
    EXPECT_TRUE(time_through_pair_ns(1'037 * SEC, 1'000 * SEC, 1'002 * SEC) == 1'039 * SEC);
    // The reference behind the local clock.
    EXPECT_TRUE(time_through_pair_ns(900 * SEC, 1'000 * SEC, 1'002 * SEC) == 902 * SEC);
}

TEST(gptp_ntpshm_values, a_time_that_cannot_be_formed_is_none)
{
    // The pair's offset does not fit 64 bits.
    EXPECT_FALSE(time_through_pair_ns(LEAST, 1, 0).has_value());
    EXPECT_FALSE(time_through_pair_ns(1, LEAST, 0).has_value());
    // The offset fits, and the local time moved by it does not.
    EXPECT_FALSE(time_through_pair_ns(MOST, 0, 1).has_value());
    // Each step fits, and the result is no time: before 0, or 2^62 and later.
    EXPECT_FALSE(time_through_pair_ns(0, 10 * SEC, 5 * SEC).has_value());
    EXPECT_FALSE(time_through_pair_ns(TIME_LIMIT_NS, 0, 0).has_value());
    EXPECT_TRUE(time_through_pair_ns(TIME_LIMIT_NS - 1, 0, 0) == TIME_LIMIT_NS - 1);
}

TEST_MAIN(statusbar_gptp, gptp_ntpshm_values_test)
