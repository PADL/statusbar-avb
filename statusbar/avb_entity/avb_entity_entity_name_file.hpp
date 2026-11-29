#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The saved entity name of an entity.
///
/// Milan v1.3 5.3.13 lists the names a PAAD-AE maintains, the entity_name of
/// its ENTITY descriptor first, and says: "The PAAD-AE shall save them in a
/// non-volatile memory and restore them after a power cycle." This is the
/// file that holds the entity name a controller set, one of the kinds in an
/// entity's state directory (avb_entity_state_dir.hpp).
///
/// Format (blank lines and '#' comments ignored):
///
///   statusbar-entity-name v1
///   name <the name's octets as hex digits; none for an empty name>
///
/// The name is UTF-8 of up to 64 octets and may hold any of them, so it is
/// kept as hex. An entity with no file has the name it was configured with.
/// The parse and serialize pair is pure (strings only) and unit-tested; load
/// and save do the file I/O and are called from the reactor thread only.

#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/status/status.hpp"

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace statusbar::avb_entity {

inline constexpr std::string_view ENTITY_NAME_MAGIC = "statusbar-entity-name v1";

namespace entity_name_detail {

inline constexpr std::string_view NAME_WORD = "name";

/// The next line of @p text that is neither blank nor a comment; empty at the end.
[[nodiscard]] inline auto take_content_line(std::string_view& text) -> std::string_view
{
    while (!text.empty()) {
        auto const line = listener_bindings_detail::take_line(text);
        if (!line.empty() && line.front() != '#') {
            return line;
        }
    }
    return {};
}

/// The value of one hex digit, nullopt for another character.
[[nodiscard]] constexpr auto hex_digit(char const c) noexcept -> std::optional<uint8_t>
{
    if (c >= '0' && c <= '9') {
        return static_cast<uint8_t>(c - '0');
    }
    bool const lower = c >= 'a' && c <= 'f';
    bool const upper = c >= 'A' && c <= 'F';
    return lower || upper ? std::optional{static_cast<uint8_t>((lower ? c - 'a' : c - 'A') + 10)} : std::nullopt;
}

/// @p hex as the octets of a name: pairs of hex digits, 64 pairs at most. nullopt when malformed.
[[nodiscard]] inline auto name_from_hex(std::string_view const hex) -> std::optional<atdecc::aem::AtdeccString>
{
    atdecc::aem::AtdeccString name{};
    if (hex.size() % 2 != 0 || hex.size() > 2 * atdecc::aem::AtdeccString::LENGTH) {
        return std::nullopt;
    }
    for (size_t i = 0; i < hex.size(); i += 2) {
        auto const high = hex_digit(hex[i]);
        auto const low = hex_digit(hex[i + 1]);
        if (!high || !low) {
            return std::nullopt;
        }
        name.value[i / 2] = static_cast<uint8_t>((*high << 4U) | *low);
    }
    return name;
}

/// The name a name line carries: the word alone for an empty name, or the word, a space and
/// the name in hex. nullopt for any other line.
[[nodiscard]] inline auto name_of_line(std::string_view line) -> std::optional<atdecc::aem::AtdeccString>
{
    if (!line.starts_with(NAME_WORD)) {
        return std::nullopt;
    }
    line.remove_prefix(NAME_WORD.size());
    bool const spaced = line.starts_with(' ');
    return (spaced || line.empty()) ? name_from_hex(line.substr(spaced ? 1 : 0)) : std::nullopt;
}

/// The octets of @p name onto @p out as hex digits, its padding left off.
inline void append_hex(std::string& out, atdecc::aem::AtdeccString const& name)
{
    for (size_t i = 0; i < name.length(); ++i) {
        char pair[4];
        listener_bindings_detail::append_line(
            out, pair, std::snprintf(pair, sizeof(pair), "%02x", static_cast<unsigned>(name.value[i])));
    }
}

}  // namespace entity_name_detail

/// Serialize @p name to the form of the file.
[[nodiscard]] inline auto serialize_entity_name(atdecc::aem::AtdeccString const& name) -> std::string
{
    std::string out{ENTITY_NAME_MAGIC};
    out.append("\nname ");
    entity_name_detail::append_hex(out, name);
    out.push_back('\n');
    return out;
}

/// Parse the file's text. An unknown magic, a line that is not the name's, or a name that is not
/// hex pairs of at most 64 octets fails the whole of it.
[[nodiscard]] inline auto parse_entity_name(std::string_view text) -> StatusValue<atdecc::aem::AtdeccString>
{
    auto const magic = entity_name_detail::take_content_line(text);
    auto const name = entity_name_detail::name_of_line(entity_name_detail::take_content_line(text));
    if (magic != ENTITY_NAME_MAGIC || !name.has_value()) {
        return failure(std::errc::illegal_byte_sequence);
    }
    return success(*name);
}

/// Load the name saved in @p path. A missing file is no saved name (nobody set one), not an error;
/// a file that is there and corrupt is one.
[[nodiscard]] inline auto load_entity_name(std::string const& path) -> StatusValue<std::optional<atdecc::aem::AtdeccString>>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(std::optional<atdecc::aem::AtdeccString>{});
    }
    auto const name = parse_entity_name(*text);
    if (!name.has_value()) {
        return failure(name.error());
    }
    return success(std::optional{*name});
}

/// Save @p name to @p path, atomically.
[[nodiscard]] inline auto save_entity_name(std::string const& path, atdecc::aem::AtdeccString const& name) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_entity_name(name));
}

}  // namespace statusbar::avb_entity
