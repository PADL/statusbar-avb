#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// From a stream port input's audio mappings to what the receive path does with them.
///
/// Milan v1.3 5.3.10.1: "each channel of each Audio Cluster of each Stream Port Input is either
/// not mapped, or mapped to a channel of a Stream Input". The kit's receive path hands a stream
/// input's audio on as the channels of the stream port input of the same index, counted over the
/// port's clusters in order: channel k is the port's k-th cluster channel. These functions turn
/// a port's mappings into the table the listener follows (which channel of the stream feeds each
/// of those channels, or none), and make the mappings a port has before a controller sets any.
///
/// Pure: the model's cluster sizes and the mappings come in as values.

#include "statusbar/nanoavb/nanoavb_dynamic_audio_maps.hpp"
#include "statusbar/sg14/inplace_vector.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace statusbar::avb_entity {

/// No channel of the stream feeds this channel of the input: it is silent.
inline constexpr uint8_t NO_SOURCE_CHANNEL = 0xFF;

/// The channels of one stream input the receive path routes.
inline constexpr size_t MAX_ROUTED_CHANNELS = 64;

/// Which channel of its stream feeds each channel of a stream input; NO_SOURCE_CHANNEL for none.
using InputChannelSources = std::array<uint8_t, MAX_ROUTED_CHANNELS>;

/// The mappings of one port, at most one for each channel the receive path routes.
using PortMappings = sg14::inplace_vector<nanoavb::DynamicAudioMapping, MAX_ROUTED_CHANNELS>;

/// The table of a stream input no channel feeds.
[[nodiscard]] constexpr auto no_channel_sources() noexcept -> InputChannelSources
{
    InputChannelSources sources{};
    sources.fill(NO_SOURCE_CHANNEL);
    return sources;
}

/// Where @p mapping's cluster channel stands among its port's, counted over the clusters in
/// order, each of the size @p cluster_channels gives it; nullopt for one the port has not.
[[nodiscard]] constexpr auto cluster_channel_ordinal(
    std::span<uint16_t const> const cluster_channels, nanoavb::DynamicAudioMapping const& mapping) noexcept
    -> std::optional<uint32_t>
{
    if (mapping.cluster_offset >= cluster_channels.size() || mapping.cluster_channel >= cluster_channels[mapping.cluster_offset]) {
        return std::nullopt;
    }
    uint32_t ordinal = mapping.cluster_channel;
    for (auto const before : cluster_channels.first(mapping.cluster_offset)) {
        ordinal += before;
    }
    return ordinal;
}

/// The table @p mappings give stream input @p stream_index: for each cluster channel of the port
/// a mapping names, the channel of that stream it is mapped to. A mapping of another stream, of a
/// cluster channel the port has not, or past what the receive path routes, gives nothing.
[[nodiscard]] constexpr auto input_channel_sources(
    std::span<uint16_t const> const cluster_channels,
    uint16_t const stream_index,
    std::span<nanoavb::DynamicAudioMapping const> const mappings) noexcept -> InputChannelSources
{
    auto sources = no_channel_sources();
    for (auto const& mapping : mappings) {
        auto const ordinal = cluster_channel_ordinal(cluster_channels, mapping);
        bool const routed = ordinal.has_value() && *ordinal < sources.size() && mapping.stream_channel < NO_SOURCE_CHANNEL;
        if (routed && mapping.stream_index == stream_index) {
            sources[*ordinal] = static_cast<uint8_t>(mapping.stream_channel);
        }
    }
    return sources;
}

/// Whether @p sources hand the first @p channels channels of a stream on as they are: channel k
/// from channel k.
[[nodiscard]] constexpr auto sources_in_order(InputChannelSources const& sources, size_t const channels) noexcept -> bool
{
    for (size_t k = 0; k < channels && k < sources.size(); ++k) {
        if (sources[k] != k) {
            return false;
        }
    }
    return true;
}

/// The mappings a port has before a controller sets any: its cluster channels in order, each
/// from the channel of stream @p stream_index that has its place, as many as the port and the
/// @p stream_channels of the stream both have.
[[nodiscard]] constexpr auto mappings_in_order(
    std::span<uint16_t const> const cluster_channels, uint16_t const stream_index, uint16_t const stream_channels) noexcept
    -> PortMappings
{
    PortMappings mappings{};
    uint16_t next_channel = 0;
    for (uint16_t offset = 0; offset < cluster_channels.size(); ++offset) {
        for (uint16_t channel = 0; channel < cluster_channels[offset] && next_channel < stream_channels; ++channel) {
            (void)mappings.try_push_back(
                {.stream_index = stream_index,
                 .stream_channel = next_channel++,
                 .cluster_offset = offset,
                 .cluster_channel = channel});
        }
    }
    return mappings;
}

/// One frame of @p channels samples of @p silence into @p frame.
constexpr void fill_silent_frame(std::span<uint8_t> const frame, std::span<uint8_t const> const silence) noexcept
{
    for (size_t at = 0; at + silence.size() <= frame.size(); at += silence.size()) {
        std::ranges::copy(silence, frame.begin() + static_cast<std::ptrdiff_t>(at));
    }
}

/// One raw frame @p from, of samples each as long as @p silence, into @p to as a frame of
/// @p sources.size() samples: sample k from sample @p sources[k], or @p silence where that names
/// no sample of @p from.
constexpr void route_frame(
    std::span<uint8_t const> const from,
    std::span<uint8_t const> const sources,
    std::span<uint8_t const> const silence,
    std::span<uint8_t> const to) noexcept
{
    size_t const sample = silence.size();
    fill_silent_frame(to, silence);
    for (size_t k = 0; k < sources.size(); ++k) {
        if ((size_t{sources[k]} + 1) * sample <= from.size()) {
            std::ranges::copy(from.subspan(sources[k] * sample, sample), to.begin() + static_cast<std::ptrdiff_t>(k * sample));
        }
    }
}

/// How many frames of @p frame octets @p octets are; 0 when they are not whole frames.
[[nodiscard]] constexpr auto whole_frames(size_t const octets, size_t const frame) noexcept -> size_t
{
    return frame != 0 && octets % frame == 0 ? octets / frame : 0;
}

/// The raw frames of one AVTPDU as the channels of the input: @p audio holds frames of
/// @p carried samples, each as long as @p silence, and @p out gets as many frames of
/// @p sources.size() samples, sample k of each from sample @p sources[k] of the frame it comes
/// from, or @p silence where that is NO_SOURCE_CHANNEL or a channel the stream does not carry.
/// The octets written; 0, with nothing handed on, when @p out has no room for them or the
/// audio is not whole frames.
[[nodiscard]] constexpr auto route_frames(
    std::span<uint8_t const> const audio,
    uint16_t const carried,
    std::span<uint8_t const> const sources,
    std::span<uint8_t const> const silence,
    std::span<uint8_t> const out) noexcept -> size_t
{
    size_t const frame_in = silence.size() * carried;
    size_t const frame_out = silence.size() * sources.size();
    size_t const frames = whole_frames(audio.size(), frame_in);
    if (frames == 0 || frames * frame_out > out.size()) {
        return 0;
    }
    for (size_t f = 0; f < frames; ++f) {
        route_frame(audio.subspan(f * frame_in, frame_in), sources, silence, out.subspan(f * frame_out, frame_out));
    }
    return frames * frame_out;
}

/// Whether every one of @p mappings is of stream @p stream_index or of its redundant peer @p peer (none:
/// nullopt).
[[nodiscard]] constexpr auto all_of_stream(
    std::span<nanoavb::DynamicAudioMapping const> const mappings,
    uint16_t const stream_index,
    std::optional<uint16_t> const peer = std::nullopt) noexcept -> bool
{
    return std::ranges::all_of(mappings, [stream_index, peer](auto const& mapping) {
        return mapping.stream_index == stream_index || mapping.stream_index == peer;
    });
}

}  // namespace statusbar::avb_entity
