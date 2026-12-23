// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// TimelineMove: which timestamps are far, and how many in a row make a move.

#include "statusbar/avb_entity/avb_entity_timeline_move.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>

using statusbar::avb_entity::TimelineMove;

TEST(timeline_move, far_is_more_than_the_step_either_way)
{
    constexpr int64_t LAST = 1'795'000'000'000'000'000;
    EXPECT_FALSE(TimelineMove::is_far(LAST, LAST + TimelineMove::MAX_STEP_NS));
    EXPECT_TRUE(TimelineMove::is_far(LAST, LAST + TimelineMove::MAX_STEP_NS + 1));
    EXPECT_FALSE(TimelineMove::is_far(LAST, LAST - TimelineMove::MAX_STEP_NS));
    EXPECT_TRUE(TimelineMove::is_far(LAST, LAST - TimelineMove::MAX_STEP_NS - 1));
    EXPECT_TRUE(TimelineMove::is_far(-TimelineMove::MAX_TIME_NS, TimelineMove::MAX_TIME_NS - 1));
}

TEST(timeline_move, a_value_past_the_year_2116_is_no_time)
{
    EXPECT_TRUE(TimelineMove::is_time(0));
    EXPECT_TRUE(TimelineMove::is_time(TimelineMove::MAX_TIME_NS));
    EXPECT_FALSE(TimelineMove::is_time(TimelineMove::MAX_TIME_NS + 1));
    EXPECT_FALSE(TimelineMove::is_time(-TimelineMove::MAX_TIME_NS - 1));
    EXPECT_FALSE(TimelineMove::is_time(std::numeric_limits<int64_t>::min()));
}

TEST(timeline_move, three_in_a_row_that_go_on_from_each_other_are_a_move)
{
    TimelineMove move{};
    EXPECT_FALSE(move.confirms(1'000));
    EXPECT_FALSE(move.confirms(2'000));
    EXPECT_TRUE(move.confirms(3'000));
}

TEST(timeline_move, strays_that_do_not_follow_each_other_are_none)
{
    TimelineMove move{};
    for (int64_t i = 0; i < 20; ++i) {
        EXPECT_FALSE(move.confirms((i % 2 == 0 ? 1 : -1) * (i + 1) * 1'000'000'000));
    }
}

TEST(timeline_move, one_repeated_or_earlier_does_not_count)
{
    TimelineMove move{};
    for (int i = 0; i < 20; ++i) {
        EXPECT_FALSE(move.confirms(5'000));
    }
    EXPECT_FALSE(move.confirms(4'000));
    EXPECT_FALSE(move.confirms(6'000));
    EXPECT_TRUE(move.confirms(7'000));
}

TEST(timeline_move, clear_begins_the_row_again)
{
    TimelineMove move{};
    EXPECT_FALSE(move.confirms(1'000));
    EXPECT_FALSE(move.confirms(2'000));
    move.clear();
    EXPECT_FALSE(move.confirms(3'000));
    EXPECT_FALSE(move.confirms(4'000));
    EXPECT_TRUE(move.confirms(5'000));
}

TEST(timeline_move, a_gap_is_as_long_on_the_receivers_clock)
{
    constexpr int64_t LAST = 1'795'000'000'000'000'000;
    constexpr int64_t RECEIVED = 40'000'000'000;  // the receiver's clock may be another than the talker's
    constexpr int64_t SILENT = 3'600'000'000'000;
    constexpr int64_t STEP = TimelineMove::MAX_STEP_NS;
    auto const gap = [](int64_t const at, int64_t const received) { return TimelineMove::is_gap(LAST, at, RECEIVED, received); };
    EXPECT_TRUE(gap(LAST + SILENT, RECEIVED + SILENT));
    EXPECT_TRUE(gap(LAST + SILENT + STEP, RECEIVED + SILENT));
    EXPECT_FALSE(gap(LAST + SILENT + STEP + 1, RECEIVED + SILENT));
    EXPECT_FALSE(gap(LAST + SILENT, RECEIVED + 2'000'000));  // a stray
    EXPECT_FALSE(gap(LAST - SILENT, RECEIVED + SILENT));
    EXPECT_FALSE(gap(LAST + SILENT, std::numeric_limits<int64_t>::min()));
    constexpr int64_t MOST = TimelineMove::MAX_TIME_NS;
    EXPECT_FALSE(TimelineMove::is_gap(-MOST, MOST, MOST, -MOST));
}

TEST(timeline_move, a_receiver_takes_what_goes_on_and_a_move_and_nothing_else)
{
    using statusbar::realtime::Nanoseconds;
    constexpr Nanoseconds SPACING{1'000'000};
    constexpr Nanoseconds FAR{10'000'000'000};
    TimelineMove move{};
    std::optional<Nanoseconds> last{};
    Nanoseconds at{5'000'000'000};
    Nanoseconds now{7'000'000'000};
    EXPECT_FALSE(move.takes(last, Nanoseconds{std::numeric_limits<int64_t>::max()}, SPACING, now));
    EXPECT_FALSE(last.has_value());
    EXPECT_TRUE(move.takes(last, at, SPACING, now));
    EXPECT_FALSE(move.takes(last, at + SPACING - Nanoseconds{1}, SPACING, now));  // the last one again
    for (int i = 0; i < 6; ++i) {                                                 // strays with good ones between
        now += SPACING;
        EXPECT_FALSE(move.takes(last, at + FAR, SPACING, now));
        EXPECT_TRUE(last == at);
        at += SPACING;
        EXPECT_TRUE(move.takes(last, at, SPACING, now));
    }
    EXPECT_FALSE(move.takes(last, at - FAR, SPACING, now));
    EXPECT_FALSE(move.takes(last, at - FAR + SPACING, SPACING, now + SPACING));
    EXPECT_TRUE(move.takes(last, at - FAR + (2 * SPACING), SPACING, now + (2 * SPACING)));
    EXPECT_TRUE(last == at - FAR + (2 * SPACING));
    EXPECT_TRUE(move.takes(last, at - FAR + (3 * SPACING), SPACING, now + (3 * SPACING)));  // and on from there
    EXPECT_TRUE(move.takes(last, at, SPACING, now + (3 * SPACING) + FAR));                  // silent for as long
}

TEST_MAIN(statusbar_avb_entity, avb_entity_timeline_move_test)
