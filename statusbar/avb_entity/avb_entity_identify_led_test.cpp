// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// IdentifyLed: an LED of the kernel's LED class shows the IDENTIFY control (Milan v1.3 5.3.12), on a
// directory of plain files standing in for the LED.

#include "statusbar/avb_entity/avb_entity_identify_led.hpp"

#include "statusbar/test/test.hpp"

#include <unistd.h>

#include <filesystem>
#include <format>
#include <fstream>
#include <optional>
#include <string>

using statusbar::avb_entity::IdentifyLed;

namespace {

/// A directory of an LED's files, its trigger file holding @p triggers; removed with the object.
struct LedFiles
{
    std::filesystem::path dir;

    explicit LedFiles(std::string_view const name, std::string_view const triggers)
        : dir{std::filesystem::temp_directory_path() / std::format("identify-led-{}-{}", name, ::getpid())}
    {
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        std::ofstream{dir / "trigger"} << triggers << '\n';
    }
    LedFiles(LedFiles const&) = delete;
    auto operator=(LedFiles const&) -> LedFiles& = delete;
    ~LedFiles() { std::filesystem::remove_all(dir); }

    /// The first line of the LED's file @p name; "<none>" when there is no such file.
    [[nodiscard]] auto line(char const* const name) const -> std::string
    {
        std::ifstream in{dir / name};
        std::string text{"<none>"};
        std::getline(in, text);
        return text;
    }
};

}  // namespace

// The trigger in force is the one in square brackets.
TEST(identify_led, the_trigger_in_force_is_the_one_in_brackets)
{
    EXPECT_TRUE(IdentifyLed::trigger_in_force("none rc-feedback timer [mmc0] heartbeat\n") == std::optional<std::string>{"mmc0"});
    EXPECT_TRUE(IdentifyLed::trigger_in_force("[none] timer mmc0") == std::optional<std::string>{"none"});
    EXPECT_TRUE(IdentifyLed::trigger_in_force("none timer [default-on]") == std::optional<std::string>{"default-on"});
    EXPECT_FALSE(IdentifyLed::trigger_in_force("none timer mmc0").has_value());
    EXPECT_FALSE(IdentifyLed::trigger_in_force("none [] mmc0").has_value());
    EXPECT_FALSE(IdentifyLed::trigger_in_force("none [mmc0").has_value());
    EXPECT_FALSE(IdentifyLed::trigger_in_force("").has_value());
}

// Milan v1.3 5.3.12: in identification mode the LED blinks, and when the control is back at 0 it does what it
// did before.
TEST(identify_led, the_led_blinks_while_identifying_and_goes_back_to_its_trigger_after)
{
    LedFiles files{"blink", "none rc-feedback timer [mmc0] heartbeat"};
    IdentifyLed led{files.dir};
    EXPECT_FALSE(led.identifying());
    EXPECT_TRUE(led.show(false));  // nothing to undo: nothing written
    EXPECT_EQ(files.line("trigger"), std::string{"none rc-feedback timer [mmc0] heartbeat"});

    EXPECT_TRUE(led.show(true));
    EXPECT_TRUE(led.identifying());
    EXPECT_EQ(files.line("trigger"), std::string{"timer"});
    EXPECT_EQ(files.line("delay_on"), std::string{IdentifyLed::BLINK_MS});
    EXPECT_EQ(files.line("delay_off"), std::string{IdentifyLed::BLINK_MS});

    // Asked again for what it shows, it does not take the timer trigger for the one to go back to.
    EXPECT_TRUE(led.show(true));
    EXPECT_TRUE(led.show(false));
    EXPECT_FALSE(led.identifying());
    EXPECT_EQ(files.line("trigger"), std::string{"mmc0"});
}

// An LED with no trigger named in force goes back to none, and one left blinking is put back when the
// entity goes away.
TEST(identify_led, an_led_left_blinking_is_put_back_at_the_end)
{
    LedFiles files{"end", "none timer mmc0"};
    {
        IdentifyLed led{files.dir};
        EXPECT_TRUE(led.show(true));
        EXPECT_EQ(files.line("trigger"), std::string{"timer"});
    }
    EXPECT_EQ(files.line("trigger"), std::string{"none"});
}

// No such LED: show() says so, and the entity carries on.
TEST(identify_led, an_led_that_cannot_be_written_is_reported)
{
    IdentifyLed led{std::filesystem::temp_directory_path() / std::format("identify-led-absent-{}", ::getpid()) / "no-such-led"};
    EXPECT_FALSE(led.show(true));
    EXPECT_TRUE(led.identifying());  // the state asked for is kept
    EXPECT_TRUE(led.show(true));     // the same again: nothing more to do
    EXPECT_FALSE(led.show(false));   // and it cannot be put back either
}

TEST_MAIN(statusbar_avb_entity, avb_entity_identify_led_test)
