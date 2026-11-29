// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_sampling_rates_file.hpp"

#include "statusbar/test/test.hpp"

#include <array>
#include <string>
#include <string_view>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

auto parses(std::string_view const text) -> bool
{
    return parse_sampling_rates(text).has_value();
}

}  // namespace

TEST(sampling_rates_file, the_text_is_the_magic_and_one_line_per_audio_unit)
{
    std::array<SavedSamplingRate, 2> const rates{{{.audio_unit = 0, .rate_hz = 96'000}, {.audio_unit = 1, .rate_hz = 44'100}}};
    EXPECT_EQ(serialize_sampling_rates(rates), std::string{"statusbar-sampling-rates v1\nunit 0 96000\nunit 1 44100\n"});
    auto const back = parse_sampling_rates(serialize_sampling_rates(rates));
    EXPECT_TRUE(back.has_value() && back->size() == 2);
    EXPECT_TRUE((*back)[0] == rates[0] && (*back)[1] == rates[1]);
}

TEST(sampling_rates_file, a_file_with_no_unit_holds_none)
{
    auto const none = parse_sampling_rates("# nothing set\n\nstatusbar-sampling-rates v1\n");
    EXPECT_TRUE(none.has_value() && none->empty());
}

TEST(sampling_rates_file, a_file_that_is_not_one_is_refused_whole)
{
    EXPECT_FALSE(parses(""));
    EXPECT_FALSE(parses("statusbar-sampling-rates v2\n"));
    EXPECT_FALSE(parses("unit 0 48000\n"));                                 // no magic
    EXPECT_FALSE(parses("statusbar-sampling-rates v1\noutput 0 48000\n"));  // another kind of line
    EXPECT_FALSE(parses("statusbar-sampling-rates v1\nunit 0\n"));          // no rate
    EXPECT_FALSE(parses("statusbar-sampling-rates v1\nunit 0 0\n"));        // no rate is 0 Hz
    EXPECT_FALSE(parses("statusbar-sampling-rates v1\nunit 0 48k\n"));
    EXPECT_FALSE(parses("statusbar-sampling-rates v1\nunit 0 48000 1\n"));
    EXPECT_FALSE(parses("statusbar-sampling-rates v1\nunit 0 48000\nunit 0 96000\n"));  // one unit twice
}

TEST(sampling_rates_file, more_units_than_are_kept_fail_the_file)
{
    std::string text{"statusbar-sampling-rates v1\n"};
    for (size_t i = 0; i < MAX_SAVED_SAMPLING_RATES; ++i) {
        text += "unit " + std::to_string(i) + " 48000\n";
    }
    EXPECT_TRUE(parses(text));
    EXPECT_FALSE(parses(text + "unit 99 48000\n"));
}

TEST(sampling_rates_file, a_missing_file_is_no_saved_rate)
{
    auto const loaded = load_sampling_rates("/no-such-directory-of-statusbar/sampling-rates");
    EXPECT_TRUE(loaded.has_value() && loaded->empty());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_sampling_rates_file_test)
