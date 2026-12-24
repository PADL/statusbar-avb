// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// clang-format off
// Include order differs between clang-19 and clang-22 here — wrap-off
// pins it so both versions produce the same layout.
#include "statusbar/udptun/udptun_redundant_rx.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/status/statusbar_assert.hpp"
// clang-format on

#include <algorithm>
#include <limits>

namespace statusbar::udptun {

RedundantRxTracker::RedundantRxTracker(int64_t slot_width_ns) noexcept
    : map_{slot_width_ns}
    , slot_width_ns_{slot_width_ns}
{
    STATUSBAR_ASSERT(slot_width_ns_ > 0 && "RedundantRxTracker: slot_width_ns must be > 0");
}

void RedundantRxTracker::make_room_for(int64_t pt_ns) noexcept
{
    int64_t const slot = slot_of(pt_ns);
    if (!cursor_initialized_) {
        cursor_slot_ = slot;
        cursor_initialized_ = true;
        return;
    }
    // A slot `capacity` or more ahead of the cursor shares its place in the
    // ring with one not yet retired. Retire those first: what they hold is
    // counted, and every slot left to retire stays within `capacity` of the
    // cursor, which is what bounds retire_up_to().
    int64_t const reach = static_cast<int64_t>(capacity) - 1;
    if ((slot >= reach) && ((slot - reach) > cursor_slot_)) {
        retire_up_to(slot - reach);
    }
}

void RedundantRxTracker::on_primary(int64_t pt_ns) noexcept
{
    make_room_for(pt_ns);
    Coverage c = map_.load(pt_ns).value_or(Coverage{});
    if (c.primary_received) {
        return;  // duplicate primary on the same PT
    }
    c.primary_received = true;
    map_.store(pt_ns, c);
    ++primary_received_;
}

auto RedundantRxTracker::on_redundant(int64_t pt_ns) noexcept -> bool
{
    make_room_for(pt_ns);
    Coverage const c = map_.load(pt_ns).value_or(Coverage{});
    if (c.redundant_received) {
        return false;  // duplicate redundant
    }
    map_.store(pt_ns, Coverage{.primary_received = c.primary_received, .redundant_received = true});
    ++redundant_received_;
    return !c.primary_received;  // the first arrival of any kind for this PT: a rescue
}

void RedundantRxTracker::retire_slot(int64_t slot) noexcept
{
    int64_t const pt_ns = slot * slot_width_ns_;
    auto cov = map_.load(pt_ns);
    if (!cov.has_value()) {
        ++true_loss_;
        return;
    }
    if (!cov->primary_received && cov->redundant_received) {
        ++recovered_;
    }
    // Primary-received slots (with or without redundant) were already
    // counted at receive time; just clear the slot here.
    map_.clear(pt_ns);
}

void RedundantRxTracker::retire_up_to(int64_t end_slot) noexcept
{
    if (end_slot <= cursor_slot_) {
        return;
    }
    // Slots are counted from time zero, so neither number is negative.
    uint64_t const slots = static_cast<uint64_t>(end_slot - cursor_slot_);
    uint64_t const held = std::min<uint64_t>(slots, capacity);
    for (uint64_t i = 0; i < held; ++i) {
        retire_slot(cursor_slot_ + static_cast<int64_t>(i));
    }
    // Nothing is held `capacity` or more past the cursor (make_room_for), so
    // the rest are empty: each is a packet that never came.
    true_loss_ += slots - held;
    cursor_slot_ = end_slot;
}

void RedundantRxTracker::scan(int64_t latest_pt_ns, int64_t grace_ns) noexcept
{
    auto const cutoff = realtime::checked_subtract(realtime::Nanoseconds{latest_pt_ns}, realtime::Nanoseconds{grace_ns});
    if (!cursor_initialized_ || !cutoff.has_value()) {
        return;
    }
    // A slot is retired once all of it lies at or before the cutoff: the slot
    // the cutoff falls in is the first one kept. A cutoff before time zero
    // falls in no slot after the cursor, and nothing is retired.
    retire_up_to(slot_of(cutoff->count()));
}

void RedundantRxTracker::flush_all(int64_t end_pt_ns) noexcept
{
    if (!cursor_initialized_ || (end_pt_ns < 0)) {
        return;
    }
    // Up to and including the slot that owns end_pt_ns.
    int64_t const last = slot_of(end_pt_ns);
    retire_up_to((last < std::numeric_limits<int64_t>::max()) ? (last + 1) : last);
}

void RedundantRxTracker::restart() noexcept
{
    map_.reset();
    cursor_slot_ = 0;
    cursor_initialized_ = false;
}

}  // namespace statusbar::udptun
