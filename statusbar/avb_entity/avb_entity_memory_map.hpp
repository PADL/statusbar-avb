#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The memory map of an entity as text, CSV or Markdown, and its budget: what statusbar-avb-memory-map
/// prints and checks (avb/docs/MEMORY_BUDGET.md).
///
/// Every part is shown with the bytes that are its own: a part's bytes less the members inside it
/// that it names. A part with such members shows the rest of its bytes as "(other members and
/// padding)". The sum of every part's own bytes is the map's total, and the bytes measured and not
/// in the map are shown as unattributed.
///
/// A budget is a list of parts, each with the most bytes of its own it may hold, for one build (the
/// entity, its interfaces and streams, the pointer size, the standard library): a part over its budget
/// is named. PLATFORM parts are left out of a budget, as the platform decides them.

#include "statusbar/nanoavb/nanoavb_memory_map.hpp"

#include <array>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace statusbar::avb_entity {

enum class MemoryMapFormat : uint8_t
{
    text,
    csv,
    markdown,
};

/// One row of a map: a part's own bytes, at its depth in the tree.
struct MemoryMapRow
{
    std::string path;
    std::string name;
    size_t depth{0};
    size_t own{0};
    nanoavb::MemoryKind kind{nanoavb::MemoryKind::fixed};
    bool heap{false};
    std::string from;
};

/// The rows of @p map in tree order: each part, then its parts; a part's "(other members and padding)"
/// last among them.
[[nodiscard]] auto memory_map_rows(nanoavb::MemoryMap const& map) -> std::vector<MemoryMapRow>;

/// The map's own bytes by kind, in MemoryKind's order.
[[nodiscard]] auto memory_map_kind_totals(nanoavb::MemoryMap const& map) -> std::array<size_t, 4>;

/// @p map in @p format, headed by @p title, with @p measured bytes held (the map's total and the
/// rest unattributed); nothing about them when none were counted.
[[nodiscard]] auto format_memory_map(
    nanoavb::MemoryMap const& map, MemoryMapFormat format, std::string_view title, std::optional<size_t> measured) -> std::string;

/// The build a budget is for, as one line: entity, platform, interfaces, streams, pointer size,
/// standard library.
[[nodiscard]] auto memory_budget_key(std::string_view entity) -> std::string;

/// A budget for @p map: each part but PLATFORM's with its own bytes and @p headroom_percent more,
/// rounded up to 64, headed by the key.
[[nodiscard]] auto write_memory_budget(nanoavb::MemoryMap const& map, std::string_view key, unsigned headroom_percent)
    -> std::string;

/// What a budget check found.
struct MemoryBudgetCheck
{
    bool same_build{false};                ///< the budget is for this build; nothing else is checked when not
    std::vector<std::string> over{};       ///< each part over its budget, with its bytes and its budget
    std::vector<std::string> new_parts{};  ///< parts the map has and the budget names not
};

/// @p map against @p budget (the text write_memory_budget gave) for the build @p key.
[[nodiscard]] auto check_memory_budget(nanoavb::MemoryMap const& map, std::string_view budget, std::string_view key)
    -> MemoryBudgetCheck;

}  // namespace statusbar::avb_entity
