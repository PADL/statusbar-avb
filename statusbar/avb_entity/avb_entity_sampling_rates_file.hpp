#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The saved sampling rates of an entity's audio units.
///
/// Milan v1.3 5.3.5.1: "At any given time, an Audio Unit must be running at
/// one of the sampling rates it supports. The current sampling rate shall be
/// saved in a non-volatile memory and restored after a power cycle." This is
/// the file that holds the rate a controller set, one of the kinds in an
/// entity's state directory (avb_entity_state_dir.hpp).
///
/// Format (blank lines and '#' comments ignored):
///
///   statusbar-sampling-rates v1
///   unit <audio unit index> <hertz>
///
/// An audio unit with no line runs at the rate its model authors. The parse
/// and serialize pair is pure (strings only) and unit-tested; load and save do
/// the file I/O and are called from the reactor thread only.

#include "statusbar/avb_entity/avb_entity_entity_name_file.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace statusbar::avb_entity {

/// One line of the file: an audio unit and its sampling rate.
struct SavedSamplingRate
{
    uint16_t audio_unit{0};
    uint32_t rate_hz{0};

    auto operator<=>(SavedSamplingRate const&) const noexcept = default;
};

/// The audio units an entity saves a rate for.
inline constexpr size_t MAX_SAVED_SAMPLING_RATES = 8;
using SavedSamplingRates = sg14::inplace_vector<SavedSamplingRate, MAX_SAVED_SAMPLING_RATES>;

inline constexpr std::string_view SAMPLING_RATES_MAGIC = "statusbar-sampling-rates v1";

namespace sampling_rates_detail {

inline constexpr std::string_view UNIT_WORD = "unit ";

/// One unit line, nullopt when malformed or its rate is 0.
[[nodiscard]] inline auto parse_line(std::string_view line) -> std::optional<SavedSamplingRate>
{
    SavedSamplingRate saved{};
    if (!line.starts_with(UNIT_WORD)) {
        return std::nullopt;
    }
    line.remove_prefix(UNIT_WORD.size());
    bool const ok = listener_bindings_detail::take_number(line, saved.audio_unit, 10, false) &&
        listener_bindings_detail::take_number(line, saved.rate_hz, 10, true) && saved.rate_hz != 0;
    return ok ? std::optional{saved} : std::nullopt;
}

/// One line after the magic into @p rates; false when malformed, a second line for a unit, or one too many.
[[nodiscard]] inline auto take_line(std::string_view const line, SavedSamplingRates& rates) -> bool
{
    auto const saved = parse_line(line);
    bool const again = saved.has_value() && std::ranges::contains(rates, saved->audio_unit, &SavedSamplingRate::audio_unit);
    return saved.has_value() && !again && rates.try_push_back(*saved) != nullptr;
}

}  // namespace sampling_rates_detail

/// Serialize @p rates to the form of the file.
[[nodiscard]] inline auto serialize_sampling_rates(std::span<SavedSamplingRate const> const rates) -> std::string
{
    std::string out{SAMPLING_RATES_MAGIC};
    out.push_back('\n');
    for (auto const& saved : rates) {
        char line[48];
        auto const n = std::snprintf(
            line, sizeof(line), "unit %u %u\n", static_cast<unsigned>(saved.audio_unit), static_cast<unsigned>(saved.rate_hz));
        listener_bindings_detail::append_line(out, line, n);
    }
    return out;
}

/// Parse the file's text. An unknown magic or a malformed line fails the whole of it: a corrupt
/// file should be noticed, not half honoured.
[[nodiscard]] inline auto parse_sampling_rates(std::string_view text) -> StatusValue<SavedSamplingRates>
{
    SavedSamplingRates rates{};
    if (entity_name_detail::take_content_line(text) != SAMPLING_RATES_MAGIC) {
        return failure(std::errc::illegal_byte_sequence);
    }
    for (auto line = entity_name_detail::take_content_line(text); !line.empty();
         line = entity_name_detail::take_content_line(text)) {
        if (!sampling_rates_detail::take_line(line, rates)) {
            return failure(std::errc::illegal_byte_sequence);
        }
    }
    return success(rates);
}

/// Load the rates saved in @p path. A missing file is no saved rate, not an error; a file that
/// is there and corrupt is one.
[[nodiscard]] inline auto load_sampling_rates(std::string const& path) -> StatusValue<SavedSamplingRates>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedSamplingRates{});
    }
    return parse_sampling_rates(*text);
}

/// Save @p rates to @p path, atomically.
[[nodiscard]] inline auto save_sampling_rates(std::string const& path, std::span<SavedSamplingRate const> const rates) -> Status
{
    return listener_bindings_detail::save_text(path, serialize_sampling_rates(rates));
}

}  // namespace statusbar::avb_entity
