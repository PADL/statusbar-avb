#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/container/container_presentation_slot_map.hpp"
#include "statusbar/udptun/udptun_wire_time.hpp"

#include <cstddef>
#include <cstdint>

namespace statusbar::udptun {

/// Per-(sender pair) coverage tracker for redundant streams, keyed by
/// presentation time (PT). The sender stamps each packet with
/// `PT = acquisition_wall + worst_case_latency`. The receiver uses PT as
/// the slot key in a fixed-capacity time-quantized ring; primary and
/// redundant copies of the same logical packet share the same PT and
/// therefore the same slot.
///
/// Use:
///   on_primary(pt_ns)             when a primary packet arrives
///   on_redundant(pt_ns)           when a redundant packet arrives
///   scan(latest_pt_ns, grace_ns)  periodically to retire slots whose PT
///                                 lies more than `grace_ns` behind the
///                                 latest observed PT
///
/// Reordering is implicit — out-of-order primaries land in the slot
/// indexed by their PT regardless of arrival order, so a late primary
/// flips the slot from "redundant only" to "primary received" without
/// any seq-gap bookkeeping.
///
/// Storage is `container::PresentationSlotMap<Coverage, capacity>`
/// (Capacity × (8 + 1) bytes ≈ 72 KB). Caller-supplied `slot_width_ns`
/// (= sender's tx_interval_ns) maps PTs to slot indices.
///
/// The slots not yet retired always lie within `capacity` slots of the
/// retirement cursor. An arrival further ahead than that first retires
/// the slots it would overwrite, so their outcomes are counted and not
/// lost. Retiring any number of slots looks at `capacity` of them at
/// most: the ones beyond hold nothing and are counted as lost in one
/// step, so a presentation time far ahead of the cursor costs the same
/// as one a little ahead.
///
/// The presentation times belong to one timeline. When the clock they
/// are stamped from moves to another, restart() forgets the slots and
/// the cursor and keeps the counts.
class RedundantRxTracker
{
  public:
    /// Slot map capacity. At slot_width = tx_interval = 1 ms this
    /// covers 8.192 s of recent PT history; at 100 ms intervals it
    /// covers 819 s.
    static constexpr size_t capacity = 8192;

    /// @param slot_width_ns The sender's tx_interval_ns. Each PT-cycle
    ///        maps to one slot; the retirement cursor steps by this
    ///        amount.
    explicit RedundantRxTracker(int64_t slot_width_ns) noexcept;

    /// @param slot_width The sender's transmit interval: one presentation
    ///        time in each, and one slot for it
    explicit RedundantRxTracker(realtime::Nanoseconds const slot_width) noexcept
        : RedundantRxTracker{slot_width.count()}
    {}

    /// A primary packet stamped @p pt arrived (see on_primary(int64_t)).
    void on_primary(WireTime const pt) noexcept { on_primary(WireTimeline::to_ns(pt)); }

    /// A redundant packet stamped @p pt arrived.
    /// @return True when it is the first arrival of any kind for that time: it rescued a primary
    [[nodiscard]] auto on_redundant(WireTime const pt) noexcept -> bool { return on_redundant(WireTimeline::to_ns(pt)); }

    /// Retire every slot that lies at least @p grace behind @p latest_pt
    /// (see scan(int64_t, int64_t)). A presentation time and a length of
    /// time: the two cannot be passed in each other's place.
    void scan(WireTime const latest_pt, realtime::Nanoseconds const grace) noexcept
    {
        scan(WireTimeline::to_ns(latest_pt), grace.count());
    }

    /// Retire every slot up to and including the one that owns @p end_pt.
    void flush_all(WireTime const end_pt) noexcept { flush_all(WireTimeline::to_ns(end_pt)); }

    /// Record a primary arrival at presentation time `pt_ns`.
    /// Increments `primary_received()`. Idempotent within a slot —
    /// a duplicate primary on the same PT is dropped silently.
    void on_primary(int64_t pt_ns) noexcept;

    /// Record a redundant arrival at presentation time `pt_ns`.
    /// Returns true iff this is the first arrival of any kind for that
    /// PT — i.e. the redundant rescued a primary loss and the caller
    /// should feed the latency (lateness) sample into the latency
    /// stats. Returns false for "primary already won" (late duplicate)
    /// and "duplicate redundant".
    [[nodiscard]] auto on_redundant(int64_t pt_ns) noexcept -> bool;

    /// Walk the retirement cursor forward, finalizing every slot whose
    /// PT is at least `slot_width_ns_` past `(latest_pt_ns - grace_ns)`.
    /// Each retired slot tallies into one of: primary-only (already
    /// counted at receive — no extra count here), redundant-only
    /// (++recovered_), or empty (++true_loss_). The work is bounded by
    /// `capacity` however far the cursor moves.
    void scan(int64_t latest_pt_ns, int64_t grace_ns) noexcept;

    /// Final flush. Walks the retirement cursor through every PT up to
    /// and including `end_pt_ns` (the sender's last stamped PT). Any
    /// expected slot left empty at end-of-run is counted as true loss.
    /// Bounded as scan() is.
    void flush_all(int64_t end_pt_ns) noexcept;

    /// The presentation times that come next are on another timeline.
    /// The slots held and the cursor are forgotten: what was not yet
    /// retired is not counted, and the next arrival starts the cursor
    /// afresh. The counts stay.
    void restart() noexcept;

    [[nodiscard]] auto primary_received() const noexcept -> uint64_t { return primary_received_; }
    [[nodiscard]] auto redundant_received() const noexcept -> uint64_t { return redundant_received_; }
    [[nodiscard]] auto recovered() const noexcept -> uint64_t { return recovered_; }
    [[nodiscard]] auto true_loss() const noexcept -> uint64_t { return true_loss_; }
    [[nodiscard]] auto pending_count() const noexcept -> size_t { return map_.live_count(); }

  private:
    struct Coverage
    {
        bool primary_received{false};
        bool redundant_received{false};
    };

    /// The number of the slot that owns @p pt_ns, counted from time zero.
    [[nodiscard]] auto slot_of(int64_t pt_ns) const noexcept -> int64_t { return pt_ns / slot_width_ns_; }

    void retire_slot(int64_t slot) noexcept;
    void retire_up_to(int64_t end_slot) noexcept;
    void make_room_for(int64_t pt_ns) noexcept;

    container::PresentationSlotMap<Coverage, capacity> map_;
    int64_t slot_width_ns_;
    int64_t cursor_slot_{0};  ///< number of the next slot to retire
    bool cursor_initialized_{false};
    uint64_t primary_received_{0};
    uint64_t redundant_received_{0};
    uint64_t recovered_{0};
    uint64_t true_loss_{0};
};

}  // namespace statusbar::udptun
