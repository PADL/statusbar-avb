// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_milan_settings_file.hpp"

#include "statusbar/test/test.hpp"

#include <string>
#include <string_view>

using namespace statusbar;
using namespace statusbar::avb_entity;
using atdecc::aem::AtdeccString;

namespace {

auto parses(std::string_view const text) -> bool
{
    return parse_milan_settings(text).has_value();
}

}  // namespace

TEST(milan_settings_file, the_text_is_the_magic_the_system_and_one_line_per_clock_domain)
{
    SavedMilanSettings settings{};
    settings.system = SavedSystemUniqueId{.id = 0x0123456789ABCDEFULL, .name = AtdeccString{"Hall"}};
    (void)settings.domains.try_push_back({.clock_domain = 0, .user_priority = 200, .domain_name = AtdeccString{"Stage"}});
    (void)settings.domains.try_push_back(
        {.clock_domain = 1, .user_priority = std::nullopt, .domain_name = AtdeccString{"DEFAULT"}});
    EXPECT_EQ(
        serialize_milan_settings(settings),
        std::string{
            "statusbar-milan-settings v1\nsystem 0123456789abcdef 48616c6c\ndomain 0 200 5374616765\ndomain 1 - 44454641554c54\n"});
}

TEST(milan_settings_file, what_was_written_is_read_back)
{
    SavedMilanSettings settings{};
    settings.system = SavedSystemUniqueId{.id = 7, .name = AtdeccString{"Caf\xc3\xa9 \n#"}};
    (void)settings.domains.try_push_back({.clock_domain = 3, .user_priority = 0, .domain_name = AtdeccString{"A"}});
    (void)settings.domains.try_push_back({.clock_domain = 2, .user_priority = std::nullopt, .domain_name = AtdeccString{}});
    auto const back = parse_milan_settings(serialize_milan_settings(settings));
    EXPECT_TRUE(back.has_value());
    EXPECT_TRUE(back->system.has_value() && back->system->id == 7 && back->system->name.value == settings.system->name.value);
    EXPECT_EQ(back->domains.size(), size_t{2});
    EXPECT_TRUE(back->domains[0].clock_domain == 3 && back->domains[0].user_priority == uint8_t{0});
    EXPECT_TRUE(back->domains[0].domain_name.as_string_view() == "A");
    // No user priority, and a name of no octets: both are kept as they are.
    EXPECT_TRUE(back->domains[1].clock_domain == 2 && !back->domains[1].user_priority.has_value());
    EXPECT_EQ(back->domains[1].domain_name.length(), size_t{0});
}

TEST(milan_settings_file, a_system_with_no_name_and_a_file_with_nothing_are_read)
{
    auto const unnamed = parse_milan_settings("statusbar-milan-settings v1\nsystem 00000000000000ff\n");
    EXPECT_TRUE(unnamed.has_value() && unnamed->system.has_value());
    EXPECT_TRUE(unnamed->system->id == 0xff && unnamed->system->name.length() == 0);
    auto const none = parse_milan_settings("# nothing set\nstatusbar-milan-settings v1\n\n");
    EXPECT_TRUE(none.has_value() && !none->system.has_value() && none->domains.empty());
}

TEST(milan_settings_file, a_file_that_is_not_one_is_refused_whole)
{
    EXPECT_FALSE(parses(""));
    EXPECT_FALSE(parses("statusbar-milan-settings v2\n"));
    EXPECT_FALSE(parses("system 01 41\n"));                                             // no magic
    EXPECT_FALSE(parses("statusbar-milan-settings v1\nsystem 01 41\nsystem 02 42\n"));  // two systems
    EXPECT_FALSE(parses("statusbar-milan-settings v1\nsystem xyz 41\n"));
    EXPECT_FALSE(parses("statusbar-milan-settings v1\nsystem 01 4\n"));      // half an octet
    EXPECT_FALSE(parses("statusbar-milan-settings v1\ndomain 0 256 41\n"));  // no priority is 256
    EXPECT_FALSE(parses("statusbar-milan-settings v1\ndomain 0 x 41\n"));
    EXPECT_FALSE(parses("statusbar-milan-settings v1\ndomain 0\n"));  // no priority field
    EXPECT_FALSE(parses("statusbar-milan-settings v1\ndomain 0 - 4g\n"));
    EXPECT_FALSE(parses("statusbar-milan-settings v1\ndomain 0 - 41\ndomain 0 - 42\n"));  // one domain twice
    EXPECT_FALSE(parses("statusbar-milan-settings v1\nname 41\n"));                       // another kind of line
    EXPECT_TRUE(parses("statusbar-milan-settings v1\ndomain 0 255 41\n"));
}

TEST(milan_settings_file, more_clock_domains_than_are_kept_fail_the_file)
{
    std::string text{"statusbar-milan-settings v1\n"};
    for (size_t i = 0; i < MAX_SAVED_CLOCK_DOMAIN_SETTINGS; ++i) {
        text += "domain " + std::to_string(i) + " - 41\n";
    }
    EXPECT_TRUE(parses(text));
    EXPECT_FALSE(parses(text + "domain 99 - 41\n"));
}

TEST(milan_settings_file, a_missing_file_is_no_saved_setting)
{
    auto const loaded = load_milan_settings("/no-such-directory-of-statusbar/milan-settings");
    EXPECT_TRUE(loaded.has_value() && !loaded->system.has_value() && loaded->domains.empty());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_milan_settings_file_test)
