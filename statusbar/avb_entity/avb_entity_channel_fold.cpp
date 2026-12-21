// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_channel_fold.hpp"

#include <algorithm>
#include <system_error>

namespace statusbar::avb_entity {

namespace {

/// Whether @p count is a number of channels a fold has on one side.
auto is_channel_count(size_t const count) noexcept -> bool
{
    return (count >= 1) && (count <= ChannelFold::MAX_CHANNELS);
}

/// The most inputs any one output is given.
auto inputs_per_output(ChannelFoldConfig const& config) noexcept -> size_t
{
    return (config.inputs + config.outputs - 1) / config.outputs;
}

}  // namespace

auto ChannelFold::create(ChannelFoldConfig const& config, std::pmr::memory_resource* const memory_resource)
    -> StatusValue<ChannelFold>
{
    if ((!is_channel_count(config.inputs)) || (!is_channel_count(config.outputs)) || (config.max_frames == 0)) {
        return failure(std::make_error_code(std::errc::invalid_argument));
    }
    return success(ChannelFold{config, memory_resource});
}

ChannelFold::ChannelFold(ChannelFoldConfig const& config, std::pmr::memory_resource* const memory_resource)
    : config_{config}
    , gain_{1.0F / static_cast<float>(inputs_per_output(config))}
    , samples_{config.outputs * config.max_frames, 0.0F, memory_resource}
    , blocks_{config.outputs, audio::InputAudioBuffer<float>{}, memory_resource}
{}

auto ChannelFold::takes(size_t const samples, size_t const frames) const noexcept -> bool
{
    return (frames >= 1) && (frames <= config_.max_frames) && (samples == (frames * config_.inputs));
}

auto ChannelFold::lane(size_t const output) noexcept -> std::span<float>
{
    return std::span<float>{samples_}.subspan(output * config_.max_frames, config_.max_frames);
}

void ChannelFold::clear(size_t const frames) noexcept
{
    for (size_t output = 0; output < config_.outputs; ++output) {
        auto const block = lane(output).first(frames);
        std::ranges::fill(block, 0.0F);
        blocks_[output].sample = block;
    }
}

void ChannelFold::add(
    std::span<float const> const interleaved, size_t const input, size_t const output, size_t const frames) noexcept
{
    auto const block = lane(output);
    for (size_t frame = 0; frame < frames; ++frame) {
        block[frame] += interleaved[(frame * config_.inputs) + input] * gain_;
    }
}

auto ChannelFold::fold(std::span<float const> const interleaved, size_t const frames) noexcept -> Blocks
{
    if (!takes(interleaved.size(), frames)) {
        return {};
    }
    clear(frames);
    // One term for each channel of the wider side: every input is heard and every output has content.
    for (size_t k = 0; k < std::max(config_.inputs, config_.outputs); ++k) {
        add(interleaved, k % config_.inputs, k % config_.outputs, frames);
    }
    return Blocks{blocks_};
}

}  // namespace statusbar::avb_entity
