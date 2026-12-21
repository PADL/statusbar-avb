// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_channel_spread.hpp"

#include <algorithm>
#include <system_error>

namespace statusbar::avb_entity {

namespace {

/// Whether @p count is a number of channels a spread has on one side.
auto is_channel_count(size_t const count) noexcept -> bool
{
    return (count >= 1) && (count <= ChannelSpread::MAX_CHANNELS);
}

/// The most inputs any one output is given.
auto inputs_per_output(ChannelSpreadConfig const& config) noexcept -> size_t
{
    return (config.inputs + config.outputs - 1) / config.outputs;
}

}  // namespace

auto ChannelSpread::create(ChannelSpreadConfig const& config, std::pmr::memory_resource* const memory_resource)
    -> StatusValue<ChannelSpread>
{
    if ((!is_channel_count(config.inputs)) || (!is_channel_count(config.outputs)) || (config.max_frames == 0)) {
        return failure(std::make_error_code(std::errc::invalid_argument));
    }
    return success(ChannelSpread{config, memory_resource});
}

ChannelSpread::ChannelSpread(ChannelSpreadConfig const& config, std::pmr::memory_resource* const memory_resource)
    : config_{config}
    , gain_{1.0F / static_cast<float>(inputs_per_output(config))}
    , samples_{config.inputs * config.max_frames, 0.0F, memory_resource}
    , rooms_{config.inputs, audio::OutputAudioBuffer<float>{}, memory_resource}
{}

auto ChannelSpread::takes(size_t const frames) const noexcept -> bool
{
    return (frames >= 1) && (frames <= config_.max_frames);
}

auto ChannelSpread::lane(size_t const input) const noexcept -> std::span<float const>
{
    return std::span<float const>{samples_}.subspan(input * config_.max_frames, config_.max_frames);
}

auto ChannelSpread::room(size_t const frames) noexcept -> Rooms
{
    if (!takes(frames)) {
        return {};
    }
    for (size_t input = 0; input < config_.inputs; ++input) {
        rooms_[input].sample = std::span<float>{samples_}.subspan(input * config_.max_frames, frames);
    }
    return Rooms{rooms_};
}

void ChannelSpread::add(
    std::span<float> const interleaved, size_t const input, size_t const output, size_t const frames) const noexcept
{
    auto const block = lane(input);
    for (size_t frame = 0; frame < frames; ++frame) {
        interleaved[(frame * config_.outputs) + output] += block[frame] * gain_;
    }
}

auto ChannelSpread::add_to(std::span<float> const interleaved, size_t const frames) const noexcept -> bool
{
    if ((!takes(frames)) || (interleaved.size() != (frames * config_.outputs))) {
        return false;
    }
    // One term for each channel of the wider side: every input is heard and every output has content.
    for (size_t k = 0; k < std::max(config_.inputs, config_.outputs); ++k) {
        add(interleaved, k % config_.inputs, k % config_.outputs, frames);
    }
    return true;
}

}  // namespace statusbar::avb_entity
