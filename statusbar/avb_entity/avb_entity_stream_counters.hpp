#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_stream_counters.hpp
/// @brief IEEE 1722.1 STREAM_INPUT health counters + the per-packet update.
///
/// Pulled out of AvbEntityAudioIO so the counter bookkeeping (and its lock /
/// timestamp-cadence logic) is unit-testable without standing up a full entity.

#include "statusbar/stats/stats_atomic_histogram.hpp"
#include "statusbar/stats/stats_atomic_time_stats.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace statusbar::avb_entity {

/// How far a CRF AVTPDU's first timestamp may lie from its receipt on gPTP time and still lock its input
/// (ListenerStreams::set_crf_lead_window): a stamp of another time is no clock this entity can follow.
struct CrfLeadWindow
{
    uint64_t behind_ns{0};  ///< the most a stamp may lie behind its receipt
    uint64_t ahead_ns{0};   ///< the most it may lie ahead of it
    /// Read every stamp from its low 32 bits, widened to the time nearest receipt (IEEE 1722-2016 Clause 4.4.4), for
    /// the lock and for the input's consumers alike: a talker that sign-extends gPTP's seconds.
    bool timestamps_32_bit{false};
};

/// Where a CRF AVTPDU lies against its input's CrfLeadWindow (tally_stream_input_packet's @p stamp_lead).
enum class StampLead : uint8_t
{
    unchecked,  ///< no window: the step alone decides, as for any input
    within,
    outside,  ///< no lock is gained and one held is lost
    unknown,  ///< no gPTP time to read it against: nothing gained and nothing lost
};

/// What an input's owner says of the media clock its stream carries (ListenerStreams::notify_media_lock_verdict).
enum class MediaLockVerdict : uint8_t
{
    accepted,  ///< the step decides, as for any input
    pending,   ///< no verdict yet: a lock held stays, none is gained
    refused,   ///< a lock held is lost and none is gained
};

/// Where a CRF AVTPDU whose first timestamp is @p first_timestamp_ns, received at @p gptp_now_ns (0: not known), lies
/// against @p window (none: unchecked).
[[nodiscard]] auto crf_stamp_lead(
    std::optional<CrfLeadWindow> const& window, uint64_t first_timestamp_ns, int64_t gptp_now_ns) noexcept -> StampLead;

/// IEEE 1722.1 STREAM_INPUT counters (Clause 7.4.42) for incoming-stream
/// health, queryable via AECP GET_COUNTERS. Published values are atomic
/// (written on the RX thread, read by the AECP handler); the lock/sequence
/// detector state below is touched only on the RX thread, but for is_locked
/// and restart_run, which either thread sets when the input loses its stream
/// (restart_stream_input).
struct StreamInputCounters
{
    std::atomic<uint32_t> media_locked{0};
    std::atomic<uint32_t> media_unlocked{0};
    /// Each media lock lost for a reason other than a controller's unbind:
    /// playback interrupted (Milan v1.3 Table 5.6).
    std::atomic<uint32_t> stream_interrupted{0};
    std::atomic<uint32_t> seq_num_mismatch{0};
    std::atomic<uint32_t> media_reset{0};
    std::atomic<uint32_t> timestamp_uncertain{0};
    std::atomic<uint32_t> timestamp_valid{0};
    std::atomic<uint32_t> timestamp_not_valid{0};
    std::atomic<uint32_t> unsupported_format{0};
    std::atomic<uint32_t> late_timestamp{0};
    std::atomic<uint32_t> early_timestamp{0};
    std::atomic<uint32_t> frames_rx{0};

    /// How much of the presentation offset was left when the listener examined
    /// each timestamped frame: avtp_timestamp minus the listener's gPTP now, in
    /// ns. Positive = time to spare; negative = LATE_TIMESTAMP, and by how much.
    /// Every tv=1 frame when gPTP now is known. Lock-free (written on the RX
    /// thread, read for the exit report). The histogram answers "how late" and
    /// "how much margin" at once: see margin_histogram_config_for().
    stats::AtomicTimeStats margin{};
    /// The late frames alone: how far past presentation each one was, in ns (>0).
    stats::AtomicTimeStats lateness{};
    stats::AtomicHistogram<128> margin_histogram{margin_histogram_config_for(DEFAULT_PRESENTATION_OFFSET_NS)};

    static constexpr uint64_t DEFAULT_PRESENTATION_OFFSET_NS = 1'000'000;

    /// The margin histogram's range for a talker presenting @p
    /// presentation_offset_ns ahead: [-offset/2, +1.5 offset) in 128 bins, so
    /// a healthy stream sits in the upper half and a late frame is resolved to
    /// a 64th of the offset (15.6 us at 1 ms). Both ends of a statusbar link
    /// use the same offset, so the listener's own value is the right guess.
    [[nodiscard]] static constexpr auto margin_histogram_config_for(uint64_t const presentation_offset_ns) noexcept
        -> stats::AtomicHistogramConfig
    {
        auto const offset = static_cast<int64_t>(presentation_offset_ns);
        int64_t const bin = std::max<int64_t>(1, (2 * offset) / 128);
        return stats::AtomicHistogramConfig{.low_ns = -offset / 2, .high_ns = (-offset / 2) + (128 * bin), .bin_width_ns = bin};
    }

    bool have_prev{false};
    bool have_prev_ts{false};
    uint8_t prev_seq{0};
    bool prev_mr{false};
    uint32_t prev_ts{0};
    // Previous inter-(valid-)timestamp step, for constant-step media lock. AAF
    // steps 125 us/packet; AM824's avtp_timestamp follows the 61883-6 SYT
    // cadence (SYT_INTERVAL=16 @ 96 kHz -> 166.67 us between valid stamps, on 3
    // of every 4 packets), so we lock on a STEADY step, not a hardcoded value.
    uint32_t prev_delta{0};
    bool have_prev_delta{false};
    int locked_run{0};
    /// Whether the input is synchronized on the media clock: MEDIA_LOCKED is
    /// then one more than MEDIA_UNLOCKED, and otherwise equal to it (Milan
    /// v1.3 5.3.8.10). Set on the RX thread alone, after it has counted
    /// MEDIA_LOCKED; cleared by an exchange on either thread, whose winner
    /// counts MEDIA_UNLOCKED. So MEDIA_UNLOCKED never runs ahead.
    std::atomic<bool> is_locked{false};
    /// Set when the input loses its stream (restart_stream_input); the RX
    /// thread clears it at its next AVTPDU and forgets the packets before it,
    /// so that AVTPDU starts a stream.
    std::atomic<bool> restart_run{false};
    /// The owner's verdict on the media clock (set_stream_input_lock_verdict); accepted until it says otherwise, a
    /// talker change included: the verdict is the owner's, and so is its end.
    std::atomic<MediaLockVerdict> lock_verdict{MediaLockVerdict::accepted};
    /// Set with a verdict other than accepted; the RX thread clears it at its next step and restarts the run there, so
    /// an input accepted again before any AVTPDU still needs LOCK_RUN_THRESHOLD steady steps.
    std::atomic<bool> requalify{false};
};

/// Update one StreamInputCounters from a received stream packet.
///
/// Pure w.r.t. entity state: the gPTP-now reference, the media-lock tolerance,
/// and the nominal sample rate are passed in. `gptp_now_ns` may be 0 to skip
/// LATE/EARLY detection.
///
/// @p ts_sparse marks a format that legitimately omits the AVTP timestamp on
/// some packets: IEC 61883-6 (AM824) carries a valid timestamp only on the
/// SYT-bearing packets (SYT_INTERVAL cadence), so tv=0 in between is NORMAL,
/// not an anomaly. When set, those tv=0 packets are counted in neither the
/// TIMESTAMP_VALID nor the TIMESTAMP_NOT_VALID bucket. For AAF (ts_sparse
/// false) every packet carries a timestamp, so tv=0 is a real fault and is
/// tallied as TIMESTAMP_NOT_VALID.
///
/// @p stamp_lead is where a CRF AVTPDU lies against its input's window (crf_stamp_lead): outside, its step gains no
/// lock and loses one held without an interruption, and the run starts afresh; unknown, it does neither.
void tally_stream_input_packet(
    StreamInputCounters& c,
    uint8_t seq,
    uint32_t avtp_ts,
    bool tv,
    bool tu,
    bool mr,
    bool format_ok,
    uint64_t samples_per_ch,
    bool ts_sparse,
    int64_t gptp_now_ns,
    uint32_t lock_tolerance_ns,
    uint32_t sample_rate_hz,
    StampLead stamp_lead = StampLead::unchecked);

/// One received AVTPDU the input does not take: not of its format, or not well
/// formed past the two header fields read for it here. It counts as received
/// and as UNSUPPORTED_FORMAT, as tally_stream_input_packet() counts one with
/// format_ok false, and it keeps its place in the stream: @p seq and @p mr are
/// its sequence_num and mr, followed as every AVTPDU's are. Milan v1.3 Table
/// 5.6 counts SEQ_NUM_MISMATCH for "a Stream Data AVTPDU ... received with a
/// non-sequential sequence_num field" and MEDIA_RESET when mr "was toggled in
/// any of the received Stream Data AVTPDUs", whatever their format. So the
/// AVTPDU after one refused is not out of sequence for it, and a toggle of mr
/// it carried is counted. Nothing of its timestamp is counted and the media
/// lock is left as it is. RX thread.
void tally_rejected_stream_input_packet(StreamInputCounters& c, uint8_t seq, bool mr);

/// One received packet of a stopped input, discarded unread (Milan v1.3
/// 5.3.8.7: "a stopped Stream Input shall discard the Stream AVTPDUs it
/// receives"). It counts as received, FRAMES_RX, and as nothing else. An
/// input that was locked is no longer synchronized on the media clock
/// (MEDIA_UNLOCKED, so that MEDIA_LOCKED equals it, 5.3.8.10), and what the
/// detector knew of the stream is forgotten: a start then begins from the
/// stream as it is, with no SEQ_NUM_MISMATCH or MEDIA_RESET for the packets
/// nobody looked at. RX thread.
void tally_discarded_stream_input_packet(StreamInputCounters& c) noexcept;

/// The input is no longer synchronized on the media clock: when it was
/// locked, MEDIA_UNLOCKED is counted, once, and it is not locked. Nothing
/// otherwise. Called when the input loses its stream (an unbind, a
/// disconnect, a Milan sink that leaves its settled state): with no stream
/// there is nothing to be synchronized on, and no AVTPDU will come to show
/// it. Milan v1.3 5.3.8.10: "either MEDIA_LOCKED=MEDIA_UNLOCKED (in this
/// case, the input stream is not synchronized on the media clock), or
/// MEDIA_LOCKED=MEDIA_UNLOCKED+1". Either thread.
void unlock_stream_input(StreamInputCounters& c) noexcept;

/// The input lost the media lock for a reason other than a controller's
/// unbind (a step out of tolerance, its talker's stream gone): if it was locked,
/// MEDIA_UNLOCKED and STREAM_INTERRUPTED count once (Milan v1.3 Table 5.6). Either thread.
void interrupt_stream_input(StreamInputCounters& c) noexcept;

/// The input's owner says of its media clock @p verdict (IEEE 1722.1-2021 Clause 7.4.42.2.4): refused, a lock held is
/// lost (unlock_stream_input: MEDIA_UNLOCKED, no STREAM_INTERRUPTED, so no media clock restart); refused or pending,
/// none is gained and the step run starts afresh (requalify). A data plane's reported lock (add_stream_input_counts)
/// follows the verdict too. Either thread; safe to call twice.
void set_stream_input_lock_verdict(StreamInputCounters& c, MediaLockVerdict verdict) noexcept;

/// The input lost its stream: unlock_stream_input(), and the RX thread's next
/// AVTPDU is the first of a stream, compared with none before it (no
/// SEQ_NUM_MISMATCH, MEDIA_RESET or timestamp step from the old stream's last
/// packet). Either thread; safe to call twice.
void restart_stream_input(StreamInputCounters& c) noexcept;

/// What a data plane beside the stream port received of one STREAM_INPUT since it last said, in
/// StreamInputCounters' terms: the AVTPDUs, of them those tally_stream_input_packet() would count in each
/// counter, and the media lock as it checks it now.
struct StreamInputCounts
{
    uint32_t frames_rx{0};
    uint32_t seq_num_mismatch{0};
    uint32_t media_reset{0};
    uint32_t timestamp_uncertain{0};
    uint32_t timestamp_valid{0};
    uint32_t timestamp_not_valid{0};
    uint32_t unsupported_format{0};
    uint32_t late_timestamp{0};
    uint32_t early_timestamp{0};
    std::optional<bool> media_locked{};  ///< nullopt: it does not check the lock
};

/// Add @p counts to @p c, a lock gained or lost counted as tally_stream_input_packet() counts it (a loss is an
/// interruption, interrupt_stream_input()). A report with AVTPDUs or a lock clears a pending restart_run and gains
/// no lock. The one thread that reports the stream, in the RX thread's place.
void add_stream_input_counts(StreamInputCounters& c, StreamInputCounts const& counts) noexcept;

/// Milan v1.3 Table 5.6 STREAM_INPUT counters, made from StreamInputCounters'
/// running ones by observation interval: an interval counter counts the
/// intervals in which its running counter moved; MEDIA_LOCKED, MEDIA_UNLOCKED
/// and STREAM_INTERRUPTED count events since the last reset, answered live
/// (current()). Reactor thread.
struct StreamInputIntervals
{
    /// Where each value is: bit value 1 << i of counters_valid is values[i]
    /// (Milan v1.3 Table 5.13).
    enum Index : uint8_t
    {
        MEDIA_LOCKED = 0,
        MEDIA_UNLOCKED = 1,
        STREAM_INTERRUPTED = 2,
        SEQ_NUM_MISMATCH = 3,
        MEDIA_RESET = 4,
        TIMESTAMP_UNCERTAIN = 5,
        UNSUPPORTED_FORMAT = 8,
        LATE_TIMESTAMP = 9,
        EARLY_TIMESTAMP = 10,
        FRAMES_RX = 11,
    };
    /// The counters_valid bits of Milan v1.3 Table 5.13.
    static constexpr uint32_t VALID = 0x0000'0F3FU;
    static constexpr size_t COUNT = 12;

    /// The values as of the last fold, or zero since a reset.
    std::array<uint32_t, COUNT> values{};
    /// The running counters at the last fold (interval counters) or reset
    /// (event counters), by the same index.
    std::array<uint32_t, COUNT> last{};
    /// values as the last fold left them.
    std::array<uint32_t, COUNT> folded{};

    /// The values GET_COUNTERS answers now: the interval counters as of the
    /// last fold, the event counters of @p c as they stand, since the last
    /// reset (Table 5.6 counts those "each time"), MEDIA_UNLOCKED never ahead of MEDIA_LOCKED.
    [[nodiscard]] auto current(StreamInputCounters const& c) const noexcept -> std::array<uint32_t, COUNT>;
    /// End one observation interval of @p c: an input still locked that
    /// received nothing in it has lost its stream (interrupt_stream_input) and
    /// one that resumes starts a new run; each interval counter whose running
    /// counter moved counts one, and values becomes current(). True when a
    /// value differs from the last fold's. The caller drops the lock of an
    /// input that is stopped on purpose first.
    [[nodiscard]] auto fold(StreamInputCounters& c) noexcept -> bool;
    /// Zero every value: the input became bound (Milan v1.3 Section 5.3.8.10).
    /// An input that was not bound has no stream, so it is not locked.
    void reset(StreamInputCounters const& c) noexcept;
};

/// What a STREAM_OUTPUT has sent, as running counts: its starts and stops,
/// its AVTPDUs, those with tu set, and its mr toggles (read from
/// TalkerTxCounters at one instant).
struct StreamOutputTotals
{
    uint32_t starts{0};
    uint32_t stops{0};
    uint32_t pdus{0};
    uint32_t tu_pdus{0};
    uint32_t mr_toggles{0};
};

/// Milan v1.3 Table 5.4 STREAM_OUTPUT counters, made from StreamOutputTotals
/// by observation interval: STREAM_START and STREAM_STOP count starts and
/// stops, answered live (current()); MEDIA_RESET, TIMESTAMP_UNCERTAIN and
/// FRAMES_TX count the intervals with an mr toggle, a tu set or any AVTPDU,
/// each zeroed when the talker starts streaming. Reactor thread.
struct StreamOutputIntervals
{
    /// Where each value is: bit value 1 << i of counters_valid is values[i]
    /// (Milan v1.3 Table 5.14, IEEE 1722.1-2021 Table 7-158).
    enum Index : uint8_t
    {
        STREAM_START = 0,
        STREAM_STOP = 1,
        MEDIA_RESET = 3,
        TIMESTAMP_UNCERTAIN = 4,
        FRAMES_TX = 7,
    };
    /// The counters_valid bits of Milan v1.3 Table 5.14's mandatory counters.
    static constexpr uint32_t VALID = 0x0000'009BU;
    static constexpr size_t COUNT = 8;

    /// The values as of the last fold.
    std::array<uint32_t, COUNT> values{};
    /// The totals at the last fold.
    StreamOutputTotals last{};

    /// The values GET_COUNTERS answers at @p totals, read now: STREAM_START and
    /// STREAM_STOP as they stand (Table 5.4 counts them each time), the interval
    /// counters as of the last fold, or zero once the talker has started since.
    [[nodiscard]] auto current(StreamOutputTotals const& totals) const noexcept -> std::array<uint32_t, COUNT>;
    /// End one observation interval at @p totals: STREAM_START and STREAM_STOP
    /// as counted, the interval counters zeroed when the talker started in it,
    /// then each counts one when its total moved. True when a value changed.
    [[nodiscard]] auto fold(StreamOutputTotals const& totals) noexcept -> bool;
};

/// Append the presentation-margin report for one STREAM_INPUT to @p out:
/// late/early counts, margin and lateness statistics, and the margin histogram
/// as an ASCII bar chart. Nothing is appended when no frame carried a usable
/// timestamp. Exit-time reporting; reads the atomics relaxed.
void format_stream_input_timing_to(std::string& out, uint16_t stream_index, StreamInputCounters const& c);

}  // namespace statusbar::avb_entity
