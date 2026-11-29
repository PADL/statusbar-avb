#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Audio mappings as text, for the controller tools.
///
/// A mapping is written as four numbers with colons between them,
///
///   <stream index>:<stream channel>:<cluster offset>:<cluster channel>
///
/// and a list of them with commas between: "1:0:0:0,1:1:1:0". That is how a
/// command line gives the mappings of an ADD_AUDIO_MAPPINGS or
/// REMOVE_AUDIO_MAPPINGS (IEEE 1722.1-2021 Clauses 7.4.45, 7.4.46) and how
/// the answer to a GET_AUDIO_MAP (Clause 7.4.44) is printed, so that what one
/// command prints another takes. Pure: text and octets only.

#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/buffer/buffer.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace statusbar::atdecc_tools {

/// The most mappings one ADD_AUDIO_MAPPINGS or REMOVE_AUDIO_MAPPINGS carries in an AECPDU of
/// 524 octets of control data: 512 of command, 8 of them the header.
inline constexpr size_t MAX_COMMAND_MAPPINGS = 63;

namespace audio_map_text_detail {

/// One number 0..65535 off the front of @p text, with the @p separator after it unless it is the
/// @p last of its mapping; false when it is not there.
[[nodiscard]] inline auto take_field(std::string_view& text, uint16_t& value, bool const last) -> bool
{
    char const* const end = text.data() + text.size();
    auto const parsed = std::from_chars(text.data(), end, value, 10);
    bool const terminated = last ? parsed.ptr == end : (parsed.ptr != end && *parsed.ptr == ':');
    if (parsed.ec != std::errc{} || !terminated) {
        return false;
    }
    text.remove_prefix(static_cast<size_t>(parsed.ptr - text.data()) + (last ? 0U : 1U));
    return true;
}

/// One mapping, "a:b:c:d" and nothing else; nullopt when malformed.
[[nodiscard]] inline auto parse_mapping(std::string_view text) -> std::optional<atdecc::aem::AemAudioMapping>
{
    std::array<uint16_t, 4> field{};
    bool const ok = take_field(text, field[0], false) && take_field(text, field[1], false) && take_field(text, field[2], false) &&
        take_field(text, field[3], true);
    if (!ok) {
        return std::nullopt;
    }
    return atdecc::aem::AemAudioMapping{
        .stream_index = field[0], .stream_channel = field[1], .cluster_offset = field[2], .cluster_channel = field[3]};
}

/// The mapping @p text says onto @p wire, as it goes on the wire; false when it is malformed
/// or one more than a command carries.
[[nodiscard]] inline auto append_mapping(std::vector<uint8_t>& wire, std::string_view const text) -> bool
{
    auto const mapping = parse_mapping(text);
    if (!mapping.has_value() || wire.size() >= MAX_COMMAND_MAPPINGS * atdecc::aem::AemAudioMapping::LENGTH) {
        return false;
    }
    wire.resize(wire.size() + atdecc::aem::AemAudioMapping::LENGTH);
    span_store(std::span{wire}.last(atdecc::aem::AemAudioMapping::LENGTH), *mapping);
    return true;
}

}  // namespace audio_map_text_detail

/// The mappings of a list like "1:0:0:0,1:1:1:0" as they go on the wire, 8 octets each (AemAudioMapping).
/// nullopt for an empty list, a malformed mapping, a comma with no mapping after it, or more
/// than MAX_COMMAND_MAPPINGS of them.
[[nodiscard]] inline auto parse_audio_mappings_text(std::string_view text) -> std::optional<std::vector<uint8_t>>
{
    std::vector<uint8_t> wire;
    for (bool more = true; more;) {
        auto const comma = text.find(',');
        if (!audio_map_text_detail::append_mapping(wire, text.substr(0, comma))) {
            return std::nullopt;
        }
        more = comma != std::string_view::npos;
        text = more ? text.substr(comma + 1) : std::string_view{};
    }
    return wire;
}

/// The mappings in @p wire, 8 octets each, as a list like "1:0:0:0,1:1:1:0"; octets past the
/// last whole mapping are left out.
[[nodiscard]] inline auto audio_mappings_text(std::span<uint8_t const> wire) -> std::string
{
    std::string text;
    for (; wire.size() >= atdecc::aem::AemAudioMapping::LENGTH; wire = wire.subspan(atdecc::aem::AemAudioMapping::LENGTH)) {
        atdecc::aem::AemAudioMapping mapping{};
        span_load(mapping, wire.first(atdecc::aem::AemAudioMapping::LENGTH));
        text += text.empty() ? "" : ",";
        text += std::to_string(mapping.stream_index.get()) + ":" + std::to_string(mapping.stream_channel.get()) + ":" +
            std::to_string(mapping.cluster_offset.get()) + ":" + std::to_string(mapping.cluster_channel.get());
    }
    return text;
}

/// A stream port as the standard writes it, "STREAM_PORT_INPUT 1"; any other descriptor type by its number.
[[nodiscard]] inline auto stream_port_text(uint16_t const type, uint16_t const index) -> std::string
{
    std::string const name = type == atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT ? "STREAM_PORT_INPUT"
        : type == atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT                   ? "STREAM_PORT_OUTPUT"
                                                                               : "descriptor type " + std::to_string(type);
    return name + " " + std::to_string(index);
}

/// The mappings a response carries after its header of @p header_octets: as many whole ones as
/// it says it has (@p count) and it holds.
[[nodiscard]] inline auto listed_mappings(std::span<uint8_t const> const data, size_t const header_octets, uint16_t const count)
    -> std::span<uint8_t const>
{
    auto const listed = data.subspan(header_octets);
    return listed.first(std::min<size_t>(listed.size(), size_t{count} * atdecc::aem::AemAudioMapping::LENGTH));
}

/// What a GET_AUDIO_MAP response @p data says, for a status line: " STREAM_PORT_INPUT 1 map 0 of
/// 1 mappings=1:0:0:0,1:1:1:0" (the list empty for a port with none). Empty for a response too
/// short to say it.
[[nodiscard]] inline auto audio_map_answer_text(std::span<uint8_t const> const data) -> std::string
{
    atdecc::aem::AemAudioMapResponseHeader header{};
    if (data.size() < atdecc::aem::AemAudioMapResponseHeader::LENGTH) {
        return {};
    }
    span_load(header, data.first(atdecc::aem::AemAudioMapResponseHeader::LENGTH));
    auto const listed = listed_mappings(data, atdecc::aem::AemAudioMapResponseHeader::LENGTH, header.number_of_mappings.get());
    return " " + stream_port_text(header.descriptor_type.get(), header.descriptor_index.get()) + " map " +
        std::to_string(header.map_index.get()) + " of " + std::to_string(header.number_of_maps.get()) +
        " mappings=" + audio_mappings_text(listed);
}

/// What an ADD_AUDIO_MAPPINGS or REMOVE_AUDIO_MAPPINGS response @p data says, which echoes the
/// command: " STREAM_PORT_INPUT 1 mappings=1:0:0:0". Empty for a response too short to say it.
[[nodiscard]] inline auto audio_mappings_answer_text(std::span<uint8_t const> const data) -> std::string
{
    atdecc::aem::AemAudioMappingsCommandHeader header{};
    if (data.size() < atdecc::aem::AemAudioMappingsCommandHeader::LENGTH) {
        return {};
    }
    span_load(header, data.first(atdecc::aem::AemAudioMappingsCommandHeader::LENGTH));
    auto const listed = listed_mappings(data, atdecc::aem::AemAudioMappingsCommandHeader::LENGTH, header.number_of_mappings.get());
    return " " + stream_port_text(header.descriptor_type.get(), header.descriptor_index.get()) +
        " mappings=" + audio_mappings_text(listed);
}

/// The body of an ADD_AUDIO_MAPPINGS or REMOVE_AUDIO_MAPPINGS of @p mappings (as on the wire, 8
/// octets each) on stream port (@p port_type, @p port_index). Empty for octets that are not
/// whole mappings, or more than MAX_COMMAND_MAPPINGS of them.
[[nodiscard]] inline auto audio_mappings_command_body(
    uint16_t const port_type, uint16_t const port_index, std::span<uint8_t const> const mappings) -> std::vector<uint8_t>
{
    size_t const count = mappings.size() / atdecc::aem::AemAudioMapping::LENGTH;
    if (mappings.size() % atdecc::aem::AemAudioMapping::LENGTH != 0 || count > MAX_COMMAND_MAPPINGS) {
        return {};
    }
    std::vector<uint8_t> body(atdecc::aem::AemAudioMappingsCommandHeader::LENGTH);
    span_store(
        std::span{body},
        atdecc::aem::AemAudioMappingsCommandHeader{
            .descriptor_type = port_type, .descriptor_index = port_index, .number_of_mappings = static_cast<uint16_t>(count)});
    body.insert(body.end(), mappings.begin(), mappings.end());
    return body;
}

}  // namespace statusbar::atdecc_tools
