#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The names of the GET_COUNTERS counters of each descriptor type (IEEE 1722.1-2021 Clause 7.4.42), by the slot of
/// the counters_block they are in: the slot i counter is valid when bit value 1 << i of counters_valid is set (the
/// tables number that bit 31 - i).
///
/// - AVB_INTERFACE: Tables 7-152, 7-153 (Milan v1.3 Tables 5.10, 5.11)
/// - CLOCK_DOMAIN: Tables 7-154, 7-155 (Milan v1.3 Table 5.12)
/// - STREAM_INPUT: Tables 7-156, 7-157 (Milan v1.3 Table 5.13)
/// - STREAM_OUTPUT: Table 7-158 (Milan v1.3 Table 5.14)
///
/// Slots 24 to 31 are ENTITY_SPECIFIC_8 to ENTITY_SPECIFIC_1 for every type.

#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <format>
#include <span>
#include <string>
#include <string_view>

namespace statusbar::atdecc {

/// One counter: its name, and whether an increase of it says something went wrong (an unlock, a loss) rather than
/// counting what is healthy (a lock, a frame).
struct CounterName
{
    std::string_view name;
    bool is_error;
};

inline constexpr std::array<CounterName, 6> AVB_INTERFACE_COUNTER_NAMES{{
    {.name = "LINK_UP", .is_error = false},
    {.name = "LINK_DOWN", .is_error = true},
    {.name = "FRAMES_TX", .is_error = false},
    {.name = "FRAMES_RX", .is_error = false},
    {.name = "RX_CRC_ERROR", .is_error = true},
    {.name = "GPTP_GM_CHANGED", .is_error = true},
}};

inline constexpr std::array<CounterName, 2> CLOCK_DOMAIN_COUNTER_NAMES{{
    {.name = "LOCKED", .is_error = false},
    {.name = "UNLOCKED", .is_error = true},
}};

inline constexpr std::array<CounterName, 13> STREAM_INPUT_COUNTER_NAMES{{
    {.name = "MEDIA_LOCKED", .is_error = false},
    {.name = "MEDIA_UNLOCKED", .is_error = true},
    {.name = "STREAM_INTERRUPTED", .is_error = true},
    {.name = "SEQ_NUM_MISMATCH", .is_error = true},
    {.name = "MEDIA_RESET", .is_error = true},
    {.name = "TIMESTAMP_UNCERTAIN", .is_error = true},
    {.name = "TIMESTAMP_VALID", .is_error = false},
    {.name = "TIMESTAMP_NOT_VALID", .is_error = true},
    {.name = "UNSUPPORTED_FORMAT", .is_error = true},
    {.name = "LATE_TIMESTAMP", .is_error = true},
    {.name = "EARLY_TIMESTAMP", .is_error = true},
    {.name = "FRAMES_RX", .is_error = false},
    {.name = "FRAMES_TX", .is_error = false},
}};

/// The pre-2021 draft order had no STREAM_INTERRUPTED, which put every later name one slot early.
inline constexpr std::array<CounterName, 8> STREAM_OUTPUT_COUNTER_NAMES{{
    {.name = "STREAM_START", .is_error = false},
    {.name = "STREAM_STOP", .is_error = false},
    {.name = "STREAM_INTERRUPTED", .is_error = true},
    {.name = "MEDIA_RESET", .is_error = true},
    {.name = "TIMESTAMP_UNCERTAIN", .is_error = true},
    {.name = "TIMESTAMP_VALID", .is_error = false},
    {.name = "TIMESTAMP_NOT_VALID", .is_error = true},
    {.name = "FRAMES_TX", .is_error = false},
}};

/// The named counters of @p descriptor_type; empty for a type with entity specific counters alone (the ENTITY).
[[nodiscard]] constexpr auto counter_names(uint16_t const descriptor_type) noexcept -> std::span<CounterName const>
{
    switch (descriptor_type) {
        case aem::DESCRIPTOR_AVB_INTERFACE:
            return AVB_INTERFACE_COUNTER_NAMES;
        case aem::DESCRIPTOR_CLOCK_DOMAIN:
            return CLOCK_DOMAIN_COUNTER_NAMES;
        case aem::DESCRIPTOR_STREAM_INPUT:
            return STREAM_INPUT_COUNTER_NAMES;
        case aem::DESCRIPTOR_STREAM_OUTPUT:
            return STREAM_OUTPUT_COUNTER_NAMES;
        default:
            return {};
    }
}

/// The name of the counter in slot @p slot of @p descriptor_type's counters_block: its table's, ENTITY_SPECIFIC_n
/// for slots 24 to 31, or counter[slot] for a reserved one.
[[nodiscard]] inline auto counter_name(uint16_t const descriptor_type, size_t const slot) -> std::string
{
    auto const names = counter_names(descriptor_type);
    if (slot < names.size()) {
        return std::string{names[slot].name};
    }
    if (slot >= 24 && slot < 32) {
        return std::format("ENTITY_SPECIFIC_{}", 32 - slot);
    }
    return std::format("counter[{}]", slot);
}

/// Whether an increase of the counter in slot @p slot of @p descriptor_type says something went wrong.
[[nodiscard]] constexpr auto counter_is_error(uint16_t const descriptor_type, size_t const slot) noexcept -> bool
{
    auto const names = counter_names(descriptor_type);
    return slot < names.size() && names[slot].is_error;
}

/// The name of a descriptor type that has counters, for a report: STREAM_INPUT, AVB_INTERFACE and so on; the type
/// in hex for another.
[[nodiscard]] inline auto counters_descriptor_name(uint16_t const descriptor_type) -> std::string
{
    switch (descriptor_type) {
        case aem::DESCRIPTOR_ENTITY:
            return "ENTITY";
        case aem::DESCRIPTOR_AVB_INTERFACE:
            return "AVB_INTERFACE";
        case aem::DESCRIPTOR_CLOCK_DOMAIN:
            return "CLOCK_DOMAIN";
        case aem::DESCRIPTOR_STREAM_INPUT:
            return "STREAM_INPUT";
        case aem::DESCRIPTOR_STREAM_OUTPUT:
            return "STREAM_OUTPUT";
        default:
            return std::format("descriptor {:#06x}", descriptor_type);
    }
}

}  // namespace statusbar::atdecc
