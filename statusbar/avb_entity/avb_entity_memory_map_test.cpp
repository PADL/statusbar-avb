// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The memory map (nanoavb_memory_map.hpp) and how it is shown and budgeted (avb_entity_memory_map.hpp),
// on a map made by hand.

#include "statusbar/avb_entity/avb_entity_memory_map.hpp"

#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/test/test.hpp"

#include <string>

using namespace statusbar;
using namespace statusbar::avb_entity;
using nanoavb::MemoryKind;
using nanoavb::MemoryMap;

namespace {

/// An entity of 1000 bytes holding a member of 300 (in which a table of 40 is named) and a block of
/// 200 on the heap, its own member of 50 a platform's.
auto sample() -> MemoryMap
{
    MemoryMap map;
    auto const top = map.block("", "entity", 1000, MemoryKind::fixed);
    auto const part = map.member(top, "part", 300, MemoryKind::fixed);
    map.member(part, "table", 40, MemoryKind::build, "MAX_THINGS");
    auto const heap = map.block(top, "heap", 200, MemoryKind::model, "the model's things");
    map.member(heap, "port", 50, MemoryKind::platform);
    return map;
}

}  // namespace

// The total is the blocks'; each part's own bytes are its bytes less the members inside it it names,
// and the own bytes of every part add up to the total.
TEST(memory_map, the_own_bytes_of_the_parts_add_up_to_the_blocks)
{
    auto const map = sample();
    EXPECT_EQ(map.total(), size_t{1200});
    EXPECT_EQ(map.own_bytes(map.parts()[0]), size_t{700});
    EXPECT_EQ(map.own_bytes(map.parts()[1]), size_t{260});
    EXPECT_EQ(map.own_bytes(map.parts()[3]), size_t{150});
    auto const totals = memory_map_kind_totals(map);
    EXPECT_EQ(totals[0] + totals[1] + totals[2] + totals[3], map.total());
    EXPECT_EQ(totals[static_cast<size_t>(MemoryKind::platform)], size_t{50});
}

// The rows are the tree: a part, then its members, then its blocks, then the rest of its own bytes.
TEST(memory_map, the_rows_are_the_tree_in_order)
{
    auto const rows = memory_map_rows(sample());
    EXPECT_EQ(rows.size(), size_t{8});
    EXPECT_EQ(rows[0].name, std::string{"entity"});
    EXPECT_EQ(rows[0].own, size_t{1200});  // a part's row shows it with what is below it
    EXPECT_EQ(rows[1].name, std::string{"part"});
    EXPECT_EQ(rows[2].name, std::string{"table"});
    EXPECT_EQ(rows[3].name, std::string{"(other members and padding)"});
    EXPECT_EQ(rows[3].own, size_t{260});
    EXPECT_EQ(rows[4].name, std::string{"heap"});
    EXPECT_EQ(rows[7].name, std::string{"(other members and padding)"});
    EXPECT_EQ(rows[7].depth, size_t{1});
}

// A budget written from a map holds that map; a part grown past it is named, as is a part it does not
// know; a budget for another build checks nothing. Platform parts are not budgeted.
TEST(memory_map, a_budget_names_the_part_that_grew)
{
    auto const budget = write_memory_budget(sample(), "test", 5);
    EXPECT_TRUE(budget.find("entity/heap/port") == std::string::npos);
    auto const same = check_memory_budget(sample(), budget, "test");
    EXPECT_TRUE(same.same_build && same.over.empty() && same.new_parts.empty());

    MemoryMap grown = sample();
    grown.member("entity/part", "table 2", 200, MemoryKind::build);
    auto const larger = check_memory_budget(grown, budget, "test");
    EXPECT_EQ(larger.new_parts.size(), size_t{1});
    EXPECT_TRUE(larger.new_parts.front().starts_with("entity/part/table 2"));

    // The entity 1000 bytes larger: the rest of its own bytes is over its budget.
    MemoryMap wider;
    auto const top = wider.block("", "entity", 2000, MemoryKind::fixed);
    wider.member(wider.member(top, "part", 300, MemoryKind::fixed), "table", 40, MemoryKind::build);
    wider.member(wider.block(top, "heap", 200, MemoryKind::model), "port", 50, MemoryKind::platform);
    auto const over = check_memory_budget(wider, budget, "test").over;
    EXPECT_EQ(over.size(), size_t{1});
    EXPECT_TRUE((!over.empty()) && over.front().starts_with("entity/(other members and padding): 1700 bytes"));
    EXPECT_FALSE(check_memory_budget(sample(), budget, "another build").same_build);
}

// A budget is a file in the source tree, and a line of it can be damaged by hand.
TEST(memory_map, a_budget_line_whose_bytes_are_not_a_number_is_a_part_the_budget_does_not_name)
{
    auto const budget = write_memory_budget(sample(), "test", 5);
    std::string const damaged = budget.substr(0, budget.rfind(',') + 1) + "many\n";
    auto const check = check_memory_budget(sample(), damaged, "test");
    EXPECT_TRUE(check.same_build);
    EXPECT_TRUE(check.over.empty());
    EXPECT_EQ(check.new_parts.size(), size_t{1});

    std::string const trailing = budget.substr(0, budget.rfind('\n')) + "bytes\n";
    EXPECT_EQ(check_memory_budget(sample(), trailing, "test").new_parts.size(), size_t{1});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_memory_map_test)
