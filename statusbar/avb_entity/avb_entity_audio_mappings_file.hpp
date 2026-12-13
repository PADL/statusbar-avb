#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The saved audio mappings of an entity's stream ports.
///
/// Milan v1.3 5.3.10.1 says of the input channel mappings, and 5.3.9.1 of the output ones: "This
/// list shall be saved in a non-volatile memory and restored after a power cycle." This is the
/// file that holds the mappings of the ports that have dynamic ones, one of the kinds in an
/// entity's state directory (avb_entity_state_dir.hpp).
///
/// Format (blank lines and '#' comments ignored):
///
///   statusbar-audio-mappings v1
///   port <input|output> <port index>
///   map <input|output> <port index> <stream index> <stream channel> <cluster offset> <cluster channel>
///
/// A port line says the port's mappings are saved here, and the map lines after it, of the same
/// port, are those mappings: a port line with none is a port a controller left with no mapping,
/// which is not the same as a port the file does not name, whose mappings are the entity's
/// defaults. The parse and serialize pair is pure (strings only) and unit-tested; load and save
/// do the file I/O and are called from the reactor thread only.

#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/avb_entity/avb_entity_entity_name_file.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/nanoavb/nanoavb_dynamic_audio_maps.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace statusbar::avb_entity {

/// One port's saved mappings, in the order of the file.
struct SavedPortMappings
{
    uint16_t port_type{0};  ///< DESCRIPTOR_STREAM_PORT_INPUT or DESCRIPTOR_STREAM_PORT_OUTPUT
    uint16_t port_index{0};
    std::vector<nanoavb::DynamicAudioMapping> mappings{};
};

/// What the file holds: the ports it names, each once.
using SavedAudioMappings = std::vector<SavedPortMappings>;

/// The ports a file may name.
inline constexpr size_t MAX_SAVED_MAPPED_PORTS = 64;
/// The mappings one port of a saved file may name: more makes the file malformed. What the
/// entity's store takes is decided by its model when it is made (DynamicAudioMaps::room()), and the
/// mappings read are put back through the command handler, which refuses what does not fit.
inline constexpr size_t MAX_SAVED_PORT_MAPPINGS = 1024;

inline constexpr std::string_view AUDIO_MAPPINGS_MAGIC = "statusbar-audio-mappings v1";

namespace audio_mappings_detail {

inline constexpr std::string_view PORT_WORD = "port ";
inline constexpr std::string_view MAP_WORD = "map ";
inline constexpr std::string_view INPUT_WORD = "input ";
inline constexpr std::string_view OUTPUT_WORD = "output ";

/// The word a port type is written as.
[[nodiscard]] inline auto direction_word(uint16_t const port_type) -> std::string_view
{
    return port_type == atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT ? INPUT_WORD : OUTPUT_WORD;
}

/// The port type at the front of @p rest, taken with its space; nullopt for another word.
[[nodiscard]] inline auto take_direction(std::string_view& rest) -> std::optional<uint16_t>
{
    bool const input = rest.starts_with(INPUT_WORD);
    if (!input && !rest.starts_with(OUTPUT_WORD)) {
        return std::nullopt;
    }
    rest.remove_prefix(input ? INPUT_WORD.size() : OUTPUT_WORD.size());
    return input ? atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT : atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;
}

/// The port a line names after its first word; @p last when its index ends the line.
[[nodiscard]] inline auto take_port(std::string_view& rest, bool const last) -> std::optional<SavedPortMappings>
{
    SavedPortMappings port{};
    auto const type = take_direction(rest);
    bool const ok = type.has_value() && listener_bindings_detail::take_number(rest, port.port_index, 10, last);
    port.port_type = type.value_or(uint16_t{0});
    return ok ? std::optional{port} : std::nullopt;
}

/// A port line after its word into @p saved; false when malformed, the second for a port, or one too many.
[[nodiscard]] inline auto take_port_line(std::string_view rest, SavedAudioMappings& saved) -> bool
{
    auto const port = take_port(rest, true);
    bool const again = port.has_value() && std::ranges::any_of(saved, [&port](SavedPortMappings const& have) {
                           return have.port_type == port->port_type && have.port_index == port->port_index;
                       });
    if (!port.has_value() || again || saved.size() >= MAX_SAVED_MAPPED_PORTS) {
        return false;
    }
    saved.push_back(*port);
    return true;
}

/// The four numbers of a mapping, the last ending the line; nullopt when malformed.
[[nodiscard]] inline auto take_mapping(std::string_view& rest) -> std::optional<nanoavb::DynamicAudioMapping>
{
    using listener_bindings_detail::take_number;
    nanoavb::DynamicAudioMapping mapping{};
    bool const ok = take_number(rest, mapping.stream_index, 10, false) && take_number(rest, mapping.stream_channel, 10, false) &&
        take_number(rest, mapping.cluster_offset, 10, false) && take_number(rest, mapping.cluster_channel, 10, true);
    return ok ? std::optional{mapping} : std::nullopt;
}

/// A map line after its word into @p saved; false when malformed, of a port other than the one
/// the last port line named, or one too many.
[[nodiscard]] inline auto take_map_line(std::string_view rest, SavedAudioMappings& saved) -> bool
{
    auto const port = take_port(rest, false);
    auto const mapping = port.has_value() ? take_mapping(rest) : std::nullopt;
    bool const of_last = mapping.has_value() && !saved.empty() && saved.back().port_type == port->port_type &&
        saved.back().port_index == port->port_index;
    if (!of_last || saved.back().mappings.size() >= MAX_SAVED_PORT_MAPPINGS) {
        return false;
    }
    saved.back().mappings.push_back(*mapping);
    return true;
}

/// One line after the magic into @p saved; false when it is neither kind or malformed.
[[nodiscard]] inline auto take_line(std::string_view const line, SavedAudioMappings& saved) -> bool
{
    if (line.starts_with(PORT_WORD)) {
        return take_port_line(line.substr(PORT_WORD.size()), saved);
    }
    return line.starts_with(MAP_WORD) && take_map_line(line.substr(MAP_WORD.size()), saved);
}

/// The lines of @p port onto @p out: its port line, then one for each of its mappings.
inline void append_port(std::string& out, SavedPortMappings const& port)
{
    out.append(PORT_WORD).append(direction_word(port.port_type)).append(std::to_string(port.port_index)).push_back('\n');
    for (auto const& mapping : port.mappings) {
        char numbers[64];
        auto const n = std::snprintf(
            numbers,
            sizeof(numbers),
            "%u %u %u %u %u\n",
            static_cast<unsigned>(port.port_index),
            static_cast<unsigned>(mapping.stream_index),
            static_cast<unsigned>(mapping.stream_channel),
            static_cast<unsigned>(mapping.cluster_offset),
            static_cast<unsigned>(mapping.cluster_channel));
        out.append(MAP_WORD).append(direction_word(port.port_type));
        listener_bindings_detail::append_line(out, numbers, n);
    }
}

}  // namespace audio_mappings_detail

/// Serialize @p saved to the form of the file.
[[nodiscard]] inline auto serialize_audio_mappings(SavedAudioMappings const& saved) -> std::string
{
    std::string out{AUDIO_MAPPINGS_MAGIC};
    out.push_back('\n');
    for (auto const& port : saved) {
        audio_mappings_detail::append_port(out, port);
    }
    return out;
}

/// Parse the file's text. An unknown magic or a malformed line fails the whole of it: a corrupt
/// file should be noticed, not half honoured.
[[nodiscard]] inline auto parse_audio_mappings(std::string_view text) -> StatusValue<SavedAudioMappings>
{
    SavedAudioMappings saved{};
    if (entity_name_detail::take_content_line(text) != AUDIO_MAPPINGS_MAGIC) {
        return failure(std::errc::illegal_byte_sequence);
    }
    for (auto line = entity_name_detail::take_content_line(text); !line.empty();
         line = entity_name_detail::take_content_line(text)) {
        if (!audio_mappings_detail::take_line(line, saved)) {
            return failure(std::errc::illegal_byte_sequence);
        }
    }
    return success(std::move(saved));
}

/// Load the mappings saved in @p path. A missing file names no port, and is not an error; a file
/// that is there and corrupt is one.
[[nodiscard]] inline auto load_audio_mappings(std::string const& path) -> StatusValue<SavedAudioMappings>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedAudioMappings{});
    }
    return parse_audio_mappings(*text);
}

/// Save @p saved to @p path, atomically.
[[nodiscard]] inline auto save_audio_mappings(std::string const& path, SavedAudioMappings const& saved) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_audio_mappings(saved));
}

}  // namespace statusbar::avb_entity
