// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_channel_spread.hpp"

#include "statusbar/test/test.hpp"

#include <algorithm>
#include <cstddef>
#include <memory_resource>
#include <span>
#include <system_error>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

auto make(size_t const inputs, size_t const outputs, size_t const max_frames = 8) -> StatusValue<ChannelSpread>
{
    return ChannelSpread::create(
        ChannelSpreadConfig{.inputs = inputs, .outputs = outputs, .max_frames = max_frames}, std::pmr::get_default_resource());
}

/// @p frames frames of every input filled: input c holds @p of(c).
template <typename ValueOfInput>
auto fill(ChannelSpread& spread, size_t const frames, ValueOfInput of) -> bool
{
    auto const rooms = spread.room(frames);
    for (size_t c = 0; c < rooms.size(); ++c) {
        std::ranges::fill(rooms[c].sample, of(c));
    }
    return rooms.size() == spread.inputs();
}

/// Whether channel @p channel of every frame of @p audio, @p channels wide, is @p value, to within rounding.
auto channel_is(std::span<float const> const audio, size_t const channels, size_t const channel, float const value) -> bool
{
    for (size_t i = channel; i < audio.size(); i += channels) {
        if ((audio[i] < (value - 1e-6F)) || (audio[i] > (value + 1e-6F))) {
            return false;
        }
    }
    return true;
}

}  // namespace

TEST(channel_spread, no_channels_too_many_channels_and_no_frames_are_refused)
{
    auto const invalid = std::make_error_code(std::errc::invalid_argument);
    EXPECT_TRUE((!make(0, 8).has_value()) && (make(0, 8).error() == invalid));
    EXPECT_TRUE((!make(2, 0).has_value()) && (make(2, 0).error() == invalid));
    EXPECT_FALSE(make(ChannelSpread::MAX_CHANNELS + 1, 8).has_value());
    EXPECT_FALSE(make(2, ChannelSpread::MAX_CHANNELS + 1).has_value());
    EXPECT_FALSE(make(2, 8, 0).has_value());
    EXPECT_TRUE(make(ChannelSpread::MAX_CHANNELS, ChannelSpread::MAX_CHANNELS).has_value());
    EXPECT_TRUE(make(1, 1, 1).has_value());
}

// A stereo capture under an entity of eight: left on the even channels, right on the odd, at unity.
TEST(channel_spread, two_onto_eight_puts_left_on_the_even_channels_and_right_on_the_odd_at_unity)
{
    auto spread = make(2, 8);
    EXPECT_TRUE(spread.has_value());
    EXPECT_EQ(spread->gain(), 1.0F);
    EXPECT_TRUE(fill(*spread, 6, [](size_t const c) { return c == 0 ? 0.25F : -0.5F; }));
    std::vector<float> audio(6 * 8, 0.0F);
    EXPECT_TRUE(spread->add_to(audio, 6));
    for (size_t j = 0; j < 8; ++j) {
        EXPECT_TRUE(channel_is(audio, 8, j, (j % 2) == 0 ? 0.25F : -0.5F));
    }
}

// The spread adds: what the audio held before stays in it.
TEST(channel_spread, the_inputs_are_added_to_what_the_audio_holds)
{
    auto spread = make(1, 4);
    EXPECT_TRUE(fill(*spread, 3, [](size_t) { return 0.125F; }));
    std::vector<float> audio(3 * 4, 0.5F);
    EXPECT_TRUE(spread->add_to(audio, 3));
    for (size_t j = 0; j < 4; ++j) {
        EXPECT_TRUE(channel_is(audio, 4, j, 0.625F));
    }
}

TEST(channel_spread, eight_onto_two_adds_the_odd_inputs_left_and_the_even_right_at_a_quarter)
{
    auto spread = make(8, 2);
    EXPECT_EQ(spread->gain(), 0.25F);
    EXPECT_TRUE(fill(*spread, 4, [](size_t const c) { return static_cast<float>(c + 1) / 16.0F; }));
    std::vector<float> audio(4 * 2, 0.0F);
    EXPECT_TRUE(spread->add_to(audio, 4));
    EXPECT_TRUE(channel_is(audio, 2, 0, (1.0F + 3.0F + 5.0F + 7.0F) / 64.0F));
    EXPECT_TRUE(channel_is(audio, 2, 1, (2.0F + 4.0F + 6.0F + 8.0F) / 64.0F));
}

// Every input at full scale and in phase onto silence: no output passes full scale, and every one
// has content, for any pair of counts.
TEST(channel_spread, inputs_at_full_scale_never_add_up_past_full_scale_and_every_output_has_content)
{
    for (size_t inputs = 1; inputs <= 9; ++inputs) {
        for (size_t outputs = 1; outputs <= 9; ++outputs) {
            auto spread = make(inputs, outputs);
            EXPECT_TRUE(fill(*spread, 2, [](size_t) { return 1.0F; }));
            std::vector<float> audio(2 * outputs, 0.0F);
            EXPECT_TRUE(spread->add_to(audio, 2));
            for (float const s : audio) {
                EXPECT_TRUE((s > 0.0F) && (s <= 1.000001F));
            }
        }
    }
}

TEST(channel_spread, the_frames_keep_their_order)
{
    auto spread = make(2, 2);
    auto const rooms = spread->room(4);
    for (size_t frame = 0; frame < 4; ++frame) {
        rooms[0].sample[frame] = static_cast<float>(frame + 1) / 10.0F;
        rooms[1].sample[frame] = -static_cast<float>(frame + 1) / 10.0F;
    }
    std::vector<float> audio(4 * 2, 0.0F);
    EXPECT_TRUE(spread->add_to(audio, 4));
    for (size_t frame = 0; frame < 4; ++frame) {
        EXPECT_EQ(audio[frame * 2], rooms[0].sample[frame]);
        EXPECT_EQ(audio[(frame * 2) + 1], rooms[1].sample[frame]);
    }
}

// A block of no frames or more than the spread was made for has no room, and audio that is not the
// block's frames of the outputs is left as it was.
TEST(channel_spread, a_block_that_is_too_long_empty_or_not_whole_frames_is_not_added)
{
    auto spread = make(2, 8, 6);
    EXPECT_EQ(spread->room(6).size(), size_t{2});
    EXPECT_EQ(spread->room(6)[0].sample.size(), size_t{6});
    EXPECT_TRUE(spread->room(7).empty());
    EXPECT_TRUE(spread->room(0).empty());
    EXPECT_TRUE(fill(*spread, 6, [](size_t) { return 0.5F; }));
    std::vector<float> audio(7 * 8, 0.0F);
    EXPECT_FALSE(spread->add_to(std::span<float>{audio}.first(47), 6));
    EXPECT_FALSE(spread->add_to(std::span<float>{audio}.first(48), 5));
    EXPECT_FALSE(spread->add_to(audio, 7));
    EXPECT_FALSE(spread->add_to({}, 0));
    EXPECT_TRUE(std::ranges::all_of(audio, [](float const s) { return s == 0.0F; }));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_channel_spread_test)
