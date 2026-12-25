#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_udptun_telemetry.hpp
/// @brief Inter-site tunnel telemetry as a value handle whose copies alias
/// one counter block.

#include "statusbar/avb_entity/avb_entity_udptun_watch.hpp"
#include "statusbar/itc/itc_published.hpp"
#include "statusbar/itc/itc_telemetry_counter.hpp"
#include "statusbar/realtime/realtime_clock.hpp"

#include <cstdint>
#include <memory>
#include <optional>

namespace statusbar::avb_entity {

/// Lock-free inter-thread telemetry for the inter-site tunnel. Producers run on
/// the RX / media-timer / punch-worker threads; readers are print_state and the
/// punch-service watchdog.
///
/// A regular-looking handle: copying it yields another handle onto the SAME
/// counters (the sharing is this type's business — the transport, ingest and
/// egress paths that bump the counters take a UdptunTelemetry by value and
/// are neither told nor concerned how it is owned). Const propagates: a
/// `UdptunTelemetry const` only reads. itc primitives (preferred over bare
/// std::atomic) give wait-free producer add()/publish() and acquire-ordered
/// reader load(); the counters live in one heap block because they are
/// atomics (non-movable) and must outlive every handle.
class UdptunTelemetry
{
  public:
    /// A fresh, zeroed counter block.
    UdptunTelemetry()
        : block_{std::make_shared<Block>()}
    {}

    /// primary tunnel datagrams sent
    [[nodiscard]] auto tx_packets() noexcept -> itc::TelemetryCounter<uint64_t>& { return block_->tx_packets; }
    [[nodiscard]] auto tx_packets() const noexcept -> itc::TelemetryCounter<uint64_t> const& { return block_->tx_packets; }
    /// decoded tunnel-audio datagrams received
    [[nodiscard]] auto rx_packets() noexcept -> itc::TelemetryCounter<uint64_t>& { return block_->rx_packets; }
    [[nodiscard]] auto rx_packets() const noexcept -> itc::TelemetryCounter<uint64_t> const& { return block_->rx_packets; }
    /// ALL datagrams received (audio + keepalive)
    [[nodiscard]] auto any_rx() noexcept -> itc::TelemetryCounter<uint64_t>& { return block_->any_rx; }
    [[nodiscard]] auto any_rx() const noexcept -> itc::TelemetryCounter<uint64_t> const& { return block_->any_rx; }
    /// egress anchor resets (watchdog)
    [[nodiscard]] auto egress_reset_count() noexcept -> itc::TelemetryCounter<uint64_t>& { return block_->egress_reset_count; }
    [[nodiscard]] auto egress_reset_count() const noexcept -> itc::TelemetryCounter<uint64_t> const&
    {
        return block_->egress_reset_count;
    }
    /// media-thread re-punches (escalation + stall)
    [[nodiscard]] auto egress_repunch_count() noexcept -> itc::TelemetryCounter<uint64_t>& { return block_->egress_repunch_count; }
    [[nodiscard]] auto egress_repunch_count() const noexcept -> itc::TelemetryCounter<uint64_t> const&
    {
        return block_->egress_repunch_count;
    }
    /// tunnel datagrams sent with the tu (timestamp uncertain) bit set
    [[nodiscard]] auto tx_uncertain() noexcept -> itc::TelemetryCounter<uint64_t>& { return block_->tx_uncertain; }
    [[nodiscard]] auto tx_uncertain() const noexcept -> itc::TelemetryCounter<uint64_t> const& { return block_->tx_uncertain; }
    /// tunnel-audio datagrams received with the tu bit set
    [[nodiscard]] auto rx_uncertain() noexcept -> itc::TelemetryCounter<uint64_t>& { return block_->rx_uncertain; }
    [[nodiscard]] auto rx_uncertain() const noexcept -> itc::TelemetryCounter<uint64_t> const& { return block_->rx_uncertain; }
    /// this node's system clock, worst-case error in ns as last judged (-1: unbounded)
    [[nodiscard]] auto utc_accuracy_ns() noexcept -> itc::Published<int64_t>& { return block_->utc_accuracy_ns; }
    [[nodiscard]] auto utc_accuracy_ns() const noexcept -> itc::Published<int64_t> const& { return block_->utc_accuracy_ns; }
    /// times this node's system clock left the limit for vouching for a TAI timestamp
    [[nodiscard]] auto utc_excursions() noexcept -> itc::Published<uint64_t>& { return block_->utc_excursions; }
    [[nodiscard]] auto utc_excursions() const noexcept -> itc::Published<uint64_t> const& { return block_->utc_excursions; }
    /// wakes of the media thread in which the tunnel's time reference had no time to give
    [[nodiscard]] auto wakes_with_no_time() noexcept -> itc::Published<uint64_t>& { return block_->wakes_with_no_time; }
    [[nodiscard]] auto wakes_with_no_time() const noexcept -> itc::Published<uint64_t> const& { return block_->wakes_with_no_time; }
    /// wakes of the media thread in which the tunnel's time was not vouched for
    [[nodiscard]] auto wakes_uncertain() noexcept -> itc::Published<uint64_t>& { return block_->wakes_uncertain; }
    [[nodiscard]] auto wakes_uncertain() const noexcept -> itc::Published<uint64_t> const& { return block_->wakes_uncertain; }
    /// those of them in which the tunnel went by the time it held from the last one vouched for
    [[nodiscard]] auto wakes_held() noexcept -> itc::Published<uint64_t>& { return block_->wakes_held; }
    [[nodiscard]] auto wakes_held() const noexcept -> itc::Published<uint64_t> const& { return block_->wakes_held; }
    /// frames the egress played as silence while its read cursor was locked
    [[nodiscard]] auto egress_silent_frames() noexcept -> itc::TelemetryCounter<uint64_t>& { return block_->egress_silent_frames; }
    [[nodiscard]] auto egress_silent_frames() const noexcept -> itc::TelemetryCounter<uint64_t> const&
    {
        return block_->egress_silent_frames;
    }
    /// times the egress locked its read cursor: the first, and one after each time it lost it
    [[nodiscard]] auto egress_locks() noexcept -> itc::TelemetryCounter<uint64_t>& { return block_->egress_locks; }
    [[nodiscard]] auto egress_locks() const noexcept -> itc::TelemetryCounter<uint64_t> const& { return block_->egress_locks; }
    /// how far the reference's time was ahead of the ingest's own at the last steer, in ns
    [[nodiscard]] auto ingest_away_ns() noexcept -> itc::Published<int64_t>& { return block_->ingest_away_ns; }
    [[nodiscard]] auto ingest_away_ns() const noexcept -> itc::Published<int64_t> const& { return block_->ingest_away_ns; }
    /// steers of the ingest by more than a source's drift explains: the reference's time moved
    [[nodiscard]] auto ingest_far_steers() noexcept -> itc::TelemetryCounter<uint64_t>& { return block_->ingest_far_steers; }
    [[nodiscard]] auto ingest_far_steers() const noexcept -> itc::TelemetryCounter<uint64_t> const&
    {
        return block_->ingest_far_steers;
    }
    /// last real tunnel-audio ingest TAI (ns)
    [[nodiscard]] auto last_real_ingest_tai() noexcept -> itc::Published<int64_t>& { return block_->last_real_ingest_tai; }
    [[nodiscard]] auto last_real_ingest_tai() const noexcept -> itc::Published<int64_t> const&
    {
        return block_->last_real_ingest_tai;
    }

    /// When real tunnel audio was last taken in, on the tunnel's TAI timeline; nothing until some was.
    [[nodiscard]] auto last_real_ingest() const noexcept -> std::optional<realtime::TaiClock::time_point>
    {
        int64_t const last = block_->last_real_ingest_tai.load();
        return last == 0 ? std::nullopt : std::optional{realtime::TaiClock::from_ns(last)};
    }
    /// The instant real tunnel audio was last taken in, to measure elapsed time from; nothing until
    /// some was. A count of zero stands for nothing: the clock is at zero only as the machine starts.
    [[nodiscard]] auto last_real_ingest_instant() const noexcept -> std::optional<TunnelInstant>
    {
        int64_t const last = block_->last_real_ingest_raw.load();
        return last == 0 ? std::nullopt : std::optional{realtime::MonotonicRawClock::from_ns(last)};
    }
    /// Real tunnel audio was taken in at the instant @p seen, which is @p tai on the tunnel's TAI
    /// timeline. With no @p tai the instant is noted and the TAI noted before stays.
    void note_real_ingest(TunnelInstant const seen, std::optional<realtime::TaiClock::time_point> const tai) noexcept
    {
        block_->last_real_ingest_raw.publish(realtime::MonotonicRawClock::to_ns(seen));
        if (tai.has_value()) {
            block_->last_real_ingest_tai.publish(realtime::TaiClock::to_ns(*tai));
        }
    }

    /// Do two handles alias the same counters?
    [[nodiscard]] friend auto operator==(UdptunTelemetry const& a, UdptunTelemetry const& b) noexcept -> bool
    {
        return a.block_ == b.block_;
    }

  private:
    struct Block
    {
        itc::TelemetryCounter<uint64_t> tx_packets{};
        itc::TelemetryCounter<uint64_t> rx_packets{};
        itc::TelemetryCounter<uint64_t> any_rx{};
        itc::TelemetryCounter<uint64_t> egress_reset_count{};
        itc::TelemetryCounter<uint64_t> egress_repunch_count{};
        itc::TelemetryCounter<uint64_t> tx_uncertain{};
        itc::TelemetryCounter<uint64_t> rx_uncertain{};
        itc::Published<int64_t> utc_accuracy_ns{-1};
        itc::Published<uint64_t> utc_excursions{};
        itc::Published<uint64_t> wakes_with_no_time{};
        itc::Published<uint64_t> wakes_uncertain{};
        itc::Published<uint64_t> wakes_held{};
        itc::TelemetryCounter<uint64_t> egress_silent_frames{};
        itc::TelemetryCounter<uint64_t> egress_locks{};
        itc::Published<int64_t> ingest_away_ns{};
        itc::TelemetryCounter<uint64_t> ingest_far_steers{};
        itc::Published<int64_t> last_real_ingest_tai{};
        itc::Published<int64_t> last_real_ingest_raw{};
    };
    std::shared_ptr<Block> block_;
};

}  // namespace statusbar::avb_entity
