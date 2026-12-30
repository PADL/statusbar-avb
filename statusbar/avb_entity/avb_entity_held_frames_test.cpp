// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// HeldFrames: whose turn it is to send, step by step, with both threads played by the test.

#include "statusbar/avb_entity/avb_entity_held_frames.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <optional>

using Held = statusbar::avb_entity::HeldFrames<int, 4>;
constexpr uint64_t MEDIA = Held::BY_MEDIA_THREAD;

TEST(held_frames, a_frame_is_sent_at_its_departure_and_not_before)
{
    Held held;
    held.publish(100, 1);
    EXPECT_FALSE(held.try_consume_due(99).has_value());
    EXPECT_FALSE(held.all_sent());
    EXPECT_TRUE(held.try_consume_due(100) == std::optional{1});
    EXPECT_FALSE(held.try_consume_due(100).has_value());
    EXPECT_TRUE(held.all_sent());
}

// The kicking thread has taken a frame and waits for the port: the queue is empty, the frame not sent.
TEST(held_frames, a_frame_on_its_way_is_not_sent_yet)
{
    Held held;
    held.publish(100, 1);
    EXPECT_TRUE(held.try_consume_due(100).has_value());
    EXPECT_FALSE(held.all_sent());
    EXPECT_FALSE(held.try_consume_due(MEDIA).has_value());  // the turn is the kicker's
    EXPECT_FALSE(held.all_sent());
    held.publish(200, 2);  // so the media thread's frame goes behind it, and the kicker goes on to it
    EXPECT_FALSE(held.try_consume_due(MEDIA).has_value());
    EXPECT_TRUE(held.try_consume_due(200) == std::optional{2});
    EXPECT_FALSE(held.try_consume_due(200).has_value());
    EXPECT_TRUE(held.all_sent());
}

TEST(held_frames, the_media_thread_sends_all_that_waits_whatever_its_departure)
{
    Held held;
    held.publish(100, 1);
    held.publish(200, 2);
    EXPECT_TRUE(held.try_consume_due(MEDIA) == std::optional{1});
    EXPECT_FALSE(held.try_consume_due(1'000).has_value());  // the kicker keeps out of the media thread's turn
    EXPECT_TRUE(held.try_consume_due(MEDIA) == std::optional{2});
    EXPECT_FALSE(held.try_consume_due(MEDIA).has_value());
    EXPECT_TRUE(held.all_sent());
    held.publish(300, 3);
    EXPECT_TRUE(held.try_consume_due(300) == std::optional{3});  // and has the next turn
}

TEST(held_frames, the_media_thread_can_send_only_what_is_due)
{
    Held held;
    held.publish(100, 1);
    held.publish(200, 2);
    EXPECT_FALSE(held.try_consume_due(Held::by_media_thread(99)).has_value());
    EXPECT_TRUE(held.try_consume_due(Held::by_media_thread(199)) == std::optional{1});
    EXPECT_FALSE(held.try_consume_due(1'000).has_value());  // its turn still
    EXPECT_FALSE(held.try_consume_due(Held::by_media_thread(199)).has_value());
    EXPECT_FALSE(held.all_sent());
    EXPECT_TRUE(held.try_consume_due(200) == std::optional{2});
}

TEST(held_frames, it_takes_as_many_as_it_has_room_for)
{
    Held held;
    for (int k = 0; k < 4; ++k) {
        EXPECT_TRUE(held.can_publish());
        held.publish(100, k);
    }
    EXPECT_FALSE(held.can_publish());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_held_frames_test)
