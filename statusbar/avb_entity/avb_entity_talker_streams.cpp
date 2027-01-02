// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// TalkerStreams methods — the local AVB stream TX path. Slots are shaped by
// StreamSpecs derived from the entity blob (kit phase 1); the per-kind
// serialization bodies are unchanged from the named-slot era.

#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"

#include "statusbar/avtp/avtp.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/net/net_rawnet.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <optional>
#include <span>
#include <system_error>

namespace statusbar::avb_entity {

namespace {

/// One more in a counter that one thread writes: a load and a store, no read-modify-write.
void bump(std::atomic<uint32_t>& counter) noexcept
{
    counter.store(counter.load(std::memory_order_relaxed) + 1U, std::memory_order_relaxed);
}

/// One AVTPDU sent, with @p tu and @p mr: an mr that differs from the last AVTPDU's is a toggle.
void count_pdu(TalkerTxCounters& c, bool const tu, bool const mr) noexcept
{
    bump(c.pdus);
    if (tu) {
        bump(c.tu_pdus);
    }
    if (c.have_mr && (mr != c.last_mr)) {
        bump(c.mr_toggles);
    }
    c.last_mr = mr;
    c.have_mr = true;
}

/// @p k more in a counter that one thread writes.
void add(std::atomic<uint32_t>& counter, uint32_t const k) noexcept
{
    counter.store(counter.load(std::memory_order_relaxed) + k, std::memory_order_relaxed);
}

/// @p pdus AVTPDUs sent, @p tu_pdus of them with tu, every one with @p mr: an mr unlike the last AVTPDU's is a toggle.
void count_pdus(TalkerTxCounters& c, uint32_t const pdus, uint32_t const tu_pdus, bool const mr) noexcept
{
    add(c.pdus, pdus);
    add(c.tu_pdus, tu_pdus);
    if (c.have_mr && (mr != c.last_mr)) {
        bump(c.mr_toggles);
    }
    c.last_mr = mr;
    c.have_mr = true;
}

/// How many of @p sent's AVTPDUs are known to carry @p mr, the mr a toggle's hold is of: all of them without
/// last_mr; with it all when the wire carried @p mr before (@p c), the last one when it does from this report, else none.
auto pdus_carrying(TalkerTxCounters const& c, bool const mr, TalkerStreams::OffloadSent const& sent) noexcept -> uint32_t
{
    if (!sent.last_mr) {
        return sent.pdus;
    }
    if (*sent.last_mr != mr) {
        return 0;
    }
    return c.have_mr && (c.last_mr == mr) ? sent.pdus : 1U;
}

/// The counter a stream's media clock restarts are counted on: a redundant pair's lower index, so a restart asked of
/// either leg is one restart of both (Milan v1.3 Annex D); else its own.
auto restart_counter_for_spec(StreamSpec const& spec) noexcept -> uint16_t
{
    return spec.redundant_peer ? std::min(spec.index, *spec.redundant_peer) : spec.index;
}

/// Whether @p a and @p b are each other's redundant peers (StreamSpec::redundant_peer).
auto redundant_pair(TalkerStreamSlot const& a, TalkerStreamSlot const& b) noexcept -> bool
{
    return a.spec.redundant_peer == b.spec.index && b.spec.redundant_peer == a.spec.index;
}

/// @p slot's serializer's next sequence_num.
auto next_sequence_for(TalkerStreamSlot const& slot) noexcept -> uint8_t
{
    if (slot.aaf) {
        return slot.aaf->sequence_num;
    }
    if (slot.am824) {
        return slot.am824->sequence_num;
    }
    return slot.crf ? slot.crf->sequence_num : uint8_t{0};
}

/// @p slot's serializer to give its next AVTPDU sequence_num @p sequence.
void set_sequence(TalkerStreamSlot& slot, uint8_t const sequence) noexcept
{
    if (slot.aaf) {
        slot.aaf->sequence_num = sequence;
    } else if (slot.am824) {
        slot.am824->sequence_num = sequence;
    } else if (slot.crf) {
        slot.crf->sequence_num = sequence;
    }
}

/// One slot's serializer for an AM824 spec.
auto open_am824(TalkerStreamSlot& slot, StreamSpec const& spec, tsn::StreamId const stream_id) -> Status
{
    auto const rate = avtp::am824_sample_rate_from_hz(spec.format.sample_rate_hz);
    if ((!rate) || (spec.format.channels == 0)) {
        return failure(std::errc::invalid_argument);
    }
    slot.am824.emplace(stream_id, *rate, static_cast<uint8_t>(spec.format.channels), /*pres_offset=*/0);
    return success();
}

/// One slot's serializer and reframer for an AAF spec. The frame is the
/// format's: its samples_per_frame, else the Table 18 count for its rate (6
/// at 44.1 kHz, not rate/8000 = 5).
auto open_aaf(TalkerStreamSlot& slot, StreamSpec const& spec, tsn::StreamId const stream_id, std::pmr::memory_resource* mr)
    -> Status
{
    auto const rate = avtp::aaf_sample_rate_from_hz(spec.format.sample_rate_hz);
    slot.aaf_samples = static_cast<uint16_t>(aaf_samples_per_pdu(spec.format));
    if ((!rate) || (spec.format.channels == 0) || (slot.aaf_samples == 0)) {
        return failure(std::errc::invalid_argument);
    }
    slot.aaf.emplace(stream_id, spec.format.aaf_format, *rate, spec.format.channels, spec.format.bit_depth, /*pres_offset=*/0);
    slot.reframer.emplace(spec.format.channels, slot.aaf_samples, 4, mr);
    return success();
}

/// One slot's serializer for a CRF spec.
auto open_crf(TalkerStreamSlot& slot, StreamSpec const& spec, tsn::StreamId const stream_id) -> Status
{
    // More timestamps than transmit_crf()'s frame holds would be sent from beyond it.
    uint16_t const timestamps = spec.format.crf_timestamps_per_pdu;
    if ((spec.format.crf_base_frequency_hz == 0) || (timestamps == 0) || (timestamps > TalkerStreams::MAX_CRF_TIMESTAMPS_PER_PDU)) {
        return failure(std::errc::invalid_argument);
    }
    slot.crf.emplace(
        stream_id,
        static_cast<avtp::CrfType>(spec.format.crf_type),
        spec.format.crf_base_frequency_hz,
        static_cast<avtp::CrfPull>(spec.format.crf_pull),
        spec.format.crf_timestamp_interval,
        spec.format.crf_timestamps_per_pdu);
    return success();
}

/// The CRF header transmit_crf() sends for @p ctx's stream, sequence_num 0, tu and mr clear. Reads none of the
/// context's running state, so the reactor may call it while the media thread sends.
auto crf_header_for(avtp::CrfStreamOutputContext const& ctx) noexcept -> avtp::CrfPdu
{
    avtp::CrfPdu pdu{};
    pdu.init_audio_sample(ctx.stream_id, ctx.base_frequency, ctx.pull, ctx.timestamp_interval, ctx.timestamps_per_packet);
    return pdu;
}

/// The serializer @p spec's kind calls for, engaged on @p slot.
auto open_kind(TalkerStreamSlot& slot, StreamSpec const& spec, tsn::StreamId const stream_id, std::pmr::memory_resource* mr)
    -> Status
{
    switch (spec.format.kind) {
        case StreamKind::am824:
            return open_am824(slot, spec, stream_id);
        case StreamKind::aaf:
            return open_aaf(slot, spec, stream_id, mr);
        case StreamKind::crf:
            return open_crf(slot, spec, stream_id);
        case StreamKind::other:
        default:
            return failure(std::errc::not_supported);
    }
}

/// The window an audio AVTPDU is serialized into: the most a tagged frame
/// carries (a format needing more is refused by its serializer).
constexpr size_t MAX_AUDIO_PAYLOAD = net::MAX_ETHERNET_PAYLOAD;

/// @p slot's running sample count: an AAF stream's samples, an AM824 stream's DBC; 0 for a CRF stream.
auto running_samples_for_slot(TalkerStreamSlot const& slot) noexcept -> uint32_t
{
    if (slot.aaf) {
        return slot.aaf->running_sample_count;
    }
    return slot.am824 ? slot.am824->running_dbc : 0U;
}

/// @p slot's audio serializer to count on from @p samples (an AM824 stream's DBC).
void set_running_samples(TalkerStreamSlot& slot, uint32_t const samples) noexcept
{
    if (slot.aaf) {
        slot.aaf->running_sample_count = samples;
    }
    if (slot.am824) {
        slot.am824->running_dbc = samples;
    }
}

/// The stream's sequence number and sample count (the AM824 DBC) from @p from into
/// @p to's serializer, whatever kind each is, so that a re-shaped stream goes on.
void carry_over(TalkerStreamSlot const& from, TalkerStreamSlot& to) noexcept
{
    set_sequence(to, next_sequence_for(from));
    set_running_samples(to, running_samples_for_slot(from));
}

/// Whether a raw audio AVTPDU of @p frames is one @p slot's serializer builds: the checks serialize_am824_raw() and
/// serialize_aaf_raw() make before they render.
[[nodiscard]] auto raw_audio_fits(TalkerStreamSlot const& slot, uint16_t const frames) noexcept -> bool
{
    if (slot.am824) {
        size_t const channels = slot.am824->config.channel_count;
        return frames != 0 && frames <= avtp::Am824Pdu::MAX_SAMPLES_PER_PACKET && channels != 0 &&
            avtp::Am824Pdu::HEADER_LENGTH + (size_t{frames} * channels * avtp::Am824Pdu::BYTES_PER_SAMPLE) <= MAX_AUDIO_PAYLOAD;
    }
    size_t const payload =
        slot.aaf ? size_t{frames} * slot.aaf->channel_count * avtp::aaf_bytes_per_sample(slot.aaf->format) : size_t{0};
    return payload != 0 && avtp::AafPdu::HEADER_LENGTH + payload <= MAX_AUDIO_PAYLOAD;
}

/// @p slot's serializer moved past one raw audio AVTPDU of @p frames, which raw_audio_fits().
void advance_raw_audio(TalkerStreamSlot& slot, uint16_t const frames) noexcept
{
    if (slot.am824) {
        slot.am824->advance_packet(static_cast<uint8_t>(frames));  // raw_audio_fits(): at most MAX_SAMPLES_PER_PACKET
    } else if (slot.aaf) {
        slot.aaf->advance_packet(frames);  // raw_audio_fits(): one of the two is engaged
    }
}

/// One withhold of @p frames owed by @p slot, whose guard is held elsewhere: numbered before its next AVTPDU.
auto owe_withhold(TalkerStreamSlot& slot, uint16_t const frames) noexcept -> WithholdOutcome
{
    ++slot.withholds_owed;
    slot.owed_frames += frames;
    return WithholdOutcome::owed;
}

/// @p slot's owed withholds numbered, under its guard: one sequence_num each, and their frames on the sample count.
void spend_owed_withholds(TalkerStreamSlot& slot) noexcept
{
    if (slot.withholds_owed != 0) {
        set_sequence(slot, static_cast<uint8_t>(next_sequence_for(slot) + slot.withholds_owed));
        set_running_samples(slot, running_samples_for_slot(slot) + slot.owed_frames);
    }
    slot.withholds_owed = 0;
    slot.owed_frames = 0;
}

/// One withhold of @p frames, which raw_audio_fits(), numbered now on @p slot under its guard, after those owed.
auto withhold_now(TalkerStreamSlot& slot, uint16_t const frames) noexcept -> WithholdOutcome
{
    spend_owed_withholds(slot);
    advance_raw_audio(slot, frames);
    return WithholdOutcome::withheld;
}

/// What TalkerStreams::next_mr() moves of a slot, kept so that an AVTPDU not sent leaves it as it was.
struct MrState
{
    bool mr{false};
    uint8_t hold{0};
    uint32_t requests_seen{0};
    std::optional<uint64_t> steps;
    std::optional<std::pair<uint32_t, uint64_t>> pinned;
};

[[nodiscard]] auto mr_state_for_slot(TalkerStreamSlot const& slot) noexcept -> MrState
{
    return {
        .mr = slot.mr,
        .hold = slot.mr_hold,
        .requests_seen = slot.mr_requests_seen,
        .steps = slot.media_clock_steps,
        .pinned = slot.restarts_pinned};
}

void restore_mr_state(TalkerStreamSlot& slot, MrState const& kept) noexcept
{  // NOLINT(statusbar-block-statements): a many-field restore
    slot.mr = kept.mr;
    slot.mr_hold = kept.hold;
    slot.mr_requests_seen = kept.requests_seen;
    slot.media_clock_steps = kept.steps;
    slot.restarts_pinned = kept.pinned;
}

/// The tu and mr bits a sent AVTPDU's stream header carries.
struct PduFlags
{
    bool timestamp_uncertain{false};
    bool media_clock_restart{false};
};

/// The tu and mr of the sent AVTPDU @p pdu: mr is bit 3 of octet 1; tu is bit 0 of octet 3, or of
/// octet 1 in a CRF PDU (IEEE 1722-2016 4.4.4, 10.4). Both clear for a PDU under 4 octets.
[[nodiscard]] auto sent_flags(std::span<uint8_t const> const pdu) noexcept -> PduFlags
{
    if (pdu.size() < 4) {
        return {};
    }
    uint8_t const tu_octet = pdu[0] == avtp::AvtpSubtype::crf ? pdu[1] : pdu[3];
    return {.timestamp_uncertain = (tu_octet & 0x01U) != 0, .media_clock_restart = (pdu[1] & 0x08U) != 0};
}

}  // namespace

auto TalkerStreams::shape(TalkerStreamSlot& slot, StreamSpec const& spec, tsn::StreamId const stream_id) -> Status
{
    return open_kind(slot, spec, stream_id, mem_resource_);
}

auto TalkerStreams::open_stream(StreamSpec const& spec, tsn::StreamId const stream_id, ieee::Eui48 const dest_mac) -> Status
{
    if (slots_.size() == MAX_ENTITY_STREAMS || spec.index >= MAX_ENTITY_STREAMS) {
        return failure(std::errc::result_out_of_range);
    }
    TalkerStreamSlot slot{.spec = spec, .dest_mac = dest_mac};
    if (auto status = shape(slot, spec, stream_id); !status) {
        return status;
    }
    keep_opened(std::move(slot));
    return success();
}

auto TalkerStreams::reformat_stream(StreamSpec const& spec) -> Status
{
    auto* const slot = slot_for(spec.index);
    if (slot == nullptr) {
        return failure(std::errc::no_such_device);
    }
    if (!kind_change_allowed(slot->spec.format.kind, spec.format.kind)) {
        return failure(std::errc::invalid_argument);
    }
    if (spec.format.kind == StreamKind::crf || spec.format.kind == StreamKind::other) {
        // One CRF format a stream: nothing to re-shape.
        return spec.format_word == slot->spec.format_word ? Status{} : Status{failure(std::errc::not_supported)};
    }
    return reshape(*slot, spec);
}

auto TalkerStreams::reshape(TalkerStreamSlot& slot, StreamSpec const& spec) -> Status
{
    auto const stream_id = slot.aaf ? slot.aaf->stream_id : slot.am824 ? slot.am824->stream_id : tsn::StreamId{};
    // A trial first, so that a refused format leaves the slot as it was.
    TalkerStreamSlot trial{};
    if (auto status = shape(trial, spec, stream_id); !status) {
        return status;
    }
    std::scoped_lock const lock{guards_[spec.index]};
    adopt_shape(slot, std::move(trial), spec);
    return success();
}

void TalkerStreams::keep_opened(TalkerStreamSlot slot)
{
    uint16_t const index = slot.spec.index;
    restart_counters_.at(index).store(restart_counter_for_spec(slot.spec), std::memory_order_relaxed);
    slot.mr_requests_seen = mr_requests_for_slot(slot);  // a request made of an earlier run is not this one's
    slots_.push_back(std::move(slot));
    mark_open(index, true);  // last: a restart asked from here on is this run's
}

void TalkerStreams::mark_open(uint16_t const stream_index, bool const open) noexcept
{
    if (stream_index < stream_open_.size()) {
        stream_open_[stream_index].store(open, std::memory_order_release);
    }
}

void TalkerStreams::set_vlan_on(uint16_t const avb_interface, uint16_t const vlan_id, uint8_t const pcp) noexcept
{
    if (avb_interface >= vlan_ids_.size()) {
        return;
    }
    bool const moved = vlan_ids_.at(avb_interface).exchange(vlan_id, std::memory_order_relaxed) != vlan_id;
    if ((stream_pcps_.at(avb_interface).exchange(pcp, std::memory_order_relaxed) == pcp) && (!moved)) {
        return;
    }
    for (auto const& slot : slots_) {
        if (slot.spec.avb_interface_index == avb_interface) {
            notify_frames_changed(slot.spec.index);
        }
    }
}

void TalkerStreams::set_destination(uint16_t const stream_index, ieee::Eui48 const& dest_mac) noexcept
{
    auto* const slot = slot_for(stream_index);
    if ((slot == nullptr) || (slot->dest_mac == dest_mac)) {
        return;
    }
    slot->dest_mac = dest_mac;
    notify_frames_changed(stream_index);
}

void TalkerStreams::notify_frames_changed(uint16_t const stream_index) const noexcept
{
    if (on_frames_changed_) {
        on_frames_changed_(stream_index);
    }
}

void TalkerStreams::adopt_shape(TalkerStreamSlot& slot, TalkerStreamSlot&& trial, StreamSpec const& spec) noexcept
{  // NOLINT(statusbar-block-statements): a many-field swap of the slot's serializers and format
    carry_over(slot, trial);
    slot.am824 = trial.am824;
    slot.aaf = trial.aaf;
    slot.aaf_samples = trial.aaf_samples;
    slot.reframer = std::move(trial.reframer);
    // The index stays (slot_for reads it unlocked); the format is the new one.
    slot.spec.format_word = spec.format_word;
    slot.spec.format = spec.format;
}

auto TalkerStreams::slot_for(uint16_t const stream_index) noexcept -> TalkerStreamSlot*
{
    for (auto& slot : slots_) {
        if (slot.spec.index == stream_index) {
            return &slot;
        }
    }
    return nullptr;
}

auto TalkerStreams::slot_for(uint16_t const stream_index) const noexcept -> TalkerStreamSlot const*
{
    for (auto const& slot : slots_) {
        if (slot.spec.index == stream_index) {
            return &slot;
        }
    }
    return nullptr;
}

auto TalkerStreams::slot_of(StreamKind const kind) noexcept -> TalkerStreamSlot*
{
    for (auto& slot : slots_) {
        if (slot.spec.format.kind == kind) {
            return &slot;
        }
    }
    return nullptr;
}

auto TalkerStreams::slot_of(StreamKind const kind) const noexcept -> TalkerStreamSlot const*
{
    for (auto const& slot : slots_) {
        if (slot.spec.format.kind == kind) {
            return &slot;
        }
    }
    return nullptr;
}

auto serialize_am824_float(
    avtp::Am824StreamOutputContext& ctx,
    std::span<uint8_t> const frame,
    uint32_t const samples,
    uint64_t const now_ns,
    std::span<float const> const src,
    bool const timestamp_uncertain,
    bool const media_clock_restart) -> size_t
{  // NOLINT(statusbar-block-statements): one frame, built field by field
    span_zero(frame);
    size_t const channels = ctx.config.channel_count;
    avtp::Am824Pdu pdu{};
    // The FDF is the stream's own rate, which a SET_STREAM_FORMAT may have changed.
    pdu.init(ctx.stream_id, static_cast<uint8_t>(channels), ctx.config.sample_rate);
    size_t const audio_bytes = avtp::am824_serialize_mbla(
        ctx,
        pdu,
        frame.subspan(avtp::Am824Pdu::HEADER_LENGTH),
        static_cast<uint8_t>(samples),
        now_ns,
        [src, channels](uint8_t ch, std::span<float> dest) {
            for (size_t s = 0; s < dest.size(); ++s) {
                dest[s] = src[(s * channels) + ch];
            }
        });
    if (audio_bytes == 0) {
        return 0;
    }
    pdu.stream_header.set_tu(timestamp_uncertain);
    pdu.stream_header.set_mr(media_clock_restart);
    span_store(frame.first(avtp::Am824Pdu::HEADER_LENGTH), pdu);
    return avtp::Am824Pdu::HEADER_LENGTH + audio_bytes;
}

auto serialize_aaf_float(
    avtp::AafStreamOutputContext& ctx,
    std::span<uint8_t> const frame,
    uint16_t const samples,
    uint64_t const now_ns,
    std::span<float const> const src,
    bool const timestamp_uncertain,
    bool const media_clock_restart) -> size_t
{  // NOLINT(statusbar-block-statements): one frame, built field by field
    span_zero(frame);
    size_t const channels = ctx.channel_count;
    avtp::AafPdu pdu{};
    size_t const audio_bytes = avtp::aaf_stream_serialize(
        ctx, pdu, frame.subspan(avtp::AafPdu::HEADER_LENGTH), samples, now_ns, [src, channels](uint8_t ch, std::span<float> dest) {
            for (size_t s = 0; s < dest.size(); ++s) {
                dest[s] = src[(s * channels) + ch];
            }
        });
    if (audio_bytes == 0) {
        return 0;
    }
    pdu.set_tu(timestamp_uncertain);
    pdu.set_mr(media_clock_restart);
    span_store(frame.first(avtp::AafPdu::HEADER_LENGTH), pdu);
    return avtp::AafPdu::HEADER_LENGTH + audio_bytes;
}

void TalkerStreams::transmit_am824(
    TalkerStreamSlot& slot, realtime::GptpClock0::time_point const presentation, uint32_t const samples, std::span<float const> src)
{
    if ((!slot.am824) || (port_ == nullptr)) {
        return;
    }
    // The wire carries the presentation time as unsigned nanoseconds (and keeps 32 bits of it).
    auto const presentation_ns = static_cast<uint64_t>(realtime::GptpClock0::to_ns(presentation));
    bool const tu = wake_timestamp_uncertain(slot.spec.avb_interface_index);
    (void)send_serialized(slot, *slot.am824, MAX_AUDIO_PAYLOAD, 0, [&](std::span<uint8_t> const frame) {
        return serialize_am824_float(*slot.am824, frame, samples, presentation_ns, src, tu, next_mr(slot));
    });
}

void TalkerStreams::transmit_aaf(
    TalkerStreamSlot& slot, realtime::GptpClock0::time_point const presentation, uint16_t const samples, std::span<float const> src)
{
    if ((!slot.aaf) || (port_ == nullptr)) {
        return;
    }
    auto const presentation_ns = static_cast<uint64_t>(realtime::GptpClock0::to_ns(presentation));
    bool const tu = wake_timestamp_uncertain(slot.spec.avb_interface_index);
    (void)send_serialized(slot, *slot.aaf, MAX_AUDIO_PAYLOAD, 0, [&](std::span<uint8_t> const frame) {
        return serialize_aaf_float(*slot.aaf, frame, samples, presentation_ns, src, tu, next_mr(slot));
    });
}

namespace {

/// The tu and mr bits of a raw packet's stream header.
struct HeaderFlags
{
    bool timestamp_uncertain{false};
    bool media_clock_restart{false};
};

/// The AAF header of a raw packet of @p frames presented at @p pts_ns into @p frame.
void store_aaf_raw_header(
    avtp::AafStreamOutputContext& ctx,
    std::span<uint8_t> const frame,
    uint16_t const frames,
    uint64_t const pts_ns,
    HeaderFlags const flags) noexcept
{
    avtp::AafPdu pdu{};
    ctx.build_packet_header(pdu, frames, pts_ns);
    // The wire timestamp is pts_ns itself: build_packet_header adds the context's
    // presentation offset, which the caller has already applied to pts_ns.
    pdu.set_avtp_timestamp(static_cast<uint32_t>(pts_ns & 0xFFFF'FFFFU));
    pdu.set_tu(flags.timestamp_uncertain);
    pdu.set_mr(flags.media_clock_restart);
    span_store(frame.first(avtp::AafPdu::HEADER_LENGTH), pdu);
}

/// The AM824 header of a raw packet of @p frames from sample @p first_index, presented at
/// @p pts_ns, into @p frame.
void store_am824_raw_header(
    avtp::Am824StreamOutputContext& ctx,
    std::span<uint8_t> const frame,
    uint16_t const frames,
    uint64_t const first_index,
    uint64_t const pts_ns,
    HeaderFlags const flags) noexcept
{  // NOLINT(statusbar-block-statements): a header, built field by field
    avtp::Am824Pdu pdu{};
    pdu.init(ctx.stream_id, ctx.config.channel_count, ctx.config.sample_rate);
    // The DBC is the sample index; build_packet_header adds the context's offset, already in pts_ns.
    ctx.running_dbc = static_cast<uint32_t>(first_index);
    ctx.build_packet_header(pdu, static_cast<uint8_t>(frames), pts_ns - ctx.presentation_offset_ns);
    pdu.stream_header.set_tu(flags.timestamp_uncertain);
    pdu.stream_header.set_mr(flags.media_clock_restart);
    span_store(frame.first(avtp::Am824Pdu::HEADER_LENGTH), pdu);
}

/// The CRF header of a PDU of @p ctx's timestamps per packet into @p frame.
void store_crf_header(avtp::CrfStreamOutputContext const& ctx, std::span<uint8_t> const frame, HeaderFlags const flags) noexcept
{
    avtp::CrfPdu pdu{};
    pdu.init_audio_sample(ctx.stream_id, ctx.base_frequency, ctx.pull, ctx.timestamp_interval, ctx.timestamps_per_packet);
    pdu.set_sequence_num(ctx.sequence_num);
    pdu.set_tu(flags.timestamp_uncertain);
    pdu.set_mr(flags.media_clock_restart);
    span_store(frame.first(avtp::CrfPdu::HEADER_LENGTH), pdu);
}

}  // namespace

auto serialize_aaf_raw(
    avtp::AafStreamOutputContext& ctx,
    std::span<uint8_t> const frame,
    uint16_t const frames,
    uint64_t const first_index,
    uint64_t const pts_ns,
    StreamRawRenderFn const& render,
    bool const timestamp_uncertain,
    bool const media_clock_restart) -> size_t
{
    size_t const bps = avtp::aaf_bytes_per_sample(ctx.format);
    size_t const payload_len = static_cast<size_t>(frames) * ctx.channel_count * bps;
    if (bps == 0 || payload_len == 0 || !render || frame.size() < avtp::AafPdu::HEADER_LENGTH + payload_len) {
        return 0;
    }
    // Render first: a refused packet must not consume a sequence number.
    if (!render(frame.subspan(avtp::AafPdu::HEADER_LENGTH, payload_len), frames, first_index, pts_ns)) {
        return 0;
    }
    store_aaf_raw_header(
        ctx, frame, frames, pts_ns, {.timestamp_uncertain = timestamp_uncertain, .media_clock_restart = media_clock_restart});
    return avtp::AafPdu::HEADER_LENGTH + payload_len;
}

template <typename Context, typename Serialize>
auto TalkerStreams::send_serialized(
    TalkerStreamSlot& slot, Context& ctx, size_t const max_frame, uint64_t const launch_time_ns, Serialize const& serialize) -> bool
{
    // Out of the port of the stream's AVB interface. On a port another thread also drives, the render
    // stays outside the guard: staged in tx_buf_.
    auto* const port = port_for(slot);
    if (port == nullptr) {
        return false;
    }
    if (dropping_late_) {
        return drop_late_frame(max_frame, serialize);
    }
    return port->writes_in_place() ? send_in_place(*port, slot, ctx, max_frame, launch_time_ns, serialize)
                                   : send_staged(slot, ctx, max_frame, launch_time_ns, serialize);
}

template <typename Serialize>
auto TalkerStreams::drop_late_frame(size_t const max_frame, Serialize const& serialize) -> bool
{
    // Made as if it were sent, its sequence number and samples spent; counted only as dropped late.
    std::span<uint8_t> const frame = tx_begin(max_frame);
    if (!frame.empty() && serialize(frame) != 0) {
        late_drops_.fetch_add(1, std::memory_order_relaxed);
    }
    return false;
}

template <typename Context, typename Serialize>
auto TalkerStreams::send_in_place(
    StreamPort& port,
    TalkerStreamSlot& slot,
    Context& ctx,
    size_t const max_frame,
    uint64_t const launch_time_ns,
    Serialize const& serialize) -> bool
{
    auto const frame = port.port().tx_start();  // timed at the commit: after the render
    if (!frame) {
        // No slot for the frame: it is not sent. Counted and nothing more, as on all of this path.
        starts_refused_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    return serialize_into(port, slot, ctx, *frame, max_frame, launch_time_ns, serialize);
}

template <typename Context, typename Serialize>
auto TalkerStreams::send_staged(
    TalkerStreamSlot& slot, Context& ctx, size_t const max_frame, uint64_t const launch_time_ns, Serialize const& serialize) -> bool
{
    std::span<uint8_t> const frame = tx_begin(max_frame);
    auto const saved = ctx;  // restored when the port refuses the frame
    size_t const length = frame.empty() ? 0 : serialize(frame);
    if (length == 0 || send_stream_frame(slot, frame.first(length), launch_time_ns)) {
        return length != 0;
    }
    ctx = saved;
    return false;
}

template <typename Context, typename Serialize>
auto TalkerStreams::serialize_into(
    StreamPort& port,
    TalkerStreamSlot& slot,
    Context& ctx,
    net::EthernetTxSlot const& frame,
    size_t const max_frame,
    uint64_t const launch_time_ns,
    Serialize const& serialize) -> bool
{
    size_t const header = store_stream_header(slot, port.port().hardware_address(), frame.buffer);
    auto const saved = ctx;  // restored when the port refuses the frame
    size_t const length = header != 0 ? serialize(payload_window(frame.buffer, header, max_frame)) : 0;
    if (length == 0) {
        (void)port.port().tx_cancel(frame.handle);  // nothing to send: the slot back
        return false;
    }
    if (!commit_frame(port, slot, frame, header, length, launch_time_ns)) {
        ctx = saved;
        return false;
    }
    return true;
}

auto TalkerStreams::transmit_aaf_raw(
    TalkerStreamSlot& slot,
    uint64_t const first_index,
    uint64_t const pts_ns,
    uint16_t const frames,
    StreamRawRenderFn const& render,
    uint64_t const launch_time_ns) -> bool
{
    std::unique_lock const entry{guards_[slot.spec.index], std::try_to_lock};
    if (!entry.owns_lock() || !slot.aaf || port_ == nullptr || stream_stopped(slot.spec.index)) {
        return false;  // being re-shaped (reformat_stream), or not sending
    }
    return send_aaf_raw(
        slot,
        *slot.aaf,
        {.first_index = first_index, .pts_ns = pts_ns, .frames = frames, .launch_time_ns = launch_time_ns},
        render);
}

auto TalkerStreams::send_aaf_raw(
    TalkerStreamSlot& slot, avtp::AafStreamOutputContext& ctx, RawAudioPdu const& pdu, StreamRawRenderFn const& render) -> bool
{
    // Not zeroed: serialize_aaf_raw writes every byte it sends. An AVTPDU not made (its render refused) moves no mr.
    return send_serialized(slot, ctx, MAX_AUDIO_PAYLOAD, pdu.launch_time_ns, [&](std::span<uint8_t> const frame) {
        auto const kept = mr_state_for_slot(slot);
        size_t const length = serialize_aaf_raw(
            ctx,
            frame,
            pdu.frames,
            pdu.first_index,
            pdu.pts_ns,
            render,
            wake_timestamp_uncertain(slot.spec.avb_interface_index),
            next_mr(slot));
        if (length == 0) {
            restore_mr_state(slot, kept);
        }
        return length;
    });
}

auto serialize_am824_raw(
    avtp::Am824StreamOutputContext& ctx,
    std::span<uint8_t> const frame,
    uint16_t const frames,
    uint64_t const first_index,
    uint64_t const pts_ns,
    StreamRawRenderFn const& render,
    bool const timestamp_uncertain,
    bool const media_clock_restart) -> size_t
{
    uint8_t const channels = ctx.config.channel_count;
    size_t const payload_len = static_cast<size_t>(frames) * channels * avtp::Am824Pdu::BYTES_PER_SAMPLE;
    if (frames == 0 || frames > avtp::Am824Pdu::MAX_SAMPLES_PER_PACKET || channels == 0 || !render ||
        frame.size() < avtp::Am824Pdu::HEADER_LENGTH + payload_len) {
        return 0;
    }
    // Render first: a refused packet must not consume a sequence number.
    if (!render(frame.subspan(avtp::Am824Pdu::HEADER_LENGTH, payload_len), frames, first_index, pts_ns)) {
        return 0;
    }
    store_am824_raw_header(
        ctx,
        frame,
        frames,
        first_index,
        pts_ns,
        {.timestamp_uncertain = timestamp_uncertain, .media_clock_restart = media_clock_restart});
    return avtp::Am824Pdu::HEADER_LENGTH + payload_len;
}

auto TalkerStreams::transmit_am824_raw(
    TalkerStreamSlot& slot,
    uint64_t const first_index,
    uint64_t const pts_ns,
    uint16_t const frames,
    StreamRawRenderFn const& render,
    uint64_t const launch_time_ns) -> bool
{
    std::unique_lock const entry{guards_[slot.spec.index], std::try_to_lock};
    if (!entry.owns_lock() || !slot.am824 || port_ == nullptr || stream_stopped(slot.spec.index)) {
        return false;  // being re-shaped (reformat_stream), or not sending
    }
    return send_am824_raw(
        slot,
        *slot.am824,
        {.first_index = first_index, .pts_ns = pts_ns, .frames = frames, .launch_time_ns = launch_time_ns},
        render);
}

auto TalkerStreams::send_am824_raw(
    TalkerStreamSlot& slot, avtp::Am824StreamOutputContext& ctx, RawAudioPdu const& pdu, StreamRawRenderFn const& render) -> bool
{
    // Not zeroed: serialize_am824_raw writes every byte it sends. An AVTPDU not made (its render refused) moves no mr.
    return send_serialized(slot, ctx, MAX_AUDIO_PAYLOAD, pdu.launch_time_ns, [&](std::span<uint8_t> const frame) {
        auto const kept = mr_state_for_slot(slot);
        size_t const length = serialize_am824_raw(
            ctx,
            frame,
            pdu.frames,
            pdu.first_index,
            pdu.pts_ns,
            render,
            wake_timestamp_uncertain(slot.spec.avb_interface_index),
            next_mr(slot));
        if (length == 0) {
            restore_mr_state(slot, kept);
        }
        return length;
    });
}

auto TalkerStreams::transmit_audio_raw(TalkerStreamSlot& slot, RawAudioPdu const& pdu, StreamRawRenderFn const& render) -> bool
{
    std::unique_lock const entry{guards_[slot.spec.index], std::try_to_lock};
    if (!entry.owns_lock() || port_ == nullptr || stream_stopped(slot.spec.index)) {
        return false;  // being re-shaped (reformat_stream), or not sending
    }
    // The kind read under the guard: SET_STREAM_FORMAT may switch the stream between AAF and AM824.
    spend_owed_withholds(slot);
    if (slot.am824) {
        return send_am824_raw(slot, *slot.am824, pdu, render);
    }
    return slot.aaf && send_aaf_raw(slot, *slot.aaf, pdu, render);
}

auto TalkerStreams::withhold_audio_raw(TalkerStreamSlot& slot, RawAudioPdu const& pdu) noexcept -> WithholdOutcome
{
    if (slot.crf || pdu.frames == 0 || port_for(slot) == nullptr || stream_stopped(slot.spec.index)) {
        return WithholdOutcome::refused;  // nothing to number, or not sending: never re-shaped to or from CRF
    }
    std::unique_lock const entry{guards_[slot.spec.index], std::try_to_lock};
    if (!entry.owns_lock()) {
        return owe_withhold(slot, pdu.frames);  // being re-shaped (reformat_stream)
    }
    return raw_audio_fits(slot, pdu.frames) ? withhold_now(slot, pdu.frames) : WithholdOutcome::refused;
}

auto TalkerStreams::send_stream_frame(TalkerStreamSlot& slot, std::span<uint8_t const> const frame, uint64_t const launch_time_ns)
    -> bool
{
    // Frames carry the SR class VID + PCP (untagged AVTP is in no SR class). The pcap stamp is the
    // gPTP wall-clock transmit time, so a capture shows avtp_ts - wall_clock = presentation_offset.
    last_tx_gptp_ns_ = last_gptp_ns_.load(std::memory_order_relaxed);
    if (!send_or_hold(slot, frame, launch_time_ns)) {
        return false;
    }
    auto const flags = sent_flags(frame);
    count_sent(slot, flags.timestamp_uncertain, flags.media_clock_restart);
    return true;
}

void fill_crf_timestamps(
    ptpclient::MediaClockGenerator const& media_clock,
    uint64_t const base_index,
    uint32_t const sample_stride,
    std::span<uint64_t> const timestamps) noexcept
{
    fill_crf_timestamps(media_clock, base_index, sample_stride, 0, timestamps);
}

void fill_crf_timestamps(
    ptpclient::MediaClockGenerator const& media_clock,
    uint64_t const base_index,
    uint32_t const sample_stride,
    int64_t const shift_ns,
    std::span<uint64_t> const timestamps) noexcept
{
    // Timestamps come from the media clock, so the CRF conveys exactly our media
    // clock (event times, evenly spaced by sample_stride in the SAMPLE_RATE domain).
    // presentation_for() already carries the presentation offset (Open1722's CRF
    // talker likewise offsets by the max transit time); shift_ns moves a stream
    // that has an offset of its own.
    for (size_t i = 0; i < timestamps.size(); ++i) {
        auto const event = media_clock.presentation_for(base_index + (static_cast<uint64_t>(i) * sample_stride));
        timestamps[i] = static_cast<uint64_t>(realtime::GptpClock0::to_ns(event + realtime::Nanoseconds{shift_ns}));
    }
}

auto serialize_crf_raw(
    avtp::CrfStreamOutputContext& ctx,
    std::span<uint8_t> const frame,
    std::span<uint64_t const> const timestamps,
    bool const timestamp_uncertain,
    bool const media_clock_restart) -> size_t
{  // NOLINT(statusbar-block-statements): a codec: the CRF PDU in wire order, then the context's counters
    uint16_t const n_ts = ctx.timestamps_per_packet;
    size_t const frame_len = avtp::CrfPdu::HEADER_LENGTH + (static_cast<size_t>(n_ts) * avtp::CrfPdu::TIMESTAMP_SIZE);
    if (n_ts == 0 || timestamps.size() != n_ts || frame.size() < frame_len) {
        return 0;
    }
    std::span<uint8_t> const ts_data = frame.subspan(avtp::CrfPdu::HEADER_LENGTH, frame_len - avtp::CrfPdu::HEADER_LENGTH);
    for (uint16_t i = 0; i < n_ts; ++i) {
        (void)avtp::crf_set_timestamp(ts_data, i, timestamps[i]);
    }
    store_crf_header(ctx, frame, {.timestamp_uncertain = timestamp_uncertain, .media_clock_restart = media_clock_restart});
    ctx.sequence_num = static_cast<uint8_t>((ctx.sequence_num + 1U) & 0xFFU);
    ++ctx.packets_sent;
    ctx.total_timestamps_sent += n_ts;
    return frame_len;
}

void TalkerStreams::transmit_crf(TalkerStreamSlot& slot, uint64_t const base_index)
{
    if (!slot.crf || port_ == nullptr || !media_clock_.anchored()) {
        return;
    }
    // Convert the DECLARED interval (in CRF base-frequency events) into the audio
    // sample-index domain that media_clock_.presentation_for() speaks. With a 48 kHz
    // CRF base and 96 kHz audio, each declared CRF event spans SAMPLE_RATE/base
    // (= 2) audio samples, so the emitted timestamp VALUES stay spaced at
    // interval/base seconds regardless of the base we advertise.
    uint32_t const sample_stride = crf_sample_stride(slot.crf->timestamp_interval, slot.crf->base_frequency, config_.sample_rate);
    // Not zeroed: fill_crf_timestamps writes the n_ts sent (open_stream capped
    // n_ts at MAX_CRF_TIMESTAMPS_PER_PDU).
    std::array<uint64_t, MAX_CRF_TIMESTAMPS_PER_PDU> timestamps;  // NOLINT(cppcoreguidelines-pro-type-member-init)
    std::span<uint64_t> const used{timestamps.data(), slot.crf->timestamps_per_packet};
    fill_crf_timestamps(
        media_clock_,
        base_index,
        sample_stride,
        presentation_shift(slot.spec.index) + interface_time_offset(slot.spec.avb_interface_index),
        used);
    (void)transmit_crf_raw(slot, used);
}

void TalkerStreams::notify_grandmaster_changed(uint16_t const avb_interface, int64_t const now_ns) noexcept
{
    if (avb_interface >= uncertainty_.size()) {
        return;
    }
    // A window that would end past the last instant there is ends there.
    auto const end =
        realtime::checked_add(realtime::Nanoseconds{now_ns}, TU_AFTER_GM_CHANGE).value_or(realtime::Nanoseconds::max());
    int64_t const until_ns = now_ns == 0 ? 0 : end.count();
    uncertainty_.at(avb_interface).store({.grandmaster_lost = false, .until_ns = until_ns});
    if (avb_interface != MEDIA_CLOCK_INTERFACE) {
        return;
    }
    for (size_t other = 0; other < uncertainty_.size(); ++other) {
        if (other != MEDIA_CLOCK_INTERFACE) {
            auto told = uncertainty_.at(other).load();
            told.until_ns = std::max(told.until_ns, until_ns);
            uncertainty_.at(other).store(told);
        }
    }
}

void TalkerStreams::notify_grandmaster_lost(uint16_t const avb_interface) noexcept
{
    if (avb_interface < uncertainty_.size()) {
        uncertainty_.at(avb_interface).store({.grandmaster_lost = true});
    }
}

void TalkerStreams::notify_grandmaster_changed(int64_t const now_ns) noexcept
{
    for (size_t i = 0; i < uncertainty_.size(); ++i) {
        notify_grandmaster_changed(static_cast<uint16_t>(i), now_ns);
    }
}

void TalkerStreams::notify_grandmaster_lost() noexcept
{
    for (size_t i = 0; i < uncertainty_.size(); ++i) {
        notify_grandmaster_lost(static_cast<uint16_t>(i));
    }
}

auto TalkerStreams::timestamp_uncertain(uint16_t const avb_interface, int64_t const now_ns) const noexcept -> bool
{
    if (avb_interface >= uncertainty_.size()) {
        return false;
    }
    auto const uncertainty = uncertainty_.at(avb_interface).load();
    return uncertainty.grandmaster_lost || ((now_ns != 0) && (now_ns < uncertainty.until_ns));
}

void TalkerStreams::notify_own_grandmaster(uint16_t const avb_interface) noexcept
{
    if (avb_interface < uncertainty_.size()) {
        uncertainty_.at(avb_interface).store({});
    }
}

auto TalkerStreams::transmit_crf_raw(
    TalkerStreamSlot& slot, std::span<uint64_t const> const timestamps_ns, uint64_t const launch_time_ns) -> bool
{
    if (!slot.crf || port_ == nullptr || stream_stopped(slot.spec.index)) {
        return false;
    }
    static constexpr size_t MAX_FRAME = avtp::CrfPdu::HEADER_LENGTH + (MAX_CRF_TIMESTAMPS_PER_PDU * avtp::CrfPdu::TIMESTAMP_SIZE);
    static_assert(MAX_FRAME <= net::MAX_ETHERNET_PAYLOAD);
    // Not zeroed: serialize_crf_raw writes every byte it sends.
    return send_serialized(slot, *slot.crf, MAX_FRAME, launch_time_ns, [&](std::span<uint8_t> const frame) {
        return serialize_crf_raw(
            *slot.crf, frame, timestamps_ns, wake_timestamp_uncertain(slot.spec.avb_interface_index), next_mr(slot));
    });
}

auto TalkerStreams::open_tx(StreamPort& port, TxPcapConfig const& pcap) -> Status
{
    // A port that did not open is not bound: the slots then stay silent, as
    // they did when the socket would not open.
    bind_port(0, port);
    // Optional TX stream capture: the egress of a bypass socket or a ring
    // is invisible to any local capture, so the frames are recorded here as
    // they are built, gPTP-timestamped.
    if (!pcap.path.empty()) {
        tx_pcap_recorder_.configure(
            std::string{pcap.path}, pcap.max_bytes, /*snaplen=*/1522, static_cast<uint64_t>(pcap.seconds) * 1'000'000'000ULL);
    }
    return port.valid() ? success() : failure(std::errc::not_connected);
}

auto TalkerStreams::open_tx_on(uint16_t const avb_interface, StreamPort& port) -> Status
{
    if ((avb_interface == 0) || (avb_interface >= ports_.size())) {
        return failure(std::errc::invalid_argument);
    }
    bind_port(avb_interface, port);
    return port.valid() ? success() : failure(std::errc::not_connected);
}

void TalkerStreams::bind_port(uint16_t const avb_interface, StreamPort& port) noexcept
{
    ports_.at(avb_interface) = port.valid() ? &port : nullptr;
    auto const* const first = std::ranges::find_if(ports_, [](StreamPort const* p) { return p != nullptr; });
    port_ = first != ports_.end() ? *first : nullptr;
}

auto TalkerStreams::port_for(TalkerStreamSlot const& slot) const noexcept -> StreamPort*
{
    auto const i = slot.spec.avb_interface_index;
    return i < ports_.size() ? ports_.at(i) : nullptr;
}

void TalkerStreams::close_tx() noexcept
{
    slots_.clear();
    ports_.fill(nullptr);
    port_ = nullptr;
    external_kick_ = false;
    for (uint16_t idx = 0; idx < MAX_ENTITY_STREAMS; ++idx) {
        mark_open(idx, false);
        stream_stopped_[idx].store(false, std::memory_order_release);
        follow_streaming(idx, false);       // the media thread has stopped: so has the stream
        tx_counters_[idx].have_mr = false;  // a reopened stream's first mr is no toggle
    }
}

auto TalkerStreams::toggle_media_clock_restart(uint16_t const stream_index) noexcept -> Status
{
    // The open flag and not slot_for(): the slots are the opening thread's, and this may be any.
    if ((stream_index >= mr_requests_.size()) || (!stream_open_[stream_index].load(std::memory_order_acquire))) {
        return failure(std::errc::invalid_argument);
    }
    uint16_t const counter = restart_counters_[stream_index].load(std::memory_order_relaxed);  // set before the open flag
    (void)mr_requests_.at(counter).fetch_add(1, std::memory_order_relaxed);                    // several writers: a real add
    return success();
}

auto TalkerStreams::media_clock_restart_requests(uint16_t const stream_index) const noexcept -> uint32_t
{
    return stream_index < restart_counters_.size() ? mr_requests(restart_counters_[stream_index].load(std::memory_order_relaxed))
                                                   : 0U;
}

auto TalkerStreams::set_signal_presence(uint16_t const stream_index, uint64_t const channels) noexcept -> Status
{
    if (stream_index >= signal_presence_.size()) {
        return failure(std::errc::invalid_argument);
    }
    uint64_t const reported = channels & ((uint64_t{1} << SIGNAL_PRESENCE_CHANNELS) - 1U);
    signal_presence_[stream_index].store(SIGNAL_PRESENCE_REPORTED | reported, std::memory_order_relaxed);
    return success();
}

auto TalkerStreams::signal_presence(uint16_t const stream_index) const noexcept -> std::optional<uint64_t>
{
    uint64_t const word =
        stream_index < signal_presence_.size() ? signal_presence_[stream_index].load(std::memory_order_relaxed) : 0U;
    return (word & SIGNAL_PRESENCE_REPORTED) != 0 ? std::optional<uint64_t>{word & ~SIGNAL_PRESENCE_REPORTED} : std::nullopt;
}

auto TalkerStreams::mr_requests(uint16_t const stream_index) const noexcept -> uint32_t
{
    return stream_index < mr_requests_.size() ? mr_requests_[stream_index].load(std::memory_order_relaxed) : 0U;
}

auto TalkerStreams::mr_requests_for_slot(TalkerStreamSlot const& slot) const noexcept -> uint32_t
{
    return mr_requests(restart_counter_for_spec(slot.spec));
}

auto TalkerStreams::restarts_now(TalkerStreamSlot const& slot) const noexcept -> std::pair<uint32_t, uint64_t>
{
    return {mr_requests_for_slot(slot), media_clock_.step_count()};
}

auto TalkerStreams::next_mr(TalkerStreamSlot& slot) noexcept -> bool
{
    auto const [requests, steps] = std::exchange(slot.restarts_pinned, std::nullopt).value_or(restarts_now(slot));
    slot.media_clock_steps = slot.media_clock_steps.value_or(steps);  // the first AVTPDU's
    bool const owed = requests != slot.mr_requests_seen || steps != *slot.media_clock_steps;
    if (slot.mr_hold == 0 && owed) {
        slot.mr = !slot.mr;
        slot.mr_hold = MR_HOLD_PDUS;
        slot.mr_requests_seen = requests;  // every restart so far: one toggle
        slot.media_clock_steps = steps;
    }
    return slot.mr;
}

auto TalkerStreams::copy_numbering(TalkerStreamSlot& from, TalkerStreamSlot& to) noexcept -> bool
{
    if (!redundant_pair(from, to) || from.spec.index >= guards_.size() || to.spec.index >= guards_.size()) {
        return false;
    }
    std::unique_lock const from_entry{guards_[from.spec.index], std::try_to_lock};
    std::unique_lock const to_entry{guards_[to.spec.index], std::try_to_lock};
    if (!from_entry.owns_lock() || !to_entry.owns_lock()) {
        return false;  // being re-shaped (reformat_stream)
    }
    copy_slot_numbering(from, to);
    return true;
}

void TalkerStreams::copy_slot_numbering(TalkerStreamSlot& from, TalkerStreamSlot& to) const noexcept
{  // NOLINT(statusbar-block-statements): a many-field copy of the numbering, then the restarts both follow
    spend_owed_withholds(from);
    to.withholds_owed = 0;  // its numbering is from's from here
    to.owed_frames = 0;
    carry_over(from, to);
    to.mr_requests_seen = from.mr_requests_seen;  // a pair's restarts are one count (restart_counter_for_spec)
    to.mr = from.mr;
    to.mr_hold = from.mr_hold;
    to.media_clock_steps = from.media_clock_steps;
    from.restarts_pinned = restarts_now(from);
    to.restarts_pinned = from.restarts_pinned;
}

void TalkerStreams::count_sent(TalkerStreamSlot& slot, bool const tu, bool const mr) noexcept
{
    ++slot.tx_packets;
    slot.mr_hold -= slot.mr_hold != 0 ? 1 : 0;  // the hold is of AVTPDUs sent
    if (slot.spec.index < tx_counters_.size()) {
        count_pdu(tx_counters_[slot.spec.index], tu, mr);
    }
}

void TalkerStreams::follow_streaming(uint16_t const stream_index, bool const on) noexcept
{
    if (stream_index >= tx_counters_.size()) {
        return;
    }
    auto& changes = tx_counters_[stream_index].streaming_changes;
    bool const streaming = (changes.load(std::memory_order_relaxed) % 2U) != 0;
    if (on != streaming) {
        bump(changes);
    }
}

auto TalkerStreams::tx_begin(size_t const length) noexcept -> std::span<uint8_t>
{
    if (port_ == nullptr || length > tx_buf_.size()) {
        return {};
    }
    return std::span<uint8_t>{tx_buf_}.first(length);
}

auto TalkerStreams::store_stream_header(
    TalkerStreamSlot const& slot, ieee::Eui48 const& src_mac, std::span<uint8_t> const buffer) const noexcept -> size_t
{
    auto const header = stream_header(slot, src_mac);
    return buffer.size() > ieee::wire_size(header) ? ieee::store_unchecked(buffer, header) : 0;
}

auto TalkerStreams::stream_header(TalkerStreamSlot const& slot, ieee::Eui48 const& src_mac) const noexcept -> ieee::EthernetFrame
{
    auto const i = slot.spec.avb_interface_index;
    return stream_frame_header(slot.dest_mac, src_mac, vlan_id(i), stream_pcp(i));
}

auto TalkerStreams::payload_window(std::span<uint8_t> const buffer, size_t const header, size_t const length) noexcept
    -> std::span<uint8_t>
{
    return buffer.subspan(header, std::min(length, buffer.size() - header));
}

auto TalkerStreams::commit_frame(
    StreamPort& port,
    TalkerStreamSlot& slot,
    net::EthernetTxSlot const& frame,
    size_t const header,
    size_t const length,
    uint64_t const launch_time_ns) -> bool
{
    if (!port.stamp_launch_time(frame.handle, launch_time_ns)) {  // after the render: a refused render holds no place
        (void)port.port().tx_cancel(frame.handle);  // the window refused it (past its horizon, or no clock reading): dropped
        return false;
    }
    auto const flags = sent_flags(frame.buffer.subspan(header, length));  // read now: the slot is the port's after the commit
    last_tx_gptp_ns_ = last_gptp_ns_.load(std::memory_order_relaxed);
    if (!commit_stream_frame(port, frame, header + length, last_tx_gptp_ns_)) {
        return false;
    }
    count_sent(slot, flags.timestamp_uncertain, flags.media_clock_restart);
    return true;
}

auto TalkerStreams::send_or_hold(TalkerStreamSlot& slot, std::span<uint8_t const> const frame, uint64_t const launch_time_ns)
    -> bool
{
    auto* const port = port_for(slot);
    // An untimed frame under spreading is held for its departure (Milan v1.3 4.3.4): the kick sends it.
    if (port == nullptr || (launch_time_ns == 0 && tx_spreading() && hold(slot, frame))) {
        return true;
    }
    return send_to_port(*port, slot.spec.avb_interface_index, slot.dest_mac, frame, launch_time_ns, last_tx_gptp_ns_);
}

auto TalkerStreams::hold(TalkerStreamSlot const& slot, std::span<uint8_t const> const payload) noexcept -> bool
{
    auto const i = std::min<size_t>(slot.spec.avb_interface_index, held_.size() - 1U);
    auto& held = held_.at(i);
    if (tick_departed_ && send_all_held(i)) {
        return false;  // its departure is past and no frame is before it
    }
    if (!room_to_hold(i, payload.size())) {
        held_overflows_.fetch_add(1, std::memory_order_relaxed);
        return false;
    }
    held.publish(
        static_cast<uint64_t>(RawTimePoint::clock::to_ns(next_departure(slot.spec.avb_interface_index))),
        HeldFrame{
            .dest_mac = slot.dest_mac,
            .tap_gptp_ns = last_tx_gptp_ns_,
            .length = static_cast<uint16_t>(payload.size()),
            .slot = store_held(i, payload)});
    return true;
}

auto TalkerStreams::held_rooms(TalkerStreamsConfig const& config, std::pmr::memory_resource* const resource)
    -> std::array<std::pmr::vector<uint8_t>, nanoavb::MAX_AVB_INTERFACES>
{
    return [&]<size_t... I>(std::index_sequence<I...>) {
        return std::array<std::pmr::vector<uint8_t>, nanoavb::MAX_AVB_INTERFACES>{
            std::pmr::vector<uint8_t>(HELD_SLOTS * held_octets(config, I), resource)...};
    }(std::make_index_sequence<nanoavb::MAX_AVB_INTERFACES>{});
}

void TalkerStreams::send_held_here(size_t const i, uint64_t const now_ns) noexcept
{
    if (ports_.at(i) != nullptr) {
        send_held(static_cast<uint16_t>(i), *ports_.at(i), decltype(held_)::value_type::by_media_thread(now_ns));
    }
}

auto TalkerStreams::send_all_held(size_t const i) noexcept -> bool
{
    send_held_here(i, decltype(held_)::value_type::BY_MEDIA_THREAD);
    return held_.at(i).all_sent();
}

auto TalkerStreams::room_to_hold(size_t const i, size_t const octets) noexcept -> bool
{
    auto const wake_ns = RawTimePoint::clock::to_ns(wake_now_);
    if ((!held_.at(i).can_publish()) && (wake_ns > 0)) {
        send_held_here(i, static_cast<uint64_t>(wake_ns - 1));
    }
    return (octets <= held_octets(config_, i)) && held_.at(i).can_publish();
}

auto TalkerStreams::store_held(size_t const i, std::span<uint8_t const> const payload) noexcept -> uint8_t
{
    auto const slot = static_cast<uint8_t>(held_next_.at(i)++ % HELD_SLOTS);
    std::ranges::copy(payload, held_bytes_.at(i).begin() + static_cast<ptrdiff_t>(slot * held_octets(config_, i)));
    return slot;
}

auto TalkerStreams::held_avtpdu(size_t const i, HeldFrame const& frame) const noexcept -> std::span<uint8_t const>
{
    return std::span<uint8_t const>{held_bytes_.at(i)}.subspan(frame.slot * held_octets(config_, i), frame.length);
}

auto TalkerStreams::streams_on(uint16_t const avb_interface) const noexcept -> uint32_t
{
    return static_cast<uint32_t>(
        std::ranges::count(slots_, avb_interface, [](TalkerStreamSlot const& slot) { return slot.spec.avb_interface_index; }));
}

auto TalkerStreams::next_departure(uint16_t const avb_interface) noexcept -> RawTimePoint
{
    if (wake_now_ != paced_wake_) {
        paced_frames_.fill(0);  // a new wake: each interface starts at its first slot
        paced_wake_ = wake_now_;
    }
    auto const interface = std::min<size_t>(avb_interface, paced_frames_.size() - 1U);
    // A stream owes one AVTPDU per class interval (125 us for SR class A), so as many per window.
    int64_t const per_stream = std::max<int64_t>(1, pacing_window_ns_ / CLASS_A_INTERVAL_NS);
    int64_t const slots = (int64_t{streams_on(avb_interface)} * per_stream) + 1;
    int64_t const k = paced_frames_.at(interface)++;
    return wake_now_ + std::chrono::nanoseconds{std::min(k, slots - 1) * pacing_window_ns_ / slots};
}

void TalkerStreams::send_held(uint16_t const avb_interface, StreamPort& port, uint64_t const now_ns)
{
    // Every frame due by now: more than one after a late wake, sent back to back to catch up.
    while (auto const frame = held_.at(avb_interface).try_consume_due(now_ns)) {
        (void)send_to_port(port, avb_interface, frame->dest_mac, held_avtpdu(avb_interface, *frame), 0, frame->tap_gptp_ns);
    }
}

auto TalkerStreams::send_to_port(
    StreamPort& port,
    uint16_t const avb_interface,
    ieee::Eui48 const& dest_mac,
    std::span<uint8_t const> const payload,
    uint64_t const launch_time_ns,
    uint64_t const tap_gptp_ns) -> bool
{
    StreamPort::Guard const guard{port};
    auto slot = start_timed(port, launch_time_ns);
    if (!slot) {
        return false;
    }
    size_t const length = build_stream_frame(
        slot->buffer, dest_mac, port.port().hardware_address(), vlan_id(avb_interface), stream_pcp(avb_interface), payload);
    if (length == 0) {
        // The handle is the one tx_start() gave under this guard, and a handle that is
        // not the port's own is all a cancel refuses.
        (void)port.port().tx_cancel(slot->handle);
        port.withdraw_launch_time();
        return false;
    }
    return commit_stream_frame(port, *slot, length, tap_gptp_ns);
}

auto TalkerStreams::start_timed(StreamPort& port, uint64_t const launch_time_ns) -> StatusValue<net::EthernetTxSlot>
{
    int64_t const launch = port.launch_time(launch_time_ns);
    if (launch == StreamPort::LAUNCH_REFUSED) {
        return failure(std::errc::result_out_of_range);  // the window refused it: past its horizon, or no clock reading
    }
    auto slot = port.port().tx_start(launch);
    if (!slot) {
        port.withdraw_launch_time();  // no frame to carry it
        starts_refused_.fetch_add(1, std::memory_order_relaxed);
    }
    return slot;
}

auto TalkerStreams::commit_stream_frame(
    StreamPort& port, net::EthernetTxSlot const& slot, size_t const length, uint64_t const tap_gptp_ns) -> bool
{
    // Recorded before the commit: a ring slot belongs to the kernel after it.
    if (tx_pcap_recorder_.recording()) {
        tx_pcap_recorder_.record(slot.buffer.first(length), tap_gptp_ns);
    }
    auto const committed = port.port().tx_commit(slot.handle, length);
    if (!committed) {
        port.withdraw_launch_time();  // the ring refused it: never sent
        count_commit_refusal(committed, commits_refused_);
        return false;
    }
    return true;
}

auto TalkerStreams::flush_tx() -> Status
{
    // A flush or a kick reaches the port of every AVB interface.
    Status result = success();
    for (auto* const port : ports_) {
        if (auto flushed = port != nullptr ? flush_port(*port) : success(); !flushed) {
            result = flushed;
        }
    }
    return result;
}

auto TalkerStreams::flush_port(StreamPort& port) -> Status
{
    StreamPort::Guard const guard{port};
    Status kicked = success();
    if (external_kick_) {
        port.kicked_elsewhere();  // the kicker thread's kick: nothing for the port to check
    } else {
        kicked = port.tx_flush();
        count_refusal(kicked, flushes_refused_);
    }
    auto ended = port.end_cycle();
    count_refusal(ended, cycle_ends_refused_);
    return kicked ? ended : kicked;
}

auto TalkerStreams::set_external_kick(bool const enable) noexcept -> bool
{
    bool const kickable = port_ != nullptr;
    external_kick_ = enable && kickable;
    return (!enable) || kickable;
}

auto TalkerStreams::kick_tx() -> Status
{
    return kick_tx(RawTimePoint::max());  // no time told: everything held is due
}

auto TalkerStreams::flush_ports() -> Status
{
    Status result = success();
    for (auto* const port : ports_) {
        if (auto kicked = port != nullptr ? port->port().tx_flush() : success(); !kicked) {
            flushes_refused_.fetch_add(1, std::memory_order_relaxed);
            result = kicked;
        }
    }
    return result;
}

auto TalkerStreams::kick_tx(RawTimePoint const now) -> Status
{
    // The held frames due by now first, on each AVB interface, then the kick.
    auto const now_ns = static_cast<uint64_t>(RawTimePoint::clock::to_ns(now));
    for (uint16_t i = 0; i < ports_.size(); ++i) {
        if (ports_.at(i) != nullptr) {
            send_held(i, *ports_.at(i), now_ns);
        }
    }
    return flush_ports();
}

void TalkerStreams::transmit_if_due(
    TalkerStreamSlot& slot,
    ptpclient::MediaClockGenerator::Emit const& tick,
    bool const srp_gate_open,
    size_t const samples,
    std::span<float const> src)
{
    std::unique_lock const entry{guards_[slot.spec.index], std::try_to_lock};
    if (!entry.owns_lock()) {
        return;  // being re-shaped (reformat_stream): this tick sends nothing
    }
    // A STOP_STREAMING'd stream behaves exactly like a closed SRP gate:
    // no emission, AAF FIFO cleared, CRF phase reset for a clean restart.
    bool const gate_open = srp_gate_open && (!stream_stopped(slot.spec.index));
    follow_streaming(slot.spec.index, gate_open);
    switch (slot.spec.format.kind) {
        case StreamKind::am824: {
            if (gate_open && (samples > 0)) {
                transmit_am824(slot, presentation_for(slot, tick.first_index), tick.samples, src);
            }
            break;
        }
        case StreamKind::aaf:
            serve_aaf(slot, tick, gate_open, samples, src);
            break;
        case StreamKind::crf:
            serve_crf(slot, tick, gate_open, samples);
            break;
        case StreamKind::other:
        default:
            break;
    }
}

void TalkerStreams::serve_aaf(
    TalkerStreamSlot& slot,
    ptpclient::MediaClockGenerator::Emit const& tick,
    bool const gate_open,
    size_t const samples,
    std::span<float const> src)
{
    if (!slot.reframer) {
        return;
    }
    if (!gate_open) {
        // Gate closed: drop any partial block so a later reconnect starts
        // clean (no stale samples / stale timestamps).
        slot.reframer->clear();
        return;
    }
    // AAF frames are constant-size (1722-2025 7.7): buffer this wake's
    // variable samples and emit only whole blocks of the format's samples per
    // AVTPDU (0, 1, or 2+ this wake); the remainder carries to the next wake.
    // The cadence is the media clock's, not the wake's: 6 samples at 44.1 kHz
    // is one frame per ~136 us, with a wake now and then that sends none. Each
    // block's avtp_timestamp is the jitter-free media-clock time of its first
    // sample.
    slot.reframer->push(src.first(samples * slot.spec.format.channels), static_cast<uint16_t>(samples), tick.first_index);
    slot.reframer->drain([this, &slot](uint64_t first_index, std::span<float const> block) {
        transmit_aaf(slot, presentation_for(slot, first_index), slot.aaf_samples, block);
    });
}

void TalkerStreams::serve_crf(
    TalkerStreamSlot& slot, ptpclient::MediaClockGenerator::Emit const& tick, bool const gate_open, size_t const samples)
{
    if (!slot.crf) {
        return;
    }
    if (!gate_open) {
        slot.crf_due.reset();  // gate closed: the next PDU is the first one owed after the gate opens
        return;
    }
    // One PDU carries timestamps_per_packet timestamps, each spaced
    // sample_stride audio samples, so a PDU is owed every span samples of the
    // media clock (the Milan 48 kHz/interval-96/1-ts format under 96 kHz audio:
    // every 192 samples, 500 PDU/s; the same format at 44.1 kHz: every 96
    // samples, 459.375 PDU/s). Counting samples rather than wakes is what
    // gives a rate the wake cadence does not divide its exact count.
    uint32_t const sample_stride = crf_sample_stride(slot.crf->timestamp_interval, slot.crf->base_frequency, config_.sample_rate);
    auto const plan = crf_schedule(
        slot.crf_due,
        tick.first_index,
        static_cast<uint32_t>(samples),
        sample_stride,
        static_cast<uint64_t>(slot.crf->timestamps_per_packet) * sample_stride);
    slot.crf_due = plan.due;
    if (plan.send) {
        transmit_crf(slot, *plan.send);
    }
}

//
// Stream frame templates
//

namespace {

/// Where a template's varying fields sit in its AVTPDU header (timestamp 0 for one it does not carry).
struct PduOffsets
{
    size_t sequence;
    size_t timestamp;
    size_t mr;
    size_t tu;
};

constexpr PduOffsets AAF_OFFSETS{
    .sequence = offsetof(avtp::AafPdu, sequence_num),
    .timestamp = offsetof(avtp::AafPdu, avtp_timestamp),
    .mr = offsetof(avtp::AafPdu, sv_version_flags),
    .tu = offsetof(avtp::AafPdu, reserved_tu)};
constexpr PduOffsets CRF_OFFSETS{
    .sequence = offsetof(avtp::CrfPdu, sequence_num),
    .timestamp = 0,
    .mr = offsetof(avtp::CrfPdu, sv_version_mr_r_fs_tu),
    .tu = offsetof(avtp::CrfPdu, sv_version_mr_r_fs_tu)};

/// @p result's varying fields at @p offsets in the AVTPDU header that starts at its octet @p at.
void place_fields(StreamFrameTemplate& result, size_t const at, PduOffsets const offsets) noexcept
{
    result.sequence_offset = at + offsets.sequence;
    result.timestamp_offset = offsets.timestamp != 0 ? at + offsets.timestamp : 0;
    result.mr_offset = at + offsets.mr;
    result.tu_offset = at + offsets.tu;
}

/// A template of @p header and the AVTPDU header @p pdu behind it, its varying fields at @p offsets.
template <typename Pdu>
[[nodiscard]] auto template_for(ieee::EthernetFrame const& header, Pdu const& pdu, PduOffsets const offsets) noexcept
    -> StreamFrameTemplate
{
    StreamFrameTemplate result{};
    size_t const at = ieee::store_unchecked(std::span{result.bytes}, header);
    span_store(std::span{result.bytes}.subspan(at, Pdu::HEADER_LENGTH), pdu);
    result.length = at + Pdu::HEADER_LENGTH;
    place_fields(result, at, offsets);
    return result;
}

/// @p flag set in the octet at the start of @p out when @p on, cleared when not.
void store_flag(std::span<uint8_t> const out, uint8_t const flag, bool const on) noexcept
{
    ieee::octet_t octet{};
    span_load(octet, out.first(1));
    octet.set_flag(flag, on);
    span_store(out.first(1), octet);
}

/// @p tmpl's varying fields stored in @p out, a frame its header was copied to.
void store_fields(
    StreamFrameTemplate const& tmpl,
    std::span<uint8_t> const out,
    uint8_t const sequence,
    uint32_t const timestamp,
    bool const mr,
    bool const tu) noexcept
{
    span_store(out.subspan(tmpl.sequence_offset, 1), ieee::octet_t{sequence});
    if (tmpl.timestamp_offset != 0) {
        span_store(out.subspan(tmpl.timestamp_offset, 4), ieee::quadlet_t{timestamp});
    }
    store_flag(out.subspan(tmpl.mr_offset), StreamFrameTemplate::MR_BIT, mr);
    store_flag(out.subspan(tmpl.tu_offset), StreamFrameTemplate::TU_BIT, tu);
}

}  // namespace

auto StreamFrameTemplate::write(
    uint8_t const sequence, uint32_t const timestamp, bool const mr, bool const tu, std::span<uint8_t> const out) const noexcept
    -> bool
{
    if (out.size() < length) {
        return false;
    }
    span_copy(out.first(length), header());
    store_fields(*this, out, sequence, timestamp, mr, tu);
    return true;
}

auto aaf_frame_template(avtp::AafStreamOutputContext const& ctx, uint16_t const frames, ieee::EthernetFrame const& header) noexcept
    -> std::optional<StreamFrameTemplate>
{
    size_t const payload = static_cast<size_t>(frames) * ctx.channel_count * avtp::aaf_bytes_per_sample(ctx.format);
    if ((payload == 0) || ((avtp::AafPdu::HEADER_LENGTH + payload) > net::MAX_ETHERNET_PAYLOAD)) {
        return std::nullopt;
    }
    // The header aaf_stream_serialize() builds, from a serializer of the stream at sequence 0, presenting at 0.
    avtp::AafStreamOutputContext twin{ctx.stream_id, ctx.format, ctx.sample_rate, ctx.channel_count, ctx.bit_depth, 0};
    avtp::AafPdu pdu{};
    twin.build_packet_header(pdu, frames, 0);
    return template_for(header, pdu, AAF_OFFSETS);
}

auto crf_frame_template(avtp::CrfStreamOutputContext const& ctx, ieee::EthernetFrame const& header) noexcept
    -> std::optional<StreamFrameTemplate>
{
    if ((ctx.timestamps_per_packet == 0) || (ctx.timestamps_per_packet > TalkerStreams::MAX_CRF_TIMESTAMPS_PER_PDU)) {
        return std::nullopt;
    }
    return template_for(header, crf_header_for(ctx), CRF_OFFSETS);
}

auto TalkerStreams::frame_template(uint16_t const stream_index, ieee::Eui48 const& src_mac) const noexcept
    -> std::optional<StreamFrameTemplate>
{
    auto const* const slot = slot_for(stream_index);
    if (slot == nullptr) {
        return std::nullopt;
    }
    auto const interface = slot->spec.avb_interface_index;
    auto const header = stream_frame_header(slot->dest_mac, src_mac, vlan_id(interface), stream_pcp(interface));
    if (slot->aaf) {
        return aaf_frame_template(*slot->aaf, slot->aaf_samples, header);
    }
    return slot->crf ? crf_frame_template(*slot->crf, header) : std::nullopt;
}

//
// A talker stream sent beside the stream port
//

auto TalkerStreams::offload_header(TalkerStreamSlot& slot) noexcept -> OffloadHeader
{
    return offload_header_for(slot, next_mr(slot));
}

auto TalkerStreams::offload_header_for(TalkerStreamSlot const& slot, bool const mr) const noexcept -> OffloadHeader
{
    return {.sequence_num = next_sequence_for(slot), .mr = mr, .tu = wake_timestamp_uncertain(slot.spec.avb_interface_index)};
}

auto TalkerStreams::notify_offload_sent(TalkerStreamSlot& slot, bool const gate_open, OffloadSent const& sent) noexcept
    -> OffloadHeader
{
    bool const streams = gate_open && (!stream_stopped(slot.spec.index));
    follow_streaming(slot.spec.index, streams);
    empty_own_schedule(slot);
    count_offload_sent(slot, sent);
    // As the kit's own path, which asks next_mr() only for an AVTPDU it sends.
    return streams ? offload_header(slot) : offload_header_for(slot, slot.mr);
}

auto TalkerStreams::try_offload_header(TalkerStreamSlot& slot) noexcept -> std::optional<OffloadHeader>
{
    std::unique_lock const entry{guards_[slot.spec.index], std::try_to_lock};
    return entry.owns_lock() ? std::optional<OffloadHeader>{offload_header(slot)} : std::nullopt;
}

auto TalkerStreams::try_notify_offload_sent(TalkerStreamSlot& slot, bool const gate_open, OffloadSent const& sent) noexcept
    -> std::optional<OffloadHeader>
{
    std::unique_lock const entry{guards_[slot.spec.index], std::try_to_lock};
    return entry.owns_lock() ? std::optional<OffloadHeader>{notify_offload_sent(slot, gate_open, sent)} : std::nullopt;
}

void TalkerStreams::empty_own_schedule(TalkerStreamSlot& slot) noexcept
{
    // The kit's own path starts clean if the stream comes back to it, as after a closed gate.
    if (slot.reframer) {
        slot.reframer->clear();
    }
    slot.crf_due.reset();
}

void TalkerStreams::count_offload_sent(TalkerStreamSlot& slot, OffloadSent const& sent) noexcept
{
    if (sent.pdus == 0 && sent.dropped == 0) {
        return;
    }
    set_sequence(slot, sent.next_sequence);  // past the dropped ones too: the stream shows them lost
    if (sent.pdus == 0) {
        return;
    }
    slot.tx_packets += sent.pdus;
    if (slot.spec.index < tx_counters_.size()) {
        auto& c = tx_counters_[slot.spec.index];
        slot.mr_hold -= static_cast<uint8_t>(std::min<uint32_t>(slot.mr_hold, pdus_carrying(c, slot.mr, sent)));
        count_pdus(c, sent.pdus, std::min(sent.tu_pdus, sent.pdus), sent.last_mr.value_or(slot.mr));
    }
}

void TalkerStreams::map_memory(nanoavb::MemoryMap& map, std::string_view const at) const
{
    using nanoavb::MemoryKind;
    map.member(at, "stream slots", sizeof(slots_), MemoryKind::build, "STATUSBAR_MAX_ENTITY_STREAMS");
    map.member(
        at,
        "per-stream counters and flags",
        sizeof(tx_counters_) + sizeof(stream_stopped_) + sizeof(presentation_shift_ns_) + sizeof(signal_presence_) +
            sizeof(mr_requests_) + sizeof(stream_open_),
        MemoryKind::build,
        "STATUSBAR_MAX_ENTITY_STREAMS");
    map.member(at, "held frame queues", sizeof(held_), MemoryKind::build, "HELD_FRAMES slots, STATUSBAR_MAX_AVB_INTERFACES");
    map.member(
        at, "capture recorder", sizeof(tx_pcap_recorder_), MemoryKind::fixed, "its arena is taken when a capture is asked for");
    map_frame_rooms(map, at);
}

void TalkerStreams::map_frame_rooms(nanoavb::MemoryMap& map, std::string_view const at) const
{
    using nanoavb::MemoryKind;
    map.member(at, "frame room", sizeof(tx_buf_), MemoryKind::fixed, "octets: the longest frame a port takes");
    for (size_t i = 0; i < held_bytes_.size(); ++i) {
        map.table(
            at,
            "held frames, AVB interface " + std::to_string(i),
            held_bytes_.at(i),
            MemoryKind::model,
            "octets: its outputs' largest frame in each slot");
    }
}

}  // namespace statusbar::avb_entity
