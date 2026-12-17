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
#include <iterator>
#include <memory>
#include <memory_resource>
#include <utility>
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

    /// Make the entries a copy of [@p first, @p last). False, with no entry kept, when they do not
    /// fit in the room the table has.
    template <typename Iterator>
    [[nodiscard]] auto assign(Iterator const first, Iterator const last) -> bool
    {
        items_.clear();
        if (static_cast<size_t>(std::distance(first, last)) > capacity_) {
            return false;
        }
        items_.assign(first, last);
        return true;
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

/// ModelSlots: a ModelTable for entries that cannot be moved, one that holds atomics, say. Its
/// room is taken when its owner is made, from the memory resource the owner gives, and each entry
/// is made where it stays: emplace_back() never moves one, and clear() destroys them all.
template <typename T>
class ModelSlots
{
  public:
    using value_type = T;
    using iterator = T*;
    using const_iterator = T const*;

    /// No room.
    ModelSlots() = default;

    /// Room for @p capacity entries, taken from @p resource now.
    ModelSlots(size_t const capacity, std::pmr::memory_resource* const resource)
        : resource_{resource}
        , items_{capacity == 0 ? nullptr : static_cast<T*>(resource->allocate(capacity * sizeof(T), alignof(T)))}
        , capacity_{capacity}
    {}

    ModelSlots(ModelSlots const&) = delete;
    auto operator=(ModelSlots const&) -> ModelSlots& = delete;
    ModelSlots(ModelSlots&&) = delete;
    auto operator=(ModelSlots&&) -> ModelSlots& = delete;

    ~ModelSlots()
    {
        clear();
        if (items_ != nullptr) {
            resource_->deallocate(items_, capacity_ * sizeof(T), alignof(T));
        }
    }

    /// A new entry made in place at the end, from @p args. The caller has seen that there is room
    /// (size() < capacity()); with none, nothing is made and nullptr is the answer.
    template <typename... Args>
    auto emplace_back(Args&&... args) -> T*
    {
        if (size_ >= capacity_) {
            return nullptr;
        }
        T* const made = std::construct_at(items_ + size_, std::forward<Args>(args)...);
        ++size_;
        return made;
    }

    /// Destroy the last entry, which the caller has seen there is. Its room stays.
    void pop_back() noexcept
    {
        --size_;
        std::destroy_at(items_ + size_);
    }

    /// Destroy every entry, the last first. The room stays.
    void clear() noexcept
    {
        while (size_ > 0) {
            --size_;
            std::destroy_at(items_ + size_);
        }
    }

    [[nodiscard]] auto data() noexcept -> T* { return items_; }
    [[nodiscard]] auto data() const noexcept -> T const* { return items_; }
    [[nodiscard]] auto size() const noexcept -> size_t { return size_; }
    [[nodiscard]] auto capacity() const noexcept -> size_t { return capacity_; }
    [[nodiscard]] auto empty() const noexcept -> bool { return size_ == 0; }
    [[nodiscard]] auto begin() noexcept -> T* { return items_; }
    [[nodiscard]] auto end() noexcept -> T* { return items_ + size_; }
    [[nodiscard]] auto begin() const noexcept -> T const* { return items_; }
    [[nodiscard]] auto end() const noexcept -> T const* { return items_ + size_; }
    [[nodiscard]] auto back() noexcept -> T& { return items_[size_ - 1]; }
    [[nodiscard]] auto back() const noexcept -> T const& { return items_[size_ - 1]; }
    [[nodiscard]] auto operator[](size_t const i) noexcept -> T& { return items_[i]; }
    [[nodiscard]] auto operator[](size_t const i) const noexcept -> T const& { return items_[i]; }

  private:
    std::pmr::memory_resource* resource_{nullptr};
    T* items_{nullptr};
    size_t capacity_{0};
    size_t size_{0};
};

/// Deletes what make_model_ptr() made: destroyed, and its room given back to the resource it came from.
template <typename T>
struct ModelDelete
{
    std::pmr::memory_resource* resource{nullptr};

    void operator()(T* const made) const noexcept
    {
        std::destroy_at(made);
        resource->deallocate(made, sizeof(T), alignof(T));
    }
};

/// Gives room taken for an object back to its resource, the object never made.
struct ModelRoomRelease
{
    std::pmr::memory_resource* resource{nullptr};
    size_t size{0};
    size_t alignment{0};

    void operator()(void* const room) const noexcept { resource->deallocate(room, size, alignment); }
};

/// One object whose room came from a memory resource: an entity's part, made when the entity is.
template <typename T>
using ModelPtr = std::unique_ptr<T, ModelDelete<T>>;

/// A @p T made from @p args in room taken from @p resource: one allocation, given back when the
/// pointer lets it go.
template <typename T, typename... Args>
[[nodiscard]] auto make_model_ptr(std::pmr::memory_resource* const resource, Args&&... args) -> ModelPtr<T>
{
    void* const room = resource->allocate(sizeof(T), alignof(T));
    // The room goes back if the constructor throws, as a new-expression's would.
    std::unique_ptr<void, ModelRoomRelease> guard{room, ModelRoomRelease{resource, sizeof(T), alignof(T)}};
    T* const made = std::construct_at(static_cast<T*>(room), std::forward<Args>(args)...);
    (void)guard.release();  // the object owns the room now
    return ModelPtr<T>{made, ModelDelete<T>{resource}};
}

}  // namespace statusbar::nanoavb
