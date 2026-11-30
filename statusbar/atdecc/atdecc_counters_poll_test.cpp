// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/atdecc/atdecc_counters_poll.hpp"

#include "statusbar/test/test.hpp"

using namespace statusbar;
using namespace statusbar::atdecc;

// IEEE 1722.1-2021 9.2.2.8: two runs of the poller on one station are two
// controllers, each with its own ID, so neither takes the other's responses.
TEST(counters_poll, each_run_has_a_controller_id_of_its_own)
{
    EXPECT_TRUE(counters_controller_id(4242) != counters_controller_id(4243));
    EXPECT_TRUE(counters_controller_id(0x1234) == (ieee::Eui64{0x70, 0xB3, 0xD5, 0xED, 0xC0, 0x02, 0x12, 0x34}));
    EXPECT_TRUE(counters_controller_id(0x51234) == counters_controller_id(0x1234));  // the low 16 bits
}

// 7.4.42.2: the answer names the descriptor it is about. One about another
// descriptor (a CLOCK_DOMAIN's for an AVB_INTERFACE poll) is not this poll's.
TEST(counters_poll, an_answer_counts_only_for_the_descriptor_asked_for)
{
    aem::AemCountersPayload answer{};
    answer.descriptor_type = doublet_t{aem::DESCRIPTOR_CLOCK_DOMAIN};
    answer.descriptor_index = doublet_t{0};
    EXPECT_TRUE(counters_answer_is_for(answer, aem::DESCRIPTOR_CLOCK_DOMAIN, 0));
    EXPECT_FALSE(counters_answer_is_for(answer, aem::DESCRIPTOR_AVB_INTERFACE, 0));
    EXPECT_FALSE(counters_answer_is_for(answer, aem::DESCRIPTOR_CLOCK_DOMAIN, 1));
}

TEST_MAIN(statusbar_atdecc, atdecc_counters_poll_test)
