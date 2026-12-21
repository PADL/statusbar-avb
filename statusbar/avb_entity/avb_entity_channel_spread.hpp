// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

/// @file avb_entity_channel_spread.hpp
/// @brief Planar audio from the host added onto an entity's interleaved channels, every one of them.
///
/// The way back of a ChannelFold: for an input on the host whose channel count is not the entity's,
/// such as a two-channel capture under an entity of eight. The map is ChannelFold's. With more
/// outputs than inputs, output j takes input j mod M; with more inputs than outputs, input i is
/// added to output i mod N. Every output takes the same gain, one over the most inputs any output is
/// given: one, unity, when the inputs are no more than the outputs.
///
/// A block is spread in two steps. room() hands out one planar block for each input, which the
/// caller fills (an audio::RateMatchedCaptureRing pops into it); add_to() adds what was put there
/// to the interleaved audio. Neither takes room or waits.

#include "statusbar/audio/audio_types.hpp"
#include "statusbar/status/status.hpp"

#include <cstddef>
#include <memory_resource>
#include <span>
#include <vector>

namespace statusbar::avb_entity {

/// What a ChannelSpread is made from.
struct ChannelSpreadConfig
{
    size_t inputs{2};       ///< planar channels taken in
    size_t outputs{8};      ///< channels of the interleaved audio added to
    size_t max_frames{16};  ///< the longest block spread at once, in frames
};

class ChannelSpread
{
  public:
    /// The most channels on either side.
    static constexpr size_t MAX_CHANNELS = 64;
    /// The planar blocks to fill: one per input, each as long as the block asked for.
    using Rooms = std::span<audio::OutputAudioBuffer<float> const>;

    /// The spread of @p config, its room from @p memory_resource. invalid_argument for no inputs,
    /// no outputs, more of either than MAX_CHANNELS, or no frames.
    [[nodiscard]] static auto create(ChannelSpreadConfig const& config, std::pmr::memory_resource* memory_resource)
        -> StatusValue<ChannelSpread>;

    /// A block of @p frames frames for each input, to be filled before add_to(). The blocks are this
    /// object's and hold until the next room(). None when @p frames is 0 or more than the spread was
    /// made for.
    [[nodiscard]] auto room(size_t frames) noexcept -> Rooms;
    /// The inputs' blocks, @p frames frames of them, added to @p interleaved, @p frames frames of the
    /// outputs. Whether they were: nothing is added when @p interleaved is not @p frames frames of
    /// the outputs, or @p frames is 0 or more than the spread was made for.
    [[nodiscard]] auto add_to(std::span<float> interleaved, size_t frames) const noexcept -> bool;

    [[nodiscard]] auto inputs() const noexcept -> size_t { return config_.inputs; }
    [[nodiscard]] auto outputs() const noexcept -> size_t { return config_.outputs; }
    [[nodiscard]] auto max_frames() const noexcept -> size_t { return config_.max_frames; }
    /// What each input is scaled by.
    [[nodiscard]] auto gain() const noexcept -> float { return gain_; }

  private:
    ChannelSpread(ChannelSpreadConfig const& config, std::pmr::memory_resource* memory_resource);

    /// Whether @p frames frames is a block this spread takes.
    [[nodiscard]] auto takes(size_t frames) const noexcept -> bool;
    /// Input @p input's samples: max_frames of them.
    [[nodiscard]] auto lane(size_t input) const noexcept -> std::span<float const>;
    /// Input @p input added to output @p output of @p interleaved, @p frames frames of it.
    void add(std::span<float> interleaved, size_t input, size_t output, size_t frames) const noexcept;

    ChannelSpreadConfig config_;
    float gain_;
    std::pmr::vector<float> samples_;                          ///< inputs x max_frames
    std::pmr::vector<audio::OutputAudioBuffer<float>> rooms_;  ///< one per input
};

}  // namespace statusbar::avb_entity
