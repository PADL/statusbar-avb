#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_held_frames.hpp
/// @brief The frames of one AVB interface that wait for their departure.

#include "statusbar/itc/itc_message_pipe.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

namespace statusbar::avb_entity {

/// Frames in departure order between the media thread, which holds them, and the kicking thread,
/// which sends each at its departure. When the media thread is behind it sends what waits itself,
/// so one of the two has the turn to send at a time. A turn begins with the first frame taken and
/// lasts until a call finds no more: a frame taken is thus known to be sent, and not still on its
/// way, once the turn is over.
template <typename FrameT, size_t Count>
class HeldFrames
{
  public:
    /// @p now_ns as the media thread gives it to try_consume_due(), so that the turn is its own: in
    /// the top bit, which no time of a clock has set.
    [[nodiscard]] static constexpr auto by_media_thread(uint64_t const now_ns) noexcept -> uint64_t { return now_ns | MEDIA_BIT; }
    /// The same for every frame, whatever its departure.
    static constexpr uint64_t BY_MEDIA_THREAD = std::numeric_limits<uint64_t>::max();

    /// Media thread.
    [[nodiscard]] auto can_publish() const noexcept -> bool { return frames_.can_publish(); }
    /// Media thread, after can_publish().
    void publish(uint64_t const departure_ns, FrameT const& frame) noexcept { frames_.publish(departure_ns, frame); }

    /// The next frame whose departure is at or before @p now_ns, to be sent before the next call.
    /// Whoever calls goes on until it gets none, which ends its turn. None as well while the other
    /// thread has the turn.
    [[nodiscard]] auto try_consume_due(uint64_t const now_ns) noexcept -> std::optional<FrameT>
    {
        if (!take_turn((now_ns & MEDIA_BIT) != 0 ? Turn::media : Turn::kicker)) {
            return std::nullopt;
        }
        auto frame = frames_.try_consume_due(now_ns & ~MEDIA_BIT);
        if (!frame) {
            turn_.store(Turn::none, std::memory_order_release);
        }
        return frame;
    }

    /// Whether every frame held so far has been sent. Media thread. The order matters: a frame the
    /// kicking thread took is missing from the queue only after its turn began.
    [[nodiscard]] auto all_sent() const noexcept -> bool
    {
        return frames_.empty() && (turn_.load(std::memory_order_acquire) == Turn::none);
    }

  private:
    static constexpr uint64_t MEDIA_BIT = uint64_t{1} << 63U;

    enum class Turn : uint8_t
    {
        none,
        media,
        kicker,
    };

    /// Whether the turn is @p mine, begun now or by an earlier call.
    [[nodiscard]] auto take_turn(Turn const mine) noexcept -> bool
    {
        Turn expected = Turn::none;
        return turn_.compare_exchange_strong(expected, mine, std::memory_order_acq_rel, std::memory_order_acquire) ||
            (expected == mine);
    }

    itc::MessagePipe<FrameT, Count, itc::Policy::Timestamped> frames_{};
    std::atomic<Turn> turn_{Turn::none};
};

}  // namespace statusbar::avb_entity
