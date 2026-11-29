#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The saved Milan settings of an entity: what its vendor unique commands set.
///
/// Milan v1.3 5.4.4.2 says of the system unique id and of its name that each
/// "shall be preserved through power cycles", and 5.4.4.4 says the same of a
/// clock domain's User Media Clock Reference Priority and of its Media Clock
/// Domain name. This is the file that holds them, one of the kinds in an
/// entity's state directory (avb_entity_state_dir.hpp).
///
/// Format (blank lines and '#' comments ignored):
///
///   statusbar-milan-settings v1
///   system <id as 16 hex digits> <name's octets as hex digits, none for an empty name>
///   domain <clock domain index> <user priority 0..255, or - for none set> <name's octets as hex digits>
///
/// With no system line the id is 0 and its name empty; a clock domain with no
/// line has no user priority (its default priority's) and the name "DEFAULT".
/// The parse and serialize pair is pure (strings only) and unit-tested; load
/// and save do the file I/O and are called from the reactor thread only.

#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/avb_entity/avb_entity_entity_name_file.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

namespace statusbar::avb_entity {

/// The system an entity belongs to (SET_SYSTEM_UNIQUE_ID).
struct SavedSystemUniqueId
{
    uint64_t id{0};
    atdecc::aem::AtdeccString name{};
};

/// One clock domain's media clock reference settings (SET_MEDIA_CLOCK_REFERENCE_INFO).
struct SavedClockDomainSettings
{
    uint16_t clock_domain{0};
    std::optional<uint8_t> user_priority{};  ///< unset: no controller set one
    atdecc::aem::AtdeccString domain_name{};
};

/// The clock domains an entity saves settings for.
inline constexpr size_t MAX_SAVED_CLOCK_DOMAIN_SETTINGS = 8;

/// What the file holds.
struct SavedMilanSettings
{
    std::optional<SavedSystemUniqueId> system{};
    sg14::inplace_vector<SavedClockDomainSettings, MAX_SAVED_CLOCK_DOMAIN_SETTINGS> domains{};
};

inline constexpr std::string_view MILAN_SETTINGS_MAGIC = "statusbar-milan-settings v1";

namespace milan_settings_detail {

inline constexpr std::string_view SYSTEM_WORD = "system ";
inline constexpr std::string_view DOMAIN_WORD = "domain ";

/// A system line after its word, nullopt when malformed: the id, then a space and the name
/// unless the name has no octets.
[[nodiscard]] inline auto parse_system(std::string_view rest) -> std::optional<SavedSystemUniqueId>
{
    SavedSystemUniqueId system{};
    bool const bare = rest.find(' ') == std::string_view::npos;
    bool const id_ok = listener_bindings_detail::take_number(rest, system.id, 16, bare);
    auto const name = id_ok ? entity_name_detail::name_from_hex(rest) : std::nullopt;
    system.name = name.value_or(system.name);
    return name.has_value() ? std::optional{system} : std::nullopt;
}

/// A system line after its word into @p settings; false when malformed or the second one.
[[nodiscard]] inline auto take_system(std::string_view const rest, SavedMilanSettings& settings) -> bool
{
    auto const system = parse_system(rest);
    bool const first = !settings.system.has_value();
    settings.system = first ? system : settings.system;
    return first && system.has_value();
}

/// The user priority field at the front of @p rest, taken with its space: a number 0..255, or
/// "-" for none set. nullopt when malformed; the inner optional is the priority.
[[nodiscard]] inline auto take_priority(std::string_view& rest) -> std::optional<std::optional<uint8_t>>
{
    if (rest.starts_with("- ") || rest == "-") {
        rest.remove_prefix(std::min<size_t>(2, rest.size()));
        return std::optional<uint8_t>{};
    }
    uint8_t priority = 0;
    bool const bare = rest.find(' ') == std::string_view::npos;
    bool const ok = listener_bindings_detail::take_number(rest, priority, 10, bare);
    return ok ? std::optional{std::optional{priority}} : std::nullopt;
}

/// A domain line after its word, nullopt when malformed.
[[nodiscard]] inline auto parse_domain(std::string_view rest) -> std::optional<SavedClockDomainSettings>
{
    uint16_t index = 0;
    bool const indexed = listener_bindings_detail::take_number(rest, index, 10, false);
    auto const priority = indexed ? take_priority(rest) : std::nullopt;
    auto const name = priority.has_value() ? entity_name_detail::name_from_hex(rest) : std::nullopt;
    if (!name.has_value()) {
        return std::nullopt;
    }
    return SavedClockDomainSettings{.clock_domain = index, .user_priority = *priority, .domain_name = *name};
}

/// A domain line after its word into @p settings; false when malformed, a second line for a
/// clock domain, or one too many.
[[nodiscard]] inline auto take_domain(std::string_view const rest, SavedMilanSettings& settings) -> bool
{
    auto const saved = parse_domain(rest);
    bool const again =
        saved.has_value() && std::ranges::contains(settings.domains, saved->clock_domain, &SavedClockDomainSettings::clock_domain);
    return saved.has_value() && !again && settings.domains.try_push_back(*saved) != nullptr;
}

/// One line after the magic into @p settings; false when it is neither kind or malformed.
[[nodiscard]] inline auto take_line(std::string_view const line, SavedMilanSettings& settings) -> bool
{
    if (line.starts_with(SYSTEM_WORD)) {
        return take_system(line.substr(SYSTEM_WORD.size()), settings);
    }
    return line.starts_with(DOMAIN_WORD) && take_domain(line.substr(DOMAIN_WORD.size()), settings);
}

/// The line of @p domain onto @p out.
inline void append_domain(std::string& out, SavedClockDomainSettings const& domain)
{
    char head[40];
    auto const n = domain.user_priority.has_value()
        ? std::snprintf(
              head,
              sizeof(head),
              "domain %u %u ",
              static_cast<unsigned>(domain.clock_domain),
              static_cast<unsigned>(*domain.user_priority))
        : std::snprintf(head, sizeof(head), "domain %u - ", static_cast<unsigned>(domain.clock_domain));
    listener_bindings_detail::append_line(out, head, n);
    entity_name_detail::append_hex(out, domain.domain_name);
    out.push_back('\n');
}

/// The line of @p system onto @p out.
inline void append_system(std::string& out, SavedSystemUniqueId const& system)
{
    char head[40];
    auto const n = std::snprintf(head, sizeof(head), "system %016llx ", static_cast<unsigned long long>(system.id));
    listener_bindings_detail::append_line(out, head, n);
    entity_name_detail::append_hex(out, system.name);
    out.push_back('\n');
}

}  // namespace milan_settings_detail

/// Serialize @p settings to the form of the file.
[[nodiscard]] inline auto serialize_milan_settings(SavedMilanSettings const& settings) -> std::string
{
    std::string out{MILAN_SETTINGS_MAGIC};
    out.push_back('\n');
    if (settings.system.has_value()) {
        milan_settings_detail::append_system(out, *settings.system);
    }
    for (auto const& domain : settings.domains) {
        milan_settings_detail::append_domain(out, domain);
    }
    return out;
}

/// Parse the file's text. An unknown magic or a malformed line fails the whole of it: a corrupt
/// file should be noticed, not half honoured.
[[nodiscard]] inline auto parse_milan_settings(std::string_view text) -> StatusValue<SavedMilanSettings>
{
    SavedMilanSettings settings{};
    if (entity_name_detail::take_content_line(text) != MILAN_SETTINGS_MAGIC) {
        return failure(std::errc::illegal_byte_sequence);
    }
    for (auto line = entity_name_detail::take_content_line(text); !line.empty();
         line = entity_name_detail::take_content_line(text)) {
        if (!milan_settings_detail::take_line(line, settings)) {
            return failure(std::errc::illegal_byte_sequence);
        }
    }
    return success(settings);
}

/// Load the settings saved in @p path. A missing file is no saved setting, not an error; a file
/// that is there and corrupt is one.
[[nodiscard]] inline auto load_milan_settings(std::string const& path) -> StatusValue<SavedMilanSettings>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedMilanSettings{});
    }
    return parse_milan_settings(*text);
}

/// Save @p settings to @p path, atomically.
[[nodiscard]] inline auto save_milan_settings(std::string const& path, SavedMilanSettings const& settings) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_milan_settings(settings));
}

}  // namespace statusbar::avb_entity
