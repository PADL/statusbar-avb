// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// WakeTime: the time of the media thread's latest wake, as the thread told it.

#include "statusbar/avb_entity/avb_entity_wake_time.hpp"

#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/test/test.hpp"

#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <optional>
#include <thread>

using statusbar::avb_entity::MediaGptpClock;
using statusbar::avb_entity::WakeTime;

TEST(wake_time, one_that_is_only_told_has_no_wake_before_the_first)
{
    WakeTime<MediaGptpClock> const wake{WakeTime<MediaGptpClock>::never_stored()};
    EXPECT_FALSE(wake.last().has_value());
    EXPECT_EQ(wake.ns(), 0);
}

TEST(wake_time, the_latest_wake_told_is_the_one_read)
{
    WakeTime<MediaGptpClock> wake{WakeTime<MediaGptpClock>::never_stored()};
    auto const first = MediaGptpClock::from_ns(1'766'000'000'000'000'125);
    wake.tell(first);
    EXPECT_TRUE(wake.last() == first);
    EXPECT_EQ(wake.ns(), 1'766'000'000'000'000'125);
    auto const second = first + std::chrono::microseconds{125};
    wake.tell(second);
    EXPECT_TRUE(wake.last() == second);
    // A wake earlier than the last, as after a step back of the gPTP time, is the latest all the same.
    wake.tell(first);
    EXPECT_TRUE(wake.last() == first);
    wake.tell(MediaGptpClock::from_ns(std::numeric_limits<int64_t>::max()));
    EXPECT_EQ(wake.ns(), std::numeric_limits<int64_t>::max());
    wake.tell(MediaGptpClock::from_ns(-1));
    EXPECT_TRUE(wake.last() == MediaGptpClock::from_ns(-1));
}

// Zero stands for "no wake yet", so a wake at exactly 0 ns reads as none, and the next one is read.
TEST(wake_time, a_wake_at_zero_reads_as_none_until_the_next)
{
    WakeTime<MediaGptpClock> wake{WakeTime<MediaGptpClock>::never_stored()};
    wake.tell(MediaGptpClock::from_ns(0));
    EXPECT_FALSE(wake.last().has_value());
    wake.tell(MediaGptpClock::from_ns(125'000));
    EXPECT_TRUE(wake.last() == MediaGptpClock::from_ns(125'000));
}

// The older way: the entity stores each wake's nanoseconds into a count of its own.
TEST(wake_time, one_made_with_an_entity_s_count_reads_it_until_it_is_told)
{
    std::atomic<int64_t> count{0};
    WakeTime<MediaGptpClock> wake{count};
    EXPECT_FALSE(wake.last().has_value());
    count.store(40'000'125'000);
    EXPECT_TRUE(wake.last() == MediaGptpClock::from_ns(40'000'125'000));
    count.store(40'000'250'000);
    EXPECT_EQ(wake.ns(), 40'000'250'000);

    // Told once, what it was told is what it reads, whatever the count goes on to.
    wake.tell(MediaGptpClock::from_ns(50'000'000'000));
    EXPECT_TRUE(wake.last() == MediaGptpClock::from_ns(50'000'000'000));
    count.store(40'000'375'000);
    EXPECT_TRUE(wake.last() == MediaGptpClock::from_ns(50'000'000'000));
}

TEST(wake_time, nothing_is_stored_into_the_count_of_one_that_is_only_told)
{
    WakeTime<MediaGptpClock> wake{WakeTime<MediaGptpClock>::never_stored()};
    wake.tell(MediaGptpClock::from_ns(7));
    EXPECT_EQ(WakeTime<MediaGptpClock>::never_stored().load(), 0);
    WakeTime<MediaGptpClock> const other{WakeTime<MediaGptpClock>::never_stored()};
    EXPECT_FALSE(other.last().has_value());
}

// The clock is a parameter: the wakes of a second gPTP domain are time points of that domain's clock.
// Another thread reads while one thread tells: every wake read is one that was told, whole, and
// none is older than the one read before it.
TEST(wake_time, a_thread_reads_whole_wakes_in_order_while_another_tells)
{
    constexpr int64_t FIRST = 0x0123'4567'0000'0000;
    constexpr int64_t STEP = 0x0000'0001'0000'0001;  // moves both halves, so half of one wake and half of the next shows
    constexpr int64_t WAKES = 200'000;
    WakeTime<MediaGptpClock> wake{WakeTime<MediaGptpClock>::never_stored()};
    std::atomic<bool> done{false};
    int64_t torn = 0;
    int64_t backwards = 0;
    int64_t read = 0;
    std::thread reader{[&] {
        int64_t before = 0;
        while (!done.load(std::memory_order_acquire) || (read == 0)) {
            int64_t const now = wake.ns();
            if (now != 0) {
                torn += (((now - FIRST) % STEP) != 0) || (now < FIRST) || (now > FIRST + (WAKES * STEP)) ? 1 : 0;
                backwards += (now < before) ? 1 : 0;
                before = now;
                ++read;
            }
        }
    }};
    for (int64_t k = 0; k <= WAKES; ++k) {
        wake.tell(MediaGptpClock::from_ns(FIRST + (k * STEP)));
    }
    done.store(true, std::memory_order_release);
    reader.join();
    EXPECT_EQ(torn, 0);
    EXPECT_EQ(backwards, 0);
    EXPECT_TRUE(read > 0);
    EXPECT_TRUE(wake.last() == MediaGptpClock::from_ns(FIRST + (WAKES * STEP)));
}

TEST(wake_time, it_is_on_whichever_clock_it_is_made_for)
{
    using Second = statusbar::realtime::GptpClock<1>;
    WakeTime<Second> wake{WakeTime<Second>::never_stored()};
    wake.tell(Second::from_ns(9'000));
    std::optional<Second::time_point> const last = wake.last();
    EXPECT_TRUE(last == Second::from_ns(9'000));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_wake_time_test)
