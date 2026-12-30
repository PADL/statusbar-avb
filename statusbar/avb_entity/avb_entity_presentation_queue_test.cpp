// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_presentation_queue.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>
#include <optional>

namespace {

using Queue = statusbar::avb_entity::PresentationQueue<int, 4>;
constexpr uint64_t LEAD = Queue::LONGEST_LEAD_NS;
constexpr uint64_t T0 = 1'000'000'000'000;

}  // namespace

TEST(presentation_queue, an_entry_comes_out_when_it_is_due)
{
    Queue queue;
    EXPECT_FALSE(queue.try_consume_due(T0).has_value());
    EXPECT_TRUE(queue.try_publish(T0 + 2, 1));
    EXPECT_FALSE(queue.try_consume_due(T0 + 1).has_value());
    EXPECT_TRUE(queue.try_consume_due(T0 + 2) == std::optional{1});
    EXPECT_EQ(queue.dropped(), uint64_t{0});
}

TEST(presentation_queue, an_entry_long_overdue_still_comes_out)
{
    Queue queue;
    EXPECT_TRUE(queue.try_publish(T0, 1));
    EXPECT_TRUE(queue.try_consume_due(T0 + (10 * LEAD)) == std::optional{1});
    EXPECT_EQ(queue.dropped(), uint64_t{0});
}

TEST(presentation_queue, an_entry_as_far_ahead_as_can_be_is_kept)
{
    Queue queue;
    EXPECT_TRUE(queue.try_publish(T0 + LEAD, 1));
    EXPECT_FALSE(queue.try_consume_due(T0).has_value());
    EXPECT_EQ(queue.dropped(), uint64_t{0});
    EXPECT_TRUE(queue.try_consume_due(T0 + LEAD) == std::optional{1});
}

TEST(presentation_queue, entries_from_before_a_step_back_hold_nothing_up)
{
    Queue queue;
    EXPECT_TRUE(queue.try_publish(T0, 1));
    EXPECT_TRUE(queue.try_publish(T0 + 1, 2));
    uint64_t const back = T0 / 2;
    EXPECT_TRUE(queue.try_publish(back, 3));
    EXPECT_TRUE(queue.try_consume_due(back) == std::optional{3});
    EXPECT_EQ(queue.dropped(), uint64_t{2});
}

TEST(presentation_queue, times_at_the_ends_of_the_range_are_taken)
{
    Queue queue;
    EXPECT_TRUE(queue.try_publish(std::numeric_limits<uint64_t>::max(), 1));
    EXPECT_FALSE(queue.try_consume_due(0).has_value());
    EXPECT_EQ(queue.dropped(), uint64_t{1});
    EXPECT_TRUE(queue.try_publish(0, 2));
    EXPECT_TRUE(queue.try_consume_due(std::numeric_limits<uint64_t>::max()) == std::optional{2});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_presentation_queue_test)
