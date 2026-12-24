#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include <cstdint>
#include <optional>

namespace statusbar::udptun {

/// Which of our own packets can be measured when they come back.
///
/// A packet that comes back to us is measured against the wire clock: its
/// round trip is the wire time it arrived at less the wire time it was
/// stamped with. The wire clock can move to another timeline (a new
/// grandmaster, a step). A packet stamped on one timeline and received on
/// another gives a difference that means nothing: it may be years, and it
/// would go into the round trip figures and the loss tracker as if it were
/// real.
///
/// The sender tells each packet's sequence number and the timeline it was
/// stamped on (realtime::BoundedTime::epoch); the receiver asks whether a
/// packet that came back can be measured. It can when it arrived on the
/// timeline we stamp on now and was sent after we moved to it. The packets
/// in flight across a change are few, so the first sequence number of the
/// timeline is forgotten once far more packets than that have followed it:
/// a number compared across the 32-bit wrap would otherwise turn every
/// packet away.
///
/// One thread stamps and asks. Before the first packet is stamped every
/// packet can be measured.
class SelfPacketTimeline
{
  public:
    /// The packets sent since a change of timeline after which no packet
    /// from before it can still be on its way.
    static constexpr uint32_t SETTLED_AFTER = uint32_t{1} << 30;

    /// The sender stamped the packet numbered @p sequence on the timeline
    /// @p epoch.
    /// @param sequence The packet's sequence number
    /// @param epoch The timeline of the wire time it was stamped with
    /// @return True when the timeline is another than the last packet's: what was learned from
    ///         the packets before this one belongs to the old timeline
    constexpr auto stamped(uint32_t const sequence, uint64_t const epoch) noexcept -> bool
    {
        if (epoch_ == epoch) {
            // Unsigned, so the count is right across the wrap.
            if (first_.has_value() && ((sequence - *first_) >= SETTLED_AFTER)) {
                first_.reset();
            }
            return false;
        }
        bool const changed = epoch_.has_value();
        epoch_ = epoch;
        first_ = changed ? std::optional<uint32_t>{sequence} : std::nullopt;
        return changed;
    }

    /// Whether our packet numbered @p sequence can be measured.
    /// @param sequence The sequence number of a packet of ours that came back
    /// @param arrival_epoch The timeline of the wire time it arrived at
    [[nodiscard]] constexpr auto measurable(uint32_t const sequence, uint64_t const arrival_epoch) const noexcept -> bool
    {
        if (!epoch_.has_value()) {
            return true;
        }
        if (arrival_epoch != *epoch_) {
            return false;
        }
        // The distance from the timeline's first packet, as a signed number: behind it is negative.
        return !first_.has_value() || (static_cast<int32_t>(sequence - *first_) >= 0);
    }

  private:
    std::optional<uint64_t> epoch_{};  ///< the timeline of the last packet stamped
    std::optional<uint32_t> first_{};  ///< the first packet stamped on it, while older ones may still arrive
};

}  // namespace statusbar::udptun
