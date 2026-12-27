#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The dynamic audio mappings of an entity's stream ports (IEEE 1722.1-2021 Clauses 7.4.44-7.4.46):
/// a store kept sorted by port, then cluster order, so that each port's mappings are one
/// contiguous span. An entity with dynamic ports owns one and hands it to AemCommandHandler, which
/// validates what goes in; the store only orders it.
///
/// Its room is set once, when it is made, from what the model allows
/// (AemCommandHandler::dynamic_mapping_room()), and taken then from the memory resource its owner
/// gives: a change of mappings never allocates, and one that does not fit is refused.

#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/nanoavb/nanoavb_model_table.hpp"

#include <algorithm>
#include <compare>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <span>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

namespace statusbar::nanoavb {

/// One audio mapping (the AemAudioMapping wire entry, host order): channel @p stream_channel of
/// stream @p stream_index to channel @p cluster_channel of the port's cluster at @p cluster_offset
/// (from its base_cluster).
struct DynamicAudioMapping
{
    uint16_t stream_index{0};
    uint16_t stream_channel{0};
    uint16_t cluster_offset{0};
    uint16_t cluster_channel{0};

    auto operator<=>(DynamicAudioMapping const&) const noexcept = default;
};

/// Cluster order: (cluster_offset, cluster_channel), then (stream_index, stream_channel).
[[nodiscard]] constexpr auto cluster_order(DynamicAudioMapping const& a, DynamicAudioMapping const& b) noexcept -> bool
{
    auto const key = [](DynamicAudioMapping const& m) {
        return std::tuple{m.cluster_offset, m.cluster_channel, m.stream_index, m.stream_channel};
    };
    return key(a) < key(b);
}

/// The room a store needs: @p total mappings over every port, and @p port for the largest set one
/// port may hold.
struct DynamicAudioMapRoom
{
    size_t total{0};
    size_t port{0};

    auto operator<=>(DynamicAudioMapRoom const&) const noexcept = default;
};

/// The most mappings a store makes room for when its owner names no other number.
///
/// The room an entity asks for is a sum over its model: the channels of every cluster of every port
/// with dynamic mappings. The model is a file, so the sum is held to a number before room is taken
/// for it: a model with one damaged channel count does not take the entity's memory. The number is for
/// one entity, and is 64 streams of 64 channels; an entity that maps more names its own to make_room().
inline constexpr size_t MAX_DYNAMIC_AUDIO_MAPPINGS = 4'096;

/// @p room held to @p max_total mappings over every port. One port's set is no larger than the whole.
[[nodiscard]] constexpr auto room_within(DynamicAudioMapRoom const room, size_t const max_total) noexcept -> DynamicAudioMapRoom
{
    size_t const total = std::min(room.total, max_total);
    return DynamicAudioMapRoom{.total = total, .port = std::min(room.port, total)};
}

class DynamicAudioMaps
{
  public:
    /// A port's mappings as a value, for a caller that builds a new set beside the store.
    using Mappings = ModelTable<DynamicAudioMapping>;

    /// No room: every port's mappings are refused.
    DynamicAudioMaps() = default;

    /// No room yet; make_room() takes it from @p resource.
    explicit DynamicAudioMaps(std::pmr::memory_resource* const resource)
        : resource_{resource}
        , keys_{resource}
        , mappings_{resource}
        , next_{0, resource}
    {}

    /// Room for @p room, taken now from @p resource; none is taken after.
    explicit DynamicAudioMaps(
        DynamicAudioMapRoom const room, std::pmr::memory_resource* const resource = std::pmr::get_default_resource())
        : DynamicAudioMaps{resource}
    {
        make_room(room);
    }

    DynamicAudioMaps(DynamicAudioMaps const&) = delete;
    auto operator=(DynamicAudioMaps const&) -> DynamicAudioMaps& = delete;
    DynamicAudioMaps(DynamicAudioMaps&&) = delete;
    auto operator=(DynamicAudioMaps&&) -> DynamicAudioMaps& = delete;
    ~DynamicAudioMaps() = default;

    /// Take room for @p room now, from the resource the store was made with: once, by an owner that
    /// learns the room after the store is made (an entity, from its model). It holds no mapping then.
    /// Room is taken for no more than MAX_DYNAMIC_AUDIO_MAPPINGS mappings; room() says what was taken.
    void make_room(DynamicAudioMapRoom const room) { make_room(room, MAX_DYNAMIC_AUDIO_MAPPINGS); }

    /// As above, for no more than @p max_total mappings: an owner with a larger or a smaller model
    /// than the default allows names its own number. A set past the room taken is refused as any
    /// set past a store's room is.
    void make_room(DynamicAudioMapRoom const room, size_t const max_total)
    {
        room_ = room_within(room, max_total);
        keys_.reserve(room_.total);
        mappings_.reserve(room_.total);
        next_ = Mappings{room_.port, resource_};
    }

    /// The room the store was made with.
    [[nodiscard]] auto room() const noexcept -> DynamicAudioMapRoom { return room_; }

    /// Port (@p port_type, @p port_index)'s mappings in cluster order: a view into the store,
    /// valid until the store next changes.
    [[nodiscard]] auto port(uint16_t const port_type, uint16_t const port_index) const noexcept
        -> std::span<DynamicAudioMapping const>
    {
        auto const [first, last] = bounds(key_for(port_type, port_index));
        return std::span<DynamicAudioMapping const>{mappings_}.subspan(first, last - first);
    }

    /// Make @p mappings the port's, sorted into cluster order with duplicates dropped. False, with
    /// nothing changed, when they (duplicates counted) do not fit beside the other ports'.
    /// @p mappings must not be a view of this store.
    [[nodiscard]] auto replace(
        uint16_t const port_type, uint16_t const port_index, std::span<DynamicAudioMapping const> const mappings) -> bool
    {
        if (!fits(port_type, port_index, mappings.size())) {
            return false;
        }
        auto const key = key_for(port_type, port_index);
        auto const first = erase_port(key);
        insert_port(key, first, mappings);
        return true;
    }

    /// Whether @p count mappings fit as the port's in place of those it has: within the room of one
    /// port, and of all of them together.
    [[nodiscard]] auto fits(uint16_t const port_type, uint16_t const port_index, size_t const count) const noexcept -> bool
    {
        return (count <= room_.port) && ((size() - port(port_type, port_index).size() + count) <= room_.total);
    }

    /// @p fn(port_type, port_index, mapping) for every mapping, by port, each port's in cluster order.
    template <typename Fn>
    // NOLINTNEXTLINE(cppcoreguidelines-missing-std-forward) fn is called, not forwarded
    void for_each(Fn&& fn) const
    {
        for (size_t i = 0; i < mappings_.size(); ++i) {
            fn(static_cast<uint16_t>(keys_[i] >> 16U), static_cast<uint16_t>(keys_[i] & 0xFFFFU), mappings_[i]);
        }
    }

    [[nodiscard]] auto size() const noexcept -> size_t { return mappings_.size(); }

    /// Room for the set a change of one port builds before replace() keeps it, so whoever changes
    /// the store needs none of its own; it holds nothing between changes.
    [[nodiscard]] auto next() noexcept -> Mappings& { return next_; }

    /// Its blocks, taken when its room was (MemoryMap).
    void map_memory(MemoryMap& map, std::string_view const at) const
    {
        map.table(at, "mappings", mappings_, MemoryKind::model, "what the ports with dynamic mappings hold");
        map.table(at, "port keys", keys_, MemoryKind::model, "one for each mapping");
        map.table(at, "next set", next_, MemoryKind::model, "the largest port's mappings");
    }

    /// Forget every port's mappings.
    void clear() noexcept
    {
        keys_.clear();
        mappings_.clear();
    }

  private:
    [[nodiscard]] static constexpr auto key_for(uint16_t const port_type, uint16_t const port_index) noexcept -> uint32_t
    {
        return (uint32_t{port_type} << 16U) | port_index;
    }

    /// The positions [first, last) of the mappings of the port @p key names.
    [[nodiscard]] auto bounds(uint32_t const key) const noexcept -> std::pair<size_t, size_t>
    {
        auto const range = std::ranges::equal_range(keys_, key);
        return {static_cast<size_t>(range.begin() - keys_.begin()), static_cast<size_t>(range.end() - keys_.begin())};
    }

    /// Erase the port's mappings; where they began, and where its new ones go.
    auto erase_port(uint32_t const key) -> size_t
    {
        auto const [first, last] = bounds(key);
        keys_.erase(keys_.begin() + static_cast<std::ptrdiff_t>(first), keys_.begin() + static_cast<std::ptrdiff_t>(last));
        mappings_.erase(
            mappings_.begin() + static_cast<std::ptrdiff_t>(first), mappings_.begin() + static_cast<std::ptrdiff_t>(last));
        return first;
    }

    /// Insert @p mappings at @p first as the port's, then sort them and drop duplicates. They fit
    /// (fits()), so the room taken when the store was made holds them.
    void insert_port(uint32_t const key, size_t const first, std::span<DynamicAudioMapping const> const mappings)
    {
        auto const at = mappings_.insert(mappings_.begin() + static_cast<std::ptrdiff_t>(first), mappings.begin(), mappings.end());
        size_t const kept = sort_unique(at, at + static_cast<std::ptrdiff_t>(mappings.size()));
        keys_.insert(keys_.begin() + static_cast<std::ptrdiff_t>(first), kept, key);
    }

    /// Sort [@p at, @p end) of the store into cluster order and erase its duplicates: how many are kept.
    auto sort_unique(
        std::pmr::vector<DynamicAudioMapping>::iterator const at, std::pmr::vector<DynamicAudioMapping>::iterator const end)
        -> size_t
    {
        std::ranges::sort(at, end, cluster_order);
        auto const duplicates = std::ranges::unique(at, end);
        auto const kept = static_cast<size_t>(duplicates.begin() - at);
        mappings_.erase(duplicates.begin(), duplicates.end());
        return kept;
    }

    std::pmr::memory_resource* resource_{std::pmr::get_default_resource()};
    DynamicAudioMapRoom room_{};
    // Each mapping's port (port_type << 16 | port_index), parallel to mappings_; both sorted by it.
    std::pmr::vector<uint32_t> keys_{};
    std::pmr::vector<DynamicAudioMapping> mappings_{};
    Mappings next_{};
};

}  // namespace statusbar::nanoavb
