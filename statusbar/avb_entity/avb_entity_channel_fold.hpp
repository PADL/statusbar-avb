// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

/// @file avb_entity_channel_fold.hpp
/// @brief An entity's interleaved audio put onto another number of channels, every one with content.
///
/// For an output on the host whose channel count is not the entity's: a display that takes two
/// channels, or six, or eight, from an entity of eight. The map is fixed. With more inputs than
/// outputs, input i is added to output i mod N; with more outputs than inputs, output j carries
/// input j mod M. Every output takes the same gain, one over the most inputs any output is given,
/// so inputs at full scale add up to no more than full scale.

#include "statusbar/audio/audio_types.hpp"
#include "statusbar/status/status.hpp"

#include <cstddef>
#include <memory_resource>
#include <span>
#include <vector>

namespace statusbar::avb_entity {

/// What a ChannelFold is made from.
struct ChannelFoldConfig
{
    size_t inputs{8};       ///< channels in the interleaved audio
    size_t outputs{2};      ///< channels folded onto
    size_t max_frames{16};  ///< the longest block folded at once, in frames
};

class ChannelFold
{
  public:
    /// The most channels on either side.
    static constexpr size_t MAX_CHANNELS = 64;

    /// The planar blocks of one fold: one per output, each as long as the block folded.
    using Blocks = std::span<audio::InputAudioBuffer<float> const>;

    /// The fold of @p config, its room from @p memory_resource. invalid_argument for no inputs, no
    /// outputs, more of either than MAX_CHANNELS, or no frames.
    [[nodiscard]] static auto create(ChannelFoldConfig const& config, std::pmr::memory_resource* memory_resource)
        -> StatusValue<ChannelFold>;

    /// @p frames frames of @p interleaved on the outputs. The blocks are this object's and hold
    /// until the next fold. No blocks when @p interleaved is not @p frames frames of the inputs,
    /// or @p frames is more than the fold was made for, or none. Takes no room and does not wait.
    [[nodiscard]] auto fold(std::span<float const> interleaved, size_t frames) noexcept -> Blocks;

    [[nodiscard]] auto inputs() const noexcept -> size_t { return config_.inputs; }
    [[nodiscard]] auto outputs() const noexcept -> size_t { return config_.outputs; }
    [[nodiscard]] auto max_frames() const noexcept -> size_t { return config_.max_frames; }
    /// What each input is scaled by.
    [[nodiscard]] auto gain() const noexcept -> float { return gain_; }

  private:
    ChannelFold(ChannelFoldConfig const& config, std::pmr::memory_resource* memory_resource);

    /// Whether a block of @p frames frames, @p samples samples long, is one this fold takes.
    [[nodiscard]] auto takes(size_t samples, size_t frames) const noexcept -> bool;
    /// Output @p output's samples: max_frames of them.
    [[nodiscard]] auto lane(size_t output) noexcept -> std::span<float>;
    /// Every output's block made @p frames frames of silence.
    void clear(size_t frames) noexcept;
    /// Input @p input of @p interleaved added to output @p output, @p frames frames of it.
    void add(std::span<float const> interleaved, size_t input, size_t output, size_t frames) noexcept;

    ChannelFoldConfig config_;
    float gain_;
    std::pmr::vector<float> samples_;                          ///< outputs x max_frames
    std::pmr::vector<audio::InputAudioBuffer<float>> blocks_;  ///< one per output
};

}  // namespace statusbar::avb_entity
