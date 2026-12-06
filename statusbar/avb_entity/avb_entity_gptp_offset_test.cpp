// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// GptpOffsetTracker: the offset of one AVB interface's gPTP time from interface 0's, from pairs of
// readings at one instant (Milan v1.3 8.3.4), on synthetic readings.

#include "statusbar/avb_entity/avb_entity_gptp_offset.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <optional>

using statusbar::avb_entity::GptpOffsetTracker;

namespace {

/// Interface 0's gPTP time of the @p k-th reading: well past the epoch, as a PHC's is.
constexpr int64_t at(int64_t const k)
{
    return 1'765'000'000'000'000'000 + (k * 1'000'000);
}

}  // namespace

// Before a reading there is no offset; the first reading is the offset.
TEST(gptp_offset, the_first_reading_is_the_offset)
{
    GptpOffsetTracker tracker{};
    EXPECT_FALSE(tracker.offset_ns().has_value());
    EXPECT_EQ(tracker.tell(at(0), at(0) + 2'500), int64_t{2'500});
    EXPECT_TRUE(tracker.offset_ns() == std::optional<int64_t>{2'500});
}

// The readings jitter: the offset in force is their median, a reading far off on its own moves it not.
TEST(gptp_offset, the_offset_is_the_median_of_the_last_readings)
{
    GptpOffsetTracker tracker{};
    int64_t const jitter[] = {-300, 0, 0, 100, -100, 40'000, 300, -200, 200};
    int64_t k = 0;
    for (auto const j : jitter) {
        (void)tracker.tell(at(k), at(k) + 10'000 + j);
        ++k;
    }
    EXPECT_EQ(tracker.offset_ns().value_or(0), int64_t{10'000});
    EXPECT_EQ(tracker.steps(), uint64_t{0});
    // One more drops the oldest (-300): the median of the nine now is the 100 among them.
    EXPECT_EQ(tracker.tell(at(k), at(k) + 10'500), int64_t{10'100});
    ++k;
    // The window keeps the last WINDOW readings: nine more at 12 us move the median there.
    for (size_t n = 0; n < GptpOffsetTracker::WINDOW; ++n) {
        (void)tracker.tell(at(k), at(k) + 12'000);
        ++k;
    }
    EXPECT_EQ(tracker.offset_ns().value_or(0), int64_t{12'000});
}

// A grandmaster change on one network steps the offset: followed at once, not over a window.
TEST(gptp_offset, a_step_is_followed_at_once)
{
    GptpOffsetTracker tracker{};
    for (int64_t k = 0; k < 9; ++k) {
        (void)tracker.tell(at(k), at(k) + 5'000);
    }
    EXPECT_EQ(tracker.tell(at(9), at(9) - 37'000'000), int64_t{-37'000'000});
    EXPECT_EQ(tracker.steps(), uint64_t{1});
    // A reading one step's worth exactly from the offset in force is not a step, either way.
    GptpOffsetTracker edge{};
    (void)edge.tell(at(0), at(0));
    EXPECT_EQ(edge.tell(at(1), at(1) + GptpOffsetTracker::STEP_NS), GptpOffsetTracker::STEP_NS);  // the median of two: the upper
    (void)edge.tell(at(2), at(2));
    EXPECT_EQ(edge.steps(), uint64_t{0});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_gptp_offset_test)
