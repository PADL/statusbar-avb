#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The saved values of the CONTROLs an entity keeps across a restart.
///
/// A CONTROL's current value is the entity's state, and neither IEEE
/// 1722.1-2021 nor Milan v1.3 says whether it outlasts a power cycle: an
/// entity chooses, control by control. This is the file that holds the values
/// of those it keeps, one of the kinds in an entity's state directory
/// (avb_entity_state_dir.hpp).
///
/// Format (blank lines and '#' comments ignored):
///
///   statusbar-control-values v1
///   control <CONTROL descriptor index> <the current values, as hex octets>
///
/// The octets are the values as SET_CONTROL carries them (IEEE 1722.1-2021
/// 7.4.25.1): each value in network order, one after another. A control with
/// no line has the value its model authors. The parse and serialize pair is
/// pure (strings only) and unit-tested; load and save do the file I/O and are
/// called from the reactor thread only.

#include "statusbar/avb_entity/avb_entity_entity_name_file.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace statusbar::avb_entity {

/// The octets of one control's values that are kept: what a SET_CONTROL can carry of them.
inline constexpr size_t MAX_SAVED_CONTROL_VALUE_OCTETS = 160;

/// One line of the file: a CONTROL and its current values.
struct SavedControlValue
{
    uint16_t control{0};
    sg14::inplace_vector<uint8_t, MAX_SAVED_CONTROL_VALUE_OCTETS> value{};

    auto operator==(SavedControlValue const&) const noexcept -> bool = default;
};

/// The controls an entity saves a value for.
inline constexpr size_t MAX_SAVED_CONTROL_VALUES = 32;
using SavedControlValues = sg14::inplace_vector<SavedControlValue, MAX_SAVED_CONTROL_VALUES>;

inline constexpr std::string_view CONTROL_VALUES_MAGIC = "statusbar-control-values v1";

namespace control_values_detail {

inline constexpr std::string_view CONTROL_WORD = "control ";

/// @p hex as octets onto @p saved's value: pairs of hex digits, one pair at least. False when malformed or too long.
[[nodiscard]] inline auto take_octets(std::string_view const hex, SavedControlValue& saved) -> bool
{
    if (hex.empty() || hex.size() % 2 != 0 || hex.size() > 2 * MAX_SAVED_CONTROL_VALUE_OCTETS) {
        return false;
    }
    for (size_t i = 0; i < hex.size(); i += 2) {
        auto const high = entity_name_detail::hex_digit(hex[i]);
        auto const low = entity_name_detail::hex_digit(hex[i + 1]);
        if (!high || !low) {
            return false;
        }
        saved.value.push_back(static_cast<uint8_t>((*high << 4U) | *low));
    }
    return true;
}

/// One control line, nullopt when malformed.
[[nodiscard]] inline auto parse_line(std::string_view line) -> std::optional<SavedControlValue>
{
    SavedControlValue saved{};
    if (!line.starts_with(CONTROL_WORD)) {
        return std::nullopt;
    }
    line.remove_prefix(CONTROL_WORD.size());
    bool const ok = listener_bindings_detail::take_number(line, saved.control, 10, false) && take_octets(line, saved);
    return ok ? std::optional{saved} : std::nullopt;
}

/// One line after the magic into @p values; false when malformed, a second line for a control, or one too many.
[[nodiscard]] inline auto take_line(std::string_view const line, SavedControlValues& values) -> bool
{
    auto const saved = parse_line(line);
    bool const again = saved.has_value() && std::ranges::contains(values, saved->control, &SavedControlValue::control);
    return saved.has_value() && !again && values.try_push_back(*saved) != nullptr;
}

/// The line of @p saved onto @p out.
inline void append_control(std::string& out, SavedControlValue const& saved)
{
    char word[24];
    listener_bindings_detail::append_line(
        out, word, std::snprintf(word, sizeof(word), "control %u ", static_cast<unsigned>(saved.control)));
    for (uint8_t const octet : saved.value) {
        char pair[4];
        listener_bindings_detail::append_line(out, pair, std::snprintf(pair, sizeof(pair), "%02x", static_cast<unsigned>(octet)));
    }
    out.push_back('\n');
}

}  // namespace control_values_detail

/// Serialize @p values to the form of the file. A control with no octets has no line: there is nothing of it to keep.
[[nodiscard]] inline auto serialize_control_values(std::span<SavedControlValue const> const values) -> std::string
{
    std::string out{CONTROL_VALUES_MAGIC};
    out.push_back('\n');
    for (auto const& saved : values) {
        if (!saved.value.empty()) {
            control_values_detail::append_control(out, saved);
        }
    }
    return out;
}

/// Parse the file's text. An unknown magic or a malformed line fails the whole of it: a corrupt
/// file should be noticed, not half honoured.
[[nodiscard]] inline auto parse_control_values(std::string_view text) -> StatusValue<SavedControlValues>
{
    SavedControlValues values{};
    if (entity_name_detail::take_content_line(text) != CONTROL_VALUES_MAGIC) {
        return failure(std::errc::illegal_byte_sequence);
    }
    for (auto line = entity_name_detail::take_content_line(text); !line.empty();
         line = entity_name_detail::take_content_line(text)) {
        if (!control_values_detail::take_line(line, values)) {
            return failure(std::errc::illegal_byte_sequence);
        }
    }
    return success(values);
}

/// Load the values saved in @p path. A missing file is no saved value, not an error; a file that
/// is there and corrupt is one.
[[nodiscard]] inline auto load_control_values(std::string const& path) -> StatusValue<SavedControlValues>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedControlValues{});
    }
    return parse_control_values(*text);
}

/// Save @p values to @p path, atomically.
[[nodiscard]] inline auto save_control_values(std::string const& path, std::span<SavedControlValue const> const values) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_control_values(values));
}

}  // namespace statusbar::avb_entity
