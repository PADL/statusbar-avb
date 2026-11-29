// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_max_transit_times_file.hpp"

#include "statusbar/test/test.hpp"

#include <array>
#include <string>
#include <string_view>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

auto parses(std::string_view const text) -> bool
{
    return parse_max_transit_times(text).has_value();
}

}  // namespace

TEST(max_transit_times_file, the_text_is_the_magic_and_one_line_per_stream_output)
{
    std::array<SavedMaxTransitTime, 2> const times{
        {{.stream_index = 0, .offset_ns = 1'500'000}, {.stream_index = 2, .offset_ns = 0}}};
    EXPECT_EQ(serialize_max_transit_times(times), std::string{"statusbar-max-transit-times v1\noutput 0 1500000\noutput 2 0\n"});
    auto const back = parse_max_transit_times(serialize_max_transit_times(times));
    EXPECT_TRUE(back.has_value() && back->size() == 2);
    EXPECT_TRUE((*back)[0] == times[0] && (*back)[1] == times[1]);
}

TEST(max_transit_times_file, a_file_with_no_stream_holds_none)
{
    auto const none = parse_max_transit_times("# nothing set\n\nstatusbar-max-transit-times v1\n");
    EXPECT_TRUE(none.has_value() && none->empty());
}

TEST(max_transit_times_file, the_largest_offset_the_command_takes_is_read_and_one_past_it_is_not)
{
    EXPECT_TRUE(parses("statusbar-max-transit-times v1\noutput 1 2147483647\n"));
    EXPECT_FALSE(parses("statusbar-max-transit-times v1\noutput 1 2147483648\n"));
}

TEST(max_transit_times_file, a_file_that_is_not_one_is_refused_whole)
{
    EXPECT_FALSE(parses(""));
    EXPECT_FALSE(parses("statusbar-max-transit-times v2\n"));
    EXPECT_FALSE(parses("output 0 1\n"));                                 // no magic
    EXPECT_FALSE(parses("statusbar-max-transit-times v1\ninput 0 1\n"));  // another kind of line
    EXPECT_FALSE(parses("statusbar-max-transit-times v1\noutput 0\n"));   // no offset
    EXPECT_FALSE(parses("statusbar-max-transit-times v1\noutput 0 12x\n"));
    EXPECT_FALSE(parses("statusbar-max-transit-times v1\noutput 0 1 2\n"));
    EXPECT_FALSE(parses("statusbar-max-transit-times v1\noutput 0 1\noutput 0 2\n"));  // one stream twice
}

TEST(max_transit_times_file, more_lines_than_an_entity_has_streams_fail_the_file)
{
    std::string text{"statusbar-max-transit-times v1\n"};
    for (size_t i = 0; i < MAX_ENTITY_STREAMS; ++i) {
        text += "output " + std::to_string(i) + " 1\n";
    }
    EXPECT_TRUE(parses(text));
    EXPECT_FALSE(parses(text + "output 99 1\n"));
}

TEST(max_transit_times_file, a_missing_file_is_no_saved_offset)
{
    auto const loaded = load_max_transit_times("/no-such-directory-of-statusbar/max-transit-times");
    EXPECT_TRUE(loaded.has_value() && loaded->empty());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_max_transit_times_file_test)
