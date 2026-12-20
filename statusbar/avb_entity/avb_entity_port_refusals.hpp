#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_port_refusals.hpp
/// @brief What a stream port refused on the real-time data path, counted.
///
/// A talker takes a slot of its port for each AVTPDU and commits it, flushes
/// the port and ends the port's cycle; a listener ends the cycle of the port
/// it drained. Each of
/// those can be refused by a backend: a send the kernel will not take, a
/// ring that does not refill, a port closed under the stream. The threads
/// that make the calls are real-time ones, so nothing is logged there and
/// the stream does nothing else about a refusal: it is counted, with one
/// relaxed atomic add, and the count is shown by whoever prints the
/// entity's status (log_port_refusals).
///
/// A frame a port would not take is also counted by its cause where the
/// port names one of two: the send would block, or there was no buffer
/// space. On a raw socket these are sendto()'s EAGAIN and ENOBUFS. The
/// first says the socket's own send buffer is full of frames the interface
/// has not sent yet, so the queue they went to drains slower than the
/// stream fills it. The second says the queue below refused the frame.

#include "statusbar/logging/logging.hpp"
#include "statusbar/net/net_error.hpp"
#include "statusbar/status/status.hpp"

#include <atomic>
#include <cstdint>

namespace statusbar::avb_entity {

/// The refusals of an entity's stream ports since it was made, by the call refused.
struct PortRefusals
{
    /// AVTPDUs a port had no slot for (tx_start): frames that were not built and did not leave.
    uint64_t tx_start{0};
    /// AVTPDUs a port would not take (tx_commit): frames the talker built that did not leave.
    uint64_t tx_commit{0};
    /// Flushes a port refused (tx_flush), from the media tick or the transmit kicker.
    uint64_t tx_flush{0};
    /// Ends of a cycle a port refused on the talker's side (end_cycle).
    uint64_t tx_end_cycle{0};
    /// Ends of a cycle a port refused on the listener's side (end_cycle): a receive ring not refilled.
    uint64_t rx_end_cycle{0};
    /// Of tx_commit, the AVTPDUs refused because the send would block (net::NetError::would_block).
    uint64_t tx_commit_would_block{0};
    /// Of tx_commit, the AVTPDUs refused for want of buffer space (net::NetError::no_buffer_space).
    uint64_t tx_commit_no_buffer_space{0};

    [[nodiscard]] auto operator==(PortRefusals const&) const noexcept -> bool = default;
};

/// One more in @p count when @p result is a refusal. Safe on a real-time
/// thread and from several threads at once: one relaxed atomic add, no lock,
/// no allocation, no clock read.
inline void count_refusal(Status const& result, std::atomic<uint64_t>& count) noexcept
{
    if (!result.has_value()) {
        count.fetch_add(1, std::memory_order_relaxed);
    }
}

/// The frames a port would not take (tx_commit): every one, and of those the ones with a named cause.
struct CommitRefusalCounts
{
    std::atomic<uint64_t> all{0};
    std::atomic<uint64_t> would_block{0};
    std::atomic<uint64_t> no_buffer_space{0};
};

/// One more in @p counts when @p result is a refusal, and one more under its cause where it is one
/// of the two named. Safe on a real-time thread, as count_refusal() is: relaxed atomic adds only.
inline void count_commit_refusal(Status const& result, CommitRefusalCounts& counts) noexcept
{
    if (result.has_value()) {
        return;
    }
    counts.all.fetch_add(1, std::memory_order_relaxed);
    if (result.error() == make_error_code(net::NetError::would_block)) {
        counts.would_block.fetch_add(1, std::memory_order_relaxed);
    }
    if (result.error() == make_error_code(net::NetError::no_buffer_space)) {
        counts.no_buffer_space.fetch_add(1, std::memory_order_relaxed);
    }
}

/// @p talker's refusals with those of @p listener, which is nullptr for an entity with no stream
/// input: TalkerStreams::port_refusals() and ListenerStreams::cycle_ends_refused().
template <typename Talker, typename Listener>
[[nodiscard]] auto port_refusals_of(Talker const& talker, Listener const* const listener) noexcept -> PortRefusals
{
    PortRefusals refusals = talker.port_refusals();
    refusals.rx_end_cycle = listener != nullptr ? listener->cycle_ends_refused() : 0;
    return refusals;
}

/// What a status line of the refusals starts with: in an entity's final status, and in the
/// once-a-second telemetry of a verbose run.
inline constexpr logging::StrLit PORT_REFUSALS_IN_STATE{"  stream ports refused:"};
inline constexpr logging::StrLit PORT_REFUSALS_IN_TELEMETRY{"[stream-port] refused:"};

/// @p refusals as one status line after @p lead, the same counts in the same order wherever shown.
/// The causes of the refused commits come last, so what read the line before still finds its counts.
inline void log_port_refusals(logging::Logger log, logging::StrLit const lead, PortRefusals const& refusals)
{
    log.status(
        "{} tx_start={} tx_commit={} tx_flush={} tx_end_cycle={} rx_end_cycle={} tx_commit_would_block={} "
        "tx_commit_no_buffer_space={}",
        lead,
        refusals.tx_start,
        refusals.tx_commit,
        refusals.tx_flush,
        refusals.tx_end_cycle,
        refusals.rx_end_cycle,
        refusals.tx_commit_would_block,
        refusals.tx_commit_no_buffer_space);
}

}  // namespace statusbar::avb_entity
