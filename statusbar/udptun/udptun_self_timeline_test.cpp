// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file udptun_self_timeline_test.cpp
/// @brief Which of our own packets can be measured when they come back, across a change of the
/// wire clock's timeline and across the wrap of the sequence number.

#include "statusbar/udptun/udptun_self_timeline.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>

using namespace statusbar;

namespace {

constexpr uint64_t OLD_TIMELINE = 11;
constexpr uint64_t NEW_TIMELINE = 12;

/// A sender that stamped packets 0 to 99 on the old timeline and packet 100 on the new one.
auto changed_at_100() -> udptun::SelfPacketTimeline
{
    udptun::SelfPacketTimeline timeline{};
    for (uint32_t sequence = 0; sequence < 100; ++sequence) {
        (void)timeline.stamped(sequence, OLD_TIMELINE);  // told below what a change answers
    }
    (void)timeline.stamped(100, NEW_TIMELINE);
    return timeline;
}

}  // namespace

TEST(udptun_self_timeline, before_anything_is_stamped_every_packet_can_be_measured)
{
    udptun::SelfPacketTimeline const timeline{};
    EXPECT_TRUE(timeline.measurable(0, OLD_TIMELINE));
    EXPECT_TRUE(timeline.measurable(4'000'000'000U, NEW_TIMELINE));
}

TEST(udptun_self_timeline, the_first_packet_stamped_is_not_a_change)
{
    udptun::SelfPacketTimeline timeline{};
    EXPECT_FALSE(timeline.stamped(0, OLD_TIMELINE));
    EXPECT_FALSE(timeline.stamped(1, OLD_TIMELINE));
    EXPECT_TRUE(timeline.measurable(0, OLD_TIMELINE));
    EXPECT_TRUE(timeline.measurable(1, OLD_TIMELINE));
}

TEST(udptun_self_timeline, a_packet_stamped_on_another_timeline_is_a_change_once)
{
    udptun::SelfPacketTimeline timeline{};
    EXPECT_FALSE(timeline.stamped(0, OLD_TIMELINE));
    EXPECT_TRUE(timeline.stamped(1, NEW_TIMELINE));
    EXPECT_FALSE(timeline.stamped(2, NEW_TIMELINE));
    EXPECT_TRUE(timeline.stamped(3, OLD_TIMELINE));
}

// Packets 0 to 99 were on their way when the clock moved: they cannot be measured. Packet 100
// and the ones after it can.
TEST(udptun_self_timeline, a_packet_from_before_the_change_cannot_be_measured)
{
    udptun::SelfPacketTimeline const timeline = changed_at_100();
    EXPECT_FALSE(timeline.measurable(99, NEW_TIMELINE));
    EXPECT_FALSE(timeline.measurable(0, NEW_TIMELINE));
    EXPECT_TRUE(timeline.measurable(100, NEW_TIMELINE));
    EXPECT_TRUE(timeline.measurable(101, NEW_TIMELINE));
}

// The wire clock has moved and nothing has been stamped on its new timeline yet: every packet of
// ours that arrives was stamped on the old one.
TEST(udptun_self_timeline, a_packet_arriving_on_a_timeline_not_yet_stamped_on_cannot_be_measured)
{
    udptun::SelfPacketTimeline timeline{};
    (void)timeline.stamped(0, OLD_TIMELINE);  // not a change: the first packet
    EXPECT_TRUE(timeline.measurable(0, OLD_TIMELINE));
    EXPECT_FALSE(timeline.measurable(0, NEW_TIMELINE));
}

// The sequence number wraps between the last packet of the old timeline and the first of the new.
TEST(udptun_self_timeline, the_change_is_followed_across_the_wrap_of_the_sequence_number)
{
    udptun::SelfPacketTimeline timeline{};
    (void)timeline.stamped(0xffff'fffeU, OLD_TIMELINE);  // not a change: the first packet
    EXPECT_TRUE(timeline.stamped(0xffff'ffffU, NEW_TIMELINE));
    (void)timeline.stamped(0, NEW_TIMELINE);  // the same timeline
    EXPECT_FALSE(timeline.measurable(0xffff'fffeU, NEW_TIMELINE));
    EXPECT_TRUE(timeline.measurable(0xffff'ffffU, NEW_TIMELINE));
    EXPECT_TRUE(timeline.measurable(0, NEW_TIMELINE));
    EXPECT_TRUE(timeline.measurable(1, NEW_TIMELINE));
}

// Half the sequence numbers after the change, a number compared with the change's own would look
// as if it came before it. By then the change has been forgotten: every packet can be measured.
TEST(udptun_self_timeline, long_after_the_change_every_packet_can_be_measured)
{
    udptun::SelfPacketTimeline timeline = changed_at_100();
    uint32_t const before_settled = 100 + udptun::SelfPacketTimeline::SETTLED_AFTER - 1;
    (void)timeline.stamped(before_settled, NEW_TIMELINE);  // the same timeline
    EXPECT_FALSE(timeline.measurable(99, NEW_TIMELINE));
    (void)timeline.stamped(before_settled + 1, NEW_TIMELINE);
    EXPECT_TRUE(timeline.measurable(99, NEW_TIMELINE));
    uint32_t const half_way_round = 100 + (uint32_t{1} << 31) + 5;
    (void)timeline.stamped(half_way_round, NEW_TIMELINE);
    EXPECT_TRUE(timeline.measurable(half_way_round, NEW_TIMELINE));
    EXPECT_TRUE(timeline.measurable(half_way_round - 1, NEW_TIMELINE));
}

// After the change is forgotten, the timeline it moved to is still the one packets must arrive on.
TEST(udptun_self_timeline, long_after_the_change_the_arrival_timeline_still_counts)
{
    udptun::SelfPacketTimeline timeline = changed_at_100();
    (void)timeline.stamped(100 + udptun::SelfPacketTimeline::SETTLED_AFTER, NEW_TIMELINE);  // the same timeline
    EXPECT_FALSE(timeline.measurable(100 + udptun::SelfPacketTimeline::SETTLED_AFTER, OLD_TIMELINE));
}

TEST_MAIN(statusbar_udptun, udptun_self_timeline_test)
