// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_memory_map.hpp"

#include "statusbar/nanoavb/nanoavb_capacity.hpp"
#include "statusbar/srp/srp_capacity.hpp"
#include "statusbar/text/text_number.hpp"

#include <algorithm>
#include <format>
#include <iterator>
#include <ranges>

// The platform a build is for, as the build names it (CMAKE_SYSTEM_NAME): a budget holds on one only.
#ifndef STATUSBAR_MEMORY_MAP_PLATFORM
#    define STATUSBAR_MEMORY_MAP_PLATFORM "unnamed"
#endif

namespace statusbar::avb_entity {

using nanoavb::MemoryKind;
using nanoavb::MemoryMap;
using nanoavb::MemoryPart;

namespace {

constexpr std::string_view REST = "(other members and padding)";

/// The parts directly inside @p path, members first, each group in the order they were reported.
auto children_of(MemoryMap const& map, std::string_view const path) -> std::vector<MemoryPart const*>
{
    std::vector<MemoryPart const*> children;
    for (auto const& part : map.parts()) {
        if (path.empty() ? part.path.find('/') == std::string::npos : MemoryMap::is_child(path, part.path)) {
            children.push_back(&part);
        }
    }
    std::ranges::stable_partition(children, [](MemoryPart const* p) { return !p->heap; });
    return children;
}

/// @p part's bytes with every block below it: what the tree shows it holding.
auto subtotal(MemoryMap const& map, MemoryPart const& part) -> size_t
{
    size_t sum = map.own_bytes(part);
    for (auto const* child : children_of(map, part.path)) {
        sum += subtotal(map, *child);
    }
    return sum;
}

auto row_of(MemoryMap const& map, MemoryPart const& part, size_t const depth) -> MemoryMapRow
{
    auto const slash = part.path.rfind('/');
    return MemoryMapRow{
        .path = part.path,
        .name = slash == std::string::npos ? part.path : part.path.substr(slash + 1),
        .depth = depth,
        .own = subtotal(map, part),
        .kind = part.kind,
        .heap = part.heap,
        .from = part.from};
}

/// The row of @p part's own bytes besides the parts inside it it names.
auto rest_of(MemoryMap const& map, MemoryPart const& part, size_t const depth) -> MemoryMapRow
{
    return MemoryMapRow{
        .path = part.path + "/" + std::string{REST},
        .name = std::string{REST},
        .depth = depth,
        .own = map.own_bytes(part),
        .kind = part.kind,
        .heap = false,
        .from = {}};
}

void emit(MemoryMap const& map, MemoryPart const& part, size_t const depth, std::vector<MemoryMapRow>& rows)
{
    auto const children = children_of(map, part.path);
    rows.push_back(row_of(map, part, depth));
    for (auto const* child : children) {
        emit(map, *child, depth + 1, rows);
    }
    if ((!children.empty()) && (map.own_bytes(part) > 0)) {
        rows.push_back(rest_of(map, part, depth + 1));
    }
}

/// Whether @p row's bytes are its own (a leaf, or a rest): the rows the totals and a budget count.
auto counts(std::vector<MemoryMapRow> const& rows, size_t const i) -> bool
{
    return ((i + 1) == rows.size()) || (rows[i + 1].depth <= rows[i].depth);
}

auto kind_cell(MemoryMapRow const& row) -> std::string
{
    return std::string{nanoavb::memory_kind_name(row.kind)} + (row.heap ? ", heap" : "");
}

void text_rows(std::vector<MemoryMapRow> const& rows, std::string& out)
{
    for (auto const& row : rows) {
        std::format_to(
            std::back_inserter(out),
            "{:<{}}{:<{}} {:>9}  {:<15} {}\n",
            "",
            row.depth * 2,
            row.name,
            56 - std::min<size_t>(row.depth * 2, 40),
            row.own,
            kind_cell(row),
            row.from);
    }
}

void csv_rows(std::vector<MemoryMapRow> const& rows, std::string& out)
{
    out += "path,bytes,kind,heap,own,from\n";
    for (size_t i = 0; i < rows.size(); ++i) {
        auto const& row = rows[i];
        std::format_to(
            std::back_inserter(out),
            "\"{}\",{},{},{},{},\"{}\"\n",
            row.path,
            row.own,
            nanoavb::memory_kind_name(row.kind),
            row.heap ? 1 : 0,
            counts(rows, i) ? 1 : 0,
            row.from);
    }
}

void markdown_rows(std::vector<MemoryMapRow> const& rows, std::string& out)
{
    out += "| Part | Bytes | Kind | What sizes it |\n|---|---:|---|---|\n";
    for (auto const& row : rows) {
        std::string indent;
        for (size_t d = 0; d < row.depth; ++d) {
            indent += "&nbsp;&nbsp;&nbsp;&nbsp;";
        }
        std::format_to(std::back_inserter(out), "| {}{} | {} | {} | {} |\n", indent, row.name, row.own, kind_cell(row), row.from);
    }
}

/// One line of the summary: @p what and its @p bytes.
void summary_line(MemoryMapFormat const format, std::string_view const what, size_t const bytes, std::string& out)
{
    if (format == MemoryMapFormat::markdown) {
        std::format_to(std::back_inserter(out), "| {} | {} |\n", what, bytes);
    } else {
        std::format_to(std::back_inserter(out), "{:<20} {:>9}\n", what, bytes);
    }
}

void summary(MemoryMap const& map, MemoryMapFormat const format, std::optional<size_t> const measured, std::string& out)
{
    auto const totals = memory_map_kind_totals(map);
    out += format == MemoryMapFormat::markdown ? "\n| Kind | Bytes |\n|---|---:|\n" : "\n";
    for (auto const kind : {MemoryKind::fixed, MemoryKind::model, MemoryKind::build, MemoryKind::platform}) {
        summary_line(format, nanoavb::memory_kind_name(kind), totals.at(static_cast<size_t>(kind)), out);
    }
    if (measured.has_value()) {
        summary_line(format, "unattributed", *measured > map.total() ? *measured - map.total() : 0, out);
        summary_line(format, "measured", *measured, out);
    }
}

auto standard_library() -> std::string_view
{
#if defined(_LIBCPP_VERSION)
    return "libc++";
#elif defined(__GLIBCXX__)
    return "libstdc++";
#else
    return "other";
#endif
}

/// The budget lines of @p budget: each part's path and the bytes it may hold. A line whose bytes are
/// not a whole number is no budget line, so its part is one the budget does not name.
auto budget_lines(std::string_view const budget) -> std::vector<std::pair<std::string, size_t>>
{
    std::vector<std::pair<std::string, size_t>> lines;
    for (auto const piece : std::views::split(budget, '\n')) {
        std::string_view const line{piece.begin(), piece.end()};
        auto const comma = line.rfind(',');
        if ((!line.empty()) && (line.front() != '#') && (comma != std::string_view::npos)) {
            auto const bytes = statusbar::text::whole_number<size_t>(line.substr(comma + 1));
            if (bytes) {
                lines.emplace_back(std::string{line.substr(0, comma)}, *bytes);
            }
        }
    }
    return lines;
}

/// The key line of @p budget, empty without one.
auto budget_key(std::string_view const budget) -> std::string_view
{
    constexpr std::string_view prefix = "# build: ";
    auto const at = budget.find(prefix);
    if (at == std::string_view::npos) {
        return {};
    }
    auto const rest = budget.substr(at + prefix.size());
    return rest.substr(0, rest.find('\n'));
}

void check_row(MemoryMapRow const& row, std::vector<std::pair<std::string, size_t>> const& lines, MemoryBudgetCheck& check)
{
    auto const line = std::ranges::find(lines, row.path, [](auto const& l) { return l.first; });
    if (line == lines.end()) {
        check.new_parts.push_back(std::format("{}: {} bytes, not in the budget", row.path, row.own));
    } else if (row.own > line->second) {
        check.over.push_back(std::format("{}: {} bytes, budget {}", row.path, row.own, line->second));
    }
}

}  // namespace

auto memory_map_rows(MemoryMap const& map) -> std::vector<MemoryMapRow>
{
    std::vector<MemoryMapRow> rows;
    for (auto const* top : children_of(map, "")) {
        emit(map, *top, 0, rows);
    }
    return rows;
}

auto memory_map_kind_totals(MemoryMap const& map) -> std::array<size_t, 4>
{
    std::array<size_t, 4> totals{};
    for (auto const& part : map.parts()) {
        totals.at(static_cast<size_t>(part.kind)) += map.own_bytes(part);
    }
    return totals;
}

auto format_memory_map(
    MemoryMap const& map, MemoryMapFormat const format, std::string_view const title, std::optional<size_t> const measured)
    -> std::string
{
    auto const rows = memory_map_rows(map);
    std::string out = format == MemoryMapFormat::csv ? std::string{} : std::format("{}\n\n", title);
    if (format == MemoryMapFormat::csv) {
        csv_rows(rows, out);
        return out;
    }
    format == MemoryMapFormat::markdown ? markdown_rows(rows, out) : text_rows(rows, out);
    summary(map, format, measured, out);
    return out;
}

auto memory_budget_key(std::string_view const entity) -> std::string
{
    return std::format(
        "entity={} platform={} interfaces={} streams={} pointer={} library={}",
        entity,
        STATUSBAR_MEMORY_MAP_PLATFORM,
        nanoavb::MAX_AVB_INTERFACES,
        srp::MAX_ENTITY_STREAMS,
        sizeof(void*),
        standard_library());
}

auto write_memory_budget(MemoryMap const& map, std::string_view const key, unsigned const headroom_percent) -> std::string
{
    std::string out =
        std::format("# The most bytes each part may hold of its own (avb/docs/MEMORY_BUDGET.md).\n# build: {}\n", key);
    auto const rows = memory_map_rows(map);
    for (size_t i = 0; i < rows.size(); ++i) {
        if (counts(rows, i) && (rows[i].kind != MemoryKind::platform) && (rows[i].own > 0)) {
            size_t const allowed = ((rows[i].own * (100 + headroom_percent) / 100) + 63) / 64 * 64;
            std::format_to(std::back_inserter(out), "{},{}\n", rows[i].path, allowed);
        }
    }
    return out;
}

auto check_memory_budget(MemoryMap const& map, std::string_view const budget, std::string_view const key) -> MemoryBudgetCheck
{
    MemoryBudgetCheck check{.same_build = budget_key(budget) == key};
    if (!check.same_build) {
        return check;
    }
    auto const lines = budget_lines(budget);
    auto const rows = memory_map_rows(map);
    for (size_t i = 0; i < rows.size(); ++i) {
        if (counts(rows, i) && (rows[i].kind != MemoryKind::platform) && (rows[i].own > 0)) {
            check_row(rows[i], lines, check);
        }
    }
    return check;
}

}  // namespace statusbar::avb_entity
