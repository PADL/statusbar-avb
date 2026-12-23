#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_talker_streams.hpp
/// @brief TalkerStreams — the local AVB stream TX path.
///
/// Borrows the StreamPort it transmits on and owns N per-stream TX slots
/// (each holding the kind-matching AM824/AAF/CRF serializer shaped by its
/// StreamSpec), the TX
/// packet counters, and the TX-capture recorder. Runs on the SCHED_FIFO
/// media-timer thread (called from the entities' process_audio). Reads the
/// entity's config / media clock / audio buffer / gPTP-now through references
/// bound at construction.
///
/// Entity Construction Kit phase 1: the stream table is no longer three named
/// AM824/AAF/CRF slots — it is a vector of slots derived from the blob's
/// STREAM_OUTPUT descriptors (see avb_entity_stream_spec.hpp), so an entity's
/// TX shape follows its declarative model instead of per-entity C++ enums.

#include "statusbar/avb_entity/avb_entity_aaf_reframe.hpp"
#include "statusbar/avb_entity/avb_entity_held_frames.hpp"
#include "statusbar/avb_entity/avb_entity_port_refusals.hpp"
#include "statusbar/avb_entity/avb_entity_stream_port.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_wake_time.hpp"
#include "statusbar/avb_entity/tx_pcap_recorder.hpp"
#include "statusbar/avtp/avtp_aaf_stream_output.hpp"
#include "statusbar/avtp/avtp_am824_stream_output.hpp"
#include "statusbar/avtp/avtp_crf_stream_output.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/ieee/ieee_protocols.hpp"
#include "statusbar/itc/itc_message_pipe.hpp"
#include "statusbar/itc/itc_seqlock_value.hpp"
#include "statusbar/itc/itc_spin_lock.hpp"
#include "statusbar/nanoavb/nanoavb_base.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/net/net_rawnet.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/status/status.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

namespace statusbar::avb_entity {

/// The subset of an entity config that TalkerStreams needs, passed by value so any
/// talker entity (96 kHz or 48 kHz) can drive the shared TX path without depending on
/// a concrete entity config. Destructured at the call site (mirrors ListenerStreams).
struct TalkerStreamsConfig
{
    uint32_t sample_rate;  ///< the media clock's rate (Hz), e.g. 96000 or 48000: transmit_if_due's streams'
    uint16_t vlan_id;      ///< AVB VLAN id
    uint8_t stream_pcp;    ///< AVB priority code point
    /// The largest AVTPDU a frame held for its departure carries on each AVB interface: what the
    /// model's outputs there send (largest_talker_frames); 0 holds none on that interface, and its
    /// frames go when they are made. Not given, each interface has room for the longest AVTPDU any
    /// stream makes, LONGEST_HELD_AVTPDU.
    std::optional<std::array<uint16_t, nanoavb::MAX_AVB_INTERFACES>> held_frame_octets{};
    /// The longest AVTPDU the model's outputs make: the room the media thread builds each one in. Not
    /// given, the room is LONGEST_HELD_AVTPDU, the longest AVTPDU any stream makes.
    std::optional<uint16_t> frame_octets{};
};

/// One TX stream slot: the StreamSpec that shaped it, its destination MAC,
/// its serializer (exactly one of am824/aaf/crf engaged, per spec.format.kind),
/// and its counters. AAF slots also own their reframe FIFO (the media clock is
/// gPTP-paced, so a wake yields a variable sample count; AAF must emit
/// constant-size blocks).
struct TalkerStreamSlot
{
    StreamSpec spec{};
    ieee::Eui48 dest_mac{};
    uint64_t tx_packets{0};
    /// AAF: sample frames per AVTPDU, the block the reframer emits and the
    /// count every frame carries (aaf_samples_per_pdu of the spec).
    uint16_t aaf_samples{0};
    /// CRF: the media-clock sample index the next PDU's first timestamp is
    /// owed at, or nothing while none is scheduled (gate closed, or not yet
    /// opened). PDUs are spaced timestamps_per_packet x stride samples apart
    /// in the media clock, whatever the wake cadence (crf_schedule).
    std::optional<uint64_t> crf_due{};
    std::optional<avtp::Am824StreamOutputContext> am824{};
    std::optional<avtp::AafStreamOutputContext> aaf{};
    std::optional<avtp::CrfStreamOutputContext> crf{};
    std::optional<AafReframer> reframer{};
    /// The mr bit the stream sends (IEEE 1722-2016 Clauses 4.4.4.3, 10.4.3). Media thread.
    bool mr{false};
    /// AVTPDUs still to send before mr may toggle again (TalkerStreams::MR_HOLD_PDUS). Media thread.
    uint8_t mr_hold{0};
    /// The media clock restart requests mr has followed (toggle_media_clock_restart), counted once for a
    /// redundant pair (TalkerStreams::mr_requests_for_slot). Media thread.
    uint32_t mr_requests_seen{0};
    /// The media clock's re-anchors mr has followed (MediaClockGenerator::step_count), from the
    /// first AVTPDU on. Media thread.
    std::optional<uint64_t> media_clock_steps{};
    /// The restart requests and media clock re-anchors this stream's next AVTPDU follows, pinned by
    /// TalkerStreams::copy_numbering so a redundant pair's legs decide mr alike; none: read as it is made.
    /// Media thread.
    std::optional<std::pair<uint32_t, uint64_t>> restarts_pinned{};
    /// Withholds refused by the guard while the stream was re-shaped (TalkerStreams::withhold_audio_raw), numbered
    /// before its next AVTPDU. Media thread.
    uint32_t withholds_owed{0};
    /// Their frames, which the sample count (an AM824 stream's DBC) moves by when they are numbered. Media thread.
    uint32_t owed_frames{0};
};

/// What TalkerStreams::withhold_audio_raw() did: withheld now; owed (the guard held while the stream is re-shaped:
/// numbered before its next AVTPDU); or refused, changing nothing (a CRF slot, no frames, stopped, no port for its
/// interface, or a count of frames its serializer does not build).
enum class WithholdOutcome : uint8_t
{
    withheld,
    owed,
    refused,
};

/// What one STREAM_OUTPUT has sent, for GET_COUNTERS: its AVTPDUs, those with
/// tu set, the mr toggles among them, and each start and stop of the stream.
/// The kit's sender (the media thread) is the one writer, a relaxed load and
/// store, no read-modify-write; the reactor thread reads.
struct TalkerTxCounters
{
    std::atomic<uint32_t> pdus{0};
    std::atomic<uint32_t> tu_pdus{0};
    std::atomic<uint32_t> mr_toggles{0};
    /// Each start and each stop, in turn: odd while the stream streams. One
    /// count, so a reader sees STREAM_START and STREAM_STOP of one instant.
    std::atomic<uint32_t> streaming_changes{0};
    bool last_mr{false};  ///< writer only
    bool have_mr{false};  ///< writer only
};

/// STREAM_START of @p streaming_changes (TalkerTxCounters): one per start.
[[nodiscard]] constexpr auto stream_starts(uint32_t const streaming_changes) noexcept -> uint32_t
{
    return (streaming_changes / 2U) + (streaming_changes % 2U);
}
/// STREAM_STOP of @p streaming_changes: one per stop.
[[nodiscard]] constexpr auto stream_stops(uint32_t const streaming_changes) noexcept -> uint32_t
{
    return streaming_changes / 2U;
}

/// The bytes every frame of one talker stream starts with, its 802.1Q-tagged Ethernet header and AVTPDU header, with
/// sequence_num, avtp_timestamp, mr and tu zero, and where those four go: write() makes the headers of one frame.
struct StreamFrameTemplate
{
    /// The most header bytes: a tagged AAF frame's.
    static constexpr size_t CAPACITY = ieee::protocols::ETHERNET_HEADER_SIZE + ieee::VlanTag::LENGTH + avtp::AafPdu::HEADER_LENGTH;
    /// mr's bit in its octet, and tu's in its (IEEE 1722-2016 Clauses 4.4.3, 7.2, 10.4).
    static constexpr uint8_t MR_BIT = 0x08U;
    static constexpr uint8_t TU_BIT = 0x01U;

    std::array<uint8_t, CAPACITY> bytes{};
    size_t length{0};            ///< header bytes before the payload: 42 for AAF, 38 for CRF
    size_t sequence_offset{0};   ///< sequence_num's octet
    size_t timestamp_offset{0};  ///< avtp_timestamp's four octets, big-endian; 0 for CRF, whose timestamps are its payload
    size_t mr_offset{0};         ///< the octet whose MR_BIT is mr
    size_t tu_offset{0};         ///< the octet whose TU_BIT is tu

    /// The header bytes, `length` of them.
    [[nodiscard]] auto header() const noexcept -> std::span<uint8_t const> { return std::span{bytes}.first(length); }
    /// The headers of the frame with @p sequence, @p timestamp (ignored for CRF), @p mr and @p tu to the start of
    /// @p out; false, writing nothing, when @p out is shorter than `length`.
    [[nodiscard]] auto write(uint8_t sequence, uint32_t timestamp, bool mr, bool tu, std::span<uint8_t> out) const noexcept -> bool;
};

struct TalkerStreams
{
    TalkerStreams(
        TalkerStreamsConfig const& config,
        ptpclient::MediaClockGenerator const& media_clock,
        std::atomic<int64_t> const& last_gptp_ns,
        std::pmr::memory_resource* memory_resource)
        : config_{config}
        , media_clock_{media_clock}
        , last_gptp_ns_{last_gptp_ns}
        , mem_resource_{memory_resource}
        , held_bytes_{held_rooms(config, memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource())}
    {
        for (size_t i = 0; i < vlan_ids_.size(); ++i) {
            vlan_ids_.at(i).store(config_.vlan_id, std::memory_order_relaxed);
            stream_pcps_.at(i).store(config_.stream_pcp, std::memory_order_relaxed);
        }
        for (size_t i = 0; i < restart_counters_.size(); ++i) {
            restart_counters_.at(i).store(static_cast<uint16_t>(i), std::memory_order_relaxed);
        }
    }

    /// The same, for a talker that is told each wake's gPTP time (tell_gptp_wake()) and given no count of it.
    TalkerStreams(
        TalkerStreamsConfig const& config,
        ptpclient::MediaClockGenerator const& media_clock,
        std::pmr::memory_resource* memory_resource)
        : TalkerStreams(config, media_clock, WakeTime<MediaGptpClock>::never_stored(), memory_resource)
    {}

    /// The media thread, first thing in each wake: the wake's instant of the gPTP time the media clock
    /// runs on. It is the "now" of the frames it sends (the stamp of a captured frame) until the next wake. A talker made with the
    /// constructor that takes a count reads that count until this is first called.
    void tell_gptp_wake(MediaGptpClock::time_point const wake) noexcept { last_gptp_ns_.tell(wake); }
    /// The wake last told (tell_gptp_wake()); nothing before the first. Safe from any thread at any
    /// time, while the media thread tells: it is one or two loads of a 64-bit atomic and takes no
    /// lock of its own (WakeTime says what a load costs). What it gives is a wake that was told, whole.
    [[nodiscard]] auto last_gptp_wake() const noexcept -> std::optional<MediaGptpClock::time_point> { return last_gptp_ns_.last(); }

    /// What the talker holds (MemoryMap).
    void map_memory(nanoavb::MemoryMap& map, std::string_view at) const;
    /// The rooms the talker's frames are built and held in (map_memory).
    void map_frame_rooms(nanoavb::MemoryMap& map, std::string_view at) const;

    /// Tag the frames of AVB interface @p avb_interface's streams with @p vlan_id and priority @p pcp from now on
    /// (the SR class Domain that interface's MSRP adopted from the wire), told to the frames hook. Each interface
    /// has its own: two networks may name different Domains (Milan v1.3 8.3.5). Reactor thread, as it reads the
    /// slots; the media thread reads the tag per frame. An interface past nanoavb::MAX_AVB_INTERFACES is ignored.
    void set_vlan_on(uint16_t avb_interface, uint16_t vlan_id, uint8_t pcp) noexcept;
    /// set_vlan_on() for interface 0.
    void set_vlan(uint16_t const vlan_id, uint8_t const pcp) noexcept { set_vlan_on(0, vlan_id, pcp); }
    /// The VLAN and priority the frames of AVB interface @p avb_interface's streams carry (interface 0 by default).
    [[nodiscard]] auto vlan_id(uint16_t const avb_interface = 0) const noexcept -> uint16_t
    {
        return vlan_ids_.at(std::min<size_t>(avb_interface, vlan_ids_.size() - 1U)).load(std::memory_order_relaxed);
    }
    [[nodiscard]] auto stream_pcp(uint16_t const avb_interface = 0) const noexcept -> uint8_t
    {
        return stream_pcps_.at(std::min<size_t>(avb_interface, stream_pcps_.size() - 1U)).load(std::memory_order_relaxed);
    }

    //
    // AVTP mr - IEEE 1722-2016 Clauses 4.4.4.3, 10.4.3
    //

    /// The AVTPDUs a toggled mr keeps its new state for, at least (IEEE 1722-2016 Clause 4.4.4.3).
    static constexpr uint8_t MR_HOLD_PDUS = 8;
    /// The most channels of a STREAM_OUTPUT whose signal presence GET_COUNTERS reports: 32 in
    /// ENTITY_SPECIFIC_9, 28 in ENTITY_SPECIFIC_10 (Milan v1.3 Section 5.3.7.7.1).
    static constexpr size_t SIGNAL_PRESENCE_CHANNELS = 60;
    /// Report the signal presence of STREAM_OUTPUT @p stream_index, bit k for channel k: bits past
    /// SIGNAL_PRESENCE_CHANNELS are dropped here, bits past the stream's channels by the kit. Until
    /// the first report the output reports none. Any one thread per output, a real-time one too: a
    /// store, no clock, no lock. invalid_argument past MAX_ENTITY_STREAMS.
    [[nodiscard]] auto set_signal_presence(uint16_t stream_index, uint64_t channels) noexcept -> Status;
    /// The signal presence last reported for STREAM_OUTPUT @p stream_index, nullopt before the first
    /// report or past MAX_ENTITY_STREAMS. Any thread.
    [[nodiscard]] auto signal_presence(uint16_t stream_index) const noexcept -> std::optional<uint64_t>;

    /// A media clock restart on open STREAM_OUTPUT @p stream_index: mr toggles on its next AVTPDU,
    /// or the first after MR_HOLD_PDUS since the last toggle, and keeps its new state; requests
    /// before then toggle it once. A redundant pair's legs count their requests on one counter, so a
    /// restart asked of either toggles both, once (Milan v1.3 Annex D). invalid_argument for a stream
    /// not open.
    ///
    /// Any thread, and several at once, a real-time one too: one atomic load and one atomic add,
    /// no lock, no clock, no system call. So a data plane that re-steps a media clock on its own
    /// thread asks here at the step, and mr goes out with the first AVTPDU after it. A request
    /// that meets the stream's close is refused or counted for the run that ends; the next run
    /// starts clear either way (open_stream()).
    [[nodiscard]] auto toggle_media_clock_restart(uint16_t stream_index) noexcept -> Status;
    /// The restarts asked of STREAM_OUTPUT @p stream_index since this object was made, counted
    /// over all its runs; 0 past MAX_ENTITY_STREAMS. Any thread.
    [[nodiscard]] auto media_clock_restart_requests(uint16_t stream_index) const noexcept -> uint32_t;
    /// The mr bit @p slot's next AVTPDU carries, toggled when a restart is owed (a request, or the
    /// media clock re-anchored on a stepped gPTP timeline) and the hold is over, as pinned by
    /// copy_numbering where it was. Media thread; call once per AVTPDU sent (count_sent runs the
    /// hold down).
    [[nodiscard]] auto next_mr(TalkerStreamSlot& slot) noexcept -> bool;
    /// @p to, the redundant peer of @p from (StreamSpec::redundant_peer, Milan v1.3 Annex D), numbered as @p from
    /// is: its next AVTPDU carries the sequence_num, sample count (an AM824 stream's DBC) and mr that @p from's
    /// would, whatever kind each is, with the same hold, restarts owed and media clock re-anchors followed. The
    /// restarts both next AVTPDUs follow are pinned now, so a request landing between the two sends toggles
    /// neither, and both at the next. False, changing nothing, for streams that are not each other's peers (their
    /// restart counts are not one) or either being re-shaped (reformat_stream). Media thread.
    [[nodiscard]] auto copy_numbering(TalkerStreamSlot& from, TalkerStreamSlot& to) noexcept -> bool;

    //
    // AVTP tu - IEEE 1722-2016 Clause 4.4.4.7, Milan v1.3 Section 4.3.5.2
    //

    /// How long every AVTPDU carries tu after a change of grandmaster (Milan v1.3 Annex B.1.1).
    static constexpr realtime::Nanoseconds TU_AFTER_GM_CHANGE{250'000'000};
    /// TU_AFTER_GM_CHANGE in bare nanoseconds.
    static constexpr int64_t TU_AFTER_GM_CHANGE_NS = TU_AFTER_GM_CHANGE.count();
    /// The clock tu is timed on, CLOCK_MONOTONIC_RAW: the one a media wake is told on, and not
    /// gPTP time, which may step at the change. The talker reads no clock: each instant is told
    /// it, the reactor cycle's by notify_grandmaster_changed() and the media wake's by
    /// tell_wake_time().
    using RawTimePoint = realtime::MonotonicRawClock::time_point;
    /// The AVB interface whose gPTP time the media clock is on: the timestamps of every stream are
    /// made from it, those of another interface moved by set_interface_time_offset().
    static constexpr uint16_t MEDIA_CLOCK_INTERFACE = 0;
    /// When the AVTPDUs of one AVB interface's streams carry tu: while that interface follows no
    /// grandmaster, and before RAW until_ns.
    struct TimestampUncertainty
    {
        bool grandmaster_lost{false};
        int64_t until_ns{0};
    };
    /// A grandmaster came into force on AVB interface @p avb_interface at @p now_ns, another or
    /// the first after none: tu on that interface's streams for TU_AFTER_GM_CHANGE (Milan v1.3
    /// 8.3.4: each interface is its own gPTP end station). On MEDIA_CLOCK_INTERFACE the time every
    /// stream's timestamps are made from is about to move, so the streams of every other interface
    /// carry tu for the same window, and one that follows no grandmaster still follows none.
    /// @p now_ns is nanoseconds on the clock tu is timed on, the one the wakes are told on; 0 is an
    /// instant never told and opens no window. An interface past nanoavb::MAX_AVB_INTERFACES is
    /// ignored. Reactor thread, the one writer.
    void notify_grandmaster_changed(uint16_t avb_interface, int64_t now_ns) noexcept;
    /// The same, told the instant as a RawTimePoint.
    void notify_grandmaster_changed(uint16_t const avb_interface, RawTimePoint const now) noexcept
    {
        notify_grandmaster_changed(avb_interface, RawTimePoint::clock::to_ns(now));
    }
    /// AVB interface @p avb_interface follows no grandmaster: tu on its streams until it follows
    /// one. The streams of the other interfaces are as they were, also when this is
    /// MEDIA_CLOCK_INTERFACE: its clock runs on from where it was. Reactor thread, the one writer.
    void notify_grandmaster_lost(uint16_t avb_interface) noexcept;
    /// A grandmaster came into force on every AVB interface, for an owner on one network or one
    /// that tells its interfaces apart nowhere: each is told as above.
    void notify_grandmaster_changed(int64_t now_ns) noexcept;
    /// The same, told the instant as a RawTimePoint.
    void notify_grandmaster_changed(RawTimePoint const now) noexcept
    {
        notify_grandmaster_changed(RawTimePoint::clock::to_ns(now));
    }
    /// No AVB interface follows a grandmaster: tu on every stream until one does.
    void notify_grandmaster_lost() noexcept;
    /// This entity is AVB interface @p avb_interface's grandmaster: its time base does not step, so
    /// tu on that interface's streams is clear and a window cut short. An interface past
    /// nanoavb::MAX_AVB_INTERFACES is ignored. Reactor thread, the one writer.
    void notify_own_grandmaster(uint16_t avb_interface) noexcept;
    /// Whether an AVTPDU of a stream on AVB interface @p avb_interface sent at @p now_ns, on the
    /// same clock, carries tu: never before the first notify_grandmaster_*, and 0, an instant
    /// never told, is in no window, so a talker that is told no time sends tu only while the
    /// interface follows no grandmaster. False for an interface past nanoavb::MAX_AVB_INTERFACES.
    /// Any thread; lock-free (itc::SeqlockValue), so the media thread too.
    [[nodiscard]] auto timestamp_uncertain(uint16_t avb_interface, int64_t now_ns) const noexcept -> bool;
    /// The same, asked with a RawTimePoint.
    [[nodiscard]] auto timestamp_uncertain(uint16_t const avb_interface, RawTimePoint const now) const noexcept -> bool
    {
        return timestamp_uncertain(avb_interface, RawTimePoint::clock::to_ns(now));
    }
    /// The same of AVB interface 0.
    [[nodiscard]] auto timestamp_uncertain(int64_t const now_ns) const noexcept -> bool
    {
        return timestamp_uncertain(uint16_t{0}, now_ns);
    }
    /// The same of AVB interface 0, asked with a RawTimePoint.
    [[nodiscard]] auto timestamp_uncertain(RawTimePoint const now) const noexcept -> bool
    {
        return timestamp_uncertain(uint16_t{0}, RawTimePoint::clock::to_ns(now));
    }
    /// Media thread: the RAW instant of the media wake now being served, as the wake was told
    /// it. Every AVTPDU sent in this wake takes its tu at that instant (wake_timestamp_uncertain()).
    /// The kit tells it from talker_should_transmit(), which an entity calls with the wake's
    /// instant before each transmit_if_due(); an entity that drives a TalkerStreams itself and
    /// tells it of grandmaster changes calls this once per wake.
    void tell_wake_time(RawTimePoint const now) noexcept { wake_now_ = now; }

    // --- Shaping (Milan v1.3 4.3.4, IEEE 802.1Q 34.6.1) -------------------------------------
    /// The SR class A measurement interval (IEEE 802.1Q 34.4): the period a stream owes one AVTPDU in.
    static constexpr realtime::Nanoseconds CLASS_A_INTERVAL{125'000};
    /// CLASS_A_INTERVAL in bare nanoseconds.
    static constexpr int64_t CLASS_A_INTERVAL_NS = CLASS_A_INTERVAL.count();
    /// The longest window frames are spread across (set_tx_spreading): a wake's period is far under it.
    static constexpr realtime::Nanoseconds MAX_TX_SPREADING{1'000'000'000};
    /// From now on the stream frames of one wake on one AVB interface are spread evenly across
    /// @p window, the wake's period. A Talker shapes each stream and its SR class (Milan v1.3 4.3.4):
    /// every stream already sends one AVTPDU per class interval, and spreading keeps the class's frames
    /// from leaving back to back. Each frame is held with its departure (next_departure) until a kick at
    /// or after it (kick_tx) sends it, never before; how close to its departure it leaves is how often
    /// the kicking thread wakes. Zero or less sends them at once, back to back, and a window past
    /// MAX_TX_SPREADING is that long. Spreading wants the kick on another thread (set_external_kick).
    /// Before the media thread runs.
    void set_tx_spreading(realtime::Nanoseconds const window) noexcept
    {
        pacing_window_ns_ = std::clamp(window, realtime::Nanoseconds{0}, MAX_TX_SPREADING).count();
    }
    /// The same in bare nanoseconds.
    void set_tx_spreading(int64_t const window_ns) noexcept { set_tx_spreading(realtime::Nanoseconds{window_ns}); }
    /// The window in force, zero when frames are not spread.
    [[nodiscard]] auto tx_spreading_window() const noexcept -> realtime::Nanoseconds
    {
        return realtime::Nanoseconds{pacing_window_ns_};
    }
    /// Whether stream frames are spread (set_tx_spreading).
    [[nodiscard]] auto tx_spreading() const noexcept -> bool { return pacing_window_ns_ > 0; }
    /// Frames sent at once, unspread, because their interface's hold was full. Any thread.
    [[nodiscard]] auto held_overflows() const noexcept -> uint64_t { return held_overflows_.load(std::memory_order_relaxed); }
    /// Whether the stream frames made from here on are dropped for being late: each is made as if
    /// it were sent, its sequence number spent, its stream's samples and CRF schedule moved on, and
    /// is neither sent nor counted as sent, only as dropped late (late_drops). A listener sees a
    /// frame missing, as it is. Until told false again. Media thread.
    void drop_late(bool const drop) noexcept { dropping_late_ = drop; }
    /// How far past its scheduled time the media tick now being served began, for an entity whose
    /// tick is told its scheduled time (tell_wake_time()). The departures of a tick late by a whole
    /// window are past: its frames are not held but sent at once, in the order they are made, so
    /// that the ticks made one after the other to catch up with a stall never fill the hold. Until
    /// told otherwise a tick is on time. What still waits when such a tick makes its first frame goes
    /// before it. Media thread.
    void tell_tick_lateness(realtime::Nanoseconds const lateness) noexcept
    {
        tick_departed_ = tx_spreading() && (lateness >= tx_spreading_window());
    }
    /// Stream frames dropped for being late (drop_late). Any thread.
    [[nodiscard]] auto late_drops() const noexcept -> uint64_t { return late_drops_.load(std::memory_order_relaxed); }
    /// What the stream ports refused on the transmit path since this was made: AVTPDUs with no slot
    /// (tx_start) or not taken (tx_commit, and of those the ones whose cause the port named), flushes
    /// (tx_flush) and ends of a cycle (end_cycle). The thread that met a refusal counted it and went
    /// on; rx_end_cycle is the listener's and stays 0 here. Any thread.
    [[nodiscard]] auto port_refusals() const noexcept -> PortRefusals
    {
        return PortRefusals{
            .tx_start = starts_refused_.load(std::memory_order_relaxed),
            .tx_commit = commits_refused_.all.load(std::memory_order_relaxed),
            .tx_flush = flushes_refused_.load(std::memory_order_relaxed),
            .tx_end_cycle = cycle_ends_refused_.load(std::memory_order_relaxed),
            .tx_commit_would_block = commits_refused_.would_block.load(std::memory_order_relaxed),
            .tx_commit_no_buffer_space = commits_refused_.no_buffer_space.load(std::memory_order_relaxed)};
    }
    /// The departure of the next stream frame of AVB interface @p avb_interface in the wake last told
    /// (tell_wake_time), counted: the k-th frame of the wake on that interface leaves k slots after the
    /// wake, a slot being the window shared among the AVTPDUs the interface's streams owe in it, plus
    /// one spare at the end for a stream that owes an extra one (AAF at 44.1 kHz now and then). Media thread.
    [[nodiscard]] auto next_departure(uint16_t avb_interface) noexcept -> RawTimePoint;
    /// The tu of an AVTPDU of a stream on AVB interface @p avb_interface sent in the wake last told
    /// (tell_wake_time). Media thread.
    [[nodiscard]] auto wake_timestamp_uncertain(uint16_t const avb_interface) const noexcept -> bool
    {
        return timestamp_uncertain(avb_interface, wake_now_);
    }
    /// The same of AVB interface 0.
    [[nodiscard]] auto wake_timestamp_uncertain() const noexcept -> bool { return wake_timestamp_uncertain(uint16_t{0}); }

    /// TX pcap capture knobs for open_tx (see TxPcapRecorder). Empty path =
    /// capture disabled.
    struct TxPcapConfig
    {
        std::string_view path{};
        size_t max_bytes{0};
        uint32_t seconds{0};
    };

    /// Send through @p port - the entity's stream port, already open - and
    /// (optionally) arm the TX pcap capture. One call from the owning
    /// entity's start(). The port outlives this class; the recorder is this
    /// class's state.
    auto open_tx(StreamPort& port, TxPcapConfig const& pcap) -> Status;
    auto open_tx(StreamPort& port) -> Status { return open_tx(port, TxPcapConfig{}); }
    /// Send the streams of AVB interface @p avb_interface (1 and on, below
    /// nanoavb::MAX_AVB_INTERFACES) through @p port, that interface's stream
    /// port, already open; open_tx() binds interface 0's. A stream whose
    /// interface has no port bound stays silent. Errors: invalid_argument for
    /// interface 0 or one past the last, not_connected for a port not open.
    auto open_tx_on(uint16_t avb_interface, StreamPort& port) -> Status;

    /// The reverse of open_stream and open_tx: no slots, no port, the kick
    /// back in flush_tx, every stream streaming again. One call from the
    /// owning entity's stop(), once the media timer that transmits has
    /// stopped; the entity's next start() opens the streams afresh, as a
    /// first start does, instead of over the ones a previous run left. A
    /// stream that was streaming counts a stop (TalkerTxCounters).
    void close_tx() noexcept;

    /// Push this tick's frames to the wire (the ring backends batch until this kick; rawnet sent
    /// each as committed). Once per media tick, after the slots. Errors: the kick's, else the
    /// port cycle's.
    [[nodiscard]] auto flush_tx() -> Status;

    /// Hand the TX kick to another thread (see kick_tx): flush_tx then only
    /// closes the cycle. Returns false, and leaves the kick in flush_tx, when
    /// there is no port to kick.
    auto set_external_kick(bool enable) noexcept -> bool;
    [[nodiscard]] auto external_kick() const noexcept -> bool { return external_kick_; }

    /// The TX kick alone, from the kicker thread: the wake-up syscall over the
    /// ring the media thread fills. Taken without the port guard on purpose:
    /// the mmap kick touches no user-space state and the xdp kick only its
    /// atomic pending flag (the kernel's ring protocol is built for a filler
    /// and a kicker), and holding the guard would make the media thread spin
    /// for the length of the syscall it was spared. Errors: the kick's.
    ///
    /// The form with no time is the kick as it was before spreading, for a kicker that is not told the
    /// time: every held frame goes now, whatever its departure; then the wake-up.
    [[nodiscard]] auto kick_tx() -> Status;
    /// kick_tx() after the held frames whose departure is at or before @p now, the kicking timer's
    /// wake, are sent (set_tx_spreading): a late wake sends the frames due back to back to catch up,
    /// never a frame before its departure.
    [[nodiscard]] auto kick_tx(RawTimePoint now) -> Status;
    /// The wake-up of each port's TX ring (tx_flush), the first error back.
    [[nodiscard]] auto flush_ports() -> Status;

    /// TX pcap forwarding (see TxPcapRecorder): the capture window closed and
    /// the file awaits the non-RT flush.
    [[nodiscard]] auto tx_pcap_ready_to_write() const noexcept -> bool { return tx_pcap_recorder_.ready_to_write(); }
    [[nodiscard]] auto flush_tx_pcap() -> Status { return tx_pcap_recorder_.write_to_file(); }
    [[nodiscard]] auto tx_pcap_frame_count() const noexcept -> size_t { return tx_pcap_recorder_.frame_count(); }

    /// Add a TX slot shaped by @p spec, constructing the kind-matching
    /// serializer for @p stream_id. CRF timing (base frequency, interval,
    /// timestamps per PDU) comes from the spec's decoded format word — the
    /// blob is the single source. Errors: unknown/unsupported format kind or
    /// rate, a CRF format with no timestamps or more than
    /// MAX_CRF_TIMESTAMPS_PER_PDU, or more than MAX_ENTITY_STREAMS slots.
    [[nodiscard]] auto open_stream(StreamSpec const& spec, tsn::StreamId stream_id, ieee::Eui48 dest_mac) -> Status;

    /// Re-shape @p spec.index's slot for @p spec, its stream id, destination, sequence and sample count
    /// kept. Reactor thread, under the slot's lock. Errors (slot unchanged): no such slot, a change to or
    /// from CRF, a format open_stream() refuses.
    [[nodiscard]] auto reformat_stream(StreamSpec const& spec) -> Status;

    /// The most timestamps one CRF AVTPDU of this talker carries: the frame
    /// transmit_crf() builds has room for these and no more. A stream format
    /// can ask for up to 255.
    static constexpr uint16_t MAX_CRF_TIMESTAMPS_PER_PDU = 64;

    /// The slot whose spec.index == @p stream_index (the STREAM_OUTPUT
    /// descriptor index == ACMP talker unique id), or nullptr.
    [[nodiscard]] auto slot_for(uint16_t stream_index) noexcept -> TalkerStreamSlot*;
    [[nodiscard]] auto slot_for(uint16_t stream_index) const noexcept -> TalkerStreamSlot const*;
    /// The first slot of @p kind, or nullptr.
    [[nodiscard]] auto slot_of(StreamKind kind) noexcept -> TalkerStreamSlot*;
    [[nodiscard]] auto slot_of(StreamKind kind) const noexcept -> TalkerStreamSlot const*;

    /// The transmit counters of STREAM_OUTPUT @p stream_index, kept across
    /// close_tx() and open_stream(); nullptr past MAX_ENTITY_STREAMS. Any thread.
    [[nodiscard]] auto tx_counters(uint16_t const stream_index) const noexcept -> TalkerTxCounters const*
    {
        return stream_index < tx_counters_.size() ? &tx_counters_[stream_index] : nullptr;
    }

    /// STREAM_OUTPUT @p stream_index's frames as this talker sends them now, from @p src_mac: its destination, the
    /// VID and PCP in force, its stream ID and format. nullopt for no AAF or CRF stream there, or a frame the talker
    /// would not send. It describes the frames and starts none: a data plane sends a stream only while its gate is open
    /// (AvbEntityKit::talker_should_transmit()), and the gate is shut while the stream's Talker Advertise is held back
    /// after a restart or a change (IEEE 802.1Q 35.2.2.8). Reactor thread.
    [[nodiscard]] auto frame_template(uint16_t stream_index, ieee::Eui48 const& src_mac) const noexcept
        -> std::optional<StreamFrameTemplate>;
    /// Called with an open stream's index at each change of its frame_template(): a VID or PCP set_vlan_on() moves
    /// (every open stream of that interface), a destination set_destination() moves. The thread that made the change calls it, the kit's
    /// reactor; not at open_stream(). A later install replaces an earlier one; it must not throw.
    using FramesChangedFn = sg14::inplace_function<void(uint16_t stream_index), 32>;
    void set_on_frames_changed(FramesChangedFn fn) noexcept { on_frames_changed_ = std::move(fn); }
    /// STREAM_OUTPUT @p stream_index's frames go to @p dest_mac from now on (a MAAP block), told to the frames hook
    /// when that moves them. Reactor thread; the media thread reads it per frame, as it always has.
    void set_destination(uint16_t stream_index, ieee::Eui48 const& dest_mac) noexcept;

    /// Emit this tick's traffic for @p slot from @p src (this stream's
    /// interleaved audio for the tick — per-stream sources are the entity's
    /// business; CRF slots ignore it): AM824 sends the tick's samples
    /// directly; AAF reframes to constant blocks of the format's samples per
    /// AVTPDU (gate closed clears the FIFO); CRF emits a PDU whenever the
    /// media clock reaches the one it owes (gate closed forgets the schedule,
    /// so the next PDU starts from the live position). The stream streams
    /// while @p gate_open and not stopped: a change counts a start or a stop.
    /// Media-timer (SCHED_FIFO) thread.
    void transmit_if_due(
        TalkerStreamSlot& slot,
        ptpclient::MediaClockGenerator::Emit const& tick,
        bool gate_open,
        size_t samples,
        std::span<float const> src);

    /// STOP_STREAMING gate for one STREAM_OUTPUT descriptor index (kit
    /// phase 5): a stopped stream is treated as gate-closed by
    /// transmit_if_due (AAF FIFO cleared, CRF phase reset). Reactor thread
    /// writes, media thread reads; streams default to streaming.
    void set_stream_stopped(uint16_t const stream_index, bool const stopped) noexcept
    {
        if (stream_index < stream_stopped_.size()) {
            stream_stopped_[stream_index].store(stopped, std::memory_order_release);
        }
    }
    [[nodiscard]] auto stream_stopped(uint16_t const stream_index) const noexcept -> bool
    {
        return (stream_index < stream_stopped_.size()) && stream_stopped_[stream_index].load(std::memory_order_acquire);
    }

    /// The media clock's presentation time for @p sample_index, typed as the
    /// gPTP instant it is: what a packet whose first sample is that index
    /// carries as its avtp_timestamp.
    [[nodiscard]] auto presentation_for(uint64_t const sample_index) const noexcept -> realtime::GptpClock0::time_point
    {
        return media_clock_.presentation_for(sample_index);
    }

    /// The same for an AVTPDU of @p slot's stream: the media clock's time moved by the stream's
    /// own shift (set_presentation_shift).
    [[nodiscard]] auto presentation_for(TalkerStreamSlot const& slot, uint64_t const sample_index) const noexcept
        -> realtime::GptpClock0::time_point
    {
        return presentation_for(sample_index) + stream_shift(slot.spec.index) + interface_offset(slot.spec.avb_interface_index);
    }

    /// Stream output @p stream_index presents its samples @p shift_ns later than the media clock
    /// has them (earlier when negative). The media clock carries one presentation time offset for
    /// every stream; a stream given its own (SET_MAX_TRANSIT_TIME, IEEE 1722.1-2021 Clause 7.4.77)
    /// is shifted by the difference, in its AVTP timestamps and in a CRF stream's timestamps
    /// alike. Refused, changing nothing: invalid_argument for an index past the last,
    /// result_out_of_range for a shift past MAX_PRESENTATION_SHIFT either way, so that the sum made
    /// for each AVTPDU needs no check. Any thread; the media thread reads it for each AVTPDU.
    [[nodiscard]] auto set_presentation_shift(uint16_t const stream_index, realtime::Nanoseconds const shift) noexcept -> Status
    {
        if (stream_index >= presentation_shift_ns_.size()) {
            return failure(std::errc::invalid_argument);
        }
        if (!is_within(shift, MAX_PRESENTATION_SHIFT)) {
            return failure(std::errc::result_out_of_range);
        }
        presentation_shift_ns_[stream_index].store(shift.count(), std::memory_order_release);
        return success();
    }
    /// The same in bare nanoseconds. What the typed form refuses is left out.
    void set_presentation_shift(uint16_t const stream_index, int64_t const shift_ns) noexcept
    {
        // Nothing to tell a caller of this form: a refused shift changes nothing, as an index past the last never did.
        (void)set_presentation_shift(stream_index, realtime::Nanoseconds{shift_ns});
    }
    /// The shift of stream output @p stream_index, zero for one never given any.
    [[nodiscard]] auto stream_shift(uint16_t const stream_index) const noexcept -> realtime::Nanoseconds
    {
        return realtime::Nanoseconds{
            stream_index < presentation_shift_ns_.size() ? presentation_shift_ns_[stream_index].load(std::memory_order_acquire)
                                                         : 0};
    }
    /// AVB interface @p avb_interface's gPTP time less the media clock's, in nanoseconds (GptpOffsetTracker):
    /// the timestamps of the streams on that interface carry it, presentation times and CRF events alike,
    /// so that they are on that interface's gPTP time (Milan v1.3 8.3.4). Interface 0's is 0 until it is
    /// told, the media clock then being on interface 0's gPTP time; an owner whose media clock keeps a
    /// timeline of its own tells interface 0's offset from it as well (ListenerStreams has the same). An
    /// Refused, changing nothing: invalid_argument for an index past the last, result_out_of_range
    /// for an offset past MAX_INTERFACE_TIME_OFFSET either way. Any thread; the media thread reads
    /// it per AVTPDU.
    [[nodiscard]] auto set_interface_time_offset(uint16_t const avb_interface, realtime::Nanoseconds const offset) noexcept
        -> Status
    {
        if (avb_interface >= interface_time_offset_ns_.size()) {
            return failure(std::errc::invalid_argument);
        }
        if (!is_within(offset, MAX_INTERFACE_TIME_OFFSET)) {
            return failure(std::errc::result_out_of_range);
        }
        interface_time_offset_ns_.at(avb_interface).store(offset.count(), std::memory_order_release);
        return success();
    }
    /// The same in bare nanoseconds. What the typed form refuses is left out.
    void set_interface_time_offset(uint16_t const avb_interface, int64_t const offset_ns) noexcept
    {
        // Nothing to tell a caller of this form: a refused offset changes nothing, as an index past the last never did.
        (void)set_interface_time_offset(avb_interface, realtime::Nanoseconds{offset_ns});
    }
    /// The offset of AVB interface @p avb_interface, zero for one never told any.
    [[nodiscard]] auto interface_offset(uint16_t const avb_interface) const noexcept -> realtime::Nanoseconds
    {
        return realtime::Nanoseconds{
            avb_interface < interface_time_offset_ns_.size()
                ? interface_time_offset_ns_.at(avb_interface).load(std::memory_order_acquire)
                : 0};
    }
    /// interface_offset() in bare nanoseconds.
    [[nodiscard]] auto interface_time_offset(uint16_t const avb_interface) const noexcept -> int64_t
    {
        return interface_offset(avb_interface).count();
    }
    /// stream_shift() in bare nanoseconds.
    [[nodiscard]] auto presentation_shift(uint16_t const stream_index) const noexcept -> int64_t
    {
        return stream_shift(stream_index).count();
    }

    /// Serialize + send one packet on a specific slot from @p src (interleaved,
    /// slot.spec.format.channels stride), its avtp_timestamp @p presentation
    /// (presentation_for the packet's first sample). Media-timer thread.
    /// (Public for entities that drive their own cadence, e.g. the pipe-fed
    /// AM824 loopback entities.)
    void transmit_am824(
        TalkerStreamSlot& slot, realtime::GptpClock0::time_point presentation, uint32_t samples, std::span<float const> src);
    void transmit_aaf(
        TalkerStreamSlot& slot, realtime::GptpClock0::time_point presentation, uint16_t samples, std::span<float const> src);
    /// Send one AAF packet of @p frames frames presented at @p pts_ns (no offset added), its payload raw wire bytes
    /// from @p render, due at @p launch_time_ns (StreamPort::launch_time). Media-timer thread; true if sent. Nothing
    /// is sent, nor the sequence or mr moved, for a non-AAF slot, no port frame, or @p render false.
    [[nodiscard]] auto transmit_aaf_raw(
        TalkerStreamSlot& slot,
        uint64_t first_index,
        uint64_t pts_ns,
        uint16_t frames,
        StreamRawRenderFn const& render,
        uint64_t launch_time_ns = 0) -> bool;
    /// One raw audio AVTPDU (transmit_audio_raw): its first sample index, its presentation time (no offset added),
    /// its frames (AM824 data blocks), and when it is due (StreamPort::launch_time; 0 untimed).
    struct RawAudioPdu
    {
        uint64_t first_index{0};
        uint64_t pts_ns{0};
        uint16_t frames{0};
        uint64_t launch_time_ns{0};
    };
    /// transmit_aaf_raw() or transmit_am824_raw(), whichever the stream's format is, read under the guard that
    /// reformat_stream() holds, so a SET_STREAM_FORMAT between AAF and AM824 meets no AVTPDU half sent as the
    /// other kind; the withholds owed (withhold_audio_raw) are numbered first. Media-timer thread; true if sent.
    /// Nothing is sent for a CRF slot, otherwise as those.
    [[nodiscard]] auto transmit_audio_raw(TalkerStreamSlot& slot, RawAudioPdu const& pdu, StreamRawRenderFn const& render) -> bool;
    /// One raw audio AVTPDU withheld, for a sender that lacks its samples: numbered as transmit_audio_raw() would
    /// number it (the serializer's advance_packet()), so the stream's next AVTPDU shows the gap, but nothing sent or
    /// counted and mr left as it is. Media-timer thread, the slot's only writer of its owed withholds. Owed while
    /// re-shaping (the guard held): numbered first by the next transmit_audio_raw(), withhold_audio_raw() or
    /// copy_numbering() from the slot. Refused, changing nothing, as WithholdOutcome says.
    [[nodiscard]] auto withhold_audio_raw(TalkerStreamSlot& slot, RawAudioPdu const& pdu) noexcept -> WithholdOutcome;
    /// Send one IEC 61883-6 AM824 packet of @p frames data blocks, the first at sample index @p first_index
    /// presented at @p pts_ns, its payload filled by @p render (see serialize_am824_raw), due at
    /// @p launch_time_ns. Media-timer thread; true if sent. As transmit_aaf_raw otherwise.
    [[nodiscard]] auto transmit_am824_raw(
        TalkerStreamSlot& slot,
        uint64_t first_index,
        uint64_t pts_ns,
        uint16_t frames,
        StreamRawRenderFn const& render,
        uint64_t launch_time_ns = 0) -> bool;
    /// Send the AVTPDU @p frame on @p slot (VLAN-tagged, pcap-stamped,
    /// due at @p launch_time_ns) and count it; false, counting nothing, when the port refuses it (no
    /// port: only counted). Media-timer thread.
    [[nodiscard]] auto send_stream_frame(TalkerStreamSlot& slot, std::span<uint8_t const> frame, uint64_t launch_time_ns = 0)
        -> bool;
    /// One AVTP stream frame to @p dest_mac, untimed and uncounted, tagged with the current VID and
    /// recorded to the pcap tap when armed; a frame the port refuses is dropped. Media-timer thread.
    void send_stream_frame(ieee::Eui48 const& dest_mac, std::span<uint8_t const> payload)
    {
        if (port_ != nullptr) {
            (void)send_to_port(*port_, 0, dest_mac, payload, 0, last_tx_gptp_ns_);
        }
    }

    /// on_frames_changed_ told of STREAM_OUTPUT @p stream_index, if set.
    void notify_frames_changed(uint16_t stream_index) const noexcept;

    /// One CRF PDU whose timestamps start at `base_index` in the media-clock
    /// sample-index domain (callers pass the LIVE position; see crf_aligned_base).
    /// Fills the timestamps from the media clock (fill_crf_timestamps) and sends
    /// them with transmit_crf_raw; nothing is sent before the media clock is anchored.
    void transmit_crf(TalkerStreamSlot& slot, uint64_t base_index);
    /// Send one CRF PDU on @p slot carrying exactly @p timestamps_ns (64-bit gPTP times, offset
    /// applied), due at @p launch_time_ns. Media-timer thread; true if sent. Nothing is sent for a
    /// non-CRF or stopped slot, no port frame, or a count other than timestamps_per_packet.
    [[nodiscard]] auto transmit_crf_raw(
        TalkerStreamSlot& slot, std::span<uint64_t const> timestamps_ns, uint64_t launch_time_ns = 0) -> bool;

    /// One AVTPDU of @p slot sent, its tu and mr as given: tx_packets and the
    /// stream's TalkerTxCounters. The sender's thread.
    void count_sent(TalkerStreamSlot& slot, bool tu, bool mr) noexcept;
    /// STREAM_OUTPUT @p stream_index streams (@p on) or not from this tick:
    /// a change counts a start or a stop. The sender's thread.
    void follow_streaming(uint16_t stream_index, bool on) noexcept;

    //
    // A talker stream sent beside the stream port (docs/ENTITY_CONSTRUCTION_KIT.md)
    //

    /// The varying header fields a data plane beside the port gives the AVTPDUs it sends of a stream from now on.
    struct OffloadHeader
    {
        uint8_t sequence_num{0};  ///< the next AVTPDU's
        bool mr{false};
        bool tu{false};
    };
    /// What such a data plane sent of a stream since it last said.
    struct OffloadSent
    {
        uint32_t pdus{0};          ///< AVTPDUs sent
        uint32_t tu_pdus{0};       ///< of them, those with tu set; counted at most pdus
        uint8_t next_sequence{0};  ///< the sequence_num of the next it sends; read when pdus or dropped is not 0
        /// AVTPDUs it numbered but did not send (its link down at their time): counted nowhere, the sequence moved on.
        uint32_t dropped{0};
        /// The mr of the last AVTPDU it sent, when it knows it: a toggle is then counted, and its hold run down, only
        /// once the wire carries it. Without it every AVTPDU reported counts with the mr last answered.
        std::optional<bool> last_mr{};
    };
    /// The header @p slot's next AVTPDU carries as it starts sending: its sequence, a pending restart applied as for
    /// an AVTPDU the kit sends (next_mr()), tu at the media wake last told (wake_timestamp_uncertain()). The data plane
    /// is told the wake as the port's sender is: through AvbEntityKit::talker_should_transmit(), or tell_wake_time()
    /// if it does not ask the gate. Media thread, in transmit_if_due()'s place for a stream a data plane beside the
    /// port sends, so the slot's mr, hold and counters keep their one writer.
    [[nodiscard]] auto offload_header(TalkerStreamSlot& slot) noexcept -> OffloadHeader;
    /// transmit_if_due() for a stream a data plane beside the port sends: @p sent counted as the kit's own AVTPDUs,
    /// a start or a stop as @p gate_open and STOP_STREAMING have it; then offload_header() while the stream streams,
    /// else the header with mr as it stands, as no AVTPDU goes. Media thread, in transmit_if_due()'s place, the wake
    /// told first as for offload_header().
    [[nodiscard]] auto notify_offload_sent(TalkerStreamSlot& slot, bool gate_open, OffloadSent const& sent) noexcept
        -> OffloadHeader;
    /// offload_header() and notify_offload_sent() for a talker whose slots reformat_stream() may re-shape
    /// meanwhile: nullopt, nothing counted, while @p slot is being re-shaped (ask again at the next wake).
    [[nodiscard]] auto try_offload_header(TalkerStreamSlot& slot) noexcept -> std::optional<OffloadHeader>;
    [[nodiscard]] auto try_notify_offload_sent(TalkerStreamSlot& slot, bool gate_open, OffloadSent const& sent) noexcept
        -> std::optional<OffloadHeader>;
    /// @p sent counted on @p slot and its stream's TalkerTxCounters, its mr hold run down, its sequence moved on.
    void count_offload_sent(TalkerStreamSlot& slot, OffloadSent const& sent) noexcept;
    /// @p slot's header with mr @p mr: its next sequence_num, tu at the wake last told.
    [[nodiscard]] auto offload_header_for(TalkerStreamSlot const& slot, bool mr) const noexcept -> OffloadHeader;
    /// @p slot's AAF reframer and CRF schedule emptied, as after a closed gate. Media thread.
    static void empty_own_schedule(TalkerStreamSlot& slot) noexcept;

    /// The AAF and CRF halves of transmit_if_due.
    void serve_aaf(
        TalkerStreamSlot& slot,
        ptpclient::MediaClockGenerator::Emit const& tick,
        bool gate_open,
        size_t samples,
        std::span<float const> src);
    void serve_crf(TalkerStreamSlot& slot, ptpclient::MediaClockGenerator::Emit const& tick, bool gate_open, size_t samples);

    // References / values (bound at construction).
    TalkerStreamsConfig config_;  ///< destructured entity config (rate + VLAN/PCP), by value
    /// The VLAN tag each AVB interface's stream frames carry: the configured one until
    /// set_vlan_on() moves it (a Domain adopted from the wire, Milan 4.2.7.2.1).
    /// Atomics: written from the control thread, read per frame on the media thread.
    std::array<std::atomic<uint16_t>, nanoavb::MAX_AVB_INTERFACES> vlan_ids_{};
    std::array<std::atomic<uint8_t>, nanoavb::MAX_AVB_INTERFACES> stream_pcps_{};
    FramesChangedFn on_frames_changed_{};
    /// When each AVB interface's AVTPDUs carry tu (notify_grandmaster_*): the reactor writes, the media
    /// thread reads.
    std::array<itc::SeqlockValue<TimestampUncertainty>, nanoavb::MAX_AVB_INTERFACES> uncertainty_{};
    /// The media wake now being served (tell_wake_time). Media thread only.
    RawTimePoint wake_now_{};
    /// set_tx_spreading(): the window, and per AVB interface the frames sent in the wake paced_wake_
    /// (next_departure). Media thread.
    int64_t pacing_window_ns_{0};
    /// Whether every departure of the tick being served is past (tell_tick_lateness). Media thread.
    bool tick_departed_{false};
    RawTimePoint paced_wake_{};
    std::array<uint32_t, nanoavb::MAX_AVB_INTERFACES> paced_frames_{};
    /// The open stream outputs on AVB interface @p avb_interface.
    [[nodiscard]] auto streams_on(uint16_t avb_interface) const noexcept -> uint32_t;
    /// The longest AM824, AAF and CRF frames held for their departure (HeldFrame).
    static constexpr size_t MAX_AM824_FRAME =
        avtp::Am824Pdu::HEADER_LENGTH + (avtp::Am824Pdu::MAX_SAMPLES_PER_PACKET * avtp::Am824Pdu::MAX_CHANNELS * 4);
    static constexpr size_t MAX_AAF_FRAME =
        avtp::AafPdu::HEADER_LENGTH + (avtp::Am824Pdu::MAX_SAMPLES_PER_PACKET * avtp::Am824Pdu::MAX_CHANNELS * 4);
    static constexpr size_t MAX_CRF_FRAME =
        avtp::CrfPdu::HEADER_LENGTH + (MAX_CRF_TIMESTAMPS_PER_PDU * avtp::CrfPdu::TIMESTAMP_SIZE);
    /// A spread frame waiting for its departure: its destination, the pcap tap's gPTP stamp, the
    /// AVTPDU's length, and which of its interface's held slots holds the AVTPDU.
    struct HeldFrame
    {
        ieee::Eui48 dest_mac{};
        uint64_t tap_gptp_ns{0};
        uint16_t length{0};
        uint8_t slot{0};
    };
    /// Spread frames per AVB interface, in departure order: the media thread holds, the kicking thread
    /// sends what is due. Room for a few wakes of a port's streams.
    static constexpr size_t HELD_FRAMES = 16;
    /// The AVTPDU slots of each interface, one more than its pipe holds: the frame the kicking thread
    /// is sending has left the pipe, so the media thread may fill HELD_FRAMES slots while it does,
    /// and the slots are used in turn, so the one it is sending is the last to be filled again.
    static constexpr size_t HELD_SLOTS = HELD_FRAMES + 1;
    /// The longest AVTPDU any stream makes: the room each held slot has when the configuration names none.
    static constexpr uint16_t LONGEST_HELD_AVTPDU =
        static_cast<uint16_t>(std::max({MAX_AM824_FRAME, MAX_AAF_FRAME, MAX_CRF_FRAME}));
    /// The room each held slot of interface @p i has: the configuration's, else LONGEST_HELD_AVTPDU.
    [[nodiscard]] static auto held_octets(TalkerStreamsConfig const& config, size_t const i) noexcept -> size_t
    {
        return config.held_frame_octets.has_value() ? size_t{config.held_frame_octets->at(i)} : size_t{LONGEST_HELD_AVTPDU};
    }
    std::array<HeldFrames<HeldFrame, HELD_FRAMES>, nanoavb::MAX_AVB_INTERFACES> held_{};
    /// Each interface's HELD_SLOTS slots of held_frame_octets octets, taken when the streams are made.
    std::array<std::pmr::vector<uint8_t>, nanoavb::MAX_AVB_INTERFACES> held_bytes_;
    /// The slot each interface's next held frame takes, counted on. The media thread.
    std::array<uint32_t, nanoavb::MAX_AVB_INTERFACES> held_next_{};
    /// held_bytes_ for @p config, taken from @p resource.
    [[nodiscard]] static auto held_rooms(TalkerStreamsConfig const& config, std::pmr::memory_resource* resource)
        -> std::array<std::pmr::vector<uint8_t>, nanoavb::MAX_AVB_INTERFACES>;
    /// @p payload into the next held slot of interface @p i: which slot. The media thread.
    [[nodiscard]] auto store_held(size_t i, std::span<uint8_t const> payload) noexcept -> uint8_t;
    /// Send what waits on interface @p i, whatever its departure: whether nothing waits there now and
    /// nothing is on its way, so that a frame sent next keeps its place. The media thread.
    [[nodiscard]] auto send_all_held(size_t i) noexcept -> bool;
    /// The frames held for interface @p i that are due by @p now_ns, sent by the media thread.
    void send_held_here(size_t i, uint64_t now_ns) noexcept;
    /// Whether interface @p i can hold one more frame of @p octets. A full hold whose frames should
    /// have left before this wake has a kicking thread that is behind: they are sent here, so that
    /// a new frame does not go before them.
    [[nodiscard]] auto room_to_hold(size_t i, size_t octets) noexcept -> bool;
    /// The AVTPDU @p frame of interface @p i holds.
    [[nodiscard]] auto held_avtpdu(size_t i, HeldFrame const& frame) const noexcept -> std::span<uint8_t const>;
    std::atomic<uint64_t> held_overflows_{0};
    /// Calls a stream port refused, counted by the thread that made them (port_refusals): the media
    /// thread and the kicking thread both commit and flush, so each is a real add.
    std::atomic<uint64_t> starts_refused_{0};
    CommitRefusalCounts commits_refused_{};
    std::atomic<uint64_t> flushes_refused_{0};
    std::atomic<uint64_t> cycle_ends_refused_{0};
    /// The held frames of AVB interface @p avb_interface due by @p now_ns, committed on @p port. The kicking thread.
    void send_held(uint16_t avb_interface, StreamPort& port, uint64_t now_ns);
    /// @p frame of @p slot to its interface's port, or held for its departure: false when the port refused it.
    [[nodiscard]] auto send_or_hold(TalkerStreamSlot& slot, std::span<uint8_t const> frame, uint64_t launch_time_ns) -> bool;
    /// @p payload of @p slot held until its departure; false, counted, when it cannot be (its hold full).
    [[nodiscard]] auto hold(TalkerStreamSlot const& slot, std::span<uint8_t const> payload) noexcept -> bool;
    ptpclient::MediaClockGenerator const& media_clock_;
    WakeTime<MediaGptpClock> last_gptp_ns_;
    std::pmr::memory_resource* mem_resource_;

    /// Build @p slot's serializer (and AAF reframer) for @p spec, its stream
    /// @p stream_id: what open_stream and reformat_stream share.
    [[nodiscard]] auto shape(TalkerStreamSlot& slot, StreamSpec const& spec, tsn::StreamId stream_id) -> Status;
    /// Re-shape @p slot for @p spec through a trial, swapped in under the slot's guard.
    [[nodiscard]] auto reshape(TalkerStreamSlot& slot, StreamSpec const& spec) -> Status;
    /// Move @p trial's serializers into @p slot, carrying the stream's counts over. Under the guard.
    static void adopt_shape(TalkerStreamSlot& slot, TalkerStreamSlot&& trial, StreamSpec const& spec) noexcept;
    /// Send the AVTPDU @p serialize writes into the port's frame, in a window of at most @p max_frame
    /// octets (its length, 0: none), due at @p launch_time_ns, restoring @p ctx when the port refuses it.
    template <typename Context, typename Serialize>
    [[nodiscard]] auto send_serialized(
        TalkerStreamSlot& slot, Context& ctx, size_t max_frame, uint64_t launch_time_ns, Serialize const& serialize) -> bool;
    /// The window an AVTPDU is built in before it goes to the port: @p length octets of tx_buf_,
    /// empty with no port or for a length past it. Media thread.
    [[nodiscard]] auto tx_begin(size_t length) noexcept -> std::span<uint8_t>;
    /// One AVTP stream frame to @p dest_mac on the port, due at @p launch_time_ns: VLAN tag from
    /// @p avb_interface's VLAN, source the port's address, recorded to the pcap tap. False when the port refuses it.
    [[nodiscard]] auto send_to_port(
        StreamPort& port,
        uint16_t avb_interface,
        ieee::Eui48 const& dest_mac,
        std::span<uint8_t const> payload,
        uint64_t launch_time_ns,
        uint64_t tap_gptp_ns) -> bool;
    /// A slot on @p port for a frame due at @p launch_time_ns, timed (StreamPort::launch_time()); refused when
    /// the window refuses the frame, or the port has no slot (counted, its time withdrawn). Under the guard.
    [[nodiscard]] auto start_timed(StreamPort& port, uint64_t launch_time_ns) -> StatusValue<net::EthernetTxSlot>;
    /// send_serialized() while frames are dropped late (drop_late): the AVTPDU rendered into tx_buf_, counted
    /// in late_drops() when made, and not sent: false.
    template <typename Serialize>
    [[nodiscard]] auto drop_late_frame(size_t max_frame, Serialize const& serialize) -> bool;
    /// send_serialized() on a @p port only this thread drives: the AVTPDU rendered into the port's slot.
    template <typename Context, typename Serialize>
    [[nodiscard]] auto send_in_place(
        StreamPort& port,
        TalkerStreamSlot& slot,
        Context& ctx,
        size_t max_frame,
        uint64_t launch_time_ns,
        Serialize const& serialize) -> bool;
    /// send_serialized() on a serialized port: rendered into tx_buf_, then copied into a slot under the guard.
    template <typename Context, typename Serialize>
    [[nodiscard]] auto send_staged(
        TalkerStreamSlot& slot, Context& ctx, size_t max_frame, uint64_t launch_time_ns, Serialize const& serialize) -> bool;
    /// @p serialize's AVTPDU into the port's @p frame and committed due at @p launch_time_ns, or the frame given back.
    template <typename Context, typename Serialize>
    [[nodiscard]] auto serialize_into(
        StreamPort& port,
        TalkerStreamSlot& slot,
        Context& ctx,
        net::EthernetTxSlot const& frame,
        size_t max_frame,
        uint64_t launch_time_ns,
        Serialize const& serialize) -> bool;
    /// @p slot's 802.1Q-tagged stream header from @p src_mac at the start of @p buffer: its length, 0 when it does not fit.
    [[nodiscard]] auto store_stream_header(
        TalkerStreamSlot const& slot, ieee::Eui48 const& src_mac, std::span<uint8_t> buffer) const noexcept -> size_t;
    /// @p slot's 802.1Q-tagged stream header from @p src_mac: its destination, the VID and PCP in force.
    [[nodiscard]] auto stream_header(TalkerStreamSlot const& slot, ieee::Eui48 const& src_mac) const noexcept
        -> ieee::EthernetFrame;
    /// Up to @p length octets of @p buffer after its @p header octets: where the AVTPDU is serialized.
    [[nodiscard]] static auto payload_window(std::span<uint8_t> buffer, size_t header, size_t length) noexcept
        -> std::span<uint8_t>;
    /// Commit @p frame, its @p header octets then its @p length-octet AVTPDU, due at @p launch_time_ns (its
    /// launch time fixed now, StreamPort::stamp_launch_time), counted on @p slot.
    [[nodiscard]] auto commit_frame(
        StreamPort& port,
        TalkerStreamSlot& slot,
        net::EthernetTxSlot const& frame,
        size_t header,
        size_t length,
        uint64_t launch_time_ns) -> bool;
    /// Record @p length bytes of @p slot to the pcap tap when armed, then commit on @p port. Under the guard.
    [[nodiscard]] auto commit_stream_frame(StreamPort& port, net::EthernetTxSlot const& slot, size_t length, uint64_t tap_gptp_ns)
        -> bool;
    /// flush_tx() of one @p port: its kick (unless another thread kicks) and the end of its cycle.
    [[nodiscard]] auto flush_port(StreamPort& port) -> Status;
    /// The port of @p slot's AVB interface; null when none is bound.
    [[nodiscard]] auto port_for(TalkerStreamSlot const& slot) const noexcept -> StreamPort*;
    /// AVB interface @p avb_interface's port to @p port when it is open, else none; port_ follows.
    void bind_port(uint16_t avb_interface, StreamPort& port) noexcept;

    // Owned TX state.
    sg14::inplace_vector<TalkerStreamSlot, MAX_ENTITY_STREAMS> slots_{};
    /// Per-stream locks between the media thread's transmits (try_lock, never waits) and the
    /// reactor's reformat_stream (lock), by STREAM_OUTPUT index.
    std::array<itc::SpinLock, MAX_ENTITY_STREAMS> guards_{};
    /// Per-stream STOP_STREAMING latches (see set_stream_stopped).
    std::array<std::atomic<bool>, MAX_ENTITY_STREAMS> stream_stopped_{};
    /// Each stream output's shift of its presentation times (set_presentation_shift), by stream index.
    std::array<std::atomic<int64_t>, MAX_ENTITY_STREAMS> presentation_shift_ns_{};
    /// Each AVB interface's gPTP time less the media clock's (set_interface_time_offset).
    std::array<std::atomic<int64_t>, nanoavb::MAX_AVB_INTERFACES> interface_time_offset_ns_{};
    /// Per-stream transmit counters, by STREAM_OUTPUT index (see tx_counters).
    std::array<TalkerTxCounters, MAX_ENTITY_STREAMS> tx_counters_{};
    /// Per-stream signal presence (set_signal_presence), SIGNAL_PRESENCE_REPORTED set once reported.
    std::array<std::atomic<uint64_t>, MAX_ENTITY_STREAMS> signal_presence_{};
    static constexpr uint64_t SIGNAL_PRESENCE_REPORTED = uint64_t{1} << 63U;
    /// Per-stream media clock restart requests, counted by whichever thread asks (toggle_media_clock_restart).
    std::array<std::atomic<uint32_t>, MAX_ENTITY_STREAMS> mr_requests_{};
    /// The counter in mr_requests_ each STREAM_OUTPUT's restarts are counted on: its own, or a redundant pair's
    /// lower index (restart_counter_for_spec), set before the stream is marked open.
    std::array<std::atomic<uint16_t>, MAX_ENTITY_STREAMS> restart_counters_{};
    /// Whether STREAM_OUTPUT index is open: what toggle_media_clock_restart() may read on any
    /// thread, where slots_ is the opening thread's. Set by open_stream(), cleared by close_tx().
    std::array<std::atomic<bool>, MAX_ENTITY_STREAMS> stream_open_{};
    /// STREAM_OUTPUT @p stream_index is open, or no longer; nothing past MAX_ENTITY_STREAMS.
    void mark_open(uint16_t stream_index, bool open) noexcept;
    /// @p slot, opened, joins the slots: the restart requests so far are not its own, and it is
    /// marked open once it is among them.
    void keep_opened(TalkerStreamSlot slot);
    /// The requests counted for STREAM_OUTPUT @p stream_index, 0 past MAX_ENTITY_STREAMS.
    [[nodiscard]] auto mr_requests(uint16_t stream_index) const noexcept -> uint32_t;
    /// The restart requests @p slot's mr follows: its pair's one count, or its own stream's. The slot's thread.
    [[nodiscard]] auto mr_requests_for_slot(TalkerStreamSlot const& slot) const noexcept -> uint32_t;
    /// The restart requests and media clock re-anchors @p slot's mr would follow now.
    [[nodiscard]] auto restarts_now(TalkerStreamSlot const& slot) const noexcept -> std::pair<uint32_t, uint64_t>;
    /// transmit_aaf_raw()'s and transmit_am824_raw()'s send through @p slot's serializer @p ctx, the guard held.
    [[nodiscard]] auto send_aaf_raw(
        TalkerStreamSlot& slot, avtp::AafStreamOutputContext& ctx, RawAudioPdu const& pdu, StreamRawRenderFn const& render) -> bool;
    [[nodiscard]] auto send_am824_raw(
        TalkerStreamSlot& slot, avtp::Am824StreamOutputContext& ctx, RawAudioPdu const& pdu, StreamRawRenderFn const& render)
        -> bool;
    /// copy_numbering()'s copy, both guards held.
    void copy_slot_numbering(TalkerStreamSlot& from, TalkerStreamSlot& to) const noexcept;
    /// drop_late(): whether the frames made now are dropped, and how many were. The media thread sets it.
    bool dropping_late_{false};
    std::atomic<uint64_t> late_drops_{0};

    /// Each AVB interface's stream port (open_tx, open_tx_on), null where none is bound; borrowed.
    std::array<StreamPort*, nanoavb::MAX_AVB_INTERFACES> ports_{};
    /// The first port bound, null with none: whether there is a port at all.
    StreamPort* port_{nullptr};
    /// The TX kick lives on another thread (set_external_kick).
    bool external_kick_{false};
    /// An AVTPDU being built (tx_begin): media thread only.
    std::array<uint8_t, net::MAX_ETHERNET_PAYLOAD> tx_buf_{};
    /// TX stream capture (diagnostic). last_tx_gptp_ns_ is set just before each
    /// send so the captured frame carries the gPTP TX time.
    TxPcapRecorder tx_pcap_recorder_{};
    uint64_t last_tx_gptp_ns_{0};
};

// ---------------------------------------------------------------------------
// Raw AAF serialization (pure, socket-free -- unit-testable in isolation).
// ---------------------------------------------------------------------------

/// Build one AAF frame into @p frame for @p frames frames, AVTP timestamp the low 32 bits of
/// @p pts_ns (no offset added), payload filled by @p render, with the tu and mr bits given. Returns the length
/// (sequence advanced), or 0 with @p ctx untouched for a format with no byte layout, a short @p frame or @p render false.
[[nodiscard]] auto serialize_aaf_raw(
    avtp::AafStreamOutputContext& ctx,
    std::span<uint8_t> frame,
    uint16_t frames,
    uint64_t first_index,
    uint64_t pts_ns,
    StreamRawRenderFn const& render,
    bool timestamp_uncertain = false,
    bool media_clock_restart = false) -> size_t;

/// Build one AM824 frame from float samples into @p frame (zeroed first): @p samples per channel of the
/// interleaved @p src, presented at @p now_ns plus the context's offset, tu and mr as given. The length, or 0 for none.
[[nodiscard]] auto serialize_am824_float(
    avtp::Am824StreamOutputContext& ctx,
    std::span<uint8_t> frame,
    uint32_t samples,
    uint64_t now_ns,
    std::span<float const> src,
    bool timestamp_uncertain,
    bool media_clock_restart) -> size_t;
/// As serialize_am824_float, one AAF frame.
[[nodiscard]] auto serialize_aaf_float(
    avtp::AafStreamOutputContext& ctx,
    std::span<uint8_t> frame,
    uint16_t samples,
    uint64_t now_ns,
    std::span<float const> src,
    bool timestamp_uncertain,
    bool media_clock_restart) -> size_t;

/// One IEC 61883-6 AM824 frame of @p frames blocks from sample @p first_index (the DBC, mod 256) at @p pts_ns (no
/// offset added), tu and mr as given; @p render writes frames x channels big-endian quadlets. The length (sequence
/// advanced), or 0 with @p ctx untouched for > 32 blocks, a short @p frame or @p render false.
[[nodiscard]] auto serialize_am824_raw(
    avtp::Am824StreamOutputContext& ctx,
    std::span<uint8_t> frame,
    uint16_t frames,
    uint64_t first_index,
    uint64_t pts_ns,
    StreamRawRenderFn const& render,
    bool timestamp_uncertain = false,
    bool media_clock_restart = false) -> size_t;

// ---------------------------------------------------------------------------
// CRF timestamp math (pure, socket-free -- unit-testable in isolation).
// ---------------------------------------------------------------------------

/// Spacing, in media-clock (@p sample_rate) samples, between consecutive CRF
/// timestamps. The DECLARED interval is in CRF base-frequency events; one such
/// event spans sample_rate/base_frequency audio samples. Returns 0 iff
/// base_frequency is 0 (degenerate config).
[[nodiscard]] constexpr auto crf_sample_stride(uint16_t interval, uint32_t base_frequency, uint32_t sample_rate) noexcept
    -> uint32_t
{
    return base_frequency == 0 ? 0U : static_cast<uint32_t>(interval) * sample_rate / base_frequency;
}

/// The media-clock base index for the next CRF PDU: the live media-clock
/// position (tick.first_index) floored to a sample_stride boundary so
/// successive PDUs stay contiguous. Re-basing to the live index each PDU is
/// what keeps CRF timestamps tracking gPTP-now instead of the anchor.
[[nodiscard]] constexpr auto crf_aligned_base(uint64_t first_index, uint32_t sample_stride) noexcept -> uint64_t
{
    return sample_stride == 0 ? first_index : (first_index / sample_stride) * sample_stride;
}

/// The media-clock index a CRF schedule starts at: the first sample_stride
/// boundary at or after the live position. The first PDU is then sent by the
/// wake that covers its index, as every later one is, and leaves as far ahead
/// of its timestamp as they do. The boundary before the live position
/// (crf_aligned_base) is already up to a stride behind: a PDU sent for it
/// goes out that much after the moment it was owed, and with a presentation
/// offset shorter than the stride a listener receives it past its timestamp
/// (LATE_TIMESTAMP, Milan v1.3 Table 5.6).
[[nodiscard]] constexpr auto crf_start_base(uint64_t const live, uint32_t const sample_stride) noexcept -> uint64_t
{
    uint64_t const before = crf_aligned_base(live, sample_stride);
    return before == live ? live : before + sample_stride;
}

/// What crf_schedule decided for one wake: the base index of the PDU to send
/// now, if one is owed, and the schedule to carry to the next wake.
struct CrfSchedule
{
    std::optional<uint64_t> send{};
    std::optional<uint64_t> due{};
};

/// Whether this wake owes a CRF PDU. A PDU covers @p span media-clock samples
/// (timestamps_per_packet x stride), so PDUs are owed at every multiple of
/// span from the first one, however many wakes that takes: the count per
/// second is the sample rate over span (459.375 at 44.1 kHz for a span of
/// 96), not a count of wakes. @p due is the index the next PDU is owed at,
/// nullopt when nothing is scheduled; the wake covers [@p live, @p live +
/// @p samples). Nothing scheduled, or a due index more than a span away from
/// the live position (the gate just opened, the media clock stepped), starts
/// again at the first stride boundary at or after the live position
/// (crf_start_base): no PDU is sent for an index a wake before this one
/// covered.
[[nodiscard]] constexpr auto crf_schedule(
    std::optional<uint64_t> due, uint64_t const live, uint32_t const samples, uint32_t const stride, uint64_t const span) noexcept
    -> CrfSchedule
{
    if ((!due) || ((*due + span) <= live) || ((live + span) < *due)) {
        due = crf_start_base(live, stride);
    }
    if ((span == 0) || (*due >= (live + samples))) {
        return {.send = std::nullopt, .due = due};
    }
    return {.send = *due, .due = *due + span};
}

/// Fill @p timestamps with @p media_clock's presentation times (offset included) for sample indices
/// from @p base_index spaced by @p sample_stride. Pure.
void fill_crf_timestamps(
    ptpclient::MediaClockGenerator const& media_clock,
    uint64_t base_index,
    uint32_t sample_stride,
    std::span<uint64_t> timestamps) noexcept;

/// The same with every timestamp moved by @p shift_ns: a stream with a presentation time offset of
/// its own (TalkerStreams::set_presentation_shift).
void fill_crf_timestamps(
    ptpclient::MediaClockGenerator const& media_clock,
    uint64_t base_index,
    uint32_t sample_stride,
    int64_t shift_ns,
    std::span<uint64_t> timestamps) noexcept;

/// Build one CRF frame into @p frame carrying @p timestamps verbatim with @p ctx's stream id, type
/// and sequence, and the tu and mr bits given. Returns the length (counters advanced), or 0 with @p ctx
/// untouched for a count other than ctx.timestamps_per_packet (or zero) or a short @p frame. Pure.
[[nodiscard]] auto serialize_crf_raw(
    avtp::CrfStreamOutputContext& ctx,
    std::span<uint8_t> frame,
    std::span<uint64_t const> timestamps,
    bool timestamp_uncertain = false,
    bool media_clock_restart = false) -> size_t;

//
// Stream frame templates (pure, socket-free)
//

/// The template of an AAF stream's frames of @p frames frames behind @p header (stream_frame_header()): the AVTPDU
/// header transmit_aaf() sends for @p ctx's stream, format and channels. nullopt for a format with no byte layout,
/// no frames, or a frame past an Ethernet payload.
[[nodiscard]] auto aaf_frame_template(
    avtp::AafStreamOutputContext const& ctx, uint16_t frames, ieee::EthernetFrame const& header) noexcept
    -> std::optional<StreamFrameTemplate>;
/// The template of a CRF stream's frames behind @p header: the AVTPDU header transmit_crf() sends for @p ctx's
/// stream, its timestamps the payload. nullopt for none, or more than MAX_CRF_TIMESTAMPS_PER_PDU.
[[nodiscard]] auto crf_frame_template(avtp::CrfStreamOutputContext const& ctx, ieee::EthernetFrame const& header) noexcept
    -> std::optional<StreamFrameTemplate>;

}  // namespace statusbar::avb_entity
