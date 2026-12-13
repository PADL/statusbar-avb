// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/nanoavb/nanoavb_model_table.hpp"

#include "statusbar/test/test.hpp"

#include <cstddef>
#include <cstdint>
#include <memory_resource>

using statusbar::nanoavb::ModelTable;

namespace {

/// Counts what is taken from it, and takes it from the new/delete resource.
class CountingResource : public std::pmr::memory_resource
{
  public:
    size_t allocations{0};
    size_t bytes{0};

  private:
    auto do_allocate(size_t const n, size_t const alignment) -> void* override
    {
        ++allocations;
        bytes += n;
        return std::pmr::new_delete_resource()->allocate(n, alignment);
    }
    void do_deallocate(void* const p, size_t const n, size_t const alignment) override
    {
        std::pmr::new_delete_resource()->deallocate(p, n, alignment);
    }
    [[nodiscard]] auto do_is_equal(std::pmr::memory_resource const& other) const noexcept -> bool override
    {
        return this == &other;
    }
};

struct Entry
{
    uint16_t index{0};
    uint32_t value{0};
};

}  // namespace

// The room is taken once, when the table is made; filling it takes nothing more.
TEST(model_table, the_room_is_taken_once_when_the_table_is_made)
{
    CountingResource resource;
    ModelTable<Entry> table{3, &resource};
    EXPECT_EQ(resource.allocations, 1U);
    EXPECT_EQ(resource.bytes, 3 * sizeof(Entry));
    for (uint16_t i = 0; i < 3; ++i) {
        EXPECT_TRUE(table.try_push_back(Entry{.index = i, .value = i * 10U}) != nullptr);
    }
    EXPECT_EQ(resource.allocations, 1U);
    EXPECT_EQ(table.size(), 3U);
}

// A full table refuses an entry and keeps what it holds.
TEST(model_table, a_full_table_refuses_an_entry)
{
    ModelTable<Entry> table{2, std::pmr::new_delete_resource()};
    EXPECT_TRUE(table.try_push_back(Entry{.index = 1}) != nullptr);
    EXPECT_TRUE(table.try_push_back(Entry{.index = 2}) != nullptr);
    EXPECT_TRUE(table.try_push_back(Entry{.index = 3}) == nullptr);
    EXPECT_EQ(table.size(), 2U);
    EXPECT_EQ(table[1].index, 2U);
}

// A table made with no room refuses everything.
TEST(model_table, a_table_with_no_room_refuses_everything)
{
    ModelTable<Entry> table;
    EXPECT_EQ(table.capacity(), 0U);
    EXPECT_TRUE(table.try_push_back(Entry{}) == nullptr);
    EXPECT_TRUE(table.empty());
}

// An entry removed frees its room for another, and the ones after it move up.
TEST(model_table, an_entry_removed_frees_its_room)
{
    ModelTable<Entry> table{2, std::pmr::new_delete_resource()};
    (void)table.try_push_back(Entry{.index = 1});  // room for both: the test reads them back
    (void)table.try_push_back(Entry{.index = 2});  // the second
    auto* const after = table.erase(table.begin());
    EXPECT_TRUE(after == table.begin());
    EXPECT_EQ(table[0].index, 2U);
    EXPECT_TRUE(table.try_push_back(Entry{.index = 3}) != nullptr);
    EXPECT_EQ(table.size(), 2U);
}

TEST_MAIN(statusbar_nanoavb, nanoavb_model_table_test)
