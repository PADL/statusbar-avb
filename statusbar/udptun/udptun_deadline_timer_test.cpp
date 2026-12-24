// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_deadline_timer.hpp"

#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>
#include <optional>

using namespace statusbar::udptun;

TEST(udptun_deadline_timer, default_constructed_is_disarmed)
{
    DeadlineTimer t;
    EXPECT_FALSE(t.armed());
    EXPECT_EQ(t.next_deadline_ns(), DeadlineTimer::disabled_value);
    EXPECT_EQ(t.consume_due(1'000'000'000), 0);
}

TEST(udptun_deadline_timer, arm_sets_first_deadline)
{
    DeadlineTimer t;
    t.arm(1'000'000'000, 100'000'000);
    EXPECT_TRUE(t.armed());
    EXPECT_EQ(t.next_deadline_ns(), int64_t{1'000'000'000});
}

TEST(udptun_deadline_timer, consume_due_below_deadline_is_noop)
{
    DeadlineTimer t;
    t.arm(1'000, 100);
    EXPECT_EQ(t.consume_due(999), 0);
    EXPECT_EQ(t.next_deadline_ns(), int64_t{1'000});
}

TEST(udptun_deadline_timer, consume_due_at_deadline_advances_one_tick)
{
    DeadlineTimer t;
    t.arm(1'000, 100);
    EXPECT_EQ(t.consume_due(1'000), 1);
    EXPECT_EQ(t.next_deadline_ns(), int64_t{1'100});
}

TEST(udptun_deadline_timer, consume_due_catches_up_missed_ticks)
{
    DeadlineTimer t;
    t.arm(1'000, 100);
    // We're 350 ns past the first deadline → 4 ticks should be consumed
    // and the next deadline should jump to 1'400 (= 1'000 + 4*100).
    EXPECT_EQ(t.consume_due(1'350), 4);
    EXPECT_EQ(t.next_deadline_ns(), int64_t{1'400});
}

TEST(udptun_deadline_timer, disarmed_arm_zero_interval)
{
    DeadlineTimer t;
    t.arm(1'000, 0);
    EXPECT_FALSE(t.armed());
    EXPECT_EQ(t.consume_due(2'000), 0);
}

TEST(udptun_deadline_timer, disarm_after_arm)
{
    DeadlineTimer t;
    t.arm(1'000, 100);
    t.disarm();
    EXPECT_FALSE(t.armed());
    EXPECT_EQ(t.consume_due(10'000), 0);
}

TEST(udptun_deadline_timer, poll_timeout_clamped_to_max)
{
    constexpr int64_t day_ns = 86'400'000'000'000LL;
    EXPECT_EQ(deadline_to_poll_timeout_ms(0, day_ns, 100), 100);
}

TEST(udptun_deadline_timer, poll_timeout_zero_when_due)
{
    EXPECT_EQ(deadline_to_poll_timeout_ms(/*now=*/2'000, /*deadline=*/1'500, /*max=*/100), 0);
}

TEST(udptun_deadline_timer, poll_timeout_disabled_returns_max)
{
    EXPECT_EQ(deadline_to_poll_timeout_ms(0, DeadlineTimer::disabled_value, 100), 100);
}

TEST(udptun_deadline_timer, poll_timeout_rounds_up_sub_millisecond)
{
    // 1 ns shy of 1 ms → must report at least 1 ms so we don't busy-spin.
    EXPECT_EQ(deadline_to_poll_timeout_ms(0, 999'999, 100), 1);
}

// The typed forms: instants of CLOCK_MONOTONIC_RAW and lengths of time, which cannot be passed in
// each other's place. They are the same timer as the counted forms.

TEST(udptun_deadline_timer, a_disarmed_timer_has_no_deadline)
{
    DeadlineTimer t;
    EXPECT_FALSE(t.next_deadline().has_value());
    EXPECT_EQ(t.consume_due(statusbar::realtime::MonotonicRawClock::from_ns(1'000'000'000)), 0);
}

TEST(udptun_deadline_timer, armed_with_an_instant_and_a_length_of_time)
{
    using statusbar::realtime::MonotonicRawClock;
    using statusbar::realtime::Nanoseconds;
    DeadlineTimer t;
    t.arm(MonotonicRawClock::from_ns(1'000'000'000), Nanoseconds{100'000'000});
    EXPECT_TRUE(t.next_deadline() == std::optional{MonotonicRawClock::from_ns(1'000'000'000)});
    EXPECT_EQ(t.consume_due(MonotonicRawClock::from_ns(999'999'999)), 0);
    EXPECT_EQ(t.consume_due(MonotonicRawClock::from_ns(1'250'000'000)), 3);
    EXPECT_TRUE(t.next_deadline() == std::optional{MonotonicRawClock::from_ns(1'300'000'000)});
    EXPECT_EQ(t.next_deadline_ns(), int64_t{1'300'000'000});
}

TEST(udptun_deadline_timer, an_interval_of_zero_or_less_leaves_it_disarmed)
{
    using statusbar::realtime::MonotonicRawClock;
    using statusbar::realtime::Nanoseconds;
    DeadlineTimer t;
    t.arm(MonotonicRawClock::from_ns(1'000'000'000), Nanoseconds{0});
    EXPECT_FALSE(t.next_deadline().has_value());
    t.arm(MonotonicRawClock::from_ns(1'000'000'000), Nanoseconds{-1});
    EXPECT_FALSE(t.next_deadline().has_value());
    EXPECT_FALSE(t.armed());
}

TEST(udptun_deadline_timer, the_earlier_of_two_deadlines_where_either_may_be_none)
{
    using statusbar::realtime::MonotonicRawClock;
    std::optional<DeadlineTimer::time_point> const none{};
    std::optional<DeadlineTimer::time_point> const soon{MonotonicRawClock::from_ns(100)};
    std::optional<DeadlineTimer::time_point> const later{MonotonicRawClock::from_ns(200)};
    EXPECT_FALSE(earlier_deadline(none, none).has_value());
    EXPECT_TRUE(earlier_deadline(soon, none) == soon);
    EXPECT_TRUE(earlier_deadline(none, later) == later);
    EXPECT_TRUE(earlier_deadline(later, soon) == soon);
    EXPECT_TRUE(earlier_deadline(soon, later) == soon);
}

TEST(udptun_deadline_timer, the_poll_timeout_to_a_typed_deadline)
{
    using statusbar::realtime::MonotonicRawClock;
    auto const now = MonotonicRawClock::from_ns(1'000'000'000);
    EXPECT_EQ(deadline_to_poll_timeout_ms(now, std::nullopt, 100), 100);
    EXPECT_EQ(deadline_to_poll_timeout_ms(now, MonotonicRawClock::from_ns(1'000'000'001), 100), 1);
    EXPECT_EQ(deadline_to_poll_timeout_ms(now, MonotonicRawClock::from_ns(1'007'000'000), 100), 7);
    EXPECT_EQ(deadline_to_poll_timeout_ms(now, MonotonicRawClock::from_ns(999'000'000), 100), 0);
    EXPECT_EQ(deadline_to_poll_timeout_ms(now, MonotonicRawClock::from_ns(9'000'000'000), 100), 100);
}

// A deadline and a now as far apart as the clock goes: the distance does not fit in a count, and
// no difference is taken that would not.
TEST(udptun_deadline_timer, the_poll_timeout_across_the_whole_clock)
{
    constexpr int64_t first = std::numeric_limits<int64_t>::min();
    constexpr int64_t last = std::numeric_limits<int64_t>::max() - 1;  // the largest count is the disarmed value
    EXPECT_EQ(deadline_to_poll_timeout_ms(first, last, 100), 100);
    EXPECT_EQ(deadline_to_poll_timeout_ms(last, first, 100), 0);
    EXPECT_EQ(deadline_to_poll_timeout_ms(last - 1, last, 100), 1);
    EXPECT_EQ(deadline_to_poll_timeout_ms(0, last, std::numeric_limits<int>::max()), std::numeric_limits<int>::max());
}

TEST_MAIN(statusbar_udptun, udptun_deadline_timer_test)
