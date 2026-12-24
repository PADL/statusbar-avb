// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file udptun_tx_cursor_test.cpp
/// @brief When the next packet is due on a clock that may step: the cadence, and what a step
/// forward, a stall and a step back do to it.

#include "statusbar/udptun/udptun_tx_cursor.hpp"

#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>
#include <optional>

using namespace statusbar;

namespace {

using realtime::GptpClock0;
using realtime::Nanoseconds;

using Cursor = udptun::TxCursor<GptpClock0>;

constexpr int64_t MILLISECOND = 1'000'000;
constexpr int64_t SECOND = 1'000'000'000;
constexpr Nanoseconds INTERVAL{100 * MILLISECOND};

constexpr auto at(int64_t const ns) -> GptpClock0::time_point
{
    return GptpClock0::from_ns(ns);
}

/// A cursor started at @p now_ns with the 100 ms interval.
auto started_at(int64_t const now_ns) -> Cursor
{
    Cursor cursor{};
    cursor.start(at(now_ns), INTERVAL);
    return cursor;
}

/// How many packets are due when the clock is asked once a millisecond from @p from_ns for @p ticks.
auto due_count(Cursor& cursor, int64_t const from_ns, int const ticks) -> int
{
    int due = 0;
    for (int tick = 0; tick < ticks; ++tick) {
        due += cursor.due(at(from_ns + (tick * MILLISECOND))) ? 1 : 0;
    }
    return due;
}

}  // namespace

TEST(udptun_tx_cursor, nothing_is_due_before_it_is_started)
{
    Cursor cursor{};
    EXPECT_FALSE(cursor.due(at(5 * SECOND)));
    EXPECT_FALSE(cursor.next().has_value());
}

TEST(udptun_tx_cursor, the_first_packet_is_due_at_the_first_multiple_after_the_start)
{
    Cursor cursor = started_at((7 * SECOND) + (30 * MILLISECOND));
    EXPECT_TRUE(cursor.next() == std::optional{at((7 * SECOND) + (100 * MILLISECOND))});
    EXPECT_FALSE(cursor.due(at((7 * SECOND) + (99 * MILLISECOND))));
    EXPECT_TRUE(cursor.due(at((7 * SECOND) + (100 * MILLISECOND))));
}

// A start that falls on a multiple waits for the next one, as two ends started together would.
TEST(udptun_tx_cursor, a_start_on_a_multiple_waits_for_the_next)
{
    Cursor cursor = started_at(7 * SECOND);
    EXPECT_FALSE(cursor.due(at(7 * SECOND)));
    EXPECT_TRUE(cursor.next() == std::optional{at((7 * SECOND) + (100 * MILLISECOND))});
}

TEST(udptun_tx_cursor, each_due_time_is_answered_once)
{
    Cursor cursor = started_at(7 * SECOND);
    EXPECT_TRUE(cursor.due(at((7 * SECOND) + (100 * MILLISECOND))));
    EXPECT_FALSE(cursor.due(at((7 * SECOND) + (100 * MILLISECOND))));
    EXPECT_FALSE(cursor.due(at((7 * SECOND) + (101 * MILLISECOND))));
}

TEST(udptun_tx_cursor, one_packet_is_due_in_each_interval)
{
    Cursor cursor = started_at(7 * SECOND);
    EXPECT_EQ(due_count(cursor, (7 * SECOND) + MILLISECOND, 1'000), 10);
}

// A packet sent late does not move the ones after it: they stay on the multiples.
TEST(udptun_tx_cursor, a_late_answer_leaves_the_cadence_on_the_multiples)
{
    Cursor cursor = started_at(7 * SECOND);
    EXPECT_TRUE(cursor.due(at((7 * SECOND) + (140 * MILLISECOND))));
    EXPECT_TRUE(cursor.next() == std::optional{at((7 * SECOND) + (200 * MILLISECOND))});
}

// The clock steps forward by an hour: one packet is due, and then one in each interval. The
// 36000 due times the step passed over are not sent one a tick.
TEST(udptun_tx_cursor, after_a_step_forward_one_packet_is_due_and_the_cadence_goes_on)
{
    Cursor cursor = started_at(7 * SECOND);
    int64_t const later = (3'607 * SECOND) + (30 * MILLISECOND);
    EXPECT_TRUE(cursor.due(at(later)));
    EXPECT_TRUE(cursor.next() == std::optional{at((3'607 * SECOND) + (100 * MILLISECOND))});
    EXPECT_EQ(due_count(cursor, later + MILLISECOND, 1'000), 10);
}

// The clock steps back by an hour: the cursor is not left an hour ahead. Nothing is due at once,
// and the next packet goes at the first multiple after the new time.
TEST(udptun_tx_cursor, after_a_step_back_the_cadence_goes_on_from_the_new_time)
{
    Cursor cursor = started_at(3'607 * SECOND);
    int64_t const earlier = (7 * SECOND) + (30 * MILLISECOND);
    EXPECT_FALSE(cursor.due(at(earlier)));
    EXPECT_TRUE(cursor.next() == std::optional{at((7 * SECOND) + (100 * MILLISECOND))});
    EXPECT_EQ(due_count(cursor, earlier + MILLISECOND, 1'000), 10);
}

// A clock a little behind the cursor is the ordinary wait for the next packet, not a step back.
TEST(udptun_tx_cursor, a_whole_interval_before_the_cursor_is_not_a_step_back)
{
    Cursor cursor = started_at(7 * SECOND);
    EXPECT_FALSE(cursor.due(at(7 * SECOND)));
    EXPECT_TRUE(cursor.next() == std::optional{at((7 * SECOND) + (100 * MILLISECOND))});
    EXPECT_FALSE(cursor.due(at((7 * SECOND) - 1)));
    EXPECT_TRUE(cursor.next() == std::optional{at(7 * SECOND)});
}

TEST(udptun_tx_cursor, an_interval_of_zero_or_less_sends_nothing)
{
    Cursor none{};
    none.start(at(7 * SECOND), Nanoseconds{0});
    EXPECT_FALSE(none.due(at(8 * SECOND)));
    Cursor negative{};
    negative.start(at(7 * SECOND), Nanoseconds{-5});
    EXPECT_FALSE(negative.due(at(8 * SECOND)));
}

// A time before the clock's epoch still has a first multiple after it.
TEST(udptun_tx_cursor, a_time_before_the_epoch_has_a_multiple_after_it)
{
    Cursor cursor = started_at(-(30 * MILLISECOND));
    EXPECT_TRUE(cursor.next() == std::optional{at(0)});
    Cursor on_one = started_at(-(100 * MILLISECOND));
    EXPECT_TRUE(on_one.next() == std::optional{at(0)});
}

// At the far end of what the clock can hold there is no next multiple: nothing is due, and no
// sum is made that does not fit.
TEST(udptun_tx_cursor, a_time_too_late_to_have_a_next_multiple_sends_nothing)
{
    Cursor cursor = started_at(std::numeric_limits<int64_t>::max() - 5);
    EXPECT_FALSE(cursor.next().has_value());
    EXPECT_FALSE(cursor.due(at(std::numeric_limits<int64_t>::max())));
}

// The cursor is a whole clock's width from the time told: the difference does not fit, and it is
// taken as a step back.
TEST(udptun_tx_cursor, a_time_too_far_before_the_cursor_to_measure_is_a_step_back)
{
    Cursor cursor = started_at(std::numeric_limits<int64_t>::max() - SECOND);
    int64_t const far_back = std::numeric_limits<int64_t>::min() + SECOND;
    EXPECT_FALSE(cursor.due(at(far_back)));
    EXPECT_TRUE(cursor.next().has_value());
    EXPECT_TRUE(*cursor.next() > at(far_back));
    EXPECT_TRUE(*cursor.next() <= at(far_back + (100 * MILLISECOND)));
}

TEST_MAIN(statusbar_udptun, udptun_tx_cursor_test)
