// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_entity_name_file.hpp"

#include "statusbar/test/test.hpp"

#include <string>
#include <string_view>

using namespace statusbar;
using namespace statusbar::avb_entity;
using atdecc::aem::AtdeccString;

namespace {

auto parses(std::string_view const text) -> bool
{
    return parse_entity_name(text).has_value();
}

/// @p text parses to exactly @p name.
auto parses_to(std::string_view const text, AtdeccString const& name) -> bool
{
    auto const parsed = parse_entity_name(text);
    return parsed.has_value() && parsed->value == name.value;
}

}  // namespace

TEST(entity_name_file, the_text_is_the_magic_and_the_name_in_hex)
{
    EXPECT_EQ(
        serialize_entity_name(AtdeccString{"Stage left"}), std::string{"statusbar-entity-name v1\nname 5374616765206c656674\n"});
    EXPECT_TRUE(parses_to("statusbar-entity-name v1\nname 5374616765206c656674\n", AtdeccString{"Stage left"}));
}

TEST(entity_name_file, any_octet_of_a_name_comes_back)
{
    // UTF-8 beyond ASCII, a line feed and a '#': none of them is the file's own.
    AtdeccString const name{"Caf\xc3\xa9 \n# 2"};
    EXPECT_TRUE(parses_to(serialize_entity_name(name), name));
    AtdeccString full{};
    full.value.fill(uint8_t{'x'});
    EXPECT_EQ(full.length(), AtdeccString::LENGTH);
    EXPECT_TRUE(parses_to(serialize_entity_name(full), full));
}

TEST(entity_name_file, an_empty_name_is_a_name)
{
    EXPECT_EQ(serialize_entity_name(AtdeccString{}), std::string{"statusbar-entity-name v1\nname \n"});
    EXPECT_TRUE(parses_to(serialize_entity_name(AtdeccString{}), AtdeccString{}));
    EXPECT_TRUE(parses_to("statusbar-entity-name v1\nname\n", AtdeccString{}));
}

TEST(entity_name_file, blank_lines_comments_and_upper_case_hex_are_read)
{
    EXPECT_TRUE(parses_to("# kept by the entity\n\nstatusbar-entity-name v1\n\n# the name\nname 4A6B\r\n", AtdeccString{"Jk"}));
}

TEST(entity_name_file, a_file_that_is_not_one_is_refused_whole)
{
    EXPECT_FALSE(parses(""));
    EXPECT_FALSE(parses("statusbar-entity-name v2\nname 41\n"));  // another form
    EXPECT_FALSE(parses("statusbar-entity-name v1\n"));           // no name line
    EXPECT_FALSE(parses("name 41\n"));                            // no magic
    EXPECT_FALSE(parses("statusbar-entity-name v1\nname 4\n"));   // half an octet
    EXPECT_FALSE(parses("statusbar-entity-name v1\nname 4g\n"));  // not hex
    EXPECT_FALSE(parses("statusbar-entity-name v1\nname41\n"));   // no space
    EXPECT_FALSE(parses("statusbar-entity-name v1\nnamed 41\n"));
    EXPECT_FALSE(parses("statusbar-entity-name v1\nname " + std::string(130, '4') + "\n"));  // 65 octets
    EXPECT_TRUE(parses("statusbar-entity-name v1\nname " + std::string(128, '4') + "\n"));
}

TEST(entity_name_file, a_missing_file_is_no_saved_name)
{
    auto const loaded = load_entity_name("/no-such-directory-of-statusbar/entity-name");
    EXPECT_TRUE(loaded.has_value() && !loaded->has_value());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_entity_name_file_test)
