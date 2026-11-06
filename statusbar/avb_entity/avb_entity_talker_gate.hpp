#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// TalkerGate: the per-stream "should this talker transmit?" gate (Milan v1.2 Sections 5.3.7.3,
/// 5.5.2.5). Written by the reactor thread, read by the media-timer thread (should_transmit), so
/// its shared state is atomic. Each side times the grace window on the clock it is told.

#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/tsn/tsn_stream_id.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace statusbar::nanoavb {
struct NanoAvbComponents;
}  // namespace statusbar::nanoavb

namespace statusbar::avb_entity {

struct TalkerGate
{
    /// The talker stream index (below STREAM_COUNT) a StreamID is declared on, or nullopt.
    using StreamIndexFn = sg14::inplace_function<std::optional<uint16_t>(tsn::StreamId const&), 32>;

    /// A gate whose note_listener_ready() finds streams by @p stream_index (reactor thread); with
    /// @p gate_enabled false every stream is admitted.
    TalkerGate(bool gate_enabled, StreamIndexFn stream_index) noexcept;
    /// The kit's gate: @p components' ACMP talker streams, which must outlive it.
    TalkerGate(bool gate_enabled, nanoavb::NanoAvbComponents const& components) noexcept;

    /// Install the reactor-thread logger for gate-transition status lines.
    void set_logger(logging::Logger const log) noexcept { logger_ = log; }

    /// Whether a stream needs an ACMP connection to be admitted (the
    /// default, IEEE 1722.1). A Milan talker keeps no connections and
    /// streams "as long as bandwidth is reserved" (Milan v1.3 5.5.4.1): for
    /// it the gate is Started and MSRP Listener Ready alone. Set before the
    /// media timer runs.
    void set_needs_acmp_connection(bool const needed) noexcept { needs_acmp_connection_ = needed; }

    /// How long a stream stays admitted after its Listener Ready was
    /// withdrawn (GRACE by default). A Milan talker sets none: nothing but the
    /// Listener's registration admits its stream, the registrar keeps that
    /// registration through a LeaveAll for LeaveTime (5 s under Milan's
    /// timers), and a grace on top would keep frames going out after the
    /// last listener left and the Talker attribute was withdrawn. Set before
    /// the media timer runs.
    void set_listener_grace(std::chrono::nanoseconds const grace) noexcept { grace_ = grace; }

    /// One per talker stream (STREAM_OUTPUT descriptor index); sized for the
    /// data plane's maximum blob-declared stream table (kit phase 1).
    static constexpr size_t STREAM_COUNT = MAX_ENTITY_STREAMS;
    /// How long the gate stays open after the listener declaration was last seen registered, so
    /// an MRP LeaveAll re-registration blip does not chop the stream.
    static constexpr auto GRACE = std::chrono::seconds{5};
    static constexpr int64_t GRACE_NS = std::chrono::nanoseconds{GRACE}.count();
    /// The media wake's instant on CLOCK_MONOTONIC_RAW, the clock should_transmit is told.
    using RawTimePoint = realtime::MonotonicRawClock::time_point;
    /// "Never seen Listener Ready" on the media side: the grace window has nothing to run from.
    static constexpr RawTimePoint NEVER = RawTimePoint::min();

    /// Reactor thread: whether a Listener declaration permitting transmission (Ready or Ready
    /// Failed) is registered for @p stream_id at steady-clock @p now_ns. Registration and
    /// withdrawal both stamp the last-ready time, from which GRACE_NS runs.
    void note_listener_ready(tsn::StreamId const& stream_id, bool ready, int64_t now_ns);
    /// As above, at the steady clock's now.
    void note_listener_ready(tsn::StreamId const& stream_id, bool ready)
    {
        note_listener_ready(
            stream_id,
            ready,
            std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    /// Reactor thread: our Talker declarations were withdrawn. Every stream closes at once (no
    /// grace) and forgets its listener state until note_listener_ready re-learns it.
    void note_talker_withdrawn() noexcept;
    /// Reactor thread: stream @p idx's Talker Advertise alone was withdrawn (a
    /// Milan talker's declaration window closed, or MAAP lost its address):
    /// that stream closes at once, as above.
    void note_talker_withdrawn(uint16_t idx) noexcept;

    /// Reactor thread: the RAW instant of the reactor cycle now being served,
    /// read by the loop when the reactor read its own clock and before any
    /// handler of the cycle ran (entity_reactor_clock). Every Listener Ready
    /// noted without an instant in this cycle is stamped with it.
    void tell_time(RawTimePoint const now) noexcept { told_now_ = now; }
    /// The instant last told (tell_time); RawTimePoint{} before the first.
    [[nodiscard]] auto told_time() const noexcept -> RawTimePoint { return told_now_; }

    /// Reactor thread: talker stream @p idx's Talker Advertise is held back (a
    /// changed value waiting out the one it replaces, IEEE 802.1Q 35.2.2.8) or
    /// no longer. A held stream is not admitted, with the gate disabled too:
    /// no frame goes out of a stream whose attribute is being kept off the
    /// wire. Returns whether that changed; out-of-range indices change nothing.
    auto note_advertise_held(uint16_t const idx, bool const held) noexcept -> bool
    {
        return idx < advertise_held_.size() && advertise_held_[idx].exchange(held, std::memory_order_relaxed) != held;
    }

    /// Reactor thread: talker stream @p idx has no destination address of its
    /// own yet (MAAP still probing, or the block lost: IEEE 1722-2025 B.3) or
    /// has one again. A pending stream is not admitted, with the gate disabled
    /// too: a frame must not go to an address nobody has claimed. Released
    /// after the address is written to the stream, so a media thread that
    /// sees the stream admitted sees the address. Out-of-range indices change
    /// nothing.
    void note_address_pending(uint16_t const idx, bool const pending) noexcept
    {
        if (idx < address_pending_.size()) {
            address_pending_[idx].store(pending, std::memory_order_release);
        }
    }

    /// Any thread: mark talker stream @p idx Started (@p started true) or Stopped.
    /// Stopped suppresses transmit without tearing down the reservation.
    /// Defaults Started; out-of-range indices are ignored.
    void note_stream_started(uint16_t idx, bool started) noexcept
    {
        if (idx < stream_started_.size()) {
            stream_started_[idx].store(started, std::memory_order_relaxed);
        }
    }

    /// Any thread: is talker stream @p idx admitted at steady-clock @p now_ns? True if gating is
    /// disabled, or the stream is Started and a permitting listener declaration is registered now
    /// or was within GRACE_NS. Time-dependent: the reactor re-evaluates it (poll_admission).
    [[nodiscard]] auto admitted(uint16_t idx, int64_t now_ns) const noexcept -> bool;

    /// Whether stream @p idx has a permitting listener declaration now or within GRACE_NS,
    /// regardless of gate_enabled_ and Started (Milan v1.2 Section 5.3.7.3).
    [[nodiscard]] auto listener_admitted(uint16_t idx, int64_t now_ns) const noexcept -> bool;

    /// Media-timer thread: may talker stream @p idx transmit at the wake told as @p now
    /// (CLOCK_MONOTONIC_RAW)? admitted()'s predicate with the grace window run from the wake at
    /// which this thread last saw the declaration; one thread calls it.
    [[nodiscard]] auto should_transmit(uint16_t idx, RawTimePoint now) noexcept -> bool;

    // --- References / values (bound at construction) ---------------------------
    bool gate_enabled_;                        ///< config.gate_talker_on_listener, destructured at the call site
    StreamIndexFn stream_index_;               ///< maps stream_id -> talker stream index
    std::optional<logging::Logger> logger_{};  ///< reactor-thread gate-transition logging

    // --- Owned gate state (cross-thread) ---------------------------------------
    /// A listener declaration permitting transmission is registered, per stream.
    /// Written by note_listener_ready (reactor), read by admitted (any thread).
    std::array<std::atomic<bool>, STREAM_COUNT> listener_ready_{};
    /// The RAW instant (ns) each stream's Listener Ready was last known registered; 0
    /// until it first is, and while the gate has been told no time. Written by
    /// note_listener_ready (reactor) alone.
    std::array<std::atomic<int64_t>, STREAM_COUNT> ready_raw_ns_{};
    /// Whether each stream's Talker Advertise is held back (note_advertise_held,
    /// reactor); read by admitted() on any thread.
    std::array<std::atomic<bool>, STREAM_COUNT> advertise_held_{};
    /// Whether each stream waits for its destination address (note_address_pending,
    /// reactor, release); read by admitted() on any thread with acquire.
    std::array<std::atomic<bool>, STREAM_COUNT> address_pending_{};
    /// Stream Started state, per stream (defaults true; see the constructor). A
    /// Stopped stream is not admitted even with Listener Ready registered.
    std::array<std::atomic<bool>, STREAM_COUNT> stream_started_{};

  private:
    /// Per stream, counted by the reactor: Listener Ready registrations, so the media side opens
    /// its grace on one it did not see set, and Talker withdrawals, on which it forgets it.
    std::array<std::atomic<uint32_t>, STREAM_COUNT> readies_{};
    std::array<std::atomic<uint32_t>, STREAM_COUNT> withdrawals_{};

    [[nodiscard]] static constexpr auto never_seen() noexcept -> std::array<RawTimePoint, STREAM_COUNT>
    {
        std::array<RawTimePoint, STREAM_COUNT> seen{};
        seen.fill(NEVER);
        return seen;
    }
    /// Reactor thread: count a Ready for the media side and stamp the reactor's grace.
    void stamp_ready(uint16_t idx, bool ready, bool was, int64_t now_ns) noexcept;
    /// Fold in the Readies and withdrawals the reactor counted since the last wake. Media-timer thread.
    void catch_up(uint16_t idx, RawTimePoint now) noexcept;
    /// Listener Ready now, or seen within GRACE of @p now (recorded here). Media-timer thread.
    [[nodiscard]] auto listener_ready_within_grace(uint16_t idx, RawTimePoint now) noexcept -> bool;

    /// Media-timer thread only: the wake each stream's declaration was last seen at, the wake the
    /// gate was last asked at, and the readies_ and withdrawals_ counts seen then.
    std::array<RawTimePoint, STREAM_COUNT> last_seen_ready_ = never_seen();
    std::array<RawTimePoint, STREAM_COUNT> last_wake_ = never_seen();
    std::array<uint32_t, STREAM_COUNT> seen_readies_{};
    std::array<uint32_t, STREAM_COUNT> seen_withdrawals_{};
};

}  // namespace statusbar::avb_entity
