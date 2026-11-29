#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The saved presentation time offsets of an entity's stream outputs.
///
/// Milan v1.3 5.3.7.6: "The Presentation time offset can be changed to any
/// value in the range between 0x0 and 0x7FFFFFFF nanoseconds by using the
/// SET_MAX_TRANSIT_TIME command", and "The Presentation time offset shall be
/// saved in a non-volatile memory and restored after a power cycle." This is
/// the file that holds the offsets a controller set, one of the kinds in an
/// entity's state directory (avb_entity_state_dir.hpp).
///
/// Format (blank lines and '#' comments ignored):
///
///   statusbar-max-transit-times v1
///   output <stream index> <nanoseconds>
///
/// A stream output with no line has the entity's configured offset. The parse
/// and serialize pair is pure (strings only) and unit-tested; load and save do
/// the file I/O and are called from the reactor thread only.

#include "statusbar/avb_entity/avb_entity_entity_name_file.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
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

/// One line of the file: a stream output and its presentation time offset.
struct SavedMaxTransitTime
{
    uint16_t stream_index{0};
    uint32_t offset_ns{0};

    auto operator<=>(SavedMaxTransitTime const&) const noexcept = default;
};

/// Every stream output of an entity.
using SavedMaxTransitTimes = sg14::inplace_vector<SavedMaxTransitTime, MAX_ENTITY_STREAMS>;

inline constexpr std::string_view MAX_TRANSIT_TIMES_MAGIC = "statusbar-max-transit-times v1";

/// The largest offset SET_MAX_TRANSIT_TIME takes (Milan v1.3 5.4.2.30).
inline constexpr uint32_t MAX_PRESENTATION_OFFSET_NS = 0x7FFFFFFF;

namespace max_transit_times_detail {

inline constexpr std::string_view OUTPUT_WORD = "output ";

/// One stream line, nullopt when malformed or its offset is more than SET_MAX_TRANSIT_TIME takes.
[[nodiscard]] inline auto parse_line(std::string_view line) -> std::optional<SavedMaxTransitTime>
{
    SavedMaxTransitTime saved{};
    if (!line.starts_with(OUTPUT_WORD)) {
        return std::nullopt;
    }
    line.remove_prefix(OUTPUT_WORD.size());
    bool const ok = listener_bindings_detail::take_number(line, saved.stream_index, 10, false) &&
        listener_bindings_detail::take_number(line, saved.offset_ns, 10, true) && saved.offset_ns <= MAX_PRESENTATION_OFFSET_NS;
    return ok ? std::optional{saved} : std::nullopt;
}

/// One line after the magic into @p times; false when malformed, a second line for a stream, or one too many.
[[nodiscard]] inline auto take_line(std::string_view const line, SavedMaxTransitTimes& times) -> bool
{
    auto const saved = parse_line(line);
    bool const again = saved.has_value() && std::ranges::contains(times, saved->stream_index, &SavedMaxTransitTime::stream_index);
    return saved.has_value() && !again && times.try_push_back(*saved) != nullptr;
}

}  // namespace max_transit_times_detail

/// Serialize @p times to the form of the file.
[[nodiscard]] inline auto serialize_max_transit_times(std::span<SavedMaxTransitTime const> const times) -> std::string
{
    std::string out{MAX_TRANSIT_TIMES_MAGIC};
    out.push_back('\n');
    for (auto const& saved : times) {
        char line[48];
        auto const n = std::snprintf(
            line,
            sizeof(line),
            "output %u %u\n",
            static_cast<unsigned>(saved.stream_index),
            static_cast<unsigned>(saved.offset_ns));
        listener_bindings_detail::append_line(out, line, n);
    }
    return out;
}

/// Parse the file's text. An unknown magic or a malformed line fails the whole of it: a corrupt
/// file should be noticed, not half honoured.
[[nodiscard]] inline auto parse_max_transit_times(std::string_view text) -> StatusValue<SavedMaxTransitTimes>
{
    SavedMaxTransitTimes times{};
    if (entity_name_detail::take_content_line(text) != MAX_TRANSIT_TIMES_MAGIC) {
        return failure(std::errc::illegal_byte_sequence);
    }
    for (auto line = entity_name_detail::take_content_line(text); !line.empty();
         line = entity_name_detail::take_content_line(text)) {
        if (!max_transit_times_detail::take_line(line, times)) {
            return failure(std::errc::illegal_byte_sequence);
        }
    }
    return success(times);
}

/// Load the offsets saved in @p path. A missing file is no saved offset, not an error; a file
/// that is there and corrupt is one.
[[nodiscard]] inline auto load_max_transit_times(std::string const& path) -> StatusValue<SavedMaxTransitTimes>
{
    auto const text = listener_bindings_detail::read_file(path);
    if (!text.has_value()) {
        return success(SavedMaxTransitTimes{});
    }
    return parse_max_transit_times(*text);
}

/// Save @p times to @p path, atomically.
[[nodiscard]] inline auto save_max_transit_times(std::string const& path, std::span<SavedMaxTransitTime const> const times)
    -> Status
{
    return listener_bindings_detail::save_text(path, serialize_max_transit_times(times));
}

}  // namespace statusbar::avb_entity
