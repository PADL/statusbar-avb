#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// MemoryMap: what an entity holds, part by part, as its parts say it themselves.
///
/// Each component that holds room reports it with a small map_memory() of its own, next to its
/// members: the members worth naming, each with the bytes it takes inside the component, and each
/// block it holds on the heap. A part says what decides its size:
///
/// - fixed: the same for any model (a member's sizeof);
/// - model: sized from the entity model when the entity is made (a table of the model's controls);
/// - build: sized by a build option or a constant of the code (STATUSBAR_MAX_ENTITY_STREAMS);
/// - platform: what the platform's back end decides (a stream port's buffers).
///
/// Parts are named by path: the owner's path, a slash, the part's name. A member's bytes are inside
/// its owner's; what an owner holds besides the members it names is its "other members and padding".
/// A block's bytes are its own. The map's total is the sum of its blocks: the entity object, when it
/// is on the heap, is the first.

#include <cstddef>
#include <cstdint>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace statusbar::nanoavb {

enum class MemoryKind : uint8_t
{
    fixed,
    model,
    build,
    platform,
};

[[nodiscard]] constexpr auto memory_kind_name(MemoryKind const kind) noexcept -> std::string_view
{
    switch (kind) {
        case MemoryKind::fixed:
            return "FIXED";
        case MemoryKind::model:
            return "MODEL";
        case MemoryKind::build:
            return "BUILD";
        case MemoryKind::platform:
            return "PLATFORM";
    }
    return "?";
}

/// One part of what an entity holds.
struct MemoryPart
{
    std::string path;  ///< its owner's path, a slash, its name; a top block's is its name
    size_t bytes{0};
    MemoryKind kind{MemoryKind::fixed};
    bool heap{false};  ///< a block of its own on the heap, else inside its owner's bytes
    std::string from;  ///< what decides its size, in words
};

class MemoryMap
{
  public:
    /// The part @p name of the object at @p owner, @p bytes of the owner's own: a member. Its path,
    /// for the parts it holds in turn.
    auto member(
        std::string_view const owner,
        std::string_view const name,
        size_t const bytes,
        MemoryKind const kind,
        std::string_view const from = {}) -> std::string
    {
        return add(owner, name, bytes, kind, false, from);
    }

    /// A block on the heap the object at @p owner holds, @p bytes of its own. Its path.
    auto block(
        std::string_view const owner,
        std::string_view const name,
        size_t const bytes,
        MemoryKind const kind,
        std::string_view const from = {}) -> std::string
    {
        return add(owner, name, bytes, kind, true, from);
    }

    /// A table whose room was taken from a resource (ModelTable, ModelSlots, a reserved pmr vector):
    /// a block of its capacity's bytes, said as "N x S B" and then @p from.
    template <typename Table>
    auto table(
        std::string_view const owner,
        std::string_view const name,
        Table const& t,
        MemoryKind const kind,
        std::string_view const from = {}) -> std::string
    {
        auto const each = sizeof(typename Table::value_type);
        auto const said =
            std::to_string(t.capacity()) + " x " + std::to_string(each) + " B" + (from.empty() ? "" : ": ") + std::string{from};
        return block(owner, name, t.capacity() * each, kind, said);
    }

    [[nodiscard]] auto parts() const noexcept -> std::span<MemoryPart const> { return parts_; }

    /// The bytes the map holds: the sum of its blocks.
    [[nodiscard]] auto total() const noexcept -> size_t
    {
        size_t sum = 0;
        for (auto const& part : parts_) {
            sum += part.heap ? part.bytes : 0;
        }
        return sum;
    }

    /// The bytes of @p part not inside a member it names: what is its own alone.
    [[nodiscard]] auto own_bytes(MemoryPart const& part) const noexcept -> size_t
    {
        size_t inside = 0;
        for (auto const& other : parts_) {
            inside += !other.heap && is_child(part.path, other.path) ? other.bytes : 0;
        }
        return part.bytes > inside ? part.bytes - inside : 0;
    }

    /// Whether @p path is a direct part of @p owner.
    [[nodiscard]] static auto is_child(std::string_view const owner, std::string_view const path) noexcept -> bool
    {
        return path.size() > owner.size() + 1 && path.starts_with(owner) && path[owner.size()] == '/' &&
            path.find('/', owner.size() + 1) == std::string_view::npos;
    }

  private:
    auto add(
        std::string_view const owner,
        std::string_view const name,
        size_t const bytes,
        MemoryKind const kind,
        bool const heap,
        std::string_view const from) -> std::string
    {
        std::string path = owner.empty() ? std::string{name} : std::string{owner} + "/" + std::string{name};
        parts_.push_back(MemoryPart{.path = path, .bytes = bytes, .kind = kind, .heap = heap, .from = std::string{from}});
        return path;
    }

    std::vector<MemoryPart> parts_;
};

}  // namespace statusbar::nanoavb
