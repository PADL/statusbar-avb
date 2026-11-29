// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_entity_counters.hpp"

#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>

using namespace statusbar;
using namespace statusbar::avb_entity;

// Milan v1.3 Table 5.10 and IEEE 1722.1-2021 7.4.42: LINK_UP at 0x00000001, LINK_DOWN at 0x00000002,
// GPTP_GM_CHANGED at 0x00000020, each value at the slot of its bit.
TEST(avb_interface_counters, the_counters_go_at_the_bits_of_table_5_10)
{
    AvbInterfaceCounters c;
    (void)c.link_went_up();
    c.grandmaster_changed();
    c.grandmaster_changed();
    uint32_t valid = 0;
    std::array<uint32_t, 32> out{};
    c.fill(valid, out);
    EXPECT_EQ(valid, 0x0000'0023U);
    EXPECT_EQ(out[0], 1U);
    EXPECT_EQ(out[1], 0U);
    EXPECT_EQ(out[5], 2U);
    // fill() adds its bits and slots, and leaves the others as they were.
    uint32_t more = 0x8000'0000U;
    std::array<uint32_t, 32> kept{};
    kept[31] = 7;
    c.fill(more, kept);
    EXPECT_TRUE(more == 0x8000'0023U && kept[31] == 7U);
}

// Milan v1.3 5.3.6.3: "either LINK_UP=LINK_DOWN ... or LINK_UP=LINK_DOWN+1": a change is counted once,
// a repeat of the state it is in not at all.
TEST(avb_interface_counters, link_up_and_link_down_keep_the_rule_of_5_3_6_3)
{
    AvbInterfaceCounters c;
    EXPECT_FALSE(c.link_went_down());  // down already
    EXPECT_TRUE(c.link_went_up());
    EXPECT_FALSE(c.link_went_up());
    EXPECT_TRUE(c.link_up() == 1U && c.link_down() == 0U);
    EXPECT_TRUE(c.link_went_down());
    EXPECT_FALSE(c.link_went_down());
    EXPECT_TRUE(c.link_up() == 1U && c.link_down() == 1U);
    for (int i = 0; i < 5; ++i) {
        (void)c.link_went_up();
        (void)c.link_went_down();
    }
    EXPECT_TRUE(c.link_up() == 6U && c.link_down() == 6U);
}

// Milan v1.3 Table 5.12: LOCKED at 0x00000001 and UNLOCKED at 0x00000002; 5.3.11.2: "either LOCKED=UNLOCKED ... or
// LOCKED=UNLOCKED+1". The clock starts unlocked, and only a change is counted.
TEST(clock_domain_counters, locked_and_unlocked_count_each_change_and_keep_the_rule_of_5_3_11_2)
{
    ClockDomainCounters c;
    EXPECT_FALSE(c.follow(false));
    EXPECT_TRUE(c.follow(true));
    EXPECT_FALSE(c.follow(true));
    EXPECT_TRUE(c.locked() == 1U && c.unlocked() == 0U);
    EXPECT_TRUE(c.follow(false));
    EXPECT_TRUE(c.locked() == 1U && c.unlocked() == 1U);
    uint32_t valid = 0;
    std::array<uint32_t, 32> out{};
    c.fill(valid, out);
    EXPECT_EQ(valid, 0x0000'0003U);
    EXPECT_TRUE(out[0] == 1U && out[1] == 1U);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_entity_counters_test)
