// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_user_names_file.hpp"

#include "statusbar/test/test.hpp"

#include <string>
#include <string_view>

using namespace statusbar;
using namespace statusbar::avb_entity;
using atdecc::aem::AtdeccString;

namespace {

auto parses(std::string_view const text) -> bool
{
    return parse_user_names(text).has_value();
}

}  // namespace

TEST(user_names_file, the_text_is_the_magic_the_group_and_one_line_per_object)
{
    SavedUserNames names{.group = AtdeccString{"Band"}};
    names.objects.push_back({.descriptor_type = 5, .descriptor_index = 1, .name = AtdeccString{"Keys"}});
    names.objects.push_back({.descriptor_type = 36, .descriptor_index = 0, .name = AtdeccString{"House"}});
    EXPECT_EQ(
        serialize_user_names(names),
        std::string{"statusbar-user-names v1\ngroup 42616e64\nobject 5 1 4b657973\nobject 36 0 486f757365\n"});
}

TEST(user_names_file, what_was_written_is_read_back)
{
    SavedUserNames names{.group = AtdeccString{"Caf\xc3\xa9 \n#"}};
    names.objects.push_back({.descriptor_type = 0x1a, .descriptor_index = 1020, .name = AtdeccString{"Identify"}});
    auto const back = parse_user_names(serialize_user_names(names));
    EXPECT_TRUE(back.has_value());
    EXPECT_TRUE(back->group.has_value() && back->group->value == names.group->value);
    EXPECT_EQ(back->objects.size(), size_t{1});
    EXPECT_EQ(back->objects[0].descriptor_type, 0x1a);
    EXPECT_EQ(back->objects[0].descriptor_index, 1020);
    EXPECT_TRUE(back->objects[0].name.value == names.objects[0].name.value);
}

TEST(user_names_file, a_file_with_no_name_holds_none)
{
    EXPECT_EQ(serialize_user_names(SavedUserNames{}), std::string{"statusbar-user-names v1\n"});
    auto const none = parse_user_names("# nothing renamed\nstatusbar-user-names v1\n\n");
    EXPECT_TRUE(none.has_value() && !none->group.has_value() && none->objects.empty());
}

TEST(user_names_file, a_file_that_is_not_one_is_refused_whole)
{
    EXPECT_FALSE(parses(""));
    EXPECT_FALSE(parses("statusbar-user-names v2\n"));
    EXPECT_FALSE(parses("group 41\n"));                                     // no magic
    EXPECT_FALSE(parses("statusbar-user-names v1\ngroup 41\ngroup 42\n"));  // two group names
    EXPECT_FALSE(parses("statusbar-user-names v1\ngroup 4\n"));             // half an octet
    EXPECT_FALSE(parses("statusbar-user-names v1\nobject 5 41\n"));         // no index
    EXPECT_FALSE(parses("statusbar-user-names v1\nobject 5 x 41\n"));
    EXPECT_FALSE(parses("statusbar-user-names v1\nobject 70000 0 41\n"));  // no descriptor type
    EXPECT_FALSE(parses("statusbar-user-names v1\nobject 5 0 4g\n"));
    EXPECT_FALSE(parses("statusbar-user-names v1\nobject 5 0 " + std::string(130, '4') + "\n"));
    EXPECT_FALSE(parses("statusbar-user-names v1\nname 41\n"));  // another kind of line
    EXPECT_TRUE(parses("statusbar-user-names v1\nobject 5 0 " + std::string(128, '4') + "\n"));
}

TEST(user_names_file, more_objects_than_an_entity_has_names_fail_the_file)
{
    std::string text{"statusbar-user-names v1\n"};
    for (size_t i = 0; i < MAX_SAVED_OBJECT_NAMES; ++i) {
        text += "object 26 " + std::to_string(i) + " 41\n";
    }
    EXPECT_TRUE(parses(text));
    EXPECT_FALSE(parses(text + "object 26 5000 41\n"));
}

TEST(user_names_file, a_missing_file_is_no_saved_name)
{
    auto const loaded = load_user_names("/no-such-directory-of-statusbar/user-names");
    EXPECT_TRUE(loaded.has_value() && !loaded->group.has_value() && loaded->objects.empty());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_user_names_file_test)
