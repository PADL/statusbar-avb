// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_channel_fold.hpp"

#include "statusbar/test/test.hpp"

#include <array>
#include <cstddef>
#include <memory_resource>
#include <system_error>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

/// @p frames frames of @p inputs channels: channel c of every frame holds @p of(c).
template <typename ValueOfChannel>
auto interleaved(size_t const inputs, size_t const frames, ValueOfChannel of) -> std::vector<float>
{
    std::vector<float> audio(inputs * frames);
    for (size_t i = 0; i < audio.size(); ++i) {
        audio[i] = of(i % inputs);
    }
    return audio;
}

auto make(size_t const inputs, size_t const outputs, size_t const max_frames = 8) -> StatusValue<ChannelFold>
{
    return ChannelFold::create(
        ChannelFoldConfig{.inputs = inputs, .outputs = outputs, .max_frames = max_frames}, std::pmr::get_default_resource());
}

/// Whether every sample of @p block is @p value, to within rounding.
auto all_are(std::span<float const> const block, float const value) -> bool
{
    for (float const s : block) {
        if ((s < (value - 1e-6F)) || (s > (value + 1e-6F))) {
            return false;
        }
    }
    return true;
}

/// Input c alone at full scale, the others silent.
auto only(size_t const c)
{
    return [c](size_t const channel) { return channel == c ? 1.0F : 0.0F; };
}

}  // namespace

TEST(channel_fold, no_channels_too_many_channels_and_no_frames_are_refused)
{
    auto const invalid = std::make_error_code(std::errc::invalid_argument);
    EXPECT_TRUE((!make(0, 2).has_value()) && (make(0, 2).error() == invalid));
    EXPECT_TRUE((!make(8, 0).has_value()) && (make(8, 0).error() == invalid));
    EXPECT_FALSE(make(ChannelFold::MAX_CHANNELS + 1, 2).has_value());
    EXPECT_FALSE(make(8, ChannelFold::MAX_CHANNELS + 1).has_value());
    EXPECT_FALSE(make(8, 2, 0).has_value());
    EXPECT_TRUE(make(ChannelFold::MAX_CHANNELS, ChannelFold::MAX_CHANNELS).has_value());
    EXPECT_TRUE(make(1, 1, 1).has_value());
}

TEST(channel_fold, eight_onto_two_puts_the_odd_channels_left_and_the_even_right_at_a_quarter)
{
    auto fold = make(8, 2);
    EXPECT_TRUE(fold.has_value());
    EXPECT_EQ(fold->gain(), 0.25F);
    for (size_t c = 0; c < 8; ++c) {
        auto const audio = interleaved(8, 6, only(c));
        auto const blocks = fold->fold(audio, 6);
        EXPECT_EQ(blocks.size(), size_t{2});
        EXPECT_EQ(blocks[0].sample.size(), size_t{6});
        EXPECT_TRUE(all_are(blocks[c % 2].sample, 0.25F));
        EXPECT_TRUE(all_are(blocks[(c + 1) % 2].sample, 0.0F));
    }
}

TEST(channel_fold, eight_onto_six_adds_the_last_two_to_the_first_two_at_a_half)
{
    auto fold = make(8, 6);
    EXPECT_EQ(fold->gain(), 0.5F);
    auto const audio = interleaved(8, 4, [](size_t const c) { return static_cast<float>(c + 1) / 16.0F; });
    auto const blocks = fold->fold(audio, 4);
    EXPECT_EQ(blocks.size(), size_t{6});
    EXPECT_TRUE(all_are(blocks[0].sample, (1.0F + 7.0F) / 32.0F));
    EXPECT_TRUE(all_are(blocks[1].sample, (2.0F + 8.0F) / 32.0F));
    for (size_t j = 2; j < 6; ++j) {
        EXPECT_TRUE(all_are(blocks[j].sample, static_cast<float>(j + 1) / 32.0F));
    }
}

TEST(channel_fold, eight_onto_eight_is_one_to_one_at_full_gain)
{
    auto fold = make(8, 8);
    EXPECT_EQ(fold->gain(), 1.0F);
    auto const audio = interleaved(8, 3, [](size_t const c) { return static_cast<float>(c) / 8.0F; });
    auto const blocks = fold->fold(audio, 3);
    for (size_t j = 0; j < 8; ++j) {
        EXPECT_TRUE(all_are(blocks[j].sample, static_cast<float>(j) / 8.0F));
    }
}

TEST(channel_fold, two_onto_eight_gives_every_output_an_input_at_full_gain)
{
    auto fold = make(2, 8);
    EXPECT_EQ(fold->gain(), 1.0F);
    auto const audio = interleaved(2, 5, [](size_t const c) { return c == 0 ? 0.25F : -0.5F; });
    auto const blocks = fold->fold(audio, 5);
    EXPECT_EQ(blocks.size(), size_t{8});
    for (size_t j = 0; j < 8; ++j) {
        EXPECT_TRUE(all_are(blocks[j].sample, (j % 2) == 0 ? 0.25F : -0.5F));
    }
}

// Every input at full scale and in phase: no output passes full scale, for any pair of counts.
TEST(channel_fold, inputs_at_full_scale_never_add_up_past_full_scale)
{
    for (size_t inputs = 1; inputs <= 9; ++inputs) {
        for (size_t outputs = 1; outputs <= 9; ++outputs) {
            auto fold = make(inputs, outputs);
            auto const audio = interleaved(inputs, 2, [](size_t) { return 1.0F; });
            for (auto const& block : fold->fold(audio, 2)) {
                EXPECT_TRUE((block.sample[0] > 0.0F) && (block.sample[0] <= 1.000001F));
            }
        }
    }
}

// Every input reaches an output, for any pair of counts.
TEST(channel_fold, every_input_is_heard_on_some_output)
{
    for (size_t inputs = 1; inputs <= 9; ++inputs) {
        for (size_t outputs = 1; outputs <= 9; ++outputs) {
            for (size_t c = 0; c < inputs; ++c) {
                auto fold = make(inputs, outputs);
                auto const audio = interleaved(inputs, 1, only(c));
                float heard = 0.0F;
                for (auto const& block : fold->fold(audio, 1)) {
                    heard += block.sample[0];
                }
                EXPECT_TRUE(heard > 0.0F);
            }
        }
    }
}

TEST(channel_fold, the_frames_keep_their_order)
{
    auto fold = make(2, 2);
    std::array<float, 8> const audio{0.1F, -0.1F, 0.2F, -0.2F, 0.3F, -0.3F, 0.4F, -0.4F};
    auto const blocks = fold->fold(audio, 4);
    for (size_t frame = 0; frame < 4; ++frame) {
        EXPECT_EQ(blocks[0].sample[frame], audio[frame * 2]);
        EXPECT_EQ(blocks[1].sample[frame], audio[(frame * 2) + 1]);
    }
}

TEST(channel_fold, a_block_that_is_not_whole_frames_or_too_long_or_empty_gives_no_blocks)
{
    auto fold = make(8, 2, 6);
    auto const audio = interleaved(8, 7, [](size_t) { return 0.5F; });
    EXPECT_TRUE(fold->fold(std::span<float const>{audio}.first(48), 6).size() == 2);
    EXPECT_TRUE(fold->fold(std::span<float const>{audio}.first(47), 6).empty());
    EXPECT_TRUE(fold->fold(std::span<float const>{audio}.first(48), 5).empty());
    EXPECT_TRUE(fold->fold(audio, 7).empty());
    EXPECT_TRUE(fold->fold({}, 0).empty());
}

// A block is what the last fold made: nothing of the fold before it is left in it.
TEST(channel_fold, a_fold_leaves_nothing_of_the_one_before)
{
    auto fold = make(8, 2);
    auto const loud = interleaved(8, 6, [](size_t) { return 1.0F; });
    auto const quiet = interleaved(8, 3, [](size_t) { return 0.0F; });
    EXPECT_TRUE(all_are(fold->fold(loud, 6)[0].sample, 1.0F));
    auto const blocks = fold->fold(quiet, 3);
    EXPECT_EQ(blocks[0].sample.size(), size_t{3});
    EXPECT_TRUE(all_are(blocks[0].sample, 0.0F) && all_are(blocks[1].sample, 0.0F));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_channel_fold_test)
