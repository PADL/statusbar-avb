#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The bytes a program's operator new holds between two moments, for the tool that checks an
/// entity's memory map (avb_entity_memory_map_tool.cpp). The count needs the program's global
/// operator new and delete replaced, so a build chooses it: STATUSBAR_ALLOCATION_COUNT=replace, the
/// default, or none, as AddressSanitizer's build does, which needs its own pair.

#include <cstddef>
#include <optional>

namespace statusbar::avb_entity {

/// Starts the count at nothing held.
void start_allocation_count();

/// Ends the count: the bytes taken since it started and not given back, or nothing in a build that
/// does not count them.
[[nodiscard]] auto stop_allocation_count() -> std::optional<size_t>;

}  // namespace statusbar::avb_entity
