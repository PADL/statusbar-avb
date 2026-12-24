#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_save_pacer.hpp
/// @brief When to save state that may change many times a second.
///
/// A control under a moving slider is set many times a second, and each save
/// of the entity's state writes a file. The pacer holds the saves to one a
/// period: a change is saved at the first look when nothing was saved within
/// the period before it, and otherwise at the first look after the period
/// since the last save is over. So the first change of a run is on disk at
/// once, the last change is always saved, and the file is written no more
/// than once a period however fast the changes come.
///
/// It is told the time, and reads no clock.

#include "statusbar/realtime/realtime_clock.hpp"

#include <cstdint>
#include <optional>
#include <utility>

namespace statusbar::avb_entity {

class SavePacer
{
  public:
    /// At most one save in each @p period.
    explicit constexpr SavePacer(realtime::Nanoseconds const period) noexcept
        : period_ns_{period.count()}
    {}

    /// SavePacer for a period held as a count of nanoseconds.
    explicit constexpr SavePacer(int64_t const period_ns) noexcept
        : SavePacer{realtime::Nanoseconds{period_ns}}
    {}

    /// Something that is to be saved has changed.
    constexpr void note_change() noexcept { waiting_ = true; }

    /// Whether a change waits to be saved.
    [[nodiscard]] constexpr auto waiting() const noexcept -> bool { return waiting_; }

    /// Whether to save at @p now_ns: a change waits, and no save was made within the period before now.
    /// A yes is the save: the caller saves, and the period runs from @p now_ns.
    [[nodiscard]] constexpr auto take_due(int64_t const now_ns) noexcept -> bool
    {
        bool const due = waiting_ && (!saved_at_ns_.has_value() || now_ns - *saved_at_ns_ >= period_ns_);
        if (due) {
            waiting_ = false;
            saved_at_ns_ = now_ns;
        }
        return due;
    }

    /// Whether a change waits, whatever the time: for the last save before a stop, which is not held
    /// back. A yes is the save.
    [[nodiscard]] constexpr auto take_waiting() noexcept -> bool { return std::exchange(waiting_, false); }

    /// Nothing waits and nothing was saved: as made.
    constexpr void reset() noexcept
    {
        waiting_ = false;
        saved_at_ns_.reset();
    }

  private:
    int64_t period_ns_;
    bool waiting_{false};
    std::optional<int64_t> saved_at_ns_{};
};

}  // namespace statusbar::avb_entity
