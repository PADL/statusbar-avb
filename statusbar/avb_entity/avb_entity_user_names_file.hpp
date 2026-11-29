#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The saved user names of an entity, the entity name apart.
///
/// Milan v1.3 5.3.13 lists the names a PAAD-AE maintains: the entity_name
/// and group_name of its ENTITY descriptor and the object_name of each
/// CONFIGURATION, AUDIO_UNIT, STREAM_INPUT, STREAM_OUTPUT, AVB_INTERFACE,
/// CLOCK_SOURCE, AUDIO_CLUSTER, CLOCK_DOMAIN, "IDENTIFY" CONTROL, TIMING,
/// PTP_INSTANCE and PTP_PORT descriptor. "The PAAD-AE shall save them in a
/// non-volatile memory and restore them after a power cycle." The entity
/// name has its own file (avb_entity_entity_name_file.hpp); this one holds
/// the group name and the object names a controller set, one of the kinds in
/// an entity's state directory (avb_entity_state_dir.hpp).
///
/// Format (blank lines and '#' comments ignored):
///
///   statusbar-user-names v1
///   group <the name's octets as hex digits>
///   object <descriptor type> <descriptor index> <the name's octets as hex digits>
///
/// A name with no line is the one the model authors. The parse and serialize
/// pair is pure (strings only) and unit-tested; load and save do the file I/O
/// and are called from the reactor thread only, where they may allocate.

#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/avb_entity/avb_entity_entity_name_file.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/status/status.hpp"

#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace statusbar::avb_entity {

/// One object and the name a controller gave it.
struct SavedObjectName
{
    uint16_t descriptor_type{0};
    uint16_t descriptor_index{0};
    atdecc::aem::AtdeccString name{};
};

/// What the file holds.
struct SavedUserNames
{
    std::optional<atdecc::aem::AtdeccString> group{};
    std::vector<SavedObjectName> objects{};
};

inline constexpr std::string_view USER_NAMES_MAGIC = "statusbar-user-names v1";

/// More object lines than this fail the file: no entity has as many names to keep.
inline constexpr size_t MAX_SAVED_OBJECT_NAMES = 4096;

namespace user_names_detail {

inline constexpr std::string_view GROUP_WORD = "group ";
inline constexpr std::string_view OBJECT_WORD = "object ";

/// An object line after its word, nullopt when malformed.
[[nodiscard]] inline auto parse_object(std::string_view rest) -> std::optional<SavedObjectName>
{
    SavedObjectName saved{};
    bool const numbered = listener_bindings_detail::take_number(rest, saved.descriptor_type, 10, false) &&
        listener_bindings_detail::take_number(rest, saved.descriptor_index, 10, false);
    auto const name = numbered ? entity_name_detail::name_from_hex(rest) : std::nullopt;
    saved.name = name.value_or(saved.name);
    return name.has_value() ? std::optional{saved} : std::nullopt;
}

/// A group line after its word into @p names; false when malformed or the second one.
[[nodiscard]] inline auto take_group(std::string_view const rest, SavedUserNames& names) -> bool
{
    auto const name = entity_name_detail::name_from_hex(rest);
    bool const first = !names.group.has_value();
    names.group = first ? name : names.group;
    return first && name.has_value();
}

/// An object line after its word into @p names; false when malformed or one too many.
[[nodiscard]] inline auto take_object(std::string_view const rest, SavedUserNames& names) -> bool
{
    auto const object = parse_object(rest);
    if (!object.has_value() || names.objects.size() >= MAX_SAVED_OBJECT_NAMES) {
        return false;
    }
    names.objects.push_back(*object);
    return true;
}

/// One line after the magic into @p names; false when it is neither kind or malformed.
[[nodiscard]] inline auto take_name_line(std::string_view const line, SavedUserNames& names) -> bool
{
    if (line.starts_with(GROUP_WORD)) {
        return take_group(line.substr(GROUP_WORD.size()), names);
    }
    return line.starts_with(OBJECT_WORD) && take_object(line.substr(OBJECT_WORD.size()), names);
}

}  // namespace user_names_detail

/// Serialize @p names to the form of the file.
[[nodiscard]] inline auto serialize_user_names(SavedUserNames const& names) -> std::string
{
    std::string out{USER_NAMES_MAGIC};
    out.push_back('\n');
    if (names.group.has_value()) {
        out.append(user_names_detail::GROUP_WORD);
        entity_name_detail::append_hex(out, *names.group);
        out.push_back('\n');
    }
    for (auto const& object : names.objects) {
        char head[32];
        auto const n = std::snprintf(
            head,
            sizeof(head),
            "object %u %u ",
            static_cast<unsigned>(object.descriptor_type),
            static_cast<unsigned>(object.descriptor_index));
        listener_bindings_detail::append_line(out, head, n);
        entity_name_detail::append_hex(out, object.name);
        out.push_back('\n');
    }
    return out;
}

/// Parse the file's text. An unknown magic or a malformed line fails the whole of it: a corrupt
/// file should be noticed, not half honoured.
[[nodiscard]] inline auto parse_user_names(std::string_view text) -> StatusValue<SavedUserNames>
{
    SavedUserNames names{};
    if (entity_name_detail::take_content_line(text) != USER_NAMES_MAGIC) {
        return failure(std::errc::illegal_byte_sequence);
    }
    for (auto line = entity_name_detail::take_content_line(text); !line.empty();
         line = entity_name_detail::take_content_line(text)) {
        if (!user_names_detail::take_name_line(line, names)) {
            return failure(std::errc::illegal_byte_sequence);
        }
    }
    return success(std::move(names));
}

/// Load the names saved in @p path. A missing file is no saved name, not an error; a file that
/// is there and corrupt is one.
[[nodiscard]] inline auto load_user_names(std::string const& path) -> StatusValue<SavedUserNames>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedUserNames{});
    }
    return parse_user_names(*text);
}

/// Save @p names to @p path, atomically.
[[nodiscard]] inline auto save_user_names(std::string const& path, SavedUserNames const& names) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_user_names(names));
}

}  // namespace statusbar::avb_entity
