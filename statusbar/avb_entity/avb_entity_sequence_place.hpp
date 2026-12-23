#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Tells AVTPDUs that were lost from a timestamp that is wrong.
///
/// A lost AVTPDU skips a sequence_num, and the next one's timestamp moves on
/// by the time of the ones missing. A timestamp that moves on by anything
/// else is in the wrong place: a stray, or the first of a timeline that
/// moved. Kept for one input's stream, whose sequence_num it follows.
///
/// A sequence_num can be wrong too, so an AVTPDU is also in its place one
/// AVTPDU after the last, or as long after it as the receiver's clock says.
/// One in none of these places is as if it had not come, until
/// TimelineMove::CONFIRMING of them in a row are in place after each other.

#include "statusbar/avb_entity/avb_entity_timeline_move.hpp"
#include "statusbar/realtime/realtime_clock.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>

namespace statusbar::avb_entity {

class SequencePlace
{
  public:
    using Nanoseconds = realtime::Nanoseconds;

    /// One AVTPDU as it was received.
    struct Told
    {
        uint64_t stream_id{0};
        Nanoseconds at{0};        ///< its first timestamp
        Nanoseconds received{0};  ///< the receiver's clock when it came
        uint8_t sequence{0};
    };

    /// Whether @p told, lasting @p span, is in its place in the stream, which then goes on from it.
    /// The first AVTPDU of a stream is. A @p span that is not positive says no place: every AVTPDU
    /// with a time is in place.
    [[nodiscard]] constexpr auto takes(Told const& told, Nanoseconds const span) noexcept -> bool
    {
        if (!TimelineMove::is_time(told.at.count())) {
            return false;
        }
        bool const taken = !follows(told) || is_after(*last_, told, span) || confirms(told, span);
        if (taken) {
            last_ = told;
            stray_.reset();  // and the row begins again with the next
        }
        return taken;
    }

    /// Where @p told's sequence_num says its timestamp is due, whatever the timestamp; nothing
    /// before the first AVTPDU of its stream.
    [[nodiscard]] constexpr auto due(Told const& told, Nanoseconds const span) const noexcept -> std::optional<Nanoseconds>
    {
        if (!follows(told) || (span <= Nanoseconds{0})) {
            return std::nullopt;
        }
        return last_->at + (span * packets_between(*last_, told, span));
    }

  private:
    /// Whether @p told is of the stream followed.
    [[nodiscard]] constexpr auto follows(Told const& told) const noexcept -> bool
    {
        return last_.has_value() && (last_->stream_id == told.stream_id);
    }

    /// What the receiver's clock went on by between @p from and @p to, when that is short enough to
    /// count AVTPDUs by.
    [[nodiscard]] static constexpr auto short_wait(Told const& from, Told const& to) noexcept -> std::optional<Nanoseconds>
    {
        bool const known = TimelineMove::is_time(from.received.count()) && TimelineMove::is_time(to.received.count());
        if (!known || TimelineMove::is_far(from.received.count(), to.received.count())) {
            return std::nullopt;
        }
        return to.received - from.received;
    }

    /// The AVTPDUs from @p from to @p to by their sequence_num, 0 to 255 and more: of the counts that
    /// give the same 8 bits, the one nearest to what the receiver's clock says.
    [[nodiscard]] static constexpr auto packets_between(Told const& from, Told const& to, Nanoseconds const span) noexcept
        -> int64_t
    {
        auto const skipped = static_cast<uint8_t>(to.sequence - from.sequence);
        auto const waited = std::max(short_wait(from, to).value_or(Nanoseconds{0}), Nanoseconds{0});
        int64_t const expected = (waited + (span / 2)) / span;
        int64_t const packets = expected + static_cast<int8_t>(static_cast<uint8_t>(skipped - static_cast<uint8_t>(expected)));
        return (packets >= 0) ? packets : int64_t{skipped};
    }

    /// Whether two times are within half of @p span.
    [[nodiscard]] static constexpr auto is_near(Nanoseconds const a, Nanoseconds const b, Nanoseconds const span) noexcept -> bool
    {
        return TimelineMove::distance(a.count(), b.count()) <= static_cast<uint64_t>((span / 2).count());
    }

    /// Whether the timestamps of @p from and @p to are as far apart as the receiver's clock says: within
    /// half an AVTPDU, or as a gap is told after a silence too long for that.
    [[nodiscard]] static constexpr auto agrees_with_clock(Told const& from, Told const& to, Nanoseconds const span) noexcept -> bool
    {
        auto const waited = short_wait(from, to);
        if (!waited.has_value()) {
            return TimelineMove::is_gap(from.at.count(), to.at.count(), from.received.count(), to.received.count());
        }
        return is_near(to.at - from.at, *waited, span);
    }

    /// Whether @p to is in its place after @p from: by its sequence_num, as the next, or by the clock.
    [[nodiscard]] static constexpr auto is_after(Told const& from, Told const& to, Nanoseconds const span) noexcept -> bool
    {
        if (span <= Nanoseconds{0}) {
            return true;
        }
        Nanoseconds const moved = to.at - from.at;
        bool const by_sequence = is_near(moved, span * packets_between(from, to, span), span);
        return by_sequence || is_near(moved, span, span) || agrees_with_clock(from, to, span);
    }

    /// Whether @p told, out of place after the last one taken, completes a row of such.
    [[nodiscard]] constexpr auto confirms(Told const& told, Nanoseconds const span) noexcept -> bool
    {
        bool const goes_on = stray_.has_value() && (told.at > stray_->at) && is_after(*stray_, told, span);
        in_a_row_ = goes_on ? (in_a_row_ + 1) : 1;
        stray_ = told;
        return in_a_row_ >= TimelineMove::CONFIRMING;
    }

    std::optional<Told> last_{};   ///< the last AVTPDU in its place
    std::optional<Told> stray_{};  ///< the last one that was not, since then
    uint32_t in_a_row_{0};
};

}  // namespace statusbar::avb_entity
