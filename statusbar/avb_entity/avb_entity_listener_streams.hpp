#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_listener_streams.hpp
/// @brief ListenerStreams — the local AVB stream RX path.
///
/// Owns N per-stream RX slots (each holding the kind-matching AM824/AAF
/// deserialize context shaped by its StreamSpec, its RX telemetry, and its
/// IEEE 1722.1 STREAM_INPUT health counters) and the borrowed StreamPort,
/// plus the methods that decode one received stream frame, gate it to
/// the connected stream, update the counters, and hand the accepted audio to
/// a StreamRxAudioSink. Runs on the reactor/RX thread (on_stream_rx_frame is
/// invoked by drain_rx; the ACMP connect/disconnect
/// methods are wired as the acmp_listener connection callbacks).
///
/// Entity Construction Kit phase 1: the input table is no longer two fixed
/// AM824/AAF contexts — it is a vector of slots derived from StreamSpecs
/// (see avb_entity_stream_spec.hpp), and a frame is matched to its slot by
/// the connected stream_id, so an entity's RX shape follows its declarative
/// model. A CRF slot hands each timestamp to its StreamCrfFn (set_crf).
///
/// Reads the entity's config / gPTP-now through references and the ACMP/MSRP
/// state through a NanoAvbComponents reference (all bound at construction).
/// It knows nothing about where the audio goes -- only the StreamRxAudioSink.

#include "statusbar/avb_entity/avb_entity_input_routes.hpp"
#include "statusbar/avb_entity/avb_entity_port_refusals.hpp"
#include "statusbar/avb_entity/avb_entity_sequence_place.hpp"
#include "statusbar/avb_entity/avb_entity_stream_counters.hpp"
#include "statusbar/avb_entity/avb_entity_stream_port.hpp"
#include "statusbar/avb_entity/avb_entity_stream_rx_sink.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_timeline_move.hpp"
#include "statusbar/avb_entity/avb_entity_wake_time.hpp"
#include "statusbar/avtp/avtp_aaf_stream_input.hpp"
#include "statusbar/avtp/avtp_am824_stream_input.hpp"
#include "statusbar/avtp/avtp_crf_stream_input.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_published.hpp"
#include "statusbar/itc/itc_seqlock_value.hpp"
#include "statusbar/itc/itc_spin_lock.hpp"
#include "statusbar/itc/itc_telemetry_counter.hpp"
#include "statusbar/nanoavb/nanoavb_components.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/nanoavb/nanoavb_model_table.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>

namespace statusbar::avb_entity {

class StreamRxHandler;

/// One RX stream slot: the StreamSpec that shaped it, its deserialize context
/// (exactly one of am824/aaf/crf engaged, per kind), its data-plane
/// telemetry, and its IEEE 1722.1 STREAM_INPUT health counters. Holds atomics,
/// so slots are constructed in place and never moved.
/// What a connected input holds on the network: the stream it declared to
/// MSRP and the multicast group it joined, when the talker's destination was
/// one. Recorded at CONNECT_RX and consumed at DISCONNECT_RX, so the leave
/// and the withdrawal are of exactly what was joined and declared -- the
/// ACMP state machine clears its own copy of the stream's identity before
/// the disconnect hook runs.
struct ListenerConnection
{
    ieee::Eui64 stream_id{};
    std::optional<ieee::Eui48> group{};
    /// A Milan sink's connection: it settled on a stream it probed.
    bool settled{false};
    /// The AVB interface of the input (its STREAM_INPUT's avb_interface_index): the MSRP its
    /// Listener attribute is declared by and the port its group is joined on (Milan v1.3 8.3.5.1).
    uint16_t avb_interface{0};
};

/// What a status line says of a connected input's MSRP declaration in @p state.
[[nodiscard]] auto listener_reservation_words(nanoavb::ListenerReservationState state) noexcept -> logging::StrLit;

/// Why a stream input lost its stream (ListenerStreams::on_listener_disconnected).
enum class StreamInputLoss : uint8_t
{
    released,     ///< a controller's unbind, bind elsewhere or disconnect, or a restart
    talker_lost,  ///< its talker's stream went: STREAM_INTERRUPTED (Milan v1.3 Table 5.6)
};

struct ListenerStreamSlot
{
    StreamSpec spec{};
    /// The connection this input holds, empty while disconnected. Reactor thread.
    ListenerConnection connection{};
    /// The other input of its redundant pair, once both are open; null for an input in no pair. RX thread.
    ListenerStreamSlot* pair_peer{nullptr};
    /// The primary of the redundant pair this input is one of (Milan v1.3 8.2.5), set on both inputs
    /// of the pair once both are open: the input whose consumers render the pair's audio. Null for an
    /// input in no pair. RX thread.
    ListenerStreamSlot* pair_primary{nullptr};
    /// Its AVB interface's gPTP time less the stream timeline's (ListenerStreams::set_interface_time_offset):
    /// what moves its presentation times onto the timeline a pair is rendered on.
    std::atomic<int64_t> const* time_offset_ns{nullptr};
    /// Whether its AVB interface is held out of the redundant pairs (ListenerStreams::set_interface_usable).
    std::atomic<bool> const* interface_held{nullptr};
    /// Whether its AVB interface, while held, still feeds a CRF pair the other input feeds nothing
    /// (ListenerStreams::set_interface_last_resort).
    std::atomic<bool> const* interface_last_resort{nullptr};
    /// Whether the AVTPDU being offered is one the pair renders: newer than the last the pair rendered,
    /// and from a usable interface, decided at its first channel. RX thread.
    bool pair_accepting{false};
    /// When the AVTPDU being offered was received, on the stream timeline. RX thread.
    avtp::Nanoseconds received{0};
    /// The sequence_num of the AVTPDU being offered. RX thread.
    uint8_t sequence{0};
    /// On an input of a pair: which of its stream's AVTPDUs have a timestamp in its place. RX thread.
    SequencePlace place{};
    /// On a pair's primary: the presentation time of the last AVTPDU the pair rendered (of a CRF pair,
    /// the first timestamp of the last it took). RX thread.
    std::optional<avtp::Nanoseconds> pair_last_pts{};
    /// On a pair's primary: how far the pair's stream has been followed: pair_last_pts, or the place of an
    /// AVTPDU after it that came with a wrong timestamp, and so was not lost. RX thread.
    std::optional<avtp::Nanoseconds> pair_followed{};
    /// On a pair's primary: tells the pair moved to another place in time from one stray timestamp, which
    /// the pair takes no AVTPDU by. RX thread.
    TimelineMove pair_move{};
    /// On a CRF pair's primary: the mr bit of the last AVTPDU the pair took. RX thread.
    std::optional<bool> pair_last_mr{};
    /// On a CRF pair's primary: the timeline steps (ListenerStreams::notify_timeline_step) it has followed. RX thread.
    uint32_t pair_timeline_steps{0};
    /// On a CRF pair's primary: how often the AVTPDUs the pair took, from either network, toggled mr or
    /// left a gap neither network filled: the disruptions of the pair's clock. The RX thread adds.
    std::atomic<uint32_t> pair_crf_events{0};
    /// The stream this input receives, as the reactor published it at
    /// CONNECT_RX and cleared it at DISCONNECT_RX; zero while disconnected.
    /// The RX thread matches frames against this (frame_is_for_listener), not
    /// against the ACMP listener's own record, which the reactor writes with
    /// no hand-off.
    itc::Published<uint64_t> rx_stream_id{};
    /// spec.format.kind: what the RX thread matches frames by, unlocked. Changes (AAF and AM824
    /// only) only under the guard, so the RX thread checks it again once entered.
    std::atomic<StreamKind> kind{StreamKind::other};
    std::optional<avtp::Am824StreamInputContext> am824{};
    std::optional<avtp::AafStreamInputContext> aaf{};
    std::optional<avtp::CrfStreamInputContext> crf{};
    /// The format word the aaf context was last made for: 0 for the format
    /// the slot was opened with (spec.format), else the one a
    /// set_stream_format() named and the RX thread took up. RX thread.
    uint64_t rx_format_word{0};

    /// Per-stream RX consumer (kit phase 2): receives each decoded channel
    /// (floats + reconstructed 64-bit PTS) on the reactor/RX thread. Empty =
    /// decode for counters only (and the raw-byte StreamRxAudioSink, if any).
    StreamConsumeFn consume{};

    /// Per-stream CRF ingest (kit phase 3): receives each CRF timestamp with
    /// the local receive time, the PDU's mr bit and its source generation —
    /// feed for media-clock recovery. CRF slots only.
    StreamCrfFn on_crf{};
    /// Told each time a timestamp of this input is kept from on_crf or on_media_timestamp because it
    /// is uncertain (ListenerStreams::set_timestamp_hold). RX thread.
    StreamHoldFn on_timestamp_hold{};
    /// Until when, on the input's own interface's gPTP time, its timestamps are kept from media clock
    /// recovery: FREEWHEEL_AFTER_TU past its last AVTPDU that carried tu. RX thread.
    std::optional<avtp::Nanoseconds> uncertain_until{};
    /// When, on that time, a timestamp of it last went to recovery. RX thread.
    std::optional<avtp::Nanoseconds> trusted_at{};
    /// When, on that time, a timestamp of it, certain or not, last arrived. RX thread.
    std::optional<avtp::Nanoseconds> received_at{};
    /// Its CRF timestamps go to its consumer while uncertain too (ListenerStreams::follow_crf_through_uncertainty).
    std::atomic<bool> crf_uncertainty_followed{false};
    /// Per-stream media clock timestamps (set_media_timestamps): each valid AM824 timestamp with
    /// the sample it is of, for recovering the talker's media clock. AM824 slots only.
    StreamMediaTimestampFn on_media_timestamp{};
    /// The typed consumer of either kind of input's timestamps (set_clock_timestamps), in place of
    /// on_crf and on_media_timestamp: an input has one consumer. CRF and AM824 slots only.
    StreamClockFn on_clock{};
    /// How often this input was given a stream or lost the one it had (publish_rx_stream): the
    /// reactor adds, the RX thread reads. A CONNECT repeated for the stream the input is on gives
    /// it nothing new and is not counted.
    std::atomic<uint32_t> stream_changes{0};
    /// Whether the newest CRF timestamp, widened under a 32-bit lead window, had other high bits than its receipt's
    /// (crf_high_bits_differ). The RX thread writes, any thread reads.
    std::atomic<bool> crf_high_bits_differ{false};
    /// The stream_id and stream_changes of the last CRF or AM824 AVTPDU whose timestamps were
    /// delivered, and the source generation handed with them (source_for). RX thread.
    uint64_t crf_stream_id{0};
    uint32_t crf_stream_change{0};
    uint32_t crf_source{0};

    /// Per-slot data-plane counters (written on the reactor/RX thread, read for status).
    itc::TelemetryCounter<uint64_t> rx_packets{};
    itc::TelemetryCounter<uint64_t> rx_samples{};
    /// The frames received on the input's stream and not delivered; one refused counts here and in UNSUPPORTED_FORMAT.
    itc::TelemetryCounter<uint64_t> rx_bad{};

    /// IEEE 1722.1 STREAM_INPUT health counters (Clause 7.4.42). The
    /// per-packet update lives in avb_entity_stream_counters.hpp (unit-tested).
    StreamInputCounters counters{};
    /// Their Milan observation-interval form (reactor thread only).
    StreamInputIntervals intervals{};

    /// The RX thread's per-frame work (try_lock, never waits) against the reactor's reformat_stream
    /// and consumer changes (lock).
    itc::SpinLock guard{};
};

/// The timed packet for @p frames whole frames of an accepted AAF payload presented from @p pts_ns,
/// after @p ctx processed its header: the payload trimmed to those frames, the sample format, tu and
/// mr. Both AAF receive paths build their packet with it.
[[nodiscard]] auto aaf_timed_packet(
    uint16_t stream_index,
    avtp::AafStreamInputContext const& ctx,
    avtp::AafPdu const& pdu,
    std::span<uint8_t const> payload,
    uint16_t frames,
    uint64_t pts_ns) noexcept -> StreamRxPacket;

/// The timed packet for one AAF frame without decoding it (the raw-only RX path): accepts what
/// avtp::aaf_stream_deserialize accepts and updates @p ctx as it does. A refused payload returns
/// frames == 0 and leaves @p ctx untouched.
[[nodiscard]] auto aaf_rx_packet(
    uint16_t stream_index,
    avtp::AafStreamInputContext& ctx,
    avtp::AafPdu const& pdu,
    std::span<uint8_t const> payload,
    uint64_t gptp_now_ns) noexcept -> StreamRxPacket;

/// Whether @p pdu's AAF header carries @p format, the STREAM_INPUT's current format (Milan v1.2
/// Section 4.4.2.2): sample format, nominal rate and channels match, the length is sample frames
/// (avtp::aaf_payload_is_sample_frames()'s rule), and the bit depth is valid for the container.
[[nodiscard]] auto aaf_header_matches_format(StreamFormatFields const& format, avtp::AafPdu const& pdu) noexcept -> bool;

/// The timed packet for @p frames data blocks of an accepted AM824 payload presented from @p pts_ns, after
/// @p ctx processed its header: the payload trimmed to frames x channels quadlets, as received (label,
/// 24-bit sample, big-endian). Both AM824 receive paths build their packet with it.
[[nodiscard]] auto am824_timed_packet(
    uint16_t stream_index,
    avtp::Am824StreamInputContext const& ctx,
    avtp::Am824Pdu const& pdu,
    std::span<uint8_t const> payload,
    uint32_t frames,
    uint64_t pts_ns) noexcept -> StreamRxPacket;

/// The timed packet for one AM824 frame without decoding it (the raw-only RX path): accepts what
/// avtp::am824_deserialize_mbla accepts and updates @p ctx as it does; pts_ns is the first block's,
/// from the last tv anchor (IEEE 1722-2016 Equation (7)). A refused payload returns frames == 0.
[[nodiscard]] auto am824_rx_packet(
    uint16_t stream_index,
    avtp::Am824StreamInputContext& ctx,
    avtp::Am824Pdu const& pdu,
    std::span<uint8_t const> payload,
    uint64_t gptp_now_ns) noexcept -> StreamRxPacket;

/// Whether @p pdu's CIP header carries @p format, the STREAM_INPUT's current format: DBS is the
/// channel count and the FDF's SFC the nominal rate (IEC 61883-6 Section 10.3.2).
[[nodiscard]] auto am824_header_matches_format(StreamFormatFields const& format, avtp::Am824Pdu const& pdu) noexcept -> bool;

/// Whether @p pdu's CRF header carries @p format, the STREAM_INPUT's current format (Milan v1.2
/// Section 4.4.2.2): type, timestamp interval, timestamps per PDU, pull and base frequency match.
[[nodiscard]] auto crf_header_matches_format(StreamFormatFields const& format, avtp::CrfPdu const& pdu) noexcept -> bool;

struct ListenerStreams
{
    /// @param lock_tolerance_ns  MEDIA_LOCKED step tolerance (config.lock_tolerance_ns); each
    ///                           stream's nominal step is at its own format's rate.
    /// Room for @p max_streams stream inputs, the ones the model declares, taken from @p resource
    /// now; a further one is refused when it opens. Told nothing, room for MAX_ENTITY_STREAMS.
    ListenerStreams(
        uint32_t lock_tolerance_ns,
        nanoavb::NanoAvbComponents& components,
        std::atomic<int64_t> const& last_gptp_ns,
        StreamRxAudioSink* audio_sink,
        size_t const max_streams = MAX_ENTITY_STREAMS,
        std::pmr::memory_resource* const resource = std::pmr::get_default_resource())
        : lock_tolerance_ns_{lock_tolerance_ns}
        , components_{components}
        , last_gptp_ns_{last_gptp_ns}
        , audio_sink_{audio_sink}
        , slots_{std::min(max_streams, MAX_ENTITY_STREAMS), resource}
    {}

    /// The same, for a listener that is told each wake's gPTP time (tell_gptp_wake()) and given no count of it.
    ListenerStreams(
        uint32_t lock_tolerance_ns,
        uint32_t sample_rate,
        nanoavb::NanoAvbComponents& components,
        StreamRxAudioSink* audio_sink,
        size_t const max_streams = MAX_ENTITY_STREAMS,
        std::pmr::memory_resource* const resource = std::pmr::get_default_resource())
        : ListenerStreams(
              lock_tolerance_ns,
              sample_rate,
              components,
              WakeTime<MediaGptpClock>::never_stored(),
              audio_sink,
              max_streams,
              resource)
    {}

    /// The media thread, first thing in each wake: the wake's instant of the gPTP time the media clock
    /// runs on. It is the "now" of the frames the reactor path receives until the next wake. A listener made with the
    /// constructor that takes a count reads that count until this is first called.
    void tell_gptp_wake(MediaGptpClock::time_point const wake) noexcept { last_gptp_ns_.tell(wake); }

    /// What accepted stream audio is handed to; nullptr = nothing.
    [[nodiscard]] auto audio_sink() const noexcept -> StreamRxAudioSink* { return audio_sink_; }

    /// Add an RX slot shaped by @p spec, constructing the kind-matching
    /// deserializer. Pending set_consume(), set_crf() and set_media_timestamps() registrations
    /// for spec.index are bound here (a media timestamp consumer only to an AM824 input).
    /// Errors: kind `other`, unknown rate, or more than MAX_ENTITY_STREAMS slots.
    [[nodiscard]] auto open_stream(StreamSpec const& spec) -> Status;

    /// AVB interface @p avb_interface's gPTP time less interface 0's, in nanoseconds: the presentation
    /// times of an input on that interface are moved by it onto interface 0's timeline when its pair's
    /// primary renders them. Interface 0's is 0; an index past the last is ignored. Any thread.
    void set_interface_time_offset(uint16_t avb_interface, int64_t offset_ns) noexcept;
    [[nodiscard]] auto interface_time_offset(uint16_t const avb_interface) const noexcept -> int64_t
    {
        return avb_interface < interface_time_offset_ns_.size()
            ? interface_time_offset_ns_.at(avb_interface).load(std::memory_order_acquire)
            : 0;
    }
    /// set_interface_time_offset() with the offset as the duration it is. Refused, changing nothing:
    /// invalid_argument for an index past the last, result_out_of_range for an offset past
    /// MAX_INTERFACE_TIME_OFFSET either way. What this refuses, the bare form leaves out.
    [[nodiscard]] auto set_interface_time_offset(uint16_t avb_interface, realtime::Nanoseconds offset) noexcept -> Status;
    /// interface_time_offset() as a duration: zero for an interface never told any.
    [[nodiscard]] auto interface_offset(uint16_t const avb_interface) const noexcept -> realtime::Nanoseconds
    {
        return realtime::Nanoseconds{interface_time_offset(avb_interface)};
    }

    /// What the listener holds (MemoryMap).
    void map_memory(nanoavb::MemoryMap& map, std::string_view at) const;

    /// Whether the inputs on AVB interface @p avb_interface may be rendered by their redundant pairs. An
    /// interface is usable until it is told otherwise. One that is not is still received, counted and
    /// handed to its own consumers, but its AVTPDUs are kept from the pairs: none of them is rendered,
    /// and none moves a pair's last presentation time, so the other network's carry on.
    ///
    /// It is for the time an interface's offset cannot be trusted (set_interface_time_offset): from a
    /// change of its grandmaster until the offset has caught up, a leg read by the old offset would
    /// look newer than the pair and silence the leg that is right. An index past the last is ignored.
    /// Any thread.
    void set_interface_usable(uint16_t avb_interface, bool usable) noexcept;
    /// Whether held AVB interface @p avb_interface's CRF inputs (set_interface_usable) still feed their pairs while the
    /// other input feeds none (Milan v1.3 8.3.2.1.3); with both legs held, the primary's does. Off by default: a held
    /// interface feeds no pair. An index past the last is ignored. Any thread.
    void set_interface_last_resort(uint16_t avb_interface, bool last_resort) noexcept;
    /// What set_interface_last_resort() last said of @p avb_interface; false past the last. Any thread.
    [[nodiscard]] auto interface_last_resort(uint16_t const avb_interface) const noexcept -> bool
    {
        return avb_interface < interface_last_resort_.size() &&
            interface_last_resort_.at(avb_interface).load(std::memory_order_acquire);
    }

    /// How long after its last AVTPDU with tu set a stream's timestamps are still kept from media clock
    /// recovery (Milan v1.3 4.4.2.3: the listener goes on free-wheeling "for an appropriate amount of
    /// time", long enough for it to have learnt of a grandmaster change the talker already follows).
    static constexpr avtp::Nanoseconds FREEWHEEL_AFTER_TU{500'000'000};
    /// A pair's other input that handed recovery no timestamp for this long is taken as not feeding it.
    static constexpr avtp::Nanoseconds PAIR_LEG_SILENT{50'000'000};

    /// Whether open CRF input @p stream_index's uncertain timestamps (tu set, and the free-wheel time after)
    /// still go to its consumer, for one that keeps its media clock continuous across a grandmaster change
    /// itself. Off by default: they are kept back and recovery free-wheels (Milan v1.3 4.4.2.3). A pair's
    /// consumer follows its primary's choice, and is handed an uncertain timestamp only while its other input
    /// feeds it none (Milan v1.3 8.3.2.1.3). False for an index not open. Any thread.
    auto follow_crf_through_uncertainty(uint16_t stream_index, bool follow) noexcept -> bool;
    /// Whether open CRF input @p stream_index follows its uncertain timestamps (false when not open).
    [[nodiscard]] auto crf_uncertainty_followed(uint16_t stream_index) const noexcept -> bool;
    /// The stream timeline the redundant pairs are rendered on stepped by @p step_ns (new minus old). After a backward
    /// step each CRF pair forgets its last presentation time at its first AVTPDU on the stepped timeline older than it,
    /// and goes on from it on either leg; AVTPDUs still on the old timeline (in flight, or the other leg's copies) leave
    /// the step to be followed. A forward step refuses nothing. The latest step is followed. Any thread.
    void notify_timeline_step(int64_t const step_ns) noexcept
    {
        timeline_step_ns_.store(step_ns, std::memory_order_relaxed);
        timeline_steps_.fetch_add(1, std::memory_order_release);
    }

    /// @p fn is told each time a timestamp of open input @p stream_index is kept from its media clock
    /// recovery consumer (set_crf, set_media_timestamps) because it is uncertain: its AVTPDU carries
    /// tu, or it is within FREEWHEEL_AFTER_TU of the last that did. A recovery that holds its rate
    /// then (CrfClockRecovery::make_hold) lets the media clock free-wheel, as Milan v1.3 4.4.2.3 asks.
    /// The timestamps are kept back whether or not anyone is told. False for an input not open.
    auto set_timestamp_hold(uint16_t stream_index, StreamHoldFn fn) -> bool;
    [[nodiscard]] auto interface_usable(uint16_t const avb_interface) const noexcept -> bool
    {
        return (avb_interface >= interface_held_.size()) || (!interface_held_.at(avb_interface).load(std::memory_order_acquire));
    }
    /// Whether @p slot's AVB interface is usable for its pair.
    [[nodiscard]] static auto leg_usable(ListenerStreamSlot const& slot) noexcept -> bool
    {
        return (slot.interface_held == nullptr) || (!slot.interface_held->load(std::memory_order_acquire));
    }
    /// Whether @p slot's AVB interface, held, may still feed its CRF pair (set_interface_last_resort).
    [[nodiscard]] static auto leg_last_resort(ListenerStreamSlot const& slot) noexcept -> bool
    {
        return slot.interface_last_resort != nullptr && slot.interface_last_resort->load(std::memory_order_acquire);
    }

    /// Size every input's presentation-margin histogram for a talker that
    /// presents @p presentation_offset_ns ahead (see
    /// StreamInputCounters::margin_histogram_config_for). Applies to the
    /// slots open now, which it resets, and to those opened later. Default 1 ms.
    void set_presentation_offset_ns(uint64_t presentation_offset_ns);

    /// set_presentation_offset_ns() with the offset as the length of time it is. Refused, changing
    /// nothing, for an offset below zero.
    [[nodiscard]] auto set_presentation_offset(realtime::Nanoseconds const presentation_offset) -> Status
    {
        if (presentation_offset < realtime::Nanoseconds::zero()) {
            return failure(std::errc::result_out_of_range);
        }
        set_presentation_offset_ns(static_cast<uint64_t>(presentation_offset.count()));
        return success();
    }

    /// Print each input's presentation-margin report (late/early counts,
    /// margin and lateness statistics, histogram) to stdout. Exit report.
    void print_timing() const;

    /// Ends of a drain's port cycle that the port refused since this was made (a receive ring not
    /// refilled, a port closed under the listener). The RX thread counted each and went on. Any thread.
    [[nodiscard]] auto cycle_ends_refused() const noexcept -> uint64_t
    {
        return cycle_ends_refused_.load(std::memory_order_relaxed);
    }

    /// Write each input's presentation-margin histogram as CSV to
    /// "<stem>-in<index><ext>" of @p path. Returns how many were written.
    auto write_margin_histogram_csvs(std::string const& path) const -> size_t;

    /// Re-shape @p spec.index's slot for @p spec, consumers and counters kept, AAF and AM824 interchangeable
    /// (Milan v1.2 Section 4.4.2.2). Reactor thread, under the slot's lock. Errors (slot unchanged): no
    /// such slot, a change to or from CRF, a format open_stream() refuses.
    [[nodiscard]] auto reformat_stream(StreamSpec const& spec) -> Status;

    /// Register a per-stream RX consumer for STREAM_INPUT @p stream_index:
    /// each decoded channel is delivered as floats with its reconstructed
    /// presentation time. Callable before or after the slot exists — the code
    /// is a menu, the model is the selection: an index the model never
    /// declares stays pending and inert (never an error). RX-thread callback. Reactor thread: it
    /// locks the slot, so never call it from a consumer.
    void set_consume(uint16_t stream_index, StreamConsumeFn fn);

    /// Register a per-stream CRF timestamp consumer for STREAM_INPUT
    /// @p stream_index (a CRF input slot). Same menu/selection + pending
    /// semantics as set_consume (never called from a consumer). RX-thread callback.
    void set_crf(uint16_t stream_index, StreamCrfFn fn);

    /// Register a media clock timestamp consumer for AM824 STREAM_INPUT @p stream_index: it is
    /// handed each valid avtp_timestamp with the sample it is of, the receive time, the mr bit and
    /// the source generation, as a CRF input's consumer is (CrfClockRecovery::make_counted_consumer).
    /// Callable before the input exists, as set_crf(): the consumer is kept for @p stream_index,
    /// open_stream() binds it when it opens an AM824 input there, and it stays inert for an input
    /// of any other kind; close_rx() keeps it for the next open_stream(). So a host that sets one
    /// before the kit's start() keeps the input, and the kit binds its stream recovery to it no
    /// more (AvbEntityKit::stream_recovery()). False, and nothing registered, for an open input
    /// at @p stream_index that is not AM824, or with no room left to keep it. RX-thread callback.
    [[nodiscard]] auto set_media_timestamps(uint16_t stream_index, StreamMediaTimestampFn fn) -> bool;

    /// Register the consumer of STREAM_INPUT @p stream_index's media clock timestamps, typed, for a CRF
    /// or an AM824 input alike: what set_crf() and set_media_timestamps() do for one of the two. An input
    /// has one such consumer, the last registered by any of the three. Callable before the input exists,
    /// as set_crf(): kept for @p stream_index until open_stream() opens a CRF or AM824 input there, and
    /// kept by close_rx() for the next. Errors, with nothing registered: not_supported for an open input
    /// of any other kind, no_buffer_space with no room left to keep it. RX-thread callback.
    [[nodiscard]] auto set_clock_timestamps(uint16_t stream_index, StreamClockFn fn) -> Status;

    /// How often the media clock that CRF input @p stream_index carries restarted or was disrupted:
    /// the toggles of mr in its AVTPDUs, its interruptions, and the times it was given a stream or
    /// lost the one it had. It is what the stream outputs that take their timestamps from the CRF
    /// stream have to follow (IEEE 1722-2025 4.7.4.4: such streams "shall toggle the mr bit if a
    /// disruption of the CRF stream occurs or if the mr bit in the CRF stream has been toggled";
    /// 10.4.3). A count that only grows; a CONNECT repeated for the stream the input is on adds
    /// nothing. nullopt for an index that is no open CRF input. Any thread.
    [[nodiscard]] auto crf_media_clock_events(uint16_t stream_index) const noexcept -> std::optional<uint32_t>;
    /// set_crf() for a consumer that accepts no source generation. Same semantics.
    template <typename Fn>
        requires(
            std::is_invocable_v<Fn&, uint64_t, uint16_t, int64_t, bool> &&
            (!std::is_invocable_v<Fn&, uint64_t, uint16_t, int64_t, bool, uint32_t>))
    void set_crf(uint16_t const stream_index, Fn fn)
    {
        set_crf(stream_index, StreamCrfFn{[fn = std::move(fn)](uint64_t ts, uint16_t index, int64_t rx, bool mr, uint32_t) mutable {
                    fn(ts, index, rx, mr);
                }});
    }

    /// The slot whose spec.index == @p stream_index (the STREAM_INPUT
    /// descriptor index == ACMP listener unique id), or nullptr.
    [[nodiscard]] auto slot_for(uint16_t stream_index) noexcept -> ListenerStreamSlot*;
    [[nodiscard]] auto slot_for(uint16_t stream_index) const noexcept -> ListenerStreamSlot const*;
    /// The first slot of @p kind, or nullptr.
    [[nodiscard]] auto slot_of(StreamKind kind) noexcept -> ListenerStreamSlot*;
    [[nodiscard]] auto slot_of(StreamKind kind) const noexcept -> ListenerStreamSlot const*;

    /// Receive from @p port (outliving this and the handler) joined to @p static_groups
    /// (only the first join's failure fails); add its drain handler to @p reactor, or
    /// with @p keep_handler, or on a single-threaded port, return it for the host to drive. Reactor thread.
    ///
    /// @p avb_interface: the AVB interface @p port is the stream port of, its inputs' frames received
    /// there and their groups joined there (interface 0 by default); one call per interface. A
    /// handler kept for the RX timer is drained with the others by drain_rx(); one handed to the
    /// reactor drains its own port.
    [[nodiscard]] auto attach_rx(
        StreamPort& port,
        std::span<ieee::Eui48 const> static_groups,
        net::MessageReactor& reactor,
        bool keep_handler = false,
        uint16_t avb_interface = 0) -> StatusValue<std::unique_ptr<net::Pollable>>;

    /// The reverse of open_stream and attach_rx: no slots, no port. Each
    /// slot's consumers go back to pending under their stream index, so the
    /// entity's next start() binds them again as it opens the streams - a
    /// consumer is registered once, at construction, not per run. One call
    /// from the owning entity's stop(), once whatever drains RX has stopped;
    /// a handler the reactor holds retires itself when the port closes.
    void close_rx() noexcept;
    /// Withdraw and leave what each input's connection declared and joined, before close_rx()
    /// discards the slots; the disconnects of a stop then find nothing left. Reactor thread.
    void release_connections(sm::TimePoint now);

    /// Told form. Non-blocking-drain every queued frame from the RX socket in
    /// one pass and process each via on_stream_rx_frame, all stamped with
    /// @p gptp_now (the caller's gPTP "now") and each told @p rx_now, the RX
    /// clock, at rx_start. The caller owns the tick: the dedicated SCHED_FIFO
    /// RX timer (stream_rx_rt_timer) passes its wake on both clocks
    /// (TimerWakeInfo actual_time / actual_raw), so a pass reads no clock at
    /// all and ingress is tallied against a time at most one tick stale.
    /// Returns the number of frames taken off the port this call, frames that
    /// were not AVTP included (for the RX-timer batch-size stat).
    auto drain_rx(realtime::GptpClock0::time_point gptp_now, net::RxTimePoint rx_now) -> size_t;

    /// The gPTP time the reactor path stamps RX frames with: the media-timer wake
    /// (last_gptp_ns_). The RT-timer path passes its own, fresher wake time instead.
    [[nodiscard]] auto current_gptp_ns() const noexcept -> int64_t { return last_gptp_ns_.load(std::memory_order_relaxed); }
    /// current_gptp_ns() as the time point it is: the media thread's latest wake, nothing before the
    /// first. Safe from any thread at any time, while the media thread tells: it is one or two loads
    /// of a 64-bit atomic and takes no lock of its own (WakeTime says what a load costs). What it
    /// gives is a wake that was told, whole.
    [[nodiscard]] auto last_gptp_wake() const noexcept -> std::optional<MediaGptpClock::time_point> { return last_gptp_ns_.last(); }

    /// Decode one received AVTP stream frame: match it to every slot whose
    /// connected stream_id it carries, those of its subtype's kind first, else
    /// each that has the stream, which refuses it (a frame of no stream is ignored);
    /// deserialize, update counters, and offer the accepted audio to the sink.
    /// @p gptp_now_ns is the gPTP receive time used for the deserialize anchor and the
    /// LATE/EARLY classification. Reactor/RX thread.
    ///
    /// @p gptp_now_ns is the receive time on the stream timeline (interface 0's gPTP time unless
    /// interface 0 was told an offset: set_interface_time_offset), whichever interface the frame came
    /// in on. The input's interface's offset is added, and that is the time its deserialize anchor,
    /// its LATE/EARLY classification and its own consumers are given.
    void on_stream_rx_frame(std::span<uint8_t const> frame, int64_t gptp_now_ns);
    /// @p slot's AVB interface's gPTP time less interface 0's, as last told.
    [[nodiscard]] static auto time_offset_of(ListenerStreamSlot const& slot) noexcept -> avtp::Nanoseconds;

    /// on_stream_rx_frame() told the receive time as avtp::Nanoseconds, a count
    /// on the stream's timeline that is never below zero.
    void on_stream_rx_frame(std::span<uint8_t const> frame, avtp::Nanoseconds const now) { on_stream_rx_frame(frame, now.count()); }

    /// The stream kind @p frame's AVTP subtype carries (other: none a listener receives).
    [[nodiscard]] static auto subtype_kind(std::span<uint8_t const> frame) noexcept -> StreamKind;
    /// Whether @p frame is for @p slot: it carries the slot's connected stream_id, whatever its subtype.
    [[nodiscard]] auto rx_slot_matches(ListenerStreamSlot const& slot, std::span<uint8_t const> frame) const -> bool;
    /// A received frame of subtype_kind() @p kind to each input of that kind that its stream is connected
    /// to (offer_frame). One stream may be connected to several inputs, and each of them is handed the frame.
    /// When no such input has the stream: the first input that has it, nullptr when none has.
    [[nodiscard]] auto offer_to_inputs_that_take(StreamKind kind, std::span<uint8_t const> frame, int64_t gptp_now_ns)
        -> ListenerStreamSlot*;
    /// A received frame that no input takes to each input from @p first on that its stream is connected
    /// to: receive_into() refuses it for each, which counts it and follows its sequence for itself.
    void offer_to_inputs_from(ListenerStreamSlot& first, StreamKind kind, std::span<uint8_t const> frame, int64_t gptp_now_ns);
    /// One received frame of @p slot's stream: counted and left unread while the input is stopped, else
    /// received (receive_into) on the slot's own interface's gPTP time. @p gptp_now_ns is the stream timeline's.
    void offer_frame(ListenerStreamSlot& slot, StreamKind kind, std::span<uint8_t const> frame, int64_t gptp_now_ns);
    /// @p frame, of subtype_kind() @p kind, into @p slot unless it is being re-shaped; another kind is counted
    /// rejected (tally_rejected_pdu). Reactor/RX thread.
    void receive_into(ListenerStreamSlot& slot, StreamKind kind, std::span<uint8_t const> frame, int64_t gptp_now_ns);
    /// One AM824 or AAF frame into @p slot (held under its guard) and its engaged @p ctx: checked,
    /// delivered, counted.
    void receive_am824(
        ListenerStreamSlot& slot, avtp::Am824StreamInputContext& ctx, std::span<uint8_t const> frame, int64_t gptp_now_ns);
    void receive_aaf(
        ListenerStreamSlot& slot, avtp::AafStreamInputContext& ctx, std::span<uint8_t const> frame, int64_t gptp_now_ns);
    /// One received CRF frame for @p slot (held under its guard): each timestamp to the CRF consumer
    /// with the receive time, and the AVTPDU into the input's counters as an AAF one is (Milan v1.3
    /// 5.3.8.10 asks Table 5.6 of each Stream Input). A CRF stream is a media-clock reference and carries no audio.
    void receive_crf(ListenerStreamSlot& slot, std::span<uint8_t const> frame, int64_t gptp_now_ns);
    /// The frame's CRF header when it is one of the input's format: its type,
    /// base frequency, pull and timestamp interval, and the timestamps a PDU
    /// of it carries. Any other frame is counted (rx_bad, FRAMES_RX and
    /// UNSUPPORTED_FORMAT), yields nullopt and reaches no consumer: a clock
    /// of another format is not this input's clock.
    [[nodiscard]] auto accepted_crf_pdu(ListenerStreamSlot& slot, std::span<uint8_t const> frame, int64_t gptp_now_ns)
        -> std::optional<avtp::CrfPdu>;
    /// The frame's CRF header when it is a CRF AVTPDU at all; nullopt for any other frame.
    [[nodiscard]] static auto parse_crf_frame(ListenerStreamSlot& slot, std::span<uint8_t const> frame)
        -> std::optional<avtp::CrfPdu>;
    /// Which of a CRF input's consumers an AVTPDU's timestamps go to: its own, and its pair's.
    struct CrfConsumers
    {
        bool own{false};
        bool pair{false};
    };
    /// The consumers @p slot's timestamps go to at @p now: both while @p trusted; while not, its own when it
    /// follows them (follow_crf_through_uncertainty), its pair's when the primary follows them and the
    /// pair's other input, on a usable interface, feeds it none.
    [[nodiscard]] static auto crf_consumers(ListenerStreamSlot const& slot, bool trusted, avtp::Nanoseconds now) noexcept
        -> CrfConsumers;
    /// deliver_crf_timestamps()' hand-on: the timestamps to @p consumers, each as @p window reads it
    /// (consumed_crf_timestamp).
    void hand_on_crf_timestamps(
        ListenerStreamSlot& slot,
        avtp::CrfPdu const& pdu,
        std::span<uint8_t const> timestamp_data,
        int64_t gptp_now_ns,
        CrfConsumers consumers,
        std::optional<CrfLeadWindow> const& window);
    /// Whether a timestamp of @p slot's AVTPDU, whose tu bit is @p tu, received at @p now on its
    /// interface's time, may feed media clock recovery: not one with tu set, and none for
    /// FREEWHEEL_AFTER_TU after the last that had it (IEEE 1722-2016 4.4.4.7, Milan v1.3 4.4.2.3).
    [[nodiscard]] static auto timestamps_trusted(ListenerStreamSlot& slot, bool tu, avtp::Nanoseconds now) noexcept -> bool;
    /// A timestamp of @p slot was kept back at @p now: its own recovery consumer is told to hold, and
    /// its pair's too unless the pair's other input is feeding it; a consumer that follows uncertain
    /// timestamps (follow_crf_through_uncertainty) is not told.
    static void hold_recovery(ListenerStreamSlot& slot, avtp::Nanoseconds now);
    /// Whether @p slot is its pair's primary input and a CRF timestamp of it, certain or not, arrived within
    /// PAIR_LEG_SILENT of @p timeline_now, the stream timeline's time: with both legs uncertain, it feeds the pair.
    [[nodiscard]] static auto primary_receiving(ListenerStreamSlot const& slot, avtp::Nanoseconds timeline_now) noexcept -> bool;
    /// Whether @p slot, an input of a pair, is feeding recovery at @p timeline_now, the stream
    /// timeline's time: its timestamps are not uncertain, and one went on within PAIR_LEG_SILENT.
    [[nodiscard]] static auto leg_feeding(ListenerStreamSlot const& slot, avtp::Nanoseconds timeline_now) noexcept -> bool;
    /// Whether @p slot, an input of a pair, delivers to the pair at @p timeline_now: it is feeding it (leg_feeding()),
    /// or receiving uncertain timestamps the pair follows (follow_crf_through_uncertainty).
    [[nodiscard]] static auto leg_delivering(ListenerStreamSlot const& slot, avtp::Nanoseconds timeline_now) noexcept -> bool;
    /// Whether @p slot's pair's other input comes first at @p now on @p slot's interface's time: a usable one feeding
    /// the pair or the primary receiving, and over a held @p slot while it delivers; with both held, the primary.
    [[nodiscard]] static auto peer_first(ListenerStreamSlot const& slot, avtp::Nanoseconds now) noexcept -> bool;
    /// The timestamps of an accepted CRF AVTPDU to the consumer with its mr bit and source generation,
    /// and the slot's packet and sample counts. Uncertain ones (timestamps_trusted) are counted and
    /// reach no consumer.
    void deliver_crf_timestamps(
        ListenerStreamSlot& slot,
        avtp::CrfPdu const& pdu,
        std::span<uint8_t const> timestamp_data,
        int64_t gptp_now_ns,
        std::optional<CrfLeadWindow> const& window = std::nullopt);
    /// An accepted CRF AVTPDU into the input's counters: sequence_num, mr and
    /// tu from its header, its first timestamp as an AAF AVTPDU's
    /// avtp_timestamp is taken (late, early, and the steady step of the media
    /// lock), the step judged at the stream's own rate: timestamps a PDU
    /// times the timestamp interval over the base frequency. Every CRF
    /// AVTPDU carries its timestamps, so each counts TIMESTAMP_VALID. After
    /// deliver_crf_timestamps().
    void tally_crf_pdu(
        ListenerStreamSlot& slot, avtp::CrfPdu const& pdu, int64_t gptp_now_ns, std::optional<CrfLeadWindow> const& window);
    /// A lock gained by an AVTPDU that crossed the input's loss of its stream is given up.
    void drop_lock_of_a_lost_stream(ListenerStreamSlot& slot);
    /// An accepted packet's audio to the timed sink raw, or decoded to the slot's consumer: its samples per channel.
    [[nodiscard]] auto deliver_am824(
        ListenerStreamSlot& slot,
        avtp::Am824StreamInputContext& ctx,
        avtp::Am824Pdu const& pdu,
        std::span<uint8_t const> audio,
        int64_t gptp_now_ns) -> uint64_t;
    [[nodiscard]] auto deliver_aaf(
        ListenerStreamSlot& slot,
        avtp::AafStreamInputContext& ctx,
        avtp::AafPdu const& pdu,
        std::span<uint8_t const> audio,
        int64_t gptp_now_ns) -> uint64_t;
    /// The float decode to the slot's consumer, then the timed sink: the samples per channel.
    [[nodiscard]] auto decode_am824(
        ListenerStreamSlot& slot,
        avtp::Am824StreamInputContext& ctx,
        avtp::Am824Pdu const& pdu,
        std::span<uint8_t const> audio,
        int64_t gptp_now_ns) -> uint64_t;
    [[nodiscard]] auto decode_aaf(
        ListenerStreamSlot& slot,
        avtp::AafStreamInputContext& ctx,
        avtp::AafPdu const& pdu,
        std::span<uint8_t const> audio,
        int64_t gptp_now_ns) -> uint64_t;
    /// An accepted audio packet counted.
    static void count_received(ListenerStreamSlot& slot, uint64_t samples);
    /// The decode of decode_am824() and decode_aaf() with the channels handed on as @p sources say:
    /// the samples per channel, and @p pts_first set to the packet's presentation time.
    [[nodiscard]] static auto decode_routed_am824(
        ListenerStreamSlot& slot,
        avtp::Am824StreamInputContext& ctx,
        avtp::Am824Pdu const& pdu,
        std::span<uint8_t const> audio,
        int64_t gptp_now_ns,
        InputChannelSources const& sources,
        uint64_t& pts_first) -> uint64_t;
    [[nodiscard]] static auto decode_routed_aaf(
        ListenerStreamSlot& slot,
        avtp::AafStreamInputContext& ctx,
        avtp::AafPdu const& pdu,
        std::span<uint8_t const> audio,
        int64_t gptp_now_ns,
        InputChannelSources const& sources,
        uint64_t& pts_first) -> uint64_t;
    /// The accepted AAF audio to the raw sink there is, for an input that hands its channels on
    /// as they are: at the opened width.
    void offer_aaf_to_sink_as_it_is(ListenerStreamSlot const& slot, std::span<uint8_t const> audio);
    /// The accepted AM824 audio to the raw sink, by the input's channel table when it has one.
    void offer_am824_to_sink(ListenerStreamSlot const& slot, std::span<uint8_t const> audio);
    /// @p audio, frames of @p carried samples each as long as @p silence, to the raw sink as
    /// frames of the slot's opened width by @p sources.
    void offer_routed_to_sink(
        ListenerStreamSlot const& slot,
        StreamAudioFormat format,
        std::span<uint8_t const> audio,
        uint16_t carried,
        std::span<uint8_t const> silence,
        InputChannelSources const& sources);

    /// True if @p frame belongs to the stream currently connected to STREAM_INPUT
    /// @p stream_index: the slot's published connection is set and the
    /// stream_id at offset 4 matches it. RX thread.
    [[nodiscard]] auto frame_is_for_listener(uint16_t stream_index, std::span<uint8_t const> frame) const -> bool;
    /// @p frame, an AVTPDU of @p slot's stream that the input does not take, is counted
    /// (tally_rejected_stream_input_packet): received, UNSUPPORTED_FORMAT, and its sequence_num and mr
    /// kept, read from where every version 0 stream header and the CRF header have them (IEEE 1722-2025
    /// 4.7.4, 10.4). A frame of another header version has neither there and is counted as received and
    /// unsupported alone. RX thread.
    void tally_rejected_pdu(ListenerStreamSlot& slot, std::span<uint8_t const> frame, int64_t gptp_now_ns);
    /// The source generation of @p pdu's timestamps: never 0, and a new one, not used before by this
    /// listener, for @p slot's first AVTPDU, after the input was given a stream (another, or its
    /// own again after losing it), or when the stream_id changed; so a change of stream may step
    /// it twice. A CONNECT repeated for the stream the input is on is the same talker and the same
    /// media clock: the source stays. RX thread.
    [[nodiscard]] auto crf_source_for(ListenerStreamSlot& slot, avtp::CrfPdu const& pdu) noexcept -> uint32_t;
    /// Where a CRF input's timestamps go besides its own consumer: to its pair's primary's, the times
    /// moved by @p offset_ns onto interface 0's timeline, under the pair's source.
    struct PairCrfDelivery
    {
        ListenerStreamSlot* to{nullptr};
        uint32_t source{0};
        int64_t offset_ns{0};
    };
    /// @p slot's pair's primary when its CRF AVTPDU, received at @p now on its interface's time, may go to the pair (a
    /// pair, a timestamp in @p timestamp_data, and a usable interface, or a held one as the last resort while the other
    /// input feeds the pair none: set_interface_last_resort); null otherwise.
    [[nodiscard]] static auto crf_pair_primary(
        ListenerStreamSlot const& slot, std::span<uint8_t const> timestamp_data, avtp::Nanoseconds now) noexcept
        -> ListenerStreamSlot*;
    /// A timeline step not yet followed by CRF pair @p primary followed at its AVTPDU at @p at spanning @p span
    /// (notify_timeline_step): its last presentation time forgotten when the AVTPDU is behind it on the stepped
    /// timeline, the step kept while the AVTPDU is on the old one. RX thread.
    void follow_timeline_step(ListenerStreamSlot& primary, avtp::Nanoseconds at, avtp::Nanoseconds span) noexcept;
    /// Whether CRF pair @p primary accepts an AVTPDU at @p at, spanning @p span, mr @p mr, a timeline step followed
    /// first (follow_timeline_step, take_newer_crf). RX thread.
    [[nodiscard]] auto accept_pair_crf(ListenerStreamSlot& primary, avtp::Nanoseconds at, avtp::Nanoseconds span, bool mr) noexcept
        -> bool;
    /// The PairCrfDelivery of @p slot's CRF AVTPDU @p pdu (timestamps @p timestamp_data), received at @p now
    /// on its interface's time: none for an input in no pair, or an AVTPDU the pair took already from the
    /// other network (Milan v1.3 8.3.2.1.3: the clock is recovered from whichever stream is active).
    [[nodiscard]] auto pair_crf_delivery(
        ListenerStreamSlot& slot, avtp::CrfPdu const& pdu, std::span<uint8_t const> timestamp_data, avtp::Nanoseconds now) noexcept
        -> PairCrfDelivery;
    /// crf_source_for() for the AVTPDU of stream @p stream_id, of any subtype. RX thread.
    [[nodiscard]] auto source_for(ListenerStreamSlot& slot, uint64_t stream_id) noexcept -> uint32_t;
    /// An AM824 AVTPDU whose timestamp moved the input's anchor (its timestamp_updates past
    /// @p anchors_before) to the input's media timestamp consumer, if it has one. RX thread.
    void deliver_media_timestamp(ListenerStreamSlot& slot, avtp::Am824Pdu const& pdu, int64_t gptp_now_ns, uint32_t anchors_before);
    /// An AM824 AVTPDU's audio delivered (deliver_am824()), and its timestamp to the media timestamp
    /// consumer if it moved the anchor: the samples it carried. RX thread.
    [[nodiscard]] auto take_am824_audio(
        ListenerStreamSlot& slot,
        avtp::Am824StreamInputContext& ctx,
        avtp::Am824Pdu const& pdu,
        std::span<uint8_t const> audio,
        int64_t gptp_now_ns) -> uint64_t;

    /// Update STREAM_INPUT counters for one received packet (delegates to the pure,
    /// unit-tested tally_stream_input_packet). See the entity-level doc for ts_sparse.
    void update_stream_input_counters(
        ListenerStreamSlot& slot,
        uint8_t seq,
        uint32_t avtp_ts,
        bool tv,
        bool tu,
        bool mr,
        bool format_ok,
        uint64_t samples_per_ch,
        bool ts_sparse,
        int64_t gptp_now_ns);

    /// Fill the GET_COUNTERS bitmap + values for a STREAM_INPUT index (true if it is
    /// one of our stream inputs). Control plane (AEM handler).
    [[nodiscard]] auto fill_stream_input_counters(uint16_t descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& out) const
        -> bool;

    /// The same as Milan v1.3 Table 5.13 has them: the slot's StreamInputIntervals,
    /// current(). True if it is one of our stream inputs. Reactor thread.
    [[nodiscard]] auto fill_interval_stream_input_counters(
        uint16_t descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& out) const -> bool;

    /// End STREAM_INPUT @p descriptor_index's observation interval
    /// (StreamInputIntervals::fold), a stopped input's lock dropped first with
    /// no interruption: true when a value changed. Reactor thread.
    [[nodiscard]] auto fold_input_counters(uint16_t descriptor_index) -> bool;

    /// The input became bound: zero its Milan counters (Milan v1.3 Section
    /// 5.3.8.10). Reactor thread.
    void reset_input_counters(uint16_t descriptor_index);

    /// Our listener connected to a remote talker: reserve via MSRP (Listener Ready)
    /// and join the talker's stream group on the RX socket -- when the
    /// destination is a multicast address (IEEE 1722.1-2021 8.2.1.13); a
    /// unicast or zero destination joins nothing. A slot contributes one
    /// MSRP attachment per stream it holds and one membership per group: a
    /// repeated connect of the same stream re-declares nothing, and of the
    /// same group keeps the one membership. What was declared and joined is
    /// recorded in the slot's ListenerConnection. Wired as the acmp_listener
    /// connect callback, told that handler's time. Reactor thread.
    ///
    /// @p only is a Milan sink's: the destination address and VLAN it
    /// probed. Its Listener declaration then follows that Talker attribute
    /// alone (MsrpHandler::listener_attach). An IEEE 1722.1 connection names
    /// none and follows any Talker attribute of its StreamID.
    void on_listener_connected(
        uint16_t stream_index,
        ieee::Eui64 const& stream_id,
        ieee::Eui48 dest_mac,
        sm::TimePoint now,
        std::optional<nanoavb::TalkerMatch> const& only = std::nullopt);

    /// Our listener disconnected: withdraw the MSRP reservation and leave the
    /// group the slot's ListenerConnection records, not what the ACMP state
    /// machine holds (cleared by then). Wired as the acmp_listener disconnect
    /// callback, told that handler's time; @p why counts STREAM_INTERRUPTED or not.
    void on_listener_disconnected(uint16_t stream_index, sm::TimePoint now, StreamInputLoss why);

    /// The group a listener joins for a talker destination: the address when
    /// it is multicast, nothing otherwise (8.2.1.13).
    [[nodiscard]] static auto group_to_join(ieee::Eui48 dest_mac) noexcept -> std::optional<ieee::Eui48>;
    /// Attach (nullptr detaches) the timed raw sink offered every accepted AM824/AAF packet with its
    /// presentation time; a stream with no StreamConsumeFn is then not decoded to float.
    /// Set before streams flow; the RX thread reads it.
    void set_timed_audio_sink(StreamRxTimedAudioSink* sink) noexcept { timed_sink_ = sink; }

    /// The stopped state of STREAM_INPUT @p stream_index (Milan v1.3 5.3.8.7;
    /// STOP_STREAMING, or a bind with STREAMING_WAIT): while it is set every
    /// AVTPDU of the input's stream is discarded unread. Nothing is decoded,
    /// no consumer is called, and the counters see it as
    /// tally_discarded_stream_input_packet() has it. The connection, the MSRP
    /// Listener declaration and the group membership stay as they are: a
    /// stopped input is still bound and still reserves. Kept by stream index,
    /// so it outlives close_rx() and open_stream(). Reactor thread; the RX
    /// thread reads it for each frame.
    void set_stream_stopped(uint16_t stream_index, bool stopped) noexcept;
    [[nodiscard]] auto stream_stopped(uint16_t const stream_index) const noexcept -> bool
    {
        return (stream_index < stream_stopped_.size()) && stream_stopped_[stream_index].load(std::memory_order_acquire);
    }

    /// The format STREAM_INPUT @p stream_index receives from now on, as a
    /// SET_STREAM_FORMAT named it (Milan v1.3 5.3.8.1). An AAF input takes
    /// any format aaf_input_can_take() accepts: another channel count, the
    /// rest as it was opened. Every input takes the format word it was
    /// opened with, which changes nothing. True when taken; false, with the
    /// input as it was, for an input that is not open or a format it cannot
    /// be brought to.
    ///
    /// The input keeps the width it was opened with towards what it feeds.
    /// Its consumers are handed every channel a narrower stream does not
    /// carry as silence, and the raw audio sink gets frames of the opened
    /// channel count: zero in the channels the stream lacks, and without
    /// the channels beyond that count.
    ///
    /// Kept by stream index, so it outlives close_rx() and open_stream().
    /// Reactor thread; the RX thread takes the change up at the next AVTPDU
    /// of the input.
    [[nodiscard]] auto set_stream_format(uint16_t stream_index, uint64_t format_word) noexcept -> bool;
    /// Have STREAM_INPUT @p stream_index hand its audio on as @p sources say (Milan v1.3
    /// 5.3.10.1): channel k of what its consumers and the raw audio sink get is channel
    /// sources[k] of the stream, and silence where that is NO_SOURCE_CHANNEL or a channel the
    /// stream does not carry. Until it is called an input hands its channels on as they are,
    /// which is also what a table of channel k from channel k does. The input keeps its opened
    /// width, as under set_stream_format().
    ///
    /// Kept by stream index, so it outlives close_rx() and open_stream(). Reactor thread; the RX
    /// thread follows it from the next AVTPDU of the input, which may be handed on with some
    /// channels by the old table and some by the new.
    void set_channel_sources(uint16_t stream_index, InputChannelSources const& sources) noexcept;
    /// The table set_channel_sources() gave the input; nullopt while its channels go on as they are.
    [[nodiscard]] auto channel_sources(uint16_t stream_index) const noexcept -> std::optional<InputChannelSources>;
    /// Whether set_stream_format() would take @p format_word for the input.
    [[nodiscard]] auto can_take_stream_format(uint16_t stream_index, uint64_t format_word) const noexcept -> bool;
    /// The format word the input receives: the one set, else the one it was
    /// opened with; 0 for an input that is not open.
    [[nodiscard]] auto stream_format(uint16_t stream_index) const noexcept -> uint64_t;

    //
    // A listener stream received beside the stream port (docs/ENTITY_CONSTRUCTION_KIT.md)
    //

    /// What a STREAM_INPUT receives, as a data plane beside the port that receives its stream needs it.
    struct InputState
    {
        uint64_t stream_id{0};  ///< the stream whose frames it receives (frame_is_for_listener()); 0: none
        bool stopped{false};    ///< its AVTPDUs discarded unread (set_stream_stopped())
        uint64_t format{0};     ///< the format in force (stream_format())
    };
    /// Called on the reactor thread with an open input's InputState at open_stream(), at each change and, stream ID 0,
    /// at close_rx(). A later install replaces an earlier one; it must not throw. The data plane discards an AAF AVTPDU
    /// not of the format itself, counted UNSUPPORTED_FORMAT (Milan v1.3 4.4.2.2).
    using InputChangedFn = sg14::inplace_function<void(uint16_t stream_index, InputState const& state), 32>;
    /// The consumers set_on_input_changed() holds, each in its own place, told in place order.
    static constexpr size_t INPUT_CHANGED_CONSUMERS = 2;
    /// @p fn in place @p consumer (0 unless several parts of an entity follow the inputs); a place past
    /// INPUT_CHANGED_CONSUMERS is ignored. Reactor thread.
    void set_on_input_changed(InputChangedFn fn, size_t const consumer = 0) noexcept
    {
        if (consumer < on_input_changed_.size()) {
            on_input_changed_[consumer] = std::move(fn);
        }
    }
    /// STREAM_INPUT @p stream_index's InputState now; nullopt for an input that is not open. Reactor thread.
    [[nodiscard]] auto input_state(uint16_t stream_index) const noexcept -> std::optional<InputState>;
    /// The data plane received @p counts of STREAM_INPUT @p stream_index, @p samples frames accepted: added to its counters
    /// and telemetry; false for no such input. One thread, while the port receives none of it and never across
    /// open_stream() or close_rx() (it walks the slots), at least twice an observation interval: none reported is silence.
    [[nodiscard]] auto notify_offload_received(uint16_t stream_index, StreamInputCounts const& counts, uint64_t samples) noexcept
        -> bool;
    /// Every CRF input locks only on AVTPDUs whose first timestamp lies within @p window of its receipt on gPTP time
    /// (crf_stamp_lead), checked at each. None (the default): the step alone decides. One writer thread; the RX
    /// thread reads it once an AVTPDU.
    void set_crf_lead_window(std::optional<CrfLeadWindow> const& window) noexcept { crf_lead_window_.store(window); }
    /// The owner of STREAM_INPUT @p stream_index says of its media clock @p verdict (set_stream_input_lock_verdict), such
    /// as whether the clock domain that selects it has locked from it. Accepted until told otherwise, across connections:
    /// the owner ends a verdict. A redundant pair holds its clock while either member is locked (Milan v1.3 Section
    /// 8.3.2.1.3), so refuse both. False for no such input. Reactor thread, never across open_stream().
    [[nodiscard]] auto notify_media_lock_verdict(uint16_t stream_index, MediaLockVerdict verdict) noexcept -> bool;
    /// Whether CRF input @p stream_index's newest timestamp, widened under a 32-bit lead window, had other high bits
    /// than its receipt's: a talker that sign-extends gPTP's seconds. Nullopt for no such CRF input. Any thread.
    [[nodiscard]] auto crf_high_bits_differ(uint16_t stream_index) const noexcept -> std::optional<bool>;

    /// Install the reactor-thread logger for connect/disconnect status lines.
    void set_logger(logging::Logger const log) noexcept { logger_ = log; }

    /// The stream input whose connection is on @p stream_id (what on_listener_connected() attached), or nullopt.
    /// Reactor thread.
    [[nodiscard]] auto input_connected_to(tsn::StreamId const& stream_id) const noexcept -> std::optional<uint16_t>;
    /// Reactor thread: MSRP moved the declaration of the input on @p stream_id, because its talker's registration
    /// changed (MsrpHandler's on_listener_state_change). A status line says where the input stands now: the
    /// line of its connect says only where it stood then, and an input that connected ahead of its talker's
    /// Advertise would read "not Ready yet" for good. The input spoken of, or nullopt when none is on the stream.
    auto on_listener_reservation_changed(tsn::StreamId const& stream_id, nanoavb::ListenerReservationState state)
        -> std::optional<uint16_t>;

    /// Join @p group on the RX port; the group held on success, nothing
    /// when there is no group, no port, or the join failed.
    /// On the stream port of AVB interface @p avb_interface; nothing without one.
    auto join_group(std::optional<ieee::Eui48> group, uint16_t avb_interface) -> std::optional<ieee::Eui48>;
    void leave_group(std::optional<ieee::Eui48> group, uint16_t avb_interface);
    /// The port of AVB interface @p avb_interface, null without one.
    [[nodiscard]] auto port_of(uint16_t avb_interface) const noexcept -> StreamPort*;
    /// Bring @p held to @p stream_id and @p group: one membership per slot,
    /// the old declaration withdrawn when the stream changes.
    void take_connection(
        ListenerConnection& held, ieee::Eui64 const& stream_id, std::optional<ieee::Eui48> group, sm::TimePoint now);
    void release_connection(ListenerConnection& held, sm::TimePoint now);
    /// Declare @p stream_id to MSRP, following @p only when it names a
    /// Talker attribute; true when the reservation is Ready.
    auto attach_ready(
        uint16_t avb_interface, ieee::Eui64 const& stream_id, sm::TimePoint now, std::optional<nanoavb::TalkerMatch> const& only)
        -> bool;
    /// What an attach left short, logged: the input not attached at all, or
    /// attached with its Listener waiting for a record in the MSRP table.
    void log_attach_shortfall(
        uint16_t avb_interface, ieee::Eui64 const& stream_id, StatusValue<nanoavb::ListenerReservationState> const& result);
    /// The declaration already standing for @p stream_id follows @p only from
    /// now on (MsrpHandler::listener_follow); true when the reservation is
    /// Ready under it.
    auto follow_ready(
        uint16_t avb_interface, ieee::Eui64 const& stream_id, sm::TimePoint now, std::optional<nanoavb::TalkerMatch> const& only)
        -> bool;
    /// Declare @p stream_id when @p held is not on it yet. A slot already on
    /// it attaches nothing again; its standing declaration is told what to
    /// follow, so a connection that names another Talker attribute than the
    /// last one (a sink that settled again on another destination address or
    /// VLAN) is not left Ready for the attribute it no longer receives. True
    /// when the reservation is Ready.
    auto attach_or_held_ready(
        ListenerConnection const& held,
        ieee::Eui64 const& stream_id,
        sm::TimePoint now,
        std::optional<nanoavb::TalkerMatch> const& only) -> bool;
    /// Whether @p frame (an AVTPDU) carries the stream @p slot has published
    /// as its connection; false for a frame too short to carry one. RX thread.
    [[nodiscard]] static auto slot_receives(ListenerStreamSlot const& slot, std::span<uint8_t const> frame) -> bool;
    /// The stream the slot now receives, for the RX thread, and whether a Milan sink settled on it.
    void publish_connection(ListenerStreamSlot& slot, ieee::Eui64 const& stream_id, bool settled);
    /// @p slot receives the frames of @p stream_id (0: none) from now on, told to on_input_changed_ when that moved.
    void publish_rx_stream(ListenerStreamSlot& slot, uint64_t stream_id) noexcept;
    /// on_input_changed_ told @p slot's InputState, if set.
    void notify_input_changed(ListenerStreamSlot const& slot) const noexcept;
    /// @p counts of a stopped @p slot, or one with no stream: no lock gained, and only a stopped one's dropped.
    void count_offload_idle(ListenerStreamSlot& slot, StreamInputCounts const& counts) noexcept;
    /// @p slot's telemetry for a report of @p counts and @p samples: its AVTPDUs accepted and refused, its samples.
    static void count_offload_delivered(ListenerStreamSlot& slot, StreamInputCounts const& counts, uint64_t samples) noexcept;
    /// The status line of a connect: log_settled with a match, log_connected without.
    void log_attached(uint16_t stream_index, ieee::Eui48 dest_mac, std::optional<nanoavb::TalkerMatch> const& only, bool ready);
    void log_connected(uint16_t stream_index, ieee::Eui48 dest_mac, bool ready, bool joined);
    /// The same for a Milan sink: it settled on what it probed.
    void log_settled(uint16_t stream_index, nanoavb::TalkerMatch const& probed, bool ready, bool joined);
    /// Make the slot's AAF context again when the format set for its input
    /// is not the one the context was made for. RX thread.
    void follow_stream_format(ListenerStreamSlot& slot);
    /// The slot's AAF context for @p format, new: no stream state carried over.
    static void make_aaf_context(ListenerStreamSlot& slot, StreamFormatFields const& format);
    /// The format the slot's AAF frames must have: the one set (follow_stream_format), else as opened.
    [[nodiscard]] static auto received_format(ListenerStreamSlot const& slot) noexcept -> StreamFormatFields;
    /// The accepted AAF audio to the raw sink, as frames of the channel count
    /// the input was opened with (see set_stream_format).
    void offer_aaf_to_sink(ListenerStreamSlot const& slot, std::span<uint8_t const> audio);

    /// As defer_crf(), for set_clock_timestamps(), in place of what was kept of either other form; false when there is no room.
    [[nodiscard]] auto defer_clock(uint16_t stream_index, StreamClockFn fn) -> bool;
    /// The media clock timestamp consumers kept for @p slot, newly opened, into it.
    void bind_pending_clock(ListenerStreamSlot& slot);
    /// The inputs' set_clock_timestamps() consumers, as they close, kept for the next at their index.
    void keep_clock_consumers();
    /// Move a pending set_consume registration into its newly-opened slot.
    void bind_pending_consume(ListenerStreamSlot& slot);
    /// Keep a registration for a slot that does not exist (yet, or any more)
    /// under its stream index, replacing one already kept for that index.
    void defer_consume(uint16_t stream_index, StreamConsumeFn fn);
    void defer_crf(uint16_t stream_index, StreamCrfFn fn);
    /// As defer_crf(); false when there is no room to keep it.
    [[nodiscard]] auto defer_media_timestamps(uint16_t stream_index, StreamMediaTimestampFn fn) -> bool;
    /// Build @p slot's deserializer for @p spec: what open_stream and
    /// reformat_stream share. Errors as open_stream's.
    [[nodiscard]] static auto shape(ListenerStreamSlot& slot, StreamSpec const& spec) -> Status;
    /// Apply @p spec to the newly shaped @p slot, bind its pending callbacks and tell the input hook.
    void begin_slot(ListenerStreamSlot& slot, StreamSpec const& spec);
    /// Re-shape @p slot for @p spec through a trial, swapped in under the slot's guard; a new format is told.
    [[nodiscard]] auto reshape(ListenerStreamSlot& slot, StreamSpec const& spec) -> Status;
    /// Move @p trial's deserializers and @p spec's format into @p slot. Under the guard.
    static void adopt_shape(ListenerStreamSlot& slot, ListenerStreamSlot const& trial, StreamSpec const& spec) noexcept;
    /// Receive one frame told @p rx_now (false: none queued): through rx_buf_ on a serialized
    /// port, else in place (rawnet's sides share nothing; a single-threaded port has one user).
    [[nodiscard]] auto receive_one(StreamPort& port, int64_t gptp_now_ns, net::RxTimePoint rx_now) -> bool;
    /// One frame decoded where the port holds it, then released: false when none was queued.
    [[nodiscard]] auto receive_in_place(StreamPort& port, int64_t gptp_now_ns, net::RxTimePoint rx_now) -> bool;
    /// One frame out of the port into rx_buf_: the AVTPDU length, 0 for a
    /// frame that was not AVTP (read and released all the same), nullopt
    /// when nothing was queued. Holds the port guard for exactly that - the
    /// decode happens outside it. @p rx_now is the RX clock drain_rx was told.
    [[nodiscard]] auto take_rx_frame(StreamPort& port, net::RxTimePoint rx_now) -> std::optional<size_t>;
    /// The handler that drains @p port for attach_rx(), with @p static_groups joined; a group the
    /// port would not join is warned of, since its frames will not arrive.
    [[nodiscard]] auto make_rx_handler(StreamPort& port, std::span<ieee::Eui48 const> static_groups, uint16_t avb_interface)
        -> std::unique_ptr<StreamRxHandler>;
    /// One pass over the frames queued on AVB interface @p avb_interface's port (drain_rx's per port).
    auto drain_port(uint16_t avb_interface, realtime::GptpClock0::time_point gptp_now, net::RxTimePoint rx_now) -> size_t;
    /// The frames of one pass, up to MAX_DRAIN_PER_CALL, each told @p rx_now
    /// and stamped @p gptp_now_ns: how many the port gave.
    [[nodiscard]] auto drain_frames(StreamPort& port, int64_t gptp_now_ns, net::RxTimePoint rx_now) -> size_t;
    /// One drain_rx pass is one port cycle: begin resets the XDP backend's
    /// per-cycle receive budget, end refills its ring. Each under the guard.
    static void begin_port_cycle(StreamPort& port);
    void end_port_cycle(StreamPort& port);
    /// Ends of a port's cycle the port refused (cycle_ends_refused), counted by the RX thread.
    std::atomic<uint64_t> cycle_ends_refused_{0};
    /// Where @p frame's AVTPDU lies (at most rx_buf_'s size), empty for a frame that is not AVTP.
    [[nodiscard]] auto avtpdu_of(std::span<uint8_t const> frame) const noexcept -> std::span<uint8_t const>;
    /// The AVTPDU of @p frame into rx_buf_: its length, 0 for a frame that is not AVTP.
    [[nodiscard]] auto copy_avtpdu(std::span<uint8_t const> frame) -> size_t;
    /// Frames per drain_rx call at most, so a flood cannot pin the RX thread.
    static constexpr size_t MAX_DRAIN_PER_CALL = 256;

    // --- References / collaborators (bound at construction) --------------------
    uint32_t lock_tolerance_ns_;  ///< MEDIA_LOCKED step tolerance
    /// Margin histogram range for new slots (set_presentation_offset_ns).
    stats::AtomicHistogramConfig margin_histogram_config_{
        StreamInputCounters::margin_histogram_config_for(StreamInputCounters::DEFAULT_PRESENTATION_OFFSET_NS)};
    nanoavb::NanoAvbComponents& components_;  ///< for acmp_listener (connection state) + msrp_handler (reservation)
    WakeTime<MediaGptpClock> last_gptp_ns_;
    /// Told what each input receives (set_on_input_changed). Reactor thread.
    std::array<InputChangedFn, INPUT_CHANGED_CONSUMERS> on_input_changed_{};
    /// Where accepted listener audio goes (today the WAN tunnel). The listener does
    /// not know what the sink does with it. Nullable.
    StreamRxAudioSink* audio_sink_{nullptr};
    /// Timestamped raw sink (a host that moves the bytes undecoded). Nullable.
    StreamRxTimedAudioSink* timed_sink_{nullptr};
    itc::SeqlockValue<std::optional<CrfLeadWindow>> crf_lead_window_{};  ///< set_crf_lead_window()
    /// Each AVB interface's stream port (attach_rx), null where none is attached; also used to join and
    /// leave a remote talker's stream group on connect/disconnect. Borrowed.
    std::array<StreamPort*, nanoavb::MAX_AVB_INTERFACES> ports_{};
    /// Each AVB interface's gPTP time less interface 0's (set_interface_time_offset).
    std::array<std::atomic<int64_t>, nanoavb::MAX_AVB_INTERFACES> interface_time_offset_ns_{};
    /// Each AVB interface held out of the redundant pairs (set_interface_usable: false holds it).
    std::array<std::atomic<bool>, nanoavb::MAX_AVB_INTERFACES> interface_held_{};
    /// Each AVB interface whose CRF inputs feed their pairs while held, as the last resort (set_interface_last_resort).
    std::array<std::atomic<bool>, nanoavb::MAX_AVB_INTERFACES> interface_last_resort_{};
    std::atomic<uint32_t> timeline_steps_{0};   ///< notify_timeline_step()'s steps, counted
    std::atomic<int64_t> timeline_step_ns_{0};  ///< the latest of them, ns
    /// @p slot's AVB interface's time offset and held flag, for the RX thread to read.
    void bind_interface_state(ListenerStreamSlot& slot) noexcept;
    /// A newly opened input @p slot joins its redundant peer, when that is open, as a pair (Milan v1.3
    /// 8.2.5, Annex D): both inputs' AVTPDUs are rendered by the primary's consumers, each once.
    void link_pair(ListenerStreamSlot& slot);
    /// @p slot and @p peer are one pair from here on: each knows the other, and both the primary.
    static void join_pair(ListenerStreamSlot& slot, ListenerStreamSlot& peer) noexcept;
    /// Reactor-thread connect/disconnect logging (nullable).
    std::optional<logging::Logger> logger_{};
    /// Receive scratch for drain_rx: one AVTPDU copied out of the port's slot. 2 KB
    /// covers a full AVB stream frame; drain_rx is single-threaded so one buffer is enough.
    static constexpr size_t RX_FRAME_OCTETS = 2048;
    std::array<uint8_t, RX_FRAME_OCTETS> rx_buf_{};

    /// Per-stream stopped states (see set_stream_stopped).
    std::array<std::atomic<bool>, MAX_ENTITY_STREAMS> stream_stopped_{};
    /// Per-stream format words (see set_stream_format); 0 = as opened.
    std::array<std::atomic<uint64_t>, MAX_ENTITY_STREAMS> stream_format_{};
    /// Per-stream channel tables (see set_channel_sources): read only while the stream's
    /// channels_routed_ is set.
    std::array<std::array<std::atomic<uint8_t>, MAX_ROUTED_CHANNELS>, MAX_ENTITY_STREAMS> channel_source_{};
    std::array<std::atomic<bool>, MAX_ENTITY_STREAMS> channels_routed_{};
    /// Room for one AVTPDU's audio widened for the sink: 24 samples of 16
    /// channels of 32 bits, the largest Milan frame an input here is opened for.
    static constexpr size_t SINK_SCRATCH_OCTETS = 2048;

    // --- Owned RX state --------------------------------------------------------
    /// The RX slots (atomics inside: constructed in place, never moved/erased).
    nanoavb::ModelSlots<ListenerStreamSlot> slots_;
    /// The room a received frame is copied in (map_memory).
    void map_receive_rooms(nanoavb::MemoryMap& map, std::string_view at) const;

    /// Consume registrations made before their slot exists (bound in
    /// open_stream; indexes the model never declares stay here, inert).
    struct PendingConsume
    {
        uint16_t stream_index{0};
        StreamConsumeFn fn{};
    };
    sg14::inplace_vector<PendingConsume, MAX_ENTITY_STREAMS> pending_consume_{};
    struct PendingCrf
    {
        uint16_t stream_index{0};
        StreamCrfFn fn{};
    };
    sg14::inplace_vector<PendingCrf, MAX_ENTITY_STREAMS> pending_crf_{};
    /// What set_media_timestamps() or set_clock_timestamps() left for an index: an index keeps one of
    /// the two, the later.
    struct PendingClock
    {
        uint16_t stream_index{0};
        std::variant<std::monostate, StreamMediaTimestampFn, StreamClockFn> fn{};
    };
    /// @p fn kept for @p stream_index in place of what was; false when there is no room.
    template <typename Fn>
    [[nodiscard]] auto keep_clock(uint16_t stream_index, Fn fn) -> bool;
    sg14::inplace_vector<PendingClock, MAX_ENTITY_STREAMS> pending_clock_{};
    /// The last source generation source_for() handed out, over every slot: it outlives
    /// close_rx() and open_stream(), so a consumer kept across them sees a new source. RX thread.
    uint32_t crf_sources_{0};
};

}  // namespace statusbar::avb_entity
