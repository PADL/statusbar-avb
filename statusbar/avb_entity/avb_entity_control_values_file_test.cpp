// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_control_values_file.hpp"

#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>
#include <initializer_list>
#include <string>
#include <string_view>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

auto parses(std::string_view const text) -> bool
{
    return parse_control_values(text).has_value();
}

auto value_of(uint16_t const control, std::initializer_list<uint8_t> const octets) -> SavedControlValue
{
    SavedControlValue saved{.control = control, .value = {}};
    for (uint8_t const octet : octets) {
        saved.value.push_back(octet);
    }
    return saved;
}

}  // namespace

TEST(control_values_file, the_text_is_the_magic_and_one_line_per_control_with_its_values_in_hex)
{
    // 1000 Hz and -20 dBFS as one LINEAR_FLOAT each, and a mute.
    std::array<SavedControlValue, 3> const values{
        value_of(1, {0x44, 0x7A, 0x00, 0x00}), value_of(2, {0xC1, 0xA0, 0x00, 0x00}), value_of(3, {0xFF})};
    auto const text = serialize_control_values(values);
    EXPECT_EQ(text, std::string{"statusbar-control-values v1\ncontrol 1 447a0000\ncontrol 2 c1a00000\ncontrol 3 ff\n"});
    auto const back = parse_control_values(text);
    EXPECT_TRUE(back.has_value() && back->size() == 3);
    EXPECT_TRUE(back.has_value() && (*back)[0] == values[0] && (*back)[1] == values[1] && (*back)[2] == values[2]);
}

TEST(control_values_file, a_file_with_no_control_holds_none_and_a_control_with_no_octets_has_no_line)
{
    auto const none = parse_control_values("# nothing set\n\nstatusbar-control-values v1\n");
    EXPECT_TRUE(none.has_value() && none->empty());
    std::array<SavedControlValue, 2> const values{value_of(4, {}), value_of(5, {0x00})};
    EXPECT_EQ(serialize_control_values(values), std::string{"statusbar-control-values v1\ncontrol 5 00\n"});
}

TEST(control_values_file, hex_digits_of_either_case_are_read)
{
    auto const read = parse_control_values("statusbar-control-values v1\ncontrol 7 aBcDeF09\n");
    EXPECT_TRUE(read.has_value() && read->size() == 1);
    EXPECT_TRUE(read.has_value() && (*read)[0] == value_of(7, {0xAB, 0xCD, 0xEF, 0x09}));
}

TEST(control_values_file, a_file_that_is_not_one_is_refused_whole)
{
    EXPECT_FALSE(parses(""));
    EXPECT_FALSE(parses("statusbar-control-values v2\n"));
    EXPECT_FALSE(parses("control 1 00\n"));                               // no magic
    EXPECT_FALSE(parses("statusbar-control-values v1\nunit 0 48000\n"));  // another kind of line
    EXPECT_FALSE(parses("statusbar-control-values v1\ncontrol 1\n"));     // no value
    EXPECT_FALSE(parses("statusbar-control-values v1\ncontrol 1 \n"));
    EXPECT_FALSE(parses("statusbar-control-values v1\ncontrol 1 0\n"));  // half an octet
    EXPECT_FALSE(parses("statusbar-control-values v1\ncontrol 1 0g\n"));
    EXPECT_FALSE(parses("statusbar-control-values v1\ncontrol 1 00 00\n"));
    EXPECT_FALSE(parses("statusbar-control-values v1\ncontrol x 00\n"));
    EXPECT_FALSE(parses("statusbar-control-values v1\ncontrol 70000 00\n"));            // no such index
    EXPECT_FALSE(parses("statusbar-control-values v1\ncontrol 1 00\ncontrol 1 ff\n"));  // one control twice
}

TEST(control_values_file, a_value_longer_than_is_kept_and_more_controls_than_are_kept_fail_the_file)
{
    std::string const most(2 * MAX_SAVED_CONTROL_VALUE_OCTETS, 'a');
    EXPECT_TRUE(parses("statusbar-control-values v1\ncontrol 1 " + most + "\n"));
    EXPECT_FALSE(parses("statusbar-control-values v1\ncontrol 1 " + most + "aa\n"));

    std::string text{"statusbar-control-values v1\n"};
    for (size_t i = 0; i < MAX_SAVED_CONTROL_VALUES; ++i) {
        text += "control " + std::to_string(i) + " 00\n";
    }
    EXPECT_TRUE(parses(text));
    EXPECT_FALSE(parses(text + "control 99 00\n"));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_control_values_file_test)
