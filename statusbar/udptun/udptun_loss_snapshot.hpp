#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The TX-side figures of the live report: how many packets were sent, how
/// many of them are old enough to have come back, and what the self-loopback
/// redundancy tracker made of the ones that did.
///
/// They come from the TX history and the redundancy tracker. The thread that
/// runs the session's packet work owns both and writes them on every packet,
/// so the reporter thread must not walk either while that happens: the
/// history's ring would be read mid-write, and the tracker's scan retires
/// slots the receive path is filling. Instead the owning thread takes the
/// snapshot (take_loss_snapshot), publishes it whole through a triple
/// buffer, and the reporter prints the published copy.

#include "statusbar/params/params_required.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/udptun/udptun_redundant_rx.hpp"
#include "statusbar/udptun/udptun_tx_history.hpp"
#include "statusbar/udptun/udptun_wire_time.hpp"

#include <cstdint>

namespace statusbar::udptun {

struct LossSnapshot
{
    uint64_t sent_total{0};
    /// Packets sent by `now - grace`: old enough that a non-arrival is loss,
    /// not pipeline depth (see TxHistory).
    uint64_t sent_at_cutoff{0};
    uint64_t recovered{0};
    uint64_t true_loss{0};
    uint64_t primary_received{0};
};

/// What take_loss_snapshot() is told, each value by its name: two times on
/// different clocks and a length of time, which as counts were three
/// numbers side by side.
struct LossSnapshotParams
{
    /// How many packets have been sent.
    params::Required<uint64_t> sent_total;
    /// The CLOCK_MONOTONIC_RAW instant the figures are taken at.
    params::Required<realtime::MonotonicRawClock::time_point> now;
    /// How long a packet may be on its way before its absence is a loss.
    params::Required<realtime::Nanoseconds> grace;
    /// The latest presentation time seen: slots more than the grace behind it are retired.
    params::Required<WireTime> latest_pt;
};

/// Retire the redundancy slots more than the grace behind the latest
/// presentation time and take the figures as of now. Called on the thread
/// that owns @p history and @p redundancy.
/// @param history When each packet was sent
/// @param redundancy What came back
/// @param told The counts and times, each by its name
[[nodiscard]] inline auto take_loss_snapshot(
    TxHistory const& history, RedundantRxTracker& redundancy, LossSnapshotParams const& told) noexcept -> LossSnapshot
{
    redundancy.scan(told.latest_pt.value, told.grace.value);
    // A cutoff too early to hold is before every send.
    auto const cutoff = realtime::checked_subtract(told.now.value.time_since_epoch(), told.grace.value);
    return LossSnapshot{
        .sent_total = told.sent_total.value,
        .sent_at_cutoff = cutoff ? history.sent_count_at_or_before(realtime::MonotonicRawClock::time_point{*cutoff}) : uint64_t{0},
        .recovered = redundancy.recovered(),
        .true_loss = redundancy.true_loss(),
        .primary_received = redundancy.primary_received(),
    };
}

/// The same in counts of nanoseconds, the form that came first: retire the
/// redundancy slots more than @p grace_ns behind @p redundancy_ref_pt_ns
/// and take the figures as of @p now_mraw.
[[nodiscard]] inline auto take_loss_snapshot(
    TxHistory const& history,
    RedundantRxTracker& redundancy,
    uint64_t sent_total,
    int64_t now_mraw,
    int64_t grace_ns,
    int64_t redundancy_ref_pt_ns) noexcept -> LossSnapshot
{
    return take_loss_snapshot(
        history,
        redundancy,
        {.sent_total = sent_total,
         .now = realtime::MonotonicRawClock::from_ns(now_mraw),
         .grace = realtime::Nanoseconds{grace_ns},
         .latest_pt = WireTimeline::from_ns(redundancy_ref_pt_ns)});
}

}  // namespace statusbar::udptun
