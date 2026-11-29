// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/atdecc/atdecc_counter_names.hpp"

#include "statusbar/test/test.hpp"

using namespace statusbar;
using namespace statusbar::atdecc;

// IEEE 1722.1-2021 Tables 7-152 and 7-153; Milan v1.3 Table 5.10: LINK_UP at bit value 0x00000001, LINK_DOWN at
// 0x00000002, GPTP_GM_CHANGED at 0x00000020.
TEST(counter_names, an_avb_interface_s_counters_are_named_by_table_7_152)
{
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_AVB_INTERFACE, 0), "LINK_UP");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_AVB_INTERFACE, 1), "LINK_DOWN");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_AVB_INTERFACE, 2), "FRAMES_TX");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_AVB_INTERFACE, 3), "FRAMES_RX");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_AVB_INTERFACE, 4), "RX_CRC_ERROR");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_AVB_INTERFACE, 5), "GPTP_GM_CHANGED");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_AVB_INTERFACE, 6), "counter[6]");
    EXPECT_FALSE(counter_is_error(aem::DESCRIPTOR_AVB_INTERFACE, 0));
    EXPECT_TRUE(counter_is_error(aem::DESCRIPTOR_AVB_INTERFACE, 1));
}

// Tables 7-154 and 7-155; Milan v1.3 Table 5.12: LOCKED at 0x00000001, UNLOCKED at 0x00000002.
TEST(counter_names, a_clock_domain_s_counters_are_named_by_table_7_154)
{
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_CLOCK_DOMAIN, 0), "LOCKED");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_CLOCK_DOMAIN, 1), "UNLOCKED");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_CLOCK_DOMAIN, 2), "counter[2]");
    EXPECT_FALSE(counter_is_error(aem::DESCRIPTOR_CLOCK_DOMAIN, 0));
    EXPECT_TRUE(counter_is_error(aem::DESCRIPTOR_CLOCK_DOMAIN, 1));
}

// The stream names as the tool had them: Table 7-157 for an input, Table 7-158 for an output.
TEST(counter_names, the_stream_counters_keep_their_names)
{
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_STREAM_INPUT, 0), "MEDIA_LOCKED");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_STREAM_INPUT, 3), "SEQ_NUM_MISMATCH");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_STREAM_INPUT, 11), "FRAMES_RX");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_STREAM_OUTPUT, 0), "STREAM_START");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_STREAM_OUTPUT, 7), "FRAMES_TX");
    EXPECT_TRUE(counter_is_error(aem::DESCRIPTOR_STREAM_INPUT, 1));
    EXPECT_FALSE(counter_is_error(aem::DESCRIPTOR_STREAM_OUTPUT, 0));
}

// Slots 24 to 31 are ENTITY_SPECIFIC_8 to ENTITY_SPECIFIC_1 for every type; the ENTITY has those alone.
TEST(counter_names, the_entity_specific_slots_and_the_entity_itself)
{
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_CLOCK_DOMAIN, 24), "ENTITY_SPECIFIC_8");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_AVB_INTERFACE, 31), "ENTITY_SPECIFIC_1");
    EXPECT_TRUE(counter_names(aem::DESCRIPTOR_ENTITY).empty());
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_ENTITY, 0), "counter[0]");
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_ENTITY, 31), "ENTITY_SPECIFIC_1");
    EXPECT_FALSE(counter_is_error(aem::DESCRIPTOR_ENTITY, 31));
    EXPECT_EQ(counter_name(aem::DESCRIPTOR_STREAM_INPUT, 32), "counter[32]");
}

TEST(counter_names, a_descriptor_type_is_named_for_a_report)
{
    EXPECT_EQ(counters_descriptor_name(aem::DESCRIPTOR_AVB_INTERFACE), "AVB_INTERFACE");
    EXPECT_EQ(counters_descriptor_name(aem::DESCRIPTOR_CLOCK_DOMAIN), "CLOCK_DOMAIN");
    EXPECT_EQ(counters_descriptor_name(aem::DESCRIPTOR_STREAM_INPUT), "STREAM_INPUT");
    EXPECT_EQ(counters_descriptor_name(aem::DESCRIPTOR_STREAM_OUTPUT), "STREAM_OUTPUT");
    EXPECT_EQ(counters_descriptor_name(aem::DESCRIPTOR_ENTITY), "ENTITY");
    EXPECT_EQ(counters_descriptor_name(0x0003), "descriptor 0x0003");
}

TEST_MAIN(statusbar_atdecc, atdecc_counter_names_test)
