// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_talker_latency.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>

using namespace statusbar;
using namespace statusbar::avb_entity;

TEST(talker_latency, octets_take_eight_nanoseconds_each_at_a_gigabit)
{
    EXPECT_EQ(link_time_ns(1, 1000), uint64_t{8});
    EXPECT_EQ(link_time_ns(1542, 1000), uint64_t{12'336});
    EXPECT_EQ(link_time_ns(1542, 100), uint64_t{123'360});
    EXPECT_EQ(link_time_ns(0, 1000), uint64_t{0});
}

TEST(talker_latency, a_part_of_a_nanosecond_is_rounded_up)
{
    // 1 octet at 2.5 Gbit/s is 3.2 ns, at 10 Gbit/s 0.8 ns.
    EXPECT_EQ(link_time_ns(1, 2500), uint64_t{4});
    EXPECT_EQ(link_time_ns(1, 10'000), uint64_t{1});
}

TEST(talker_latency, a_speed_not_known_is_the_slowest_link_of_a_stream)
{
    EXPECT_EQ(link_time_ns(1542, 0), link_time_ns(1542, SLOWEST_STREAM_LINK_MBPS));
}

TEST(talker_latency, a_stream_puts_its_frames_and_their_overhead_on_the_wire)
{
    // A MaxFrameSize of 224 octets is 266 on the wire.
    EXPECT_EQ(stream_interval_octets(224, 1), uint32_t{266});
    EXPECT_EQ(stream_interval_octets(224, 2), uint32_t{532});
    EXPECT_EQ(stream_interval_octets(0, 1), SRP_PER_FRAME_OVERHEAD_OCTETS);
}

TEST(talker_latency, the_port_latency_is_the_sum_of_the_four_shares)
{
    TalkerPortLatency const port{.link_mbps = 1000, .class_interval_octets = 266, .internal_ns = 1000, .propagation_ns = 500};
    // a) 266 octets = 2128 ns, b) 1542 octets = 12336 ns, c) 1000 ns, d) 500 ns.
    EXPECT_EQ(port_tc_max_latency_ns(port), uint32_t{2128 + 12'336 + 1000 + 500});
}

TEST(talker_latency, a_slower_link_declares_more)
{
    TalkerPortLatency port{.link_mbps = 1000, .class_interval_octets = 266};
    uint32_t const gigabit = port_tc_max_latency_ns(port);
    port.link_mbps = 100;
    EXPECT_EQ(port_tc_max_latency_ns(port) - gigabit, uint32_t{(21'280 - 2128) + (123'360 - 12'336)});
}

TEST(talker_latency, every_stream_of_the_class_is_ahead_in_the_queue)
{
    TalkerPortLatency port{.link_mbps = 1000, .class_interval_octets = stream_interval_octets(224, 1)};
    uint32_t const one = port_tc_max_latency_ns(port);
    port.class_interval_octets += stream_interval_octets(28, 1);  // a CRF stream beside it: 70 octets
    EXPECT_EQ(port_tc_max_latency_ns(port) - one, uint32_t{560});
}

TEST(talker_latency, the_defaults_are_an_interval_inside_and_the_longest_copper_link)
{
    TalkerPortLatency const port{.link_mbps = 1000, .class_interval_octets = 0};
    EXPECT_EQ(port_tc_max_latency_ns(port), uint32_t{12'336 + DEFAULT_TALKER_INTERNAL_LATENCY_NS + MAX_LINK_PROPAGATION_NS});
}

TEST(talker_latency, a_sum_past_the_field_is_the_largest_value_it_holds)
{
    TalkerPortLatency const port{
        .link_mbps = 1000, .class_interval_octets = 266, .internal_ns = std::numeric_limits<uint32_t>::max()};
    EXPECT_EQ(port_tc_max_latency_ns(port), std::numeric_limits<uint32_t>::max());
}

// IEEE 802.1Q-2022 Annex L: under a cbs at the class's reservation the queue of one interval drains over
// the interval, so the last stream's frame may wait all of it; at a link too slow for the interval, the link.
TEST(talker_latency, under_a_cbs_the_class_queue_drains_over_its_interval)
{
    TalkerPortLatency port{.link_mbps = 1000, .class_interval_octets = 12 * stream_interval_octets(168, 1), .cbs = true};
    uint32_t const others = 12'336 + DEFAULT_TALKER_INTERNAL_LATENCY_NS + MAX_LINK_PROPAGATION_NS;
    EXPECT_EQ(port_tc_max_latency_ns(port), uint32_t{CLASS_A_MEASUREMENT_INTERVAL_NS + others});
    port.cbs = false;
    EXPECT_EQ(port_tc_max_latency_ns(port), uint32_t{(12 * 210 * 8) + others});
    port = TalkerPortLatency{.link_mbps = 10, .class_interval_octets = 2000, .cbs = true};
    EXPECT_EQ(
        port_tc_max_latency_ns(port), port_tc_max_latency_ns(TalkerPortLatency{.link_mbps = 10, .class_interval_octets = 2000}));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_talker_latency_test)
