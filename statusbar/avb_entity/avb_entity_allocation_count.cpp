// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The count with the program's operator new and delete replaced (STATUSBAR_ALLOCATION_COUNT=replace).
// Link it into a program, never into a library.

#include "statusbar/avb_entity/avb_entity_allocation_count.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdlib>
#include <memory>
#include <new>
#include <optional>

namespace {

// The bytes the heap holds while counting is on.
size_t g_held = 0;
bool g_counting = false;

// What stands in front of each block handed out: its size, and what malloc gave for it.
struct BlockHeader
{
    size_t bytes;
    void* given;
};

// The block of @p bytes on an @p alignment boundary inside @p given, its header written in front.
auto block_in(void* const given, size_t const bytes, size_t const alignment) -> void*
{
    void* block = static_cast<BlockHeader*>(given) + 1;
    size_t space = bytes + alignment;
    if (std::align(alignment, bytes, block, space) == nullptr) {
        std::abort();
    }
    std::construct_at(static_cast<BlockHeader*>(block) - 1, bytes, given);
    return block;
}

auto take(size_t const bytes, std::align_val_t const align = std::align_val_t{alignof(std::max_align_t)}) -> void*
{
    size_t const alignment = std::max(static_cast<size_t>(align), alignof(std::max_align_t));
    void* const given = std::malloc(sizeof(BlockHeader) + bytes + alignment);  // NOLINT(cppcoreguidelines-no-malloc)
    if (given == nullptr) {
        std::abort();
    }
    g_held += g_counting ? bytes : 0;
    return block_in(given, bytes, alignment);
}

void give(void* const block) noexcept
{
    if (block == nullptr) {
        return;
    }
    BlockHeader const header = *(static_cast<BlockHeader*>(block) - 1);
    g_held -= g_counting && g_held >= header.bytes ? header.bytes : 0;
    std::free(header.given);  // NOLINT(cppcoreguidelines-no-malloc)
}

}  // namespace

// Every allocation of the program goes through these, so the count sees all the entity takes.
auto operator new(size_t const n) -> void*
{
    return take(n);
}
auto operator new[](size_t const n) -> void*
{
    return take(n);
}
auto operator new(size_t const n, std::align_val_t const align) -> void*
{
    return take(n, align);
}
auto operator new[](size_t const n, std::align_val_t const align) -> void*
{
    return take(n, align);
}
void operator delete(void* const p) noexcept
{
    give(p);
}
void operator delete[](void* const p) noexcept
{
    give(p);
}
void operator delete(void* const p, size_t) noexcept
{
    give(p);
}
void operator delete[](void* const p, size_t) noexcept
{
    give(p);
}
void operator delete(void* const p, std::align_val_t) noexcept
{
    give(p);
}
void operator delete[](void* const p, std::align_val_t) noexcept
{
    give(p);
}
void operator delete(void* const p, size_t, std::align_val_t) noexcept
{
    give(p);
}
void operator delete[](void* const p, size_t, std::align_val_t) noexcept
{
    give(p);
}

namespace statusbar::avb_entity {

void start_allocation_count()
{
    g_held = 0;
    g_counting = true;
}

auto stop_allocation_count() -> std::optional<size_t>
{
    g_counting = false;
    return g_held;
}

}  // namespace statusbar::avb_entity
