#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file
/// What was received, waiting for its presentation time, when that time may step.

#include "statusbar/itc/itc_message_pipe.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace statusbar::avb_entity {

/// A queue from the receiving thread to the media thread, each entry due at a gPTP time. An entry
/// waits behind those queued before it. gPTP time steps back when another grandmaster takes over
/// whose time is behind: what was queued before the step would then be due far ahead, and hold up
/// all that follows. Such entries are dropped and counted.
template <typename T, size_t Count>
class PresentationQueue
{
  public:
    /// The furthest ahead that an entry can be due: far longer than a presentation time leads by.
    /// After a shorter step back the queue goes on by itself once this much time has passed.
    static constexpr uint64_t LONGEST_LEAD_NS = 100'000'000;

    /// @p entry, due at gPTP time @p due_ns: false with no room for it. Receiving thread.
    [[nodiscard]] auto try_publish(uint64_t const due_ns, T const& entry) noexcept -> bool
    {
        return pipe_.try_publish(due_ns, entry);
    }

    /// The oldest entry if it is due by @p now_ns. Media thread.
    [[nodiscard]] auto try_consume_due(uint64_t const now_ns) noexcept -> std::optional<T>
    {
        while (is_too_far_ahead(pipe_.peek_activation_time(), now_ns)) {
            (void)pipe_.try_consume();  // the entry just looked at
            dropped_.fetch_add(1, std::memory_order_relaxed);
        }
        return pipe_.try_consume_due(now_ns);
    }

    /// Entries dropped because gPTP time stepped back. Any thread.
    [[nodiscard]] auto dropped() const noexcept -> uint64_t { return dropped_.load(std::memory_order_relaxed); }

  private:
    [[nodiscard]] static constexpr auto is_too_far_ahead(std::optional<uint64_t> const due_ns, uint64_t const now_ns) noexcept
        -> bool
    {
        return due_ns.has_value() && (*due_ns > now_ns) && ((*due_ns - now_ns) > LONGEST_LEAD_NS);
    }

    itc::MessagePipe<T, Count, itc::Policy::Timestamped> pipe_{};
    std::atomic<uint64_t> dropped_{0};
};

}  // namespace statusbar::avb_entity
