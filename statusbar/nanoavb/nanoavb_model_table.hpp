#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// ModelTable: a table whose room is set once, when its owner is made, from
/// what the entity's model declares. It takes one allocation then, from the
/// memory resource its owner gives, and none after: adding an entry never
/// allocates, and a table with no room left refuses one, as a table of
/// fixed size did. A microcontroller gives a resource over a fixed region,
/// so an entity holds what its model needs and nothing more.
///
/// The entries' iterators are pointers, as an inplace_vector's are, so code
/// written for one keeps working.

#include <cstddef>
#include <memory_resource>
#include <vector>

namespace statusbar::nanoavb {

template <typename T>
class ModelTable
{
  public:
    using value_type = T;
    using iterator = T*;
    using const_iterator = T const*;

    /// No room: every entry is refused.
    ModelTable() = default;

    /// Room for @p capacity entries, taken from @p resource now.
    ModelTable(size_t const capacity, std::pmr::memory_resource* const resource)
        : items_{resource}
        , capacity_{capacity}
    {
        items_.reserve(capacity);
    }

    /// The entry added at the end, or nullptr when there is no room for it.
    [[nodiscard]] auto try_push_back(T const& item) -> T*
    {
        if (items_.size() >= capacity_) {
            return nullptr;
        }
        items_.push_back(item);
        return &items_.back();
    }

    /// Remove the entry at @p position; the ones after it move up.
    auto erase(T const* const position) -> T*
    {
        auto const offset = position - items_.data();
        return items_.data() + (items_.erase(items_.begin() + offset) - items_.begin());
    }

    void clear() noexcept { items_.clear(); }

    [[nodiscard]] auto data() noexcept -> T* { return items_.data(); }
    [[nodiscard]] auto data() const noexcept -> T const* { return items_.data(); }
    [[nodiscard]] auto size() const noexcept -> size_t { return items_.size(); }
    [[nodiscard]] auto capacity() const noexcept -> size_t { return capacity_; }
    [[nodiscard]] auto empty() const noexcept -> bool { return items_.empty(); }
    [[nodiscard]] auto begin() noexcept -> T* { return items_.data(); }
    [[nodiscard]] auto end() noexcept -> T* { return items_.data() + items_.size(); }
    [[nodiscard]] auto begin() const noexcept -> T const* { return items_.data(); }
    [[nodiscard]] auto end() const noexcept -> T const* { return items_.data() + items_.size(); }
    [[nodiscard]] auto operator[](size_t const i) noexcept -> T& { return items_[i]; }
    [[nodiscard]] auto operator[](size_t const i) const noexcept -> T const& { return items_[i]; }

  private:
    std::pmr::vector<T> items_{};
    size_t capacity_{0};
};

}  // namespace statusbar::nanoavb
