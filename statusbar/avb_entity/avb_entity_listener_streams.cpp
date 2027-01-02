// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// ListenerStreams methods — the local AVB stream RX path. Slots are shaped by
// StreamSpecs (kit phase 1); the per-kind deserialize bodies are unchanged
// from the fixed-two-context era, but a frame now finds its slot by the
// connected stream_id rather than by a hardcoded subtype->index mapping.

#include "statusbar/avb_entity/avb_entity_listener_streams.hpp"

#include "statusbar/avb_entity/avb_entity_histogram_csv.hpp"
#include "statusbar/avb_entity/avb_entity_stream_margin_chosen.hpp"
#include "statusbar/avb_entity/avb_entity_stream_rx_handler.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <format>
#include <mutex>
#include <print>
#include <span>
#include <string>
#include <system_error>
#include <utility>

namespace statusbar::avb_entity {

namespace {

/// Whether an AVTPDU of @p subtype is one of a stream, to be matched to an input by its stream_id and
/// counted. The rule: the subtype is defined, is a continuous format and has a stream_id field, for then
/// it is known what is read. Today those are the subtypes of the common stream header (IEEE 1722-2025
/// 4.7.4, Table 7: the audio and video formats, TSCF, the vendor and experimental stream formats) and
/// CRF, whose own header has sv, stream_id, sequence_num and mr in the same places (10.4).
///
/// What the rule leaves out:
///  - a subtype Table 7 reserves. One that is not defined yet may have no stream_id, or have it in
///    another place, and that cannot be known before it is defined.
///  - AEF_CONTINUOUS, the one assigned value below 0x80 that is no stream format. It wraps a complete
///    encrypted AVTPDU (Clause 13) and is for a handler at packet ingress, which decrypts it and hands
///    the inner AVTPDU on, to be taken or refused here by its own subtype. There is no such handler yet,
///    so an AEF AVTPDU reaches no input.
///  - NTSCF. It names a stream in the same octets, but it has the alternative header, with sequence_num
///    an octet later and no mr (9.2): it would need its own following, and no input here is of that kind.
///  - the other control formats, which have no stream.
[[nodiscard]] constexpr auto is_of_a_stream(uint8_t const subtype) noexcept -> bool
{
    return avtp::avtp_is_stream_subtype(subtype) || subtype == avtp::AvtpSubtype::crf;
}

/// StreamKind name as a static-storage log token (the deferred-formatting
/// logger rejects transient pointers; stream_kind_name() returns char const*).
auto kind_lit(ListenerStreamSlot const* slot)
{
    if (slot == nullptr) {
        return logging::lit("?");
    }
    switch (slot->kind.load(std::memory_order_relaxed)) {
        case StreamKind::am824:
            return logging::lit("AM824");
        case StreamKind::aaf:
            return logging::lit("AAF");
        case StreamKind::crf:
            return logging::lit("CRF");
        case StreamKind::other:
        default:
            return logging::lit("other");
    }
}

/// The blocks (samples) of an AM824 payload of @p payload_size octets in @p channels channels,
/// 0 when the deserializer would refuse them (avtp::am824_deserialize_mbla).
constexpr auto am824_rx_samples(uint8_t const channels, size_t const payload_size) noexcept -> uint8_t
{
    constexpr size_t MAX_BLOCKS = avtp::Am824Pdu::MAX_SAMPLES_PER_PACKET;
    size_t const blocks = channels == 0 ? 0 : payload_size / (avtp::Am824Pdu::BYTES_PER_SAMPLE * channels);
    return blocks > MAX_BLOCKS ? 0 : static_cast<uint8_t>(blocks);
}

/// @p counts with no media lock in them.
auto without_lock(StreamInputCounts counts) noexcept -> StreamInputCounts
{
    counts.media_locked.reset();
    return counts;
}

}  // namespace

auto aaf_timed_packet(
    uint16_t const stream_index,
    avtp::AafStreamInputContext const& ctx,
    avtp::AafPdu const& pdu,
    std::span<uint8_t const> const payload,
    uint16_t const frames,
    uint64_t const pts_ns) noexcept -> StreamRxPacket
{
    size_t const bps = avtp::aaf_bytes_per_sample(ctx.format);
    return StreamRxPacket{
        .stream_index = stream_index,
        .fmt = StreamAudioFormat::aaf_int32,
        .aaf_format = ctx.format,
        .bytes_per_sample = static_cast<uint8_t>(bps),
        .payload = payload.first(std::min(payload.size(), size_t{frames} * bps * ctx.channel_count)),
        .frames = frames,
        .channels = ctx.channel_count,
        .pts_ns = pts_ns,
        .pts_valid = ctx.has_valid_timestamp,
        .tu = pdu.tu(),
        .mr = pdu.mr(),
        .sequence_num = pdu.get_sequence_num()};
}

/// What one AAF AVTPDU gave the consumers: its samples per channel and their time.
struct AafDelivery
{
    uint64_t samples{0};
    uint64_t pts{0};
    uint64_t period{0};
};

/// One channel's worth of silence, as long as the longest lane an AVTPDU
/// that fits the receive buffer can hold.
constexpr std::array<float, 1024> SILENT_LANE{};

/// One decoded channel to the slot's own consumer.
void offer_to(ListenerStreamSlot& slot, uint8_t const ch, std::span<float const> samples, uint64_t const pts, uint64_t const period)
{
    if (slot.consume) {
        slot.consume(ch, samples, pts, period);
    }
}

/// An AVTPDU came with a wrong timestamp where one was @p due: when that is the next the pair waits for,
/// the pair is followed to there, for nothing was lost.
void follow_stray(ListenerStreamSlot& primary, std::optional<avtp::Nanoseconds> const due, avtp::Nanoseconds const span)
{
    if (!due || !primary.pair_followed) {
        return;
    }
    if ((*due > *primary.pair_followed) && (*due <= *primary.pair_followed + span + (span / 2))) {
        primary.pair_followed = due;
    }
}

/// Whether @p slot's AVTPDU at @p at, lasting @p span, is near where its pair is but not in its place in
/// @p slot's own stream (SequencePlace): a stray that, taken, would leave the good ones up to it looking old.
[[nodiscard]] auto is_near_stray(ListenerStreamSlot& slot, avtp::Nanoseconds const at, avtp::Nanoseconds const span) -> bool
{
    SequencePlace::Told const told{
        .stream_id = slot.rx_stream_id.load(), .at = at, .received = slot.received, .sequence = slot.sequence};
    auto const due = slot.place.due(told, span);
    if (slot.place.takes(told, span)) {
        return false;
    }
    follow_stray(*slot.pair_primary, due, span);
    auto const& last = slot.pair_primary->pair_last_pts;
    return last.has_value() && !TimelineMove::is_far(last->count(), at.count());
}

/// Whether @p slot's AVTPDU presented at @p at, lasting @p span, is one its pair's primary renders: the first,
/// or one at least half an AVTPDU after the last rendered. The other input's copy of an AVTPDU already
/// rendered is not: the two networks' timestamps of one AVTPDU differ by far less than half of it. Nor is
/// one with a stray time, near (is_near_stray) or far (TimelineMove), which would leave every AVTPDU after
/// it looking old. One taken ends a row of strays: a network with a wrong time takes the pair nowhere while
/// the other goes on.
[[nodiscard]] auto take_newer(ListenerStreamSlot& slot, avtp::Nanoseconds const at, avtp::Nanoseconds const span) -> bool
{
    if (is_near_stray(slot, at, span)) {
        return false;
    }
    ListenerStreamSlot& primary = *slot.pair_primary;
    bool const taken = primary.pair_move.takes(primary.pair_last_pts, at, span / 2, slot.received);
    if (taken) {
        primary.pair_followed = at;
    }
    return taken;
}

/// One decoded channel of @p slot, a leg of a pair, to its @p primary's consumer when it is newer than the
/// last the pair rendered, its times moved onto the stream timeline.
void offer_to_pair(
    ListenerStreamSlot& slot,
    ListenerStreamSlot& primary,
    uint8_t const ch,
    std::span<float const> samples,
    uint64_t const pts,
    uint64_t const period)
{
    int64_t const offset = slot.time_offset_ns != nullptr ? slot.time_offset_ns->load(std::memory_order_acquire) : 0;
    auto const at = pts - static_cast<uint64_t>(offset);
    if (ch == 0) {
        auto const span = avtp::Nanoseconds{static_cast<int64_t>(period * samples.size())};
        // A leg whose interface is held is not asked: it must not move the pair's last presentation time.
        slot.pair_accepting =
            ListenerStreams::leg_usable(slot) && take_newer(slot, avtp::Nanoseconds{static_cast<int64_t>(at)}, span);
    }
    if (slot.pair_accepting) {
        offer_to(primary, ch, samples, at, period);
    }
}

/// One decoded channel to the slot's consumer. An input of a redundant pair (Milan v1.3 8.2.5, Annex
/// D) on a usable interface also hands its pair's primary every AVTPDU newer than the last the pair
/// rendered, its times moved onto the stream timeline: whichever network delivers an AVTPDU first is
/// rendered, once, and a network that fails leaves the other's.
void offer_audio(
    ListenerStreamSlot& slot, uint8_t const ch, std::span<float const> samples, uint64_t const pts, uint64_t const period)
{
    auto* const primary = slot.pair_primary;
    if (primary == nullptr || &slot != primary) {
        offer_to(slot, ch, samples, pts, period);  // an input in no pair, or a secondary's own consumer
    }
    if (primary != nullptr) {
        offer_to_pair(slot, *primary, ch, samples, pts, period);
    }
}

/// The channels of the opened input that a stream of @p carried channels
/// does not carry, to the slot's consumer as silence of the AVTPDU's length
/// and time (ListenerStreams::set_stream_format).
void offer_silent_channels(ListenerStreamSlot& slot, uint16_t const carried, AafDelivery const& delivery)
{
    std::span<float const> const silence{SILENT_LANE.data(), std::min<size_t>(delivery.samples, SILENT_LANE.size())};
    for (uint16_t ch = carried; !silence.empty() && ch < slot.spec.format.channels; ++ch) {
        offer_audio(slot, static_cast<uint8_t>(ch), silence, delivery.pts, delivery.period);
    }
}

/// The decode of an AAF AVTPDU to @p slot's consumer with its channels as they are, into @p delivery.
void decode_aaf_as_it_is(
    ListenerStreamSlot& slot,
    avtp::AafStreamInputContext& ctx,
    avtp::AafPdu const& pdu,
    std::span<uint8_t const> const audio,
    int64_t const gptp_now_ns,
    AafDelivery& delivery)
{
    avtp::aaf_stream_deserialize(
        ctx,
        pdu,
        audio,
        static_cast<uint64_t>(gptp_now_ns),
        [&delivery, &slot](uint8_t ch, std::span<float> s, uint64_t pts, uint64_t period) {
            delivery = AafDelivery{.samples = s.size(), .pts = pts, .period = period};
            offer_audio(slot, ch, s, pts, period);
        });
    offer_silent_channels(slot, ctx.channel_count, delivery);
}

/// The lanes of one AVTPDU, kept as its deserializer hands them over (they stand until it
/// returns), so that at the last of them the channels of the input go on in their own order.
struct RoutedLanes
{
    ListenerStreamSlot& slot;
    InputChannelSources const& sources;
    uint16_t carried{0};
    std::array<std::span<float const>, MAX_ROUTED_CHANNELS> lanes{};
    uint64_t samples{0};
    uint64_t pts{0};

    /// Channel k of the input from the lane its source names, silent when it names none.
    void offer_all(uint64_t const pts_ns, uint64_t const period) const
    {
        std::span<float const> const silence{SILENT_LANE.data(), std::min<size_t>(samples, SILENT_LANE.size())};
        for (uint16_t k = 0; k < slot.spec.format.channels && k < sources.size(); ++k) {
            bool const fed = sources[k] < carried && sources[k] < lanes.size();
            offer_audio(slot, static_cast<uint8_t>(k), fed ? lanes[sources[k]] : silence, pts_ns, period);
        }
    }

    /// One lane from the deserializer; the last one hands them all on.
    void accept(uint8_t const ch, std::span<float const> const lane, uint64_t const pts_ns, uint64_t const period)
    {
        if (ch < lanes.size()) {
            lanes[ch] = lane;
        }
        samples = lane.size();
        pts = pts_ns;
        if (ch + 1 == carried) {
            offer_all(pts_ns, period);
        }
    }
};

/// One MBLA quadlet of silence, and one AAF sample of it at the longest sample there is.
constexpr std::array<uint8_t, 4> SILENT_MBLA{0x40, 0x00, 0x00, 0x00};
constexpr std::array<uint8_t, 4> SILENT_PCM{};

namespace {

/// Whether @p length octets of audio are sample frames of @p format, as avtp::aaf_payload_is_sample_frames() has it
/// (IEEE 1722-2025 7.1): its samples per frame of them when it names a count, else one or more whole ones.
[[nodiscard]] constexpr auto aaf_length_is_sample_frames(StreamFormatFields const& format, size_t const length) noexcept -> bool
{
    size_t const frame = size_t{format.channels} * avtp::aaf_bytes_per_sample(format.aaf_format);
    if (frame == 0) {
        return true;
    }
    if (format.aaf_samples_per_frame != 0) {
        return length == frame * format.aaf_samples_per_frame;
    }
    return length != 0 && length % frame == 0;
}

}  // namespace

auto aaf_header_matches_format(StreamFormatFields const& format, avtp::AafPdu const& pdu) noexcept -> bool
{
    if (format.kind != StreamKind::aaf || pdu.get_format() != format.aaf_format ||
        avtp::aaf_nsr_to_hz(static_cast<uint8_t>(pdu.nsr())) != format.sample_rate_hz ||
        pdu.channels_per_frame() != format.channels) {
        return false;
    }
    size_t const bps = avtp::aaf_bytes_per_sample(format.aaf_format);
    if (bps != 0) {
        uint8_t const depth = pdu.get_bit_depth();
        if (depth == 0 || depth > bps * 8) {
            return false;
        }
    }
    return aaf_length_is_sample_frames(format, pdu.get_stream_data_length());
}

auto aaf_rx_packet(
    uint16_t const stream_index,
    avtp::AafStreamInputContext& ctx,
    avtp::AafPdu const& pdu,
    std::span<uint8_t const> const payload,
    uint64_t const gptp_now_ns) noexcept -> StreamRxPacket
{
    // The deserializer's acceptance rule (avtp::aaf_stream_deserialize's defaults).
    auto const frames = static_cast<uint16_t>(avtp::aaf_samples_in_packet<64, 256>(ctx, payload.size()));
    if (frames == 0) {
        return StreamRxPacket{.stream_index = stream_index, .aaf_format = ctx.format, .channels = ctx.channel_count};
    }
    ctx.process_packet_header(pdu, gptp_now_ns);
    uint64_t const pts = ctx.compute_pts_ns();
    ctx.advance_samples(frames);
    return aaf_timed_packet(stream_index, ctx, pdu, payload, frames, pts);
}

auto am824_timed_packet(
    uint16_t const stream_index,
    avtp::Am824StreamInputContext const& ctx,
    avtp::Am824Pdu const& pdu,
    std::span<uint8_t const> const payload,
    uint32_t const frames,
    uint64_t const pts_ns) noexcept -> StreamRxPacket
{
    uint16_t const channels = ctx.config.channel_count;
    size_t const bytes = size_t{frames} * channels * avtp::Am824Pdu::BYTES_PER_SAMPLE;
    return StreamRxPacket{
        .stream_index = stream_index,
        .fmt = StreamAudioFormat::am824_mbla,
        .bytes_per_sample = static_cast<uint8_t>(avtp::Am824Pdu::BYTES_PER_SAMPLE),
        .payload = payload.first(std::min(payload.size(), bytes)),
        .frames = frames,
        .channels = channels,
        .pts_ns = pts_ns,
        .pts_valid = ctx.has_valid_anchor,
        .tu = pdu.stream_header.tu(),
        .mr = pdu.stream_header.mr(),
        .sequence_num = pdu.sequence_num()};
}

auto am824_rx_packet(
    uint16_t const stream_index,
    avtp::Am824StreamInputContext& ctx,
    avtp::Am824Pdu const& pdu,
    std::span<uint8_t const> const payload,
    uint64_t const gptp_now_ns) noexcept -> StreamRxPacket
{
    uint8_t const channels = ctx.config.channel_count;
    uint8_t const samples = am824_rx_samples(channels, payload.size());
    if (!avtp::is_valid_am824_deserialize_params<avtp::Am824Pdu::MAX_CHANNELS, avtp::Am824Pdu::MAX_SAMPLES_PER_PACKET>(
            samples, channels)) {
        return StreamRxPacket{.stream_index = stream_index, .fmt = StreamAudioFormat::am824_mbla, .channels = channels};
    }
    ctx.process_packet_header(pdu, samples, gptp_now_ns);
    return am824_timed_packet(stream_index, ctx, pdu, payload, samples, ctx.compute_base_pts_ns());
}

auto am824_header_matches_format(StreamFormatFields const& format, avtp::Am824Pdu const& pdu) noexcept -> bool
{
    return format.kind == StreamKind::am824 && pdu.channel_count() == format.channels &&
        avtp::am824_sample_rate_hz(pdu.sample_rate()) == format.sample_rate_hz;
}

/// CRF timestamp @p ts_ns as an input's consumers are handed it: under a 32-bit window its low 32 bits widened to
/// @p gptp_now_ns, the receipt (IEEE 1722-2016 Clause 4.4.4); as it came otherwise, or with no time to widen to.
[[nodiscard]] auto consumed_crf_timestamp(
    std::optional<CrfLeadWindow> const& window, uint64_t const ts_ns, int64_t const gptp_now_ns) noexcept -> uint64_t
{
    bool const widen = window && window->timestamps_32_bit && gptp_now_ns > 0;
    return widen ? avtp::reconstruct_avtp_timestamp(static_cast<uint32_t>(ts_ns), static_cast<uint64_t>(gptp_now_ns)) : ts_ns;
}

/// Whether @p pdu, with @p timestamp_octets of timestamp data behind its
/// header, is a CRF AVTPDU of @p format (IEEE 1722-2016 Clause 10.4; Milan
/// v1.3 Table 7.1): its type, base frequency, pull and timestamp interval,
/// and as many timestamps as a PDU of the format carries, all of them there.
[[nodiscard]] auto crf_pdu_is_of_format(
    StreamFormatFields const& format, avtp::CrfPdu const& pdu, size_t const timestamp_octets) noexcept -> bool
{
    bool const clock = static_cast<uint8_t>(pdu.get_crf_type()) == format.crf_type &&
        pdu.base_frequency() == format.crf_base_frequency_hz && static_cast<uint8_t>(pdu.get_pull()) == format.crf_pull &&
        pdu.timestamp_interval() == format.crf_timestamp_interval;
    bool const timestamps = pdu.timestamp_count() == format.crf_timestamps_per_pdu &&
        timestamp_octets >= size_t{pdu.timestamp_count()} * avtp::CrfPdu::TIMESTAMP_SIZE;
    return clock && timestamps;
}

auto ListenerStreams::shape(ListenerStreamSlot& slot, StreamSpec const& spec) -> Status
{
    switch (spec.format.kind) {
        case StreamKind::am824: {
            auto const rate = avtp::am824_sample_rate_from_hz(spec.format.sample_rate_hz);
            if (!rate || spec.format.channels == 0) {
                return failure(std::errc::invalid_argument);
            }
            slot.am824.emplace(*rate, static_cast<uint8_t>(spec.format.channels));
            return success();
        }
        case StreamKind::aaf: {
            auto const rate = avtp::aaf_sample_rate_from_hz(spec.format.sample_rate_hz);
            if (!rate || spec.format.channels == 0) {
                return failure(std::errc::invalid_argument);
            }
            make_aaf_context(slot, spec.format);
            return success();
        }
        case StreamKind::crf: {
            // CRF input (kit phase 3): a media-clock reference stream. The
            // context tracks sequence/mr and delivers each 64-bit timestamp
            // to the slot's on_crf consumer (see set_crf).
            if (spec.format.crf_base_frequency_hz == 0) {
                return failure(std::errc::invalid_argument);
            }
            slot.crf.emplace(
                static_cast<avtp::CrfType>(spec.format.crf_type),
                spec.format.crf_base_frequency_hz,
                static_cast<avtp::CrfPull>(spec.format.crf_pull),
                spec.format.crf_timestamp_interval);
            return success();
        }
        case StreamKind::other:
        default:
            return failure(std::errc::not_supported);
    }
}

auto ListenerStreams::open_stream(StreamSpec const& spec) -> Status
{
    if (slots_.size() == slots_.capacity()) {
        return failure(std::errc::result_out_of_range);
    }
    if (spec.format.kind == StreamKind::other) {
        return failure(std::errc::not_supported);
    }
    auto& slot = *slots_.emplace_back();  // in place: the slot holds atomics; the caller saw room
    if (auto status = shape(slot, spec); !status) {
        slots_.pop_back();
        return status;
    }
    begin_slot(slot, spec);
    return success();
}

void ListenerStreams::bind_interface_state(ListenerStreamSlot& slot) noexcept
{
    size_t const avb_interface = std::min<size_t>(slot.spec.avb_interface_index, interface_time_offset_ns_.size() - 1U);
    slot.time_offset_ns = &interface_time_offset_ns_.at(avb_interface);
    slot.interface_held = &interface_held_.at(avb_interface);
    slot.interface_last_resort = &interface_last_resort_.at(avb_interface);
    slot.connection.avb_interface = slot.spec.avb_interface_index;
}

void ListenerStreams::link_pair(ListenerStreamSlot& slot)
{
    bind_interface_state(slot);
    auto* const peer = slot.spec.redundant_peer ? slot_for(*slot.spec.redundant_peer) : nullptr;
    if (peer != nullptr) {
        join_pair(slot, *peer);
    }
}

void ListenerStreams::join_pair(ListenerStreamSlot& slot, ListenerStreamSlot& peer) noexcept
{
    // The primary is the input on AVB_INTERFACE 0 (Milan v1.3 8.2.4).
    auto* const primary = peer.spec.avb_interface_index == 0 ? &peer : &slot;
    slot.pair_primary = primary;
    peer.pair_primary = primary;
    slot.pair_peer = &peer;
    peer.pair_peer = &slot;
}

void ListenerStreams::set_interface_usable(uint16_t const avb_interface, bool const usable) noexcept
{
    if (avb_interface < interface_held_.size()) {
        interface_held_.at(avb_interface).store(!usable, std::memory_order_release);
    }
}

void ListenerStreams::set_interface_last_resort(uint16_t const avb_interface, bool const last_resort) noexcept
{
    if (avb_interface < interface_last_resort_.size()) {
        interface_last_resort_.at(avb_interface).store(last_resort, std::memory_order_release);
    }
}

void ListenerStreams::set_interface_time_offset(uint16_t const avb_interface, int64_t const offset_ns) noexcept
{
    // Nothing to tell a caller of this form: a refused offset changes nothing, as an index past the last never did.
    (void)set_interface_time_offset(avb_interface, realtime::Nanoseconds{offset_ns});
}

auto ListenerStreams::set_interface_time_offset(uint16_t const avb_interface, realtime::Nanoseconds const offset) noexcept -> Status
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

void ListenerStreams::make_aaf_context(ListenerStreamSlot& slot, StreamFormatFields const& format)
{
    auto const rate = avtp::aaf_sample_rate_from_hz(format.sample_rate_hz);
    slot.aaf.emplace(format.aaf_format, rate.value_or(avtp::AafSampleRate::user_specified), format.channels, format.bit_depth);
    slot.aaf->samples_per_pdu = format.aaf_samples_per_frame;
}

auto ListenerStreams::can_take_stream_format(uint16_t const stream_index, uint64_t const format_word) const noexcept -> bool
{
    auto const* const slot = slot_for(stream_index);
    if ((slot == nullptr) || (stream_index >= stream_format_.size())) {
        return false;
    }
    return (format_word == slot->spec.format_word) || aaf_input_can_take(slot->spec.format, format_word);
}

auto ListenerStreams::set_stream_format(uint16_t const stream_index, uint64_t const format_word) noexcept -> bool
{
    if (!can_take_stream_format(stream_index, format_word)) {
        return false;
    }
    // The opened word is kept as 0: a slot opened from fields alone has no
    // word of its own to be decoded again.
    bool const as_opened = format_word == slot_for(stream_index)->spec.format_word;
    uint64_t const before = stream_format(stream_index);
    stream_format_[stream_index].store(as_opened ? 0 : format_word, std::memory_order_release);
    if (format_word != before) {
        notify_input_changed(*slot_for(stream_index));
    }
    return true;
}

void ListenerStreams::set_channel_sources(uint16_t const stream_index, InputChannelSources const& sources) noexcept
{
    if (stream_index >= channel_source_.size()) {
        return;
    }
    for (size_t k = 0; k < sources.size(); ++k) {
        channel_source_[stream_index][k].store(sources[k], std::memory_order_relaxed);
    }
    // An input that is not open yet has no width to compare over: its table is followed as given.
    auto const* const slot = slot_for(stream_index);
    bool const in_order = (slot != nullptr) && sources_in_order(sources, slot->spec.format.channels);
    channels_routed_[stream_index].store(!in_order, std::memory_order_release);
}

auto ListenerStreams::channel_sources(uint16_t const stream_index) const noexcept -> std::optional<InputChannelSources>
{
    if ((stream_index >= channels_routed_.size()) || (!channels_routed_[stream_index].load(std::memory_order_acquire))) {
        return std::nullopt;
    }
    InputChannelSources sources{};
    for (size_t k = 0; k < sources.size(); ++k) {
        sources[k] = channel_source_[stream_index][k].load(std::memory_order_relaxed);
    }
    return sources;
}

auto ListenerStreams::stream_format(uint16_t const stream_index) const noexcept -> uint64_t
{
    auto const* const slot = slot_for(stream_index);
    if ((slot == nullptr) || (stream_index >= stream_format_.size())) {
        return 0;
    }
    uint64_t const set = stream_format_[stream_index].load(std::memory_order_acquire);
    return set != 0 ? set : slot->spec.format_word;
}

void ListenerStreams::follow_stream_format(ListenerStreamSlot& slot)
{
    uint64_t const wanted =
        slot.spec.index < stream_format_.size() ? stream_format_[slot.spec.index].load(std::memory_order_acquire) : 0;
    if (wanted == slot.rx_format_word || !slot.aaf) {
        return;
    }
    make_aaf_context(slot, wanted != 0 ? decode_stream_format(wanted) : slot.spec.format);
    slot.rx_format_word = wanted;
}

auto ListenerStreams::received_format(ListenerStreamSlot const& slot) noexcept -> StreamFormatFields
{
    return slot.rx_format_word != 0 ? decode_stream_format(slot.rx_format_word) : slot.spec.format;
}

void ListenerStreams::offer_aaf_to_sink(ListenerStreamSlot const& slot, std::span<uint8_t const> const audio)
{
    // The accepted audio to the RX sink, which decides whether to consume it, at the width the input was opened with.
    if (audio_sink_ == nullptr || !slot.aaf.has_value()) {
        return;
    }
    if (auto const sources = channel_sources(slot.spec.index)) {
        auto const silence = std::span{SILENT_PCM}.first(avtp::aaf_bytes_per_sample(slot.aaf->format));
        offer_routed_to_sink(slot, StreamAudioFormat::aaf_int32, audio, slot.aaf->channel_count, silence, *sources);
        return;
    }
    offer_aaf_to_sink_as_it_is(slot, audio);
}

void ListenerStreams::offer_aaf_to_sink_as_it_is(ListenerStreamSlot const& slot, std::span<uint8_t const> const audio)
{
    uint16_t const width = slot.spec.format.channels;
    if (slot.aaf->channel_count == width) {
        audio_sink_->on_listener_audio(slot.spec.index, StreamAudioFormat::aaf_int32, audio);
        return;
    }
    std::array<uint8_t, SINK_SCRATCH_OCTETS> widened{};
    size_t const octets =
        avtp::aaf_frames_to_width(audio, avtp::aaf_bytes_per_sample(slot.aaf->format), slot.aaf->channel_count, width, widened);
    if (octets != 0) {
        audio_sink_->on_listener_audio(slot.spec.index, StreamAudioFormat::aaf_int32, std::span{widened}.first(octets));
    }
}

void ListenerStreams::begin_slot(ListenerStreamSlot& slot, StreamSpec const& spec)
{
    slot.spec = spec;
    slot.counters.margin_histogram.configure(margin_histogram_config_);
    slot.kind.store(spec.format.kind, std::memory_order_relaxed);
    bind_pending_consume(slot);
    link_pair(slot);
    notify_input_changed(slot);  // open: the hook learns the input and the format in force
}

void ListenerStreams::set_presentation_offset_ns(uint64_t const presentation_offset_ns)
{
    margin_histogram_config_ = StreamInputCounters::margin_histogram_config_for(presentation_offset_ns);
    for (auto& slot : slots_) {
        slot.counters.margin_histogram.configure(margin_histogram_config_);
    }
}

void ListenerStreams::print_timing() const
{
    // STATUSBAR_STREAM_MARGIN=counts keeps no statistics to print: the late and early counts reach a
    // controller as the input's counters, and the board links no printing.
    if constexpr (!KEEP_MARGIN_STATS) {
        return;
    }
    std::string report;
    for (auto const& slot : slots_) {
        format_stream_input_timing_to(report, slot.spec.index, slot.counters);
    }
    std::print("{}", report);
}

auto ListenerStreams::write_margin_histogram_csvs(std::string const& path) const -> size_t
{
    if constexpr (!KEEP_MARGIN_STATS) {
        return 0;  // no histogram is kept, and the board links no files
    }
    std::filesystem::path const p{path};
    size_t written = 0;
    for (auto const& slot : slots_) {
        if (slot.counters.margin.count() == 0) {
            continue;
        }
        auto const file = p.parent_path() / std::format("{}-in{}{}", p.stem().string(), slot.spec.index, p.extension().string());
        written += write_histogram_csv(file.string(), slot.counters.margin_histogram.snapshot()) ? 1U : 0U;
    }
    return written;
}

auto ListenerStreams::reformat_stream(StreamSpec const& spec) -> Status
{
    auto* const slot = slot_for(spec.index);
    if (slot == nullptr) {
        return failure(std::errc::no_such_device);
    }
    if (!kind_change_allowed(slot->kind.load(std::memory_order_relaxed), spec.format.kind)) {
        return failure(std::errc::invalid_argument);
    }
    if (spec.format.kind == StreamKind::crf) {
        // One CRF format a stream: nothing to re-shape.
        return spec.format_word == slot->spec.format_word ? Status{} : Status{failure(std::errc::not_supported)};
    }
    return reshape(*slot, spec);
}

auto ListenerStreams::reshape(ListenerStreamSlot& slot, StreamSpec const& spec) -> Status
{
    // A trial first, so that a refused format leaves the slot as it was.
    ListenerStreamSlot trial{};
    if (auto status = shape(trial, spec); !status) {
        return status;
    }
    uint64_t const before = stream_format(slot.spec.index);
    {
        std::scoped_lock const lock{slot.guard};
        adopt_shape(slot, trial, spec);
    }
    if (stream_format(slot.spec.index) != before) {
        notify_input_changed(slot);
    }
    return success();
}

void ListenerStreams::adopt_shape(ListenerStreamSlot& slot, ListenerStreamSlot const& trial, StreamSpec const& spec) noexcept
{
    slot.am824 = trial.am824;
    slot.aaf = trial.aaf;
    slot.kind.store(spec.format.kind, std::memory_order_relaxed);
    // The index stays (slot_for reads it unlocked); the format is the new one.
    slot.spec.format_word = spec.format_word;
    slot.spec.format = spec.format;
}

void ListenerStreams::set_consume(uint16_t const stream_index, StreamConsumeFn fn)
{
    if (auto* slot = slot_for(stream_index); slot != nullptr) {
        std::scoped_lock const lock{slot->guard};  // the RX thread skips the frame meanwhile
        slot->consume = std::move(fn);
        return;
    }
    defer_consume(stream_index, std::move(fn));
}

void ListenerStreams::defer_consume(uint16_t const stream_index, StreamConsumeFn fn)
{
    // No slot (yet): keep it pending. open_stream() binds it when the model
    // declares the index; otherwise it stays here, inert (menu/selection).
    for (auto& pending : pending_consume_) {
        if (pending.stream_index == stream_index) {
            pending.fn = std::move(fn);
            return;
        }
    }
    if (pending_consume_.size() < MAX_ENTITY_STREAMS) {
        pending_consume_.push_back(PendingConsume{.stream_index = stream_index, .fn = std::move(fn)});
    }
}

auto ListenerStreams::set_timestamp_hold(uint16_t const stream_index, StreamHoldFn fn) -> bool
{
    auto* const slot = slot_for(stream_index);
    if (slot != nullptr) {
        slot->on_timestamp_hold = std::move(fn);
    }
    return slot != nullptr;
}

auto ListenerStreams::follow_crf_through_uncertainty(uint16_t const stream_index, bool const follow) noexcept -> bool
{
    auto* const slot = slot_for(stream_index);
    if (slot != nullptr) {
        slot->crf_uncertainty_followed.store(follow, std::memory_order_relaxed);
    }
    return slot != nullptr;
}

auto ListenerStreams::crf_uncertainty_followed(uint16_t const stream_index) const noexcept -> bool
{
    auto const* const slot = slot_for(stream_index);
    return slot != nullptr && slot->crf_uncertainty_followed.load(std::memory_order_relaxed);
}

namespace {

/// Whether @p at is within PAIR_LEG_SILENT of @p now, either way: one further ahead is from before a backward step.
[[nodiscard]] auto is_recent(std::optional<avtp::Nanoseconds> const at, avtp::Nanoseconds const now) noexcept -> bool
{
    return at.has_value() && std::chrono::abs(now - *at) <= ListenerStreams::PAIR_LEG_SILENT;
}

}  // namespace

auto ListenerStreams::timestamps_trusted(ListenerStreamSlot& slot, bool const tu, avtp::Nanoseconds const now) noexcept -> bool
{
    // Further ahead than it is ever set, it is from before a backward step: the free-wheel time starts again.
    bool const stepped = slot.uncertain_until.has_value() && (*slot.uncertain_until > (now + FREEWHEEL_AFTER_TU));
    if (tu || stepped) {
        slot.uncertain_until = now + FREEWHEEL_AFTER_TU;
    }
    bool const trusted = (!slot.uncertain_until.has_value()) || (now >= *slot.uncertain_until);
    slot.received_at = now;
    if (trusted) {
        slot.trusted_at = now;
    }
    return trusted;
}

auto ListenerStreams::primary_receiving(ListenerStreamSlot const& slot, avtp::Nanoseconds const timeline_now) noexcept -> bool
{
    auto const now = timeline_now + time_offset_of(slot);
    return slot.pair_primary == &slot && is_recent(slot.received_at, now);
}

auto ListenerStreams::leg_feeding(ListenerStreamSlot const& slot, avtp::Nanoseconds const timeline_now) noexcept -> bool
{
    auto const now = timeline_now + time_offset_of(slot);
    bool const uncertain = slot.uncertain_until.has_value() && (now < *slot.uncertain_until);
    return (!uncertain) && is_recent(slot.trusted_at, now);
}

namespace {

/// Whether @p slot's consumer follows its uncertain CRF timestamps (follow_crf_through_uncertainty).
[[nodiscard]] auto follows_uncertain(ListenerStreamSlot const& slot) noexcept -> bool
{
    return slot.crf_uncertainty_followed.load(std::memory_order_relaxed);
}

}  // namespace

void ListenerStreams::hold_recovery(ListenerStreamSlot& slot, avtp::Nanoseconds const now)
{
    auto* const primary = slot.pair_primary;
    if (primary != &slot && slot.on_timestamp_hold && !follows_uncertain(slot)) {
        slot.on_timestamp_hold();  // an input in no pair, or a secondary's own consumer
    }
    // The pair's recovery goes on from its other input while that one feeds it; with neither feeding, it holds.
    bool const pair_starved = (slot.pair_peer == nullptr) || (!leg_feeding(*slot.pair_peer, now - time_offset_of(slot)));
    if (primary != nullptr && pair_starved && primary->on_timestamp_hold && !follows_uncertain(*primary)) {
        primary->on_timestamp_hold();
    }
}

auto ListenerStreams::leg_delivering(ListenerStreamSlot const& slot, avtp::Nanoseconds const timeline_now) noexcept -> bool
{
    auto const now = timeline_now + time_offset_of(slot);
    bool const followed = slot.pair_primary != nullptr && follows_uncertain(*slot.pair_primary);
    return leg_feeding(slot, timeline_now) || (followed && is_recent(slot.received_at, now));
}

auto ListenerStreams::peer_first(ListenerStreamSlot const& slot, avtp::Nanoseconds const now) noexcept -> bool
{
    // A held leg (set_interface_usable) is never first over a usable one, which is first over it while it delivers to
    // the pair at all; with both held, a last-resort primary is first, so two timelines are never interleaved.
    auto const* const peer = slot.pair_peer;
    if (peer == nullptr) {
        return false;
    }
    auto const timeline_now = now - time_offset_of(slot);
    bool const held = !leg_usable(slot);
    bool const may_lead = leg_usable(*peer) || (held && peer == slot.pair_primary && leg_last_resort(*peer));
    return may_lead &&
        (leg_feeding(*peer, timeline_now) || primary_receiving(*peer, timeline_now) ||
         (held && leg_delivering(*peer, timeline_now)));
}

auto ListenerStreams::crf_consumers(ListenerStreamSlot const& slot, bool const trusted, avtp::Nanoseconds const now) noexcept
    -> CrfConsumers
{
    if (trusted) {
        return {.own = true, .pair = true};
    }
    // An uncertain leg never feeds the pair over a leg that is feeding it; with both uncertain, the primary's feeds it.
    auto const* const primary = slot.pair_primary;
    return {.own = follows_uncertain(slot), .pair = primary != nullptr && follows_uncertain(*primary) && !peer_first(slot, now)};
}

void ListenerStreams::set_crf(uint16_t const stream_index, StreamCrfFn fn)
{
    if (auto* slot = slot_for(stream_index); slot != nullptr) {
        std::scoped_lock const lock{slot->guard};
        slot->on_crf = std::move(fn);
        if (slot->crf) {
            slot->on_clock = {};
        }
        return;
    }
    defer_crf(stream_index, std::move(fn));
}

auto ListenerStreams::set_media_timestamps(uint16_t const stream_index, StreamMediaTimestampFn fn) -> bool
{
    if (auto* slot = slot_for(stream_index); slot != nullptr) {
        if (!slot->am824) {
            return false;
        }
        slot->on_media_timestamp = std::move(fn);
        slot->on_clock = {};
        return true;
    }
    return defer_media_timestamps(stream_index, std::move(fn));
}

template <typename Fn>
auto ListenerStreams::keep_clock(uint16_t const stream_index, Fn fn) -> bool
{
    auto const at = std::ranges::find(pending_clock_, stream_index, &PendingClock::stream_index);
    if (at != pending_clock_.end()) {
        at->fn = std::move(fn);
        return true;
    }
    return pending_clock_.try_push_back(PendingClock{.stream_index = stream_index, .fn = std::move(fn)}) != nullptr;
}

auto ListenerStreams::defer_clock(uint16_t const stream_index, StreamClockFn fn) -> bool
{
    bool const kept = keep_clock(stream_index, std::move(fn));
    auto const crf = std::ranges::find(pending_crf_, stream_index, &PendingCrf::stream_index);
    if (kept && (crf != pending_crf_.end())) {
        crf->fn = {};  // this one is in its place
    }
    return kept;
}

auto ListenerStreams::defer_media_timestamps(uint16_t const stream_index, StreamMediaTimestampFn fn) -> bool
{
    return keep_clock(stream_index, std::move(fn));
}

void ListenerStreams::defer_crf(uint16_t const stream_index, StreamCrfFn fn)
{
    auto const clock = std::ranges::find(pending_clock_, stream_index, &PendingClock::stream_index);
    if ((clock != pending_clock_.end()) && std::holds_alternative<StreamClockFn>(clock->fn)) {
        clock->fn = {};  // this one is in its place
    }
    auto const at = std::ranges::find(pending_crf_, stream_index, &PendingCrf::stream_index);
    if (at != pending_crf_.end()) {
        at->fn = std::move(fn);
        return;
    }
    (void)pending_crf_.try_push_back(PendingCrf{.stream_index = stream_index, .fn = std::move(fn)});  // full: as if not set
}

namespace {

/// @p fn the consumer of @p slot's clock timestamps, in place of one of any form.
void be_only_clock_consumer(ListenerStreamSlot& slot, StreamClockFn fn)
{
    slot.on_crf = {};
    slot.on_media_timestamp = {};
    slot.on_clock = std::move(fn);
}

}  // namespace

auto ListenerStreams::set_clock_timestamps(uint16_t const stream_index, StreamClockFn fn) -> Status
{
    auto* const slot = slot_for(stream_index);
    if (slot == nullptr) {
        return defer_clock(stream_index, std::move(fn)) ? success() : failure(std::errc::no_buffer_space);
    }
    if ((!slot->crf) && (!slot->am824)) {
        return failure(std::errc::not_supported);
    }
    be_only_clock_consumer(*slot, std::move(fn));
    return success();
}

void ListenerStreams::keep_clock_consumers()
{
    for (auto& slot : slots_) {
        if (slot.on_clock) {
            (void)defer_clock(slot.spec.index, std::move(slot.on_clock));  // no room: as if not set
        }
    }
}

void ListenerStreams::bind_pending_clock(ListenerStreamSlot& slot)
{
    auto const at = std::ranges::find(pending_clock_, slot.spec.index, &PendingClock::stream_index);
    if (at == pending_clock_.end()) {
        return;
    }
    // One for an input of another kind stays kept.
    if (auto* const media = std::get_if<StreamMediaTimestampFn>(&at->fn); (media != nullptr) && slot.am824) {
        slot.on_media_timestamp = std::move(*media);
        at->fn = {};
    } else if (auto* const clock = std::get_if<StreamClockFn>(&at->fn); (clock != nullptr) && (slot.am824 || slot.crf)) {
        slot.on_clock = std::move(*clock);
        at->fn = {};
    }
}

void ListenerStreams::bind_pending_consume(ListenerStreamSlot& slot)
{
    bind_pending_clock(slot);
    for (auto& pending : pending_consume_) {
        if ((pending.stream_index == slot.spec.index) && pending.fn) {
            slot.consume = std::move(pending.fn);
            pending.fn = {};  // consumed; entry stays (never erased, slots are stable)
            break;
        }
    }
    for (auto& pending : pending_crf_) {
        if ((pending.stream_index == slot.spec.index) && pending.fn) {
            slot.on_crf = std::move(pending.fn);
            pending.fn = {};
            break;
        }
    }
}

auto ListenerStreams::slot_for(uint16_t const stream_index) noexcept -> ListenerStreamSlot*
{
    for (auto& slot : slots_) {
        if (slot.spec.index == stream_index) {
            return &slot;
        }
    }
    return nullptr;
}

auto ListenerStreams::slot_for(uint16_t const stream_index) const noexcept -> ListenerStreamSlot const*
{
    for (auto const& slot : slots_) {
        if (slot.spec.index == stream_index) {
            return &slot;
        }
    }
    return nullptr;
}

auto ListenerStreams::slot_of(StreamKind const kind) noexcept -> ListenerStreamSlot*
{
    for (auto& slot : slots_) {
        if (slot.kind.load(std::memory_order_relaxed) == kind) {
            return &slot;
        }
    }
    return nullptr;
}

auto ListenerStreams::slot_of(StreamKind const kind) const noexcept -> ListenerStreamSlot const*
{
    for (auto const& slot : slots_) {
        if (slot.kind.load(std::memory_order_relaxed) == kind) {
            return &slot;
        }
    }
    return nullptr;
}

auto ListenerStreams::attach_rx(
    StreamPort& port,
    std::span<ieee::Eui48 const> const static_groups,
    net::MessageReactor& reactor,
    bool const keep_handler,
    uint16_t const avb_interface) -> StatusValue<std::unique_ptr<net::Pollable>>
{
    if ((!port.valid()) || (avb_interface >= ports_.size())) {
        return failure(std::errc::io_error);
    }
    ports_.at(avb_interface) = &port;
    auto rx = make_rx_handler(port, static_groups, avb_interface);
    if (keep_handler || port.single_threaded()) {  // a single-threaded port's RX is its host's to drain
        return success(std::unique_ptr<net::Pollable>{std::move(rx)});
    }
    reactor.add(std::move(rx));
    return success(std::unique_ptr<net::Pollable>{});
}

auto ListenerStreams::make_rx_handler(
    StreamPort& port, std::span<ieee::Eui48 const> const static_groups, uint16_t const avb_interface)
    -> std::unique_ptr<StreamRxHandler>
{
    // The reactor owns a tick on neither clock: its adapter reads the RX clock
    // once per pass and stamps with the last media wake's gPTP time.
    auto rx = std::make_unique<StreamRxHandler>(port, static_groups, [this, avb_interface] {
        (void)drain_port(avb_interface, realtime::GptpClock0::from_ns(current_gptp_ns()), net::rx_clock_now());
    });
    if (Status const& joined = rx->join_status(); (!joined.has_value()) && logger_) {
        logger_->warning(
            "stream rx: {} of the {} stream groups joined at the start could not be joined on AVB interface {} ({}): "
            "frames sent to them will not arrive",
            rx->groups_not_joined(),
            static_groups.size(),
            avb_interface,
            logging::embed<40>(joined.error().message()));
    }
    return rx;
}

void ListenerStreams::close_rx() noexcept
{
    for (auto& slot : slots_) {
        slot.rx_stream_id.publish(0);  // released: the hook and input_state() agree on it
        notify_input_changed(slot);
        if (slot.consume) {
            defer_consume(slot.spec.index, std::move(slot.consume));
        }
        if (slot.on_crf) {
            defer_crf(slot.spec.index, std::move(slot.on_crf));
        }
        if (slot.on_media_timestamp) {
            (void)defer_media_timestamps(slot.spec.index, std::move(slot.on_media_timestamp));
        }
    }
    keep_clock_consumers();
    slots_.clear();
    ports_.fill(nullptr);
}

void ListenerStreams::release_connections(sm::TimePoint const now)
{
    for (auto& slot : slots_) {
        publish_rx_stream(slot, 0);  // no frame is this input's any more
        release_connection(slot.connection, now);
    }
}

auto ListenerStreams::take_rx_frame(StreamPort& port, net::RxTimePoint const rx_now) -> std::optional<size_t>
{
    StreamPort::Guard const guard{port};
    auto rx = port.port().rx_start(rx_now);
    if ((!rx) || (!rx->has_value())) {
        return std::nullopt;
    }
    size_t const length = copy_avtpdu((*rx)->buffer);
    // The handle is the one rx_start() gave under this guard, and a handle that is
    // not the port's own is all a release refuses.
    (void)port.port().rx_release((*rx)->handle);
    return length;
}

auto ListenerStreams::avtpdu_of(std::span<uint8_t const> const frame) const noexcept -> std::span<uint8_t const>
{
    // Where the AVTPDU starts depends on whether the frame arrived tagged;
    // a frame that is not AVTP at all is dropped here.
    auto const offset = net::avtp_payload_offset(frame);
    if ((!offset) || (*offset >= frame.size())) {
        return {};
    }
    return frame.subspan(*offset, std::min(frame.size() - *offset, rx_buf_.size()));
}

auto ListenerStreams::copy_avtpdu(std::span<uint8_t const> const frame) -> size_t
{
    auto const avtpdu = avtpdu_of(frame);
    span_copy(std::span<uint8_t>{rx_buf_}.first(avtpdu.size()), avtpdu);
    return avtpdu.size();
}

auto ListenerStreams::drain_rx(realtime::GptpClock0::time_point const gptp_now, net::RxTimePoint const rx_now) -> size_t
{
    size_t drained = 0;
    for (uint16_t i = 0; i < ports_.size(); ++i) {
        drained += drain_port(i, gptp_now, rx_now);
    }
    return drained;
}

auto ListenerStreams::drain_port(
    uint16_t const avb_interface, realtime::GptpClock0::time_point const gptp_now, net::RxTimePoint const rx_now) -> size_t
{
    auto* const port = port_of(avb_interface);
    if (port == nullptr) {
        return 0;
    }
    // Drain every queued frame in one pass (the arrival rate is 8000/s = 125 us apart;
    // a 50 us RX-timer tick or a reactor wake sees 0-3 frames). All frames in this pass
    // share gptp_now -- the caller's gPTP "now" -- and rx_now, the RX clock as the
    // caller holds it, told to the port for each frame: no clock read in the pass.
    //
    // One pass is one port cycle. The XDP backend hands out at most its
    // per-cycle budget of frames between begin_cycle() and end_cycle(), and
    // without the begin the budget is never reset: the first 32 frames
    // arrive and nothing after them.
    begin_port_cycle(*port);
    // gptp_now is interface 0's gPTP time: less interface 0's offset it is the stream timeline's, which
    // is what each frame is told (on_stream_rx_frame).
    size_t const drained = drain_frames(*port, realtime::GptpClock0::to_ns(gptp_now) - interface_time_offset(0), rx_now);
    end_port_cycle(*port);
    return drained;
}

auto ListenerStreams::port_of(uint16_t const avb_interface) const noexcept -> StreamPort*
{
    return avb_interface < ports_.size() ? ports_.at(avb_interface) : nullptr;
}

auto ListenerStreams::drain_frames(StreamPort& port, int64_t const gptp_now_ns, net::RxTimePoint const rx_now) -> size_t
{
    size_t drained = 0;
    while (drained < MAX_DRAIN_PER_CALL && receive_one(port, gptp_now_ns, rx_now)) {
        ++drained;
    }
    return drained;
}

auto ListenerStreams::receive_one(StreamPort& port, int64_t const gptp_now_ns, net::RxTimePoint const rx_now) -> bool
{
    if (!port.serialized()) {
        return receive_in_place(port, gptp_now_ns, rx_now);
    }
    auto const length = take_rx_frame(port, rx_now);
    if (length && *length != 0) {  // a frame that is not AVTP goes, and the drain goes on
        on_stream_rx_frame({rx_buf_.data(), *length}, gptp_now_ns);
    }
    return length.has_value();
}

auto ListenerStreams::receive_in_place(StreamPort& port, int64_t const gptp_now_ns, net::RxTimePoint const rx_now) -> bool
{
    auto rx = port.port().rx_start(rx_now);
    if (!rx || !rx->has_value()) {
        return false;
    }
    if (auto const avtpdu = avtpdu_of((*rx)->buffer); !avtpdu.empty()) {
        on_stream_rx_frame(avtpdu, gptp_now_ns);
    }
    // The handle is the one rx_start() gave above, and a handle that is not the port's own is
    // all a release refuses.
    (void)port.port().rx_release((*rx)->handle);
    return true;
}

void ListenerStreams::begin_port_cycle(StreamPort& port)
{
    StreamPort::Guard const guard{port};
    port.port().begin_cycle();
}

void ListenerStreams::end_port_cycle(StreamPort& port)
{
    // The ring backends refill their receive ring here (and apply a counter reset asked for), rawnet has
    // nothing to do. A refill the port refuses is counted and nothing more: this may be the real-time RX thread.
    StreamPort::Guard const guard{port};
    count_refusal(port.end_cycle(), cycle_ends_refused_);
}

auto ListenerStreams::offer_to_inputs_that_take(
    StreamKind const kind, std::span<uint8_t const> const frame, int64_t const gptp_now_ns) -> ListenerStreamSlot*
{
    // An input has the frame when the frame's stream_id is the stream connected to it (the promiscuous
    // socket also sees our own TX and any other stream on the segment). A controller may give one stream
    // to several inputs, so the walk does not end at the first. Each slot is tested as it is in hand:
    // a frame for no slot - our own transmit, another stream on the segment - pays one walk and no more.
    ListenerStreamSlot* first_that_does_not = nullptr;
    bool taken = false;
    for (auto& s : slots_) {
        if (!rx_slot_matches(s, frame)) {
            continue;
        }
        if (s.kind.load(std::memory_order_relaxed) == kind) {
            offer_frame(s, kind, frame, gptp_now_ns);
            taken = true;
        } else if (first_that_does_not == nullptr) {
            first_that_does_not = &s;
        }
    }
    return taken ? nullptr : first_that_does_not;
}

void ListenerStreams::offer_to_inputs_from(
    ListenerStreamSlot& first, StreamKind const kind, std::span<uint8_t const> const frame, int64_t const gptp_now_ns)
{
    for (auto& s : std::span{&first, slots_.data() + slots_.size()}) {
        if (rx_slot_matches(s, frame)) {
            offer_frame(s, kind, frame, gptp_now_ns);
        }
    }
}

void ListenerStreams::on_stream_rx_frame(std::span<uint8_t const> frame, int64_t gptp_now_ns)
{
    if (frame.empty() || !is_of_a_stream(frame[0])) {
        return;
    }
    // Each input that has the stream and takes the subtype takes the frame. With none, each input that has
    // the stream is handed it, and refuses it (receive_into): it is an AVTPDU of that input's stream, and
    // not of its format. IEEE 1722.1-2021 Table 7-157 counts UNSUPPORTED_FORMAT for a stream data AVTPDU
    // "that contains an unsupported media type", and each STREAM_INPUT keeps its own counters, so each
    // counts it: an AAF AVTPDU on a CRF input's stream, and a video one on any input's here.
    auto const kind = subtype_kind(frame);
    if (ListenerStreamSlot* const first = offer_to_inputs_that_take(kind, frame, gptp_now_ns); first != nullptr) {
        offer_to_inputs_from(*first, kind, frame, gptp_now_ns);
    }
}

void ListenerStreams::offer_frame(
    ListenerStreamSlot& slot, StreamKind const kind, std::span<uint8_t const> const frame, int64_t const gptp_now_ns)
{
    if (stream_stopped(slot.spec.index)) {
        tally_discarded_stream_input_packet(slot.counters);  // Milan v1.3 Section 5.3.8.7
        return;
    }
    // The frame's timestamps are on its own AVB interface's gPTP time, and so is everything they are read
    // against: the "now" a 32-bit avtp_timestamp is widened around, the LATE and EARLY bounds, and the
    // receive time its own consumers are handed. Two networks' grandmasters stand any distance apart.
    slot.received = avtp::Nanoseconds{gptp_now_ns};
    slot.sequence = avtp::avtp_get_sequence_num(frame).value_or(0);
    receive_into(slot, kind, frame, gptp_now_ns + time_offset_of(slot).count());
}

auto ListenerStreams::time_offset_of(ListenerStreamSlot const& slot) noexcept -> avtp::Nanoseconds
{
    return avtp::Nanoseconds{slot.time_offset_ns != nullptr ? slot.time_offset_ns->load(std::memory_order_acquire) : 0};
}

void ListenerStreams::receive_into(
    ListenerStreamSlot& slot, StreamKind const kind, std::span<uint8_t const> frame, int64_t const gptp_now_ns)
{
    std::unique_lock const entry{slot.guard, std::try_to_lock};
    if (!entry.owns_lock()) {
        return;  // being re-shaped (reformat_stream)
    }
    follow_stream_format(slot);
    if (slot.kind.load(std::memory_order_relaxed) != kind) {
        slot.rx_bad.add(1);
        tally_rejected_pdu(slot, frame, gptp_now_ns);  // another subtype on its stream_id
        return;
    }
    if (slot.am824) {
        receive_am824(slot, *slot.am824, frame, gptp_now_ns);
    } else if (slot.aaf) {
        receive_aaf(slot, *slot.aaf, frame, gptp_now_ns);
    } else if (slot.crf) {
        receive_crf(slot, frame, gptp_now_ns);
    }
}

auto ListenerStreams::subtype_kind(std::span<uint8_t const> const frame) noexcept -> StreamKind
{
    if (frame.empty()) {
        return StreamKind::other;
    }
    return frame[0] == avtp::AvtpSubtype::iec_61883_iidc ? StreamKind::am824
        : frame[0] == avtp::AvtpSubtype::aaf             ? StreamKind::aaf
        : frame[0] == avtp::AvtpSubtype::crf             ? StreamKind::crf
                                                         : StreamKind::other;
}

auto ListenerStreams::rx_slot_matches(ListenerStreamSlot const& slot, std::span<uint8_t const> const frame) const -> bool
{
    // The frame carries the slot's connected stream_id, whatever its subtype (the socket also sees our
    // own TX and other streams); several inputs may be connected to one stream.
    return slot_receives(slot, frame);
}

void ListenerStreams::receive_am824(
    ListenerStreamSlot& slot, avtp::Am824StreamInputContext& ctx, std::span<uint8_t const> const frame, int64_t const gptp_now_ns)
{  // NOLINT(statusbar-block-statements) one PDU checked, delivered and counted
    avtp::Am824Pdu pdu{};
    bool const whole = frame.size() >= avtp::Am824Pdu::HEADER_LENGTH;
    if (whole) {
        span_load(pdu, frame.first(avtp::Am824Pdu::HEADER_LENGTH));
    }
    if (!whole || !pdu.is_valid()) {
        slot.rx_bad.add(1);
        tally_rejected_pdu(slot, frame, gptp_now_ns);
        return;
    }
    if (!am824_header_matches_format(slot.spec.format, pdu)) {
        slot.rx_bad.add(1);
        tally_rejected_pdu(slot, frame, gptp_now_ns);  // discarded, UNSUPPORTED_FORMAT, as for AAF
        return;
    }
    auto const& header = pdu.stream_header;
    // The declared audio length, not the Ethernet padding past it.
    std::span<uint8_t const> const audio = avtp::am824_get_audio_payload(pdu, frame);
    uint64_t const samples = take_am824_audio(slot, ctx, pdu, audio, gptp_now_ns);
    // 61883-6 SYT cadence: tv=0 between SYT packets is normal (ts_sparse).
    update_stream_input_counters(
        slot,
        pdu.sequence_num(),
        pdu.avtp_timestamp(),
        header.tv(),
        header.tu(),
        header.mr(),
        /*format_ok=*/true,
        samples,
        /*ts_sparse=*/true,
        gptp_now_ns);
}

auto ListenerStreams::deliver_am824(
    ListenerStreamSlot& slot,
    avtp::Am824StreamInputContext& ctx,
    avtp::Am824Pdu const& pdu,
    std::span<uint8_t const> const audio,
    int64_t const gptp_now_ns) -> uint64_t
{
    uint64_t samples = 0;
    if (timed_sink_ != nullptr && !slot.consume) {
        // Raw-only: the timed sink receives the quadlets as they are; no float decode.
        auto const packet = am824_rx_packet(slot.spec.index, ctx, pdu, audio, static_cast<uint64_t>(gptp_now_ns));
        samples = packet.frames;
        if (packet.frames != 0) {
            timed_sink_->on_listener_packet(packet);
        }
    } else {
        samples = decode_am824(slot, ctx, pdu, audio, gptp_now_ns);
    }
    count_received(slot, samples);
    offer_am824_to_sink(slot, audio);
    return samples;
}

auto ListenerStreams::take_am824_audio(
    ListenerStreamSlot& slot,
    avtp::Am824StreamInputContext& ctx,
    avtp::Am824Pdu const& pdu,
    std::span<uint8_t const> const audio,
    int64_t const gptp_now_ns) -> uint64_t
{
    uint32_t const anchors_before = ctx.timestamp_updates;
    uint64_t const samples = deliver_am824(slot, ctx, pdu, audio, gptp_now_ns);
    deliver_media_timestamp(slot, pdu, gptp_now_ns, anchors_before);
    return samples;
}

auto ListenerStreams::decode_am824(
    ListenerStreamSlot& slot,
    avtp::Am824StreamInputContext& ctx,
    avtp::Am824Pdu const& pdu,
    std::span<uint8_t const> const audio,
    int64_t const gptp_now_ns) -> uint64_t
{
    uint64_t samples = 0;
    uint64_t pts_first = 0;
    if (auto const sources = channel_sources(slot.spec.index)) {
        samples = decode_routed_am824(slot, ctx, pdu, audio, gptp_now_ns, *sources, pts_first);
    } else {
        avtp::am824_deserialize_mbla(
            ctx,
            pdu,
            audio,
            static_cast<uint64_t>(gptp_now_ns),
            [&samples, &pts_first, &slot](uint8_t ch, std::span<float> s, uint64_t pts, uint64_t period) {
                samples = s.size();
                pts_first = pts;
                offer_audio(slot, ch, s, pts, period);
            });
    }
    if (timed_sink_ != nullptr && samples != 0) {
        timed_sink_->on_listener_packet(
            am824_timed_packet(slot.spec.index, ctx, pdu, audio, static_cast<uint32_t>(samples), pts_first));
    }
    return samples;
}

void ListenerStreams::receive_aaf(
    ListenerStreamSlot& slot, avtp::AafStreamInputContext& ctx, std::span<uint8_t const> const frame, int64_t const gptp_now_ns)
{
    auto const pdu = avtp::aaf_parse_header(frame);
    if (!pdu) {
        slot.rx_bad.add(1);
        tally_rejected_pdu(slot, frame, gptp_now_ns);
        return;
    }
    // Milan v1.2 Section 4.4.2.2: a mismatched format is discarded, counted in UNSUPPORTED_FORMAT.
    if (!aaf_header_matches_format(received_format(slot), *pdu)) {
        slot.rx_bad.add(1);
        tally_rejected_pdu(slot, frame, gptp_now_ns);
        return;
    }
    uint64_t const samples = deliver_aaf(slot, ctx, *pdu, avtp::aaf_get_audio_payload(*pdu, frame), gptp_now_ns);
    // AAF timestamps every packet: tv=0 is a real fault (not ts_sparse).
    update_stream_input_counters(
        slot,
        pdu->get_sequence_num(),
        pdu->get_avtp_timestamp(),
        pdu->tv(),
        pdu->tu(),
        pdu->mr(),
        /*format_ok=*/true,
        samples,
        /*ts_sparse=*/false,
        gptp_now_ns);
}

auto ListenerStreams::deliver_aaf(
    ListenerStreamSlot& slot,
    avtp::AafStreamInputContext& ctx,
    avtp::AafPdu const& pdu,
    std::span<uint8_t const> const audio,
    int64_t const gptp_now_ns) -> uint64_t
{
    uint64_t samples = 0;
    if (timed_sink_ != nullptr && !slot.consume) {
        // Raw-only: the timed sink receives the payload as is, so skip the
        // float decode and read the timing from the header alone.
        auto const packet = aaf_rx_packet(slot.spec.index, ctx, pdu, audio, static_cast<uint64_t>(gptp_now_ns));
        samples = packet.frames;
        if (packet.frames != 0) {
            timed_sink_->on_listener_packet(packet);
        }
    } else {
        samples = decode_aaf(slot, ctx, pdu, audio, gptp_now_ns);
    }
    count_received(slot, samples);
    offer_aaf_to_sink(slot, audio);
    return samples;
}

auto ListenerStreams::decode_aaf(
    ListenerStreamSlot& slot,
    avtp::AafStreamInputContext& ctx,
    avtp::AafPdu const& pdu,
    std::span<uint8_t const> const audio,
    int64_t const gptp_now_ns) -> uint64_t
{
    AafDelivery delivery{};
    if (auto const sources = channel_sources(slot.spec.index)) {
        delivery.samples = decode_routed_aaf(slot, ctx, pdu, audio, gptp_now_ns, *sources, delivery.pts);
    } else {
        decode_aaf_as_it_is(slot, ctx, pdu, audio, gptp_now_ns, delivery);
    }
    if (timed_sink_ != nullptr && delivery.samples != 0) {
        timed_sink_->on_listener_packet(
            aaf_timed_packet(slot.spec.index, ctx, pdu, audio, static_cast<uint16_t>(delivery.samples), delivery.pts));
    }
    return delivery.samples;
}

auto ListenerStreams::decode_routed_am824(
    ListenerStreamSlot& slot,
    avtp::Am824StreamInputContext& ctx,
    avtp::Am824Pdu const& pdu,
    std::span<uint8_t const> const audio,
    int64_t const gptp_now_ns,
    InputChannelSources const& sources,
    uint64_t& pts_first) -> uint64_t
{
    RoutedLanes lanes{.slot = slot, .sources = sources, .carried = ctx.config.channel_count};
    avtp::am824_deserialize_mbla(
        ctx,
        pdu,
        audio,
        static_cast<uint64_t>(gptp_now_ns),
        [&lanes](uint8_t ch, std::span<float> s, uint64_t pts, uint64_t period) { lanes.accept(ch, s, pts, period); });
    pts_first = lanes.pts;
    return lanes.samples;
}

auto ListenerStreams::decode_routed_aaf(
    ListenerStreamSlot& slot,
    avtp::AafStreamInputContext& ctx,
    avtp::AafPdu const& pdu,
    std::span<uint8_t const> const audio,
    int64_t const gptp_now_ns,
    InputChannelSources const& sources,
    uint64_t& pts_first) -> uint64_t
{
    RoutedLanes lanes{.slot = slot, .sources = sources, .carried = ctx.channel_count};
    avtp::aaf_stream_deserialize(
        ctx,
        pdu,
        audio,
        static_cast<uint64_t>(gptp_now_ns),
        [&lanes](uint8_t ch, std::span<float> s, uint64_t pts, uint64_t period) { lanes.accept(ch, s, pts, period); });
    pts_first = lanes.pts;
    return lanes.samples;
}

void ListenerStreams::offer_routed_to_sink(
    ListenerStreamSlot const& slot,
    StreamAudioFormat const format,
    std::span<uint8_t const> const audio,
    uint16_t const carried,
    std::span<uint8_t const> const silence,
    InputChannelSources const& sources)
{
    std::array<uint8_t, SINK_SCRATCH_OCTETS> routed{};
    size_t const width = std::min<size_t>(slot.spec.format.channels, sources.size());
    size_t const octets = route_frames(audio, carried, std::span{sources}.first(width), silence, routed);
    if (octets != 0) {
        audio_sink_->on_listener_audio(slot.spec.index, format, std::span{routed}.first(octets));
    }
}

void ListenerStreams::offer_am824_to_sink(ListenerStreamSlot const& slot, std::span<uint8_t const> const audio)
{
    // The accepted audio to the RX sink, which decides whether to consume it.
    if (audio_sink_ == nullptr || audio.empty() || !slot.am824.has_value()) {
        return;
    }
    if (auto const sources = channel_sources(slot.spec.index)) {
        offer_routed_to_sink(slot, StreamAudioFormat::am824_mbla, audio, slot.am824->config.channel_count, SILENT_MBLA, *sources);
        return;
    }
    audio_sink_->on_listener_audio(slot.spec.index, StreamAudioFormat::am824_mbla, audio);
}

void ListenerStreams::count_received(ListenerStreamSlot& slot, uint64_t const samples)
{
    slot.rx_packets.add(1);
    slot.rx_samples.add(samples);
}

void ListenerStreams::receive_crf(ListenerStreamSlot& slot, std::span<uint8_t const> const frame, int64_t const gptp_now_ns)
{
    auto const pdu = accepted_crf_pdu(slot, frame, gptp_now_ns);
    if (!pdu) {
        return;
    }
    auto const window = crf_lead_window_.load();  // once an AVTPDU
    deliver_crf_timestamps(slot, *pdu, frame.subspan(avtp::CrfPdu::HEADER_LENGTH), gptp_now_ns, window);
    tally_crf_pdu(slot, *pdu, gptp_now_ns, window);
}

auto ListenerStreams::parse_crf_frame(ListenerStreamSlot& /*slot*/, std::span<uint8_t const> frame) -> std::optional<avtp::CrfPdu>
{
    if (frame.size() < avtp::CrfPdu::HEADER_LENGTH) {
        return std::nullopt;
    }
    avtp::CrfPdu pdu{};
    span_load(pdu, frame.first(avtp::CrfPdu::HEADER_LENGTH));
    return pdu.is_valid() ? std::optional{pdu} : std::nullopt;
}

auto ListenerStreams::accepted_crf_pdu(ListenerStreamSlot& slot, std::span<uint8_t const> frame, int64_t const gptp_now_ns)
    -> std::optional<avtp::CrfPdu>
{
    auto const pdu = parse_crf_frame(slot, frame);
    if (pdu && crf_pdu_is_of_format(slot.spec.format, *pdu, frame.size() - avtp::CrfPdu::HEADER_LENGTH)) {
        return pdu;
    }
    slot.rx_bad.add(1);
    tally_rejected_pdu(slot, frame, gptp_now_ns);
    return std::nullopt;
}

void ListenerStreams::deliver_crf_timestamps(
    ListenerStreamSlot& slot,
    avtp::CrfPdu const& pdu,
    std::span<uint8_t const> const timestamp_data,
    int64_t const gptp_now_ns,
    std::optional<CrfLeadWindow> const& window)
{
    if (!slot.crf) {
        return;  // no CRF input: the dispatcher sends none here, and a direct caller gets nothing
    }
    // Uncertain timestamps (tu, and the free-wheel time after) reach no consumer unless it follows them: recovery holds its rate.
    auto const now = avtp::Nanoseconds{gptp_now_ns};
    bool const trusted = timestamps_trusted(slot, pdu.tu(), now);
    if (!trusted) {
        hold_recovery(slot, now);
    }
    hand_on_crf_timestamps(slot, pdu, timestamp_data, gptp_now_ns, crf_consumers(slot, trusted, now), window);
}

namespace {

/// One CRF timestamp to @p slot's consumer, of either form.
void tell_crf(
    ListenerStreamSlot& slot, uint64_t const ts_ns, uint16_t const index, int64_t const rx_ns, bool const mr, uint32_t const source)
{
    if (slot.on_crf) {
        slot.on_crf(ts_ns, index, rx_ns, mr, source);
    }
    if (slot.on_clock) {
        slot.on_clock(StreamClockTimestamp{
            .event = realtime::GptpClock0::from_ns(static_cast<int64_t>(ts_ns)),
            .received = realtime::GptpClock0::from_ns(rx_ns),
            .index = index,
            .mr = mr,
            .source = source});
    }
}

}  // namespace

void ListenerStreams::hand_on_crf_timestamps(
    ListenerStreamSlot& slot,
    avtp::CrfPdu const& pdu,
    std::span<uint8_t const> const timestamp_data,
    int64_t const gptp_now_ns,
    CrfConsumers const consumers,
    std::optional<CrfLeadWindow> const& window)
{
    // A pair's primary hands its timestamps on as the pair's alone; any other input to its own consumer.
    auto const own = consumers.own && slot.pair_primary != &slot ? std::optional{crf_source_for(slot, pdu)} : std::nullopt;
    auto const pair =
        consumers.pair ? pair_crf_delivery(slot, pdu, timestamp_data, avtp::Nanoseconds{gptp_now_ns}) : PairCrfDelivery{};
    slot.crf->process_packet(
        pdu, timestamp_data, [&slot, own, &pair, &window, gptp_now_ns, mr = pdu.mr()](uint64_t const raw_ns, uint16_t index) {
            auto const ts_ns = consumed_crf_timestamp(window, raw_ns, gptp_now_ns);
            slot.crf_high_bits_differ.store(ts_ns != raw_ns, std::memory_order_relaxed);
            // Each (CRF timestamp, local receive time) pair feeds media-clock
            // recovery via the registered consumer, with the PDU's mr and source.
            if (own) {
                tell_crf(slot, ts_ns, index, gptp_now_ns, mr, *own);
            }
            if (pair.to != nullptr) {
                // The pair's consumer is on interface 0's timeline: the timestamp and the receive time both.
                tell_crf(
                    *pair.to,
                    ts_ns - static_cast<uint64_t>(pair.offset_ns),  // modulo 2^64: a later one in the AVTPDU may be any value
                    index,
                    gptp_now_ns - pair.offset_ns,
                    mr,
                    pair.source);
            }
        });
    slot.rx_packets.add(1);
    slot.rx_samples.add(slot.crf->last_timestamp_count);
}

namespace {

/// The time one CRF AVTPDU of @p format spans: its timestamps' events.
[[nodiscard]] auto crf_pdu_span(StreamFormatFields const& format) noexcept -> avtp::Nanoseconds
{
    int64_t const events = int64_t{format.crf_timestamps_per_pdu} * format.crf_timestamp_interval;
    return avtp::Nanoseconds{format.crf_base_frequency_hz != 0 ? events * 1'000'000'000 / format.crf_base_frequency_hz : 0};
}

/// A CRF pair's AVTPDU taken after the pair was followed to @p followed, its first timestamp @p at,
/// spanning @p span, mr @p mr: one that toggles mr, or comes after AVTPDUs lost on both networks or a
/// move in time, is a disruption of the pair's clock, counted on its primary.
void count_pair_disruption(
    ListenerStreamSlot& primary,
    std::optional<avtp::Nanoseconds> const followed,
    avtp::Nanoseconds const at,
    avtp::Nanoseconds const span,
    bool const mr)
{
    bool const gap = followed && ((at > (*followed + span + (span / 2))) || (at < (*followed - (span / 2))));
    bool const toggled = primary.pair_last_mr && (*primary.pair_last_mr != mr);
    if (gap || toggled) {
        primary.pair_crf_events.fetch_add(1, std::memory_order_release);
    }
}

/// Whether @p slot's CRF pair takes its AVTPDU whose first timestamp is @p at, spanning @p span, mr @p mr,
/// by take_newer().
[[nodiscard]] auto take_newer_crf(ListenerStreamSlot& slot, avtp::Nanoseconds const at, avtp::Nanoseconds const span, bool const mr)
    -> bool
{
    ListenerStreamSlot& primary = *slot.pair_primary;
    auto const followed = primary.pair_followed;
    if (!take_newer(slot, at, span)) {
        return false;
    }
    count_pair_disruption(primary, followed, at, span, mr);
    primary.pair_last_mr = mr;
    return true;
}

/// The first timestamp of a CRF AVTPDU's @p timestamp_data (at least one) moved back by @p offset; nothing
/// when that is past what a time can hold.
[[nodiscard]] auto first_crf_timestamp(std::span<uint8_t const> const timestamp_data, avtp::Nanoseconds const offset)
    -> std::optional<avtp::Nanoseconds>
{
    ieee::octlet_t first{};
    span_load(first, timestamp_data.first(avtp::CrfPdu::TIMESTAMP_SIZE));
    return realtime::checked_subtract(avtp::Nanoseconds{static_cast<int64_t>(first.get())}, offset);
}

}  // namespace

auto ListenerStreams::crf_pair_primary(
    ListenerStreamSlot const& slot, std::span<uint8_t const> const timestamp_data, avtp::Nanoseconds const now) noexcept
    -> ListenerStreamSlot*
{
    // A held interface feeds the pair only as its last resort, while the other input feeds it none.
    bool const leg = leg_usable(slot) || (leg_last_resort(slot) && !peer_first(slot, now));
    bool const usable = timestamp_data.size() >= avtp::CrfPdu::TIMESTAMP_SIZE && leg;
    return usable ? slot.pair_primary : nullptr;  // else no timestamp, or an interface held out of the pairs
}

namespace {

/// Where a CRF pair's AVTPDU at @p at, spanning @p span, lies after a timeline step of @p step not yet followed, against
/// the pair's last presentation time @p last.
enum class StepPlace : uint8_t
{
    old_timeline,    ///< a copy of the last, or the next on the old timeline: the step stays to be followed
    stepped_onward,  ///< newer than the last on the stepped timeline, or nothing to forget: the step is followed
    stepped_behind,  ///< older than the last on a backward step's timeline: the last is forgotten
};

[[nodiscard]] auto place_after_step(
    std::optional<avtp::Nanoseconds> const last,
    avtp::Nanoseconds const at,
    avtp::Nanoseconds const span,
    avtp::Nanoseconds const step) -> StepPlace
{
    if (!last || step >= avtp::Nanoseconds{0}) {
        return StepPlace::stepped_onward;  // a forward step refuses no AVTPDU on its timeline
    }
    if (at < *last - (span / 2) && at >= *last + step - span) {
        return StepPlace::stepped_behind;
    }
    bool const onward = at >= *last + (span / 2) && at < *last + span + (step / 2);  // nearer the stepped next than the old
    return onward ? StepPlace::stepped_onward : StepPlace::old_timeline;
}

}  // namespace

void ListenerStreams::follow_timeline_step(
    ListenerStreamSlot& primary, avtp::Nanoseconds const at, avtp::Nanoseconds const span) noexcept
{
    uint32_t const steps = timeline_steps_.load(std::memory_order_acquire);
    if (primary.pair_timeline_steps == steps) {
        return;
    }
    auto const place =
        place_after_step(primary.pair_last_pts, at, span, avtp::Nanoseconds{timeline_step_ns_.load(std::memory_order_acquire)});
    if (place != StepPlace::old_timeline) {
        primary.pair_timeline_steps = steps;
        primary.place = SequencePlace{};  // neither input's next is where its last says
        if (primary.pair_peer != nullptr) {
            primary.pair_peer->place = SequencePlace{};
        }
    }
    if (place == StepPlace::stepped_behind) {
        primary.pair_last_pts.reset();
        primary.pair_followed.reset();
    }
}

auto ListenerStreams::accept_pair_crf(
    ListenerStreamSlot& slot, avtp::Nanoseconds const at, avtp::Nanoseconds const span, bool const mr) noexcept -> bool
{
    follow_timeline_step(*slot.pair_primary, at, span);
    return take_newer_crf(slot, at, span, mr);
}

auto ListenerStreams::pair_crf_delivery(
    ListenerStreamSlot& slot,
    avtp::CrfPdu const& pdu,
    std::span<uint8_t const> const timestamp_data,
    avtp::Nanoseconds const now) noexcept -> PairCrfDelivery
{
    auto* const primary = crf_pair_primary(slot, timestamp_data, now);
    if (primary == nullptr) {
        return {};
    }
    int64_t const offset_ns = slot.time_offset_ns != nullptr ? slot.time_offset_ns->load(std::memory_order_acquire) : 0;
    auto const at = first_crf_timestamp(timestamp_data, avtp::Nanoseconds{offset_ns});
    if (!at || !accept_pair_crf(slot, *at, crf_pdu_span(slot.spec.format), pdu.mr())) {
        return {};
    }
    return {.to = primary, .source = source_for(*primary, primary->rx_stream_id.load()), .offset_ns = offset_ns};
}

auto ListenerStreams::crf_media_clock_events(uint16_t const stream_index) const noexcept -> std::optional<uint32_t>
{
    auto const* const slot = slot_for(stream_index);
    if ((slot == nullptr) || (!slot->crf)) {
        return std::nullopt;
    }
    // A pair's clock is disrupted only when the AVTPDUs it takes, from either network, say so.
    if (slot->pair_primary == slot) {
        return slot->pair_crf_events.load(std::memory_order_acquire) + slot->stream_changes.load(std::memory_order_acquire);
    }
    auto const& c = slot->counters;
    return c.media_reset.load(std::memory_order_relaxed) + c.stream_interrupted.load(std::memory_order_relaxed) +
        slot->stream_changes.load(std::memory_order_acquire);
}

auto ListenerStreams::crf_high_bits_differ(uint16_t const stream_index) const noexcept -> std::optional<bool>
{
    auto const* const slot = slot_for(stream_index);
    if (slot == nullptr || !slot->crf) {
        return std::nullopt;
    }
    return slot->crf_high_bits_differ.load(std::memory_order_relaxed);
}

auto ListenerStreams::crf_source_for(ListenerStreamSlot& slot, avtp::CrfPdu const& pdu) noexcept -> uint32_t
{
    return source_for(slot, pdu.stream_id().to_uint64());
}

namespace {

/// The timestamp @p pdu moved @p slot's anchor to, to the slot's consumer, of either form.
void tell_media_timestamp(ListenerStreamSlot& slot, avtp::Am824Pdu const& pdu, avtp::Nanoseconds const now, uint32_t const source)
{
    auto const& ctx = *slot.am824;
    bool const mr = pdu.stream_header.mr();
    if (slot.on_media_timestamp) {
        slot.on_media_timestamp(static_cast<uint64_t>(ctx.last_anchor_pts_ns), ctx.last_anchor_dbc, now.count(), mr, source);
    }
    if (slot.on_clock) {
        slot.on_clock(StreamClockTimestamp{
            .event = realtime::GptpClock0::from_ns(ctx.last_anchor_pts_ns),
            .received = realtime::GptpClock0::from_ns(now.count()),
            .index = ctx.last_anchor_dbc,
            .mr = mr,
            .source = source});
    }
}

}  // namespace

void ListenerStreams::deliver_media_timestamp(
    ListenerStreamSlot& slot, avtp::Am824Pdu const& pdu, int64_t const gptp_now_ns, uint32_t const anchors_before)
{
    // An AVTPDU with tu set, and each one for the free-wheel time after, gives recovery no timestamp: it
    // holds its rate (Milan v1.3 4.4.2.3). An AM824 input's consumer is its own, in a pair too.
    if (!timestamps_trusted(slot, pdu.stream_header.tu(), avtp::Nanoseconds{gptp_now_ns})) {
        if (slot.on_timestamp_hold) {
            slot.on_timestamp_hold();
        }
        return;
    }
    auto const& ctx = *slot.am824;
    if (ctx.timestamp_updates != anchors_before) {
        tell_media_timestamp(slot, pdu, avtp::Nanoseconds{gptp_now_ns}, source_for(slot, pdu.stream_id().to_uint64()));
    }
}

auto ListenerStreams::source_for(ListenerStreamSlot& slot, uint64_t const stream_id) noexcept -> uint32_t
{
    uint32_t const change = slot.stream_changes.load(std::memory_order_acquire);
    if ((slot.crf_source == 0) || (stream_id != slot.crf_stream_id) || (change != slot.crf_stream_change)) {
        slot.crf_stream_id = stream_id;
        slot.crf_stream_change = change;
        slot.crf_source = ++crf_sources_;
    }
    return slot.crf_source;
}

void ListenerStreams::tally_crf_pdu(
    ListenerStreamSlot& slot, avtp::CrfPdu const& pdu, int64_t const gptp_now_ns, std::optional<CrfLeadWindow> const& window)
{
    auto const& format = slot.spec.format;
    tally_stream_input_packet(
        slot.counters,
        pdu.get_sequence_num(),
        static_cast<uint32_t>(slot.crf->first_timestamp_ns),  // the low 32 bits, which an avtp_timestamp is of gPTP time
        /*tv=*/true,
        pdu.tu(),
        pdu.mr(),
        /*format_ok=*/true,
        uint64_t{format.crf_timestamps_per_pdu} * format.crf_timestamp_interval,
        /*ts_sparse=*/false,
        gptp_now_ns,
        lock_tolerance_ns_,
        format.crf_base_frequency_hz,
        crf_stamp_lead(window, slot.crf->first_timestamp_ns, gptp_now_ns));
    drop_lock_of_a_lost_stream(slot);
}

auto ListenerStreams::frame_is_for_listener(uint16_t const stream_index, std::span<uint8_t const> frame) const -> bool
{
    auto const* slot = slot_for(stream_index);
    return (slot != nullptr) && slot_receives(*slot, frame);
}

auto ListenerStreams::slot_receives(ListenerStreamSlot const& slot, std::span<uint8_t const> frame) -> bool
{
    // AVTP stream_id is 8 bytes at offset 4 (subtype@0, sv/ver/flags@1, seq@2,
    // ...). The frame arrives here as the AVTPDU: the L2 header and any VLAN
    // tag are gone. Checked here, on the one path every caller takes, so a
    // frame too short to read is refused whichever way it came.
    if (frame.size() < (4 + ieee::Eui64::LENGTH)) {
        return false;
    }
    // Without sv those eight octets are no stream_id, and the frame is no AVTPDU of any stream: "AVTPDUs with sv set
    // to zero (0) are ignored by a Listener" (IEEE 1722-2025 4.7.4.2 of the common stream header, 10.4.2 of CRF).
    // Ignored is not refused: nothing of it is counted, and its sequence_num and mr are not followed.
    if (!avtp::avtp_get_sv(frame).value_or(false)) {
        return false;
    }
    // The connection as the reactor published it (on_listener_connected), not
    // the ACMP listener's record, which that thread writes with no hand-off.
    uint64_t const connected = slot.rx_stream_id.load();
    ieee::Eui64 carried{};
    span_load(carried, frame.subspan(4, ieee::Eui64::LENGTH));
    return (connected != 0) && (carried.to_uint64() == connected);
}

void ListenerStreams::update_stream_input_counters(
    ListenerStreamSlot& slot,
    uint8_t const seq,
    uint32_t const avtp_ts,
    bool const tv,
    bool const tu,
    bool const mr,
    bool const format_ok,
    uint64_t const samples_per_ch,
    bool const ts_sparse,
    int64_t const gptp_now_ns)
{
    // The bookkeeping itself lives in avb_entity_stream_counters.* (unit-tested); feed
    // it the entity-state inputs it can't see (gPTP-now, lock tolerance, Fs). gptp_now_ns
    // is the caller's fresh receive time -- the reactor path passes current_gptp_ns()
    // (the media-timer wake), the RT-timer path passes its own wake time.
    tally_stream_input_packet(
        slot.counters,
        seq,
        avtp_ts,
        tv,
        tu,
        mr,
        format_ok,
        samples_per_ch,
        ts_sparse,
        gptp_now_ns,
        lock_tolerance_ns_,
        slot.spec.format.kind == StreamKind::crf ? slot.spec.format.crf_base_frequency_hz : slot.spec.format.sample_rate_hz);
    drop_lock_of_a_lost_stream(slot);
}

void ListenerStreams::tally_rejected_pdu(ListenerStreamSlot& slot, std::span<uint8_t const> const frame, int64_t const gptp_now_ns)
{
    // rx_slot_matches() has matched the stream_id, so the frame holds the header's first
    // twelve octets; the version says whether sequence_num and mr are where version 0 has them.
    auto const seq = avtp::avtp_get_sequence_num(frame);
    auto const mr = avtp::avtp_get_mr(frame);
    if ((avtp::avtp_get_version(frame) != uint8_t{0}) || (!seq.has_value()) || (!mr.has_value())) {
        update_stream_input_counters(slot, 0, 0, false, false, false, /*format_ok=*/false, 0, /*ts_sparse=*/false, gptp_now_ns);
        return;
    }
    tally_rejected_stream_input_packet(slot.counters, *seq, *mr);
    drop_lock_of_a_lost_stream(slot);
}

void ListenerStreams::drop_lock_of_a_lost_stream(ListenerStreamSlot& slot)
{
    // An AVTPDU taken up just before the input lost its stream may lock it
    // after the reactor thread has dropped the lock (on_listener_disconnected).
    // The reactor clears the stream id first and the lock after, so a lock
    // set after that sees the id gone here, and is dropped; the run restarts,
    // so this AVTPDU is not the one the next stream's first is compared with.
    if (slot.rx_stream_id.load() == 0) {
        restart_stream_input(slot.counters);
    }
}

namespace {

/// The running counter behind each STREAM_INPUT counter of IEEE 1722.1-2021
/// Clause 7.4.42, by its bit in counters_valid: counters[bit] holds the value.
constexpr std::array<std::pair<uint8_t, std::atomic<uint32_t> StreamInputCounters::*>, 12> STREAM_INPUT_COUNTERS{{
    {0, &StreamInputCounters::media_locked},
    {1, &StreamInputCounters::media_unlocked},
    {2, &StreamInputCounters::stream_interrupted},
    {3, &StreamInputCounters::seq_num_mismatch},
    {4, &StreamInputCounters::media_reset},
    {5, &StreamInputCounters::timestamp_uncertain},
    {6, &StreamInputCounters::timestamp_valid},
    {7, &StreamInputCounters::timestamp_not_valid},
    {8, &StreamInputCounters::unsupported_format},
    {9, &StreamInputCounters::late_timestamp},
    {10, &StreamInputCounters::early_timestamp},
    {11, &StreamInputCounters::frames_rx},
}};

}  // namespace

auto ListenerStreams::fill_stream_input_counters(
    uint16_t const descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& out) const -> bool
{  // NOLINT(statusbar-block-statements) the STREAM_INPUT counter table; pre-dates the gate
    auto const* slot = slot_for(descriptor_index);
    if (slot == nullptr) {
        return false;
    }
    for (auto const& [bit, counter] : STREAM_INPUT_COUNTERS) {
        valid |= (1U << bit);
        out[bit] = (slot->counters.*counter).load(std::memory_order_relaxed);
    }
    return true;
}

auto ListenerStreams::fill_interval_stream_input_counters(
    uint16_t const descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& out) const -> bool
{
    auto const* slot = slot_for(descriptor_index);
    if (slot == nullptr) {
        return false;
    }
    valid |= StreamInputIntervals::VALID;
    auto const values = slot->intervals.current(slot->counters);
    for (size_t i = 0; i < values.size(); ++i) {
        if ((StreamInputIntervals::VALID & (1U << i)) != 0) {
            out[i] = values[i];
        }
    }
    return true;
}

auto ListenerStreams::fold_input_counters(uint16_t const descriptor_index) -> bool
{
    auto* const slot = slot_for(descriptor_index);
    if (slot == nullptr) {
        return false;
    }
    // A stopped input discards its stream on purpose (5.3.8.7): no interruption.
    if (stream_stopped(descriptor_index)) {
        unlock_stream_input(slot->counters);
    }
    return slot->intervals.fold(slot->counters);
}

void ListenerStreams::reset_input_counters(uint16_t const descriptor_index)
{
    if (auto* const slot = slot_for(descriptor_index); slot != nullptr) {
        slot->intervals.reset(slot->counters);
    }
}

namespace {

/// A rebind to another stream's first frame continues no sequence (Milan v1.3 Section 5.3.8.10).
void restart_run_on_rebind(ListenerStreamSlot& slot, ieee::Eui64 const& stream_id) noexcept
{
    if (slot.connection.stream_id != ieee::Eui64{} && slot.connection.stream_id != stream_id) {
        slot.counters.restart_run.store(true, std::memory_order_relaxed);
    }
}

auto to_stream_id(ieee::Eui64 const& id) -> tsn::StreamId
{
    tsn::StreamId sid{};
    (void)statusbar::tsn::load_unchecked(id.span(), &sid);
    return sid;
}

}  // namespace

auto ListenerStreams::group_to_join(ieee::Eui48 const dest_mac) noexcept -> std::optional<ieee::Eui48>
{
    // IEEE 1722.1-2021 8.2.1.13: the listener joins stream_dest_mac when it
    // is a multicast address. A unicast destination is delivered without a
    // group, and a zero one (a talker that has none yet) is not a group
    // either -- joining it put 00:00:00:00:00:00 in the NIC's table.
    if (dest_mac.is_multicast()) {
        return dest_mac;
    }
    return std::nullopt;
}

auto ListenerStreams::join_group(std::optional<ieee::Eui48> const group, uint16_t const avb_interface) -> std::optional<ieee::Eui48>
{
    auto* const port = port_of(avb_interface);
    if ((!group.has_value()) || (port == nullptr)) {
        return std::nullopt;
    }
    StreamPort::Guard const guard{*port};
    if (!port->port().join_multicast(*group).has_value()) {
        return std::nullopt;
    }
    return group;
}

void ListenerStreams::leave_group(std::optional<ieee::Eui48> const group, uint16_t const avb_interface)
{
    auto* const port = port_of(avb_interface);
    if ((!group.has_value()) || (port == nullptr)) {
        return;
    }
    StreamPort::Guard const guard{*port};
    // A group the port would not leave stays in its filter until the port closes. Its
    // frames are then for no slot and are dropped by stream ID, as any stray frame is.
    (void)port->port().leave_multicast(*group);
}

void ListenerStreams::take_connection(
    ListenerConnection& held, ieee::Eui64 const& stream_id, std::optional<ieee::Eui48> const group, sm::TimePoint const now)
{
    // A stream this slot already declared and is leaving behind is withdrawn;
    // the same stream again is one declaration (listener_attach is idempotent).
    if (held.stream_id.is_set() && (held.stream_id != stream_id)) {
        components_.msrp(held.avb_interface).listener_withdraw(to_stream_id(held.stream_id), now);
    }
    held.stream_id = stream_id;
    // One membership per slot: the same group again is kept as it is, a
    // different one replaces it, join and leave balanced either way.
    if (held.group != group) {
        leave_group(held.group, held.avb_interface);
        held.group = join_group(group, held.avb_interface);
    }
}

void ListenerStreams::release_connection(ListenerConnection& held, sm::TimePoint const now)
{
    if (held.stream_id.is_set()) {
        components_.msrp(held.avb_interface).listener_withdraw(to_stream_id(held.stream_id), now);
    }
    // Release the talker's stream group so per-connection dest-MAC churn does
    // not pile up stale NIC multicast filter entries.
    leave_group(held.group, held.avb_interface);
    held = ListenerConnection{.avb_interface = held.avb_interface};
}

void ListenerStreams::log_connected(uint16_t const stream_index, ieee::Eui48 const dest_mac, bool const ready, bool const joined)
{
    if (!logger_) {
        return;
    }
    logger_->status(
        "acmp: listener stream {} ({}) CONNECTED to talker dest={:012x} -> MSRP Listener {}, mcast join {}",
        stream_index,
        kind_lit(slot_for(stream_index)),
        dest_mac.to_uint64(),
        ready ? logging::lit("Ready") : logging::lit("AskingFailed (talker not advertising yet)"),
        joined ? logging::lit("ok") : logging::lit("none"));
}

auto ListenerStreams::attach_ready(
    uint16_t const avb_interface,
    ieee::Eui64 const& stream_id,
    sm::TimePoint const now,
    std::optional<nanoavb::TalkerMatch> const& only) -> bool
{
    // Attach (kit phase 5d): declares Ready when the talker's Advertise is
    // registered. Until then (e.g. a fast-connect racing the talker's boot)
    // the handler waits with nothing declared and declares Ready when it
    // appears; a registered Talker Failed gets Asking Failed.
    auto const result = components_.msrp(avb_interface).listener_attach(to_stream_id(stream_id), now, only);
    if (logger_) {
        log_attach_shortfall(avb_interface, stream_id, result);
    }
    return result.has_value() && (*result == nanoavb::ListenerReservationState::Ready);
}

void ListenerStreams::log_attach_shortfall(
    uint16_t const avb_interface, ieee::Eui64 const& stream_id, StatusValue<nanoavb::ListenerReservationState> const& result)
{
    if (!result.has_value()) {
        // Not "waits for that Talker attribute": the handler has no room for another stream, the
        // input is not attached at all, and no Talker attribute arriving later declares for it.
        logger_->warning(
            "msrp: stream {:016x} could not be attached on AVB interface {} (error {}): no Listener is declared for it",
            stream_id.to_uint64(),
            avb_interface,
            result.error().value());
    } else if (components_.msrp(avb_interface).listener_waits_for_room(to_stream_id(stream_id))) {
        // Attached, and its Talker attribute is registered: the MSRP attribute table, which also
        // holds the Listeners registered from the network, had no record for the declaration.
        logger_->warning(
            "msrp: stream {:016x} is attached on AVB interface {} and its Listener waits for room in the attribute table",
            stream_id.to_uint64(),
            avb_interface);
    }
}

auto listener_reservation_words(nanoavb::ListenerReservationState const state) noexcept -> logging::StrLit
{
    switch (state) {
        case nanoavb::ListenerReservationState::Ready:
            return logging::lit("Ready (Talker Advertise registered)");
        case nanoavb::ListenerReservationState::AskingFailed:
            return logging::lit("Asking Failed (Talker Failed registered)");
        case nanoavb::ListenerReservationState::Waiting:
            return logging::lit("waiting (no Talker attribute registered any more)");
        case nanoavb::ListenerReservationState::ReadyFailed:
            return logging::lit("Ready Failed");
        case nanoavb::ListenerReservationState::Idle:
            break;
    }
    return logging::lit("withdrawn");
}

auto ListenerStreams::input_connected_to(tsn::StreamId const& stream_id) const noexcept -> std::optional<uint16_t>
{
    for (auto const& slot : slots_) {
        if (slot.connection.stream_id.is_set() && (to_stream_id(slot.connection.stream_id) == stream_id)) {
            return slot.spec.index;
        }
    }
    return std::nullopt;
}

auto ListenerStreams::on_listener_reservation_changed(tsn::StreamId const& stream_id, nanoavb::ListenerReservationState const state)
    -> std::optional<uint16_t>
{
    auto const input = input_connected_to(stream_id);
    if (input.has_value() && logger_) {
        logger_->status(
            "srp: listener stream {} ({}) MSRP Listener {}", *input, kind_lit(slot_for(*input)), listener_reservation_words(state));
    }
    return input;
}

auto ListenerStreams::attach_or_held_ready(
    ListenerConnection const& held,
    ieee::Eui64 const& stream_id,
    sm::TimePoint const now,
    std::optional<nanoavb::TalkerMatch> const& only) -> bool
{
    // One attachment per stream a slot holds: a slot already on this stream
    // attaches nothing again, so attach and withdraw stay one-for-one however
    // many times a controller repeats the CONNECT. What the declaration
    // follows is the last connection's all the same.
    return held.stream_id != stream_id ? attach_ready(held.avb_interface, stream_id, now, only)
                                       : follow_ready(held.avb_interface, stream_id, now, only);
}

auto ListenerStreams::follow_ready(
    uint16_t const avb_interface,
    ieee::Eui64 const& stream_id,
    sm::TimePoint const now,
    std::optional<nanoavb::TalkerMatch> const& only) -> bool
{
    return components_.msrp(avb_interface).listener_follow(to_stream_id(stream_id), only, now) ==
        nanoavb::ListenerReservationState::Ready;
}

void ListenerStreams::on_listener_connected(
    uint16_t const stream_index,
    ieee::Eui64 const& stream_id,
    ieee::Eui48 const dest_mac,
    sm::TimePoint const now,
    std::optional<nanoavb::TalkerMatch> const& only)
{  // NOLINT(statusbar-block-statements) the CONNECT's bookkeeping: rebind, attach, connect, publish, log
    auto* slot = slot_for(stream_index);
    if (slot == nullptr) {
        return;  // not one of our inputs: nothing to receive on, nothing to join for
    }
    restart_run_on_rebind(*slot, stream_id);
    bool const ready = attach_or_held_ready(slot->connection, stream_id, now, only);
    take_connection(slot->connection, stream_id, group_to_join(dest_mac), now);
    slot->connection.settled = only.has_value();
    publish_rx_stream(*slot, stream_id.to_uint64());  // the RX thread may match its frames from here on
    log_attached(stream_index, dest_mac, only, ready);
}

void ListenerStreams::publish_connection(ListenerStreamSlot& slot, ieee::Eui64 const& stream_id, bool const settled)
{
    slot.connection.settled = settled;
    publish_rx_stream(slot, stream_id.to_uint64());  // the RX thread may match its frames from here on
}

void ListenerStreams::publish_rx_stream(ListenerStreamSlot& slot, uint64_t const stream_id) noexcept
{
    bool const moved = slot.rx_stream_id.load() != stream_id;
    if (moved) {
        // The count before the stream: an AVTPDU matched by the new stream_id is then delivered as a new
        // source. One of the old stream delivered after the count is caught by crf_source_for's stream_id.
        slot.stream_changes.fetch_add(1, std::memory_order_release);
    }
    slot.rx_stream_id.publish(stream_id);
    if (moved) {
        notify_input_changed(slot);
    }
}

void ListenerStreams::notify_input_changed(ListenerStreamSlot const& slot) const noexcept
{
    auto const state = input_state(slot.spec.index);
    for (auto const& fn : on_input_changed_) {
        if (state && fn) {
            fn(slot.spec.index, *state);
        }
    }
}

auto ListenerStreams::input_state(uint16_t const stream_index) const noexcept -> std::optional<InputState>
{
    auto const* const slot = slot_for(stream_index);
    if (slot == nullptr) {
        return std::nullopt;
    }
    return InputState{
        .stream_id = slot->rx_stream_id.load(), .stopped = stream_stopped(stream_index), .format = stream_format(stream_index)};
}

auto ListenerStreams::notify_offload_received(
    uint16_t const stream_index, StreamInputCounts const& counts, uint64_t const samples) noexcept -> bool
{
    auto* const slot = slot_for(stream_index);
    if (slot == nullptr) {
        return false;
    }
    if (stream_stopped(stream_index) || (slot->rx_stream_id.load() == 0)) {
        count_offload_idle(*slot, counts);  // nothing delivered
        return true;
    }
    add_stream_input_counts(slot->counters, counts);
    count_offload_delivered(*slot, counts, samples);
    return true;
}

auto ListenerStreams::notify_media_lock_verdict(uint16_t const stream_index, MediaLockVerdict const verdict) noexcept -> bool
{
    auto* const slot = slot_for(stream_index);
    if (slot != nullptr) {
        set_stream_input_lock_verdict(slot->counters, verdict);
    }
    return slot != nullptr;
}

void ListenerStreams::count_offload_idle(ListenerStreamSlot& slot, StreamInputCounts const& counts) noexcept
{
    add_stream_input_counts(slot.counters, without_lock(counts));
    // A stopped input is not synchronized and loses no lock as an interruption (Milan v1.3 5.3.8.7). One with no
    // stream is left to the reactor, which drops its lock as it releases the stream (5.3.8.10, Table 5.6).
    if (stream_stopped(slot.spec.index)) {
        unlock_stream_input(slot.counters);
    }
}

void ListenerStreams::count_offload_delivered(
    ListenerStreamSlot& slot, StreamInputCounts const& counts, uint64_t const samples) noexcept
{
    uint32_t const bad = std::min(counts.unsupported_format, counts.frames_rx);
    slot.rx_bad.add(bad);
    slot.rx_packets.add(counts.frames_rx - bad);
    slot.rx_samples.add(samples);
}

void ListenerStreams::set_stream_stopped(uint16_t const stream_index, bool const stopped) noexcept
{
    if ((stream_index >= stream_stopped_.size()) ||
        (stream_stopped_[stream_index].exchange(stopped, std::memory_order_acq_rel) == stopped)) {
        return;
    }
    if (auto const* const slot = slot_for(stream_index); slot != nullptr) {
        notify_input_changed(*slot);
    }
}

void ListenerStreams::log_attached(
    uint16_t const stream_index, ieee::Eui48 const dest_mac, std::optional<nanoavb::TalkerMatch> const& only, bool const ready)
{
    auto const* slot = slot_for(stream_index);
    bool const joined = (slot != nullptr) && slot->connection.group.has_value();
    if (only.has_value()) {
        log_settled(stream_index, *only, ready, joined);
    } else {
        log_connected(stream_index, dest_mac, ready, joined);
    }
}

void ListenerStreams::log_settled(
    uint16_t const stream_index, nanoavb::TalkerMatch const& probed, bool const ready, bool const joined)
{
    if (!logger_) {
        return;
    }
    logger_->status(
        "acmp: listener stream {} ({}) SETTLED on dest={:012x} vlan={} -> MSRP Listener {}, mcast join {}",
        stream_index,
        kind_lit(slot_for(stream_index)),
        probed.dest_address.to_uint64(),
        probed.vlan_id,
        ready ? logging::lit("Ready") : logging::lit("waits for that Talker attribute"),
        joined ? logging::lit("ok") : logging::lit("none"));
}

void ListenerStreams::on_listener_disconnected(uint16_t const stream_index, sm::TimePoint const now, StreamInputLoss const why)
{
    bool settled = false;
    if (auto* slot = slot_for(stream_index); slot != nullptr) {
        settled = slot->connection.settled;
        publish_rx_stream(*slot, 0);  // no frame is this input's any more
        // With no stream it is not synchronized: a held lock is dropped here (Milan
        // v1.3 5.3.8.10), as an interruption unless the stream was released. After
        // the id, see update_stream_input_counters.
        if (why == StreamInputLoss::talker_lost) {
            interrupt_stream_input(slot->counters);
        }
        restart_stream_input(slot->counters);
        release_connection(slot->connection, now);
    }
    if (logger_) {
        logger_->status(
            "acmp: listener stream {} ({}) {} -> MSRP Listener withdrawn",
            stream_index,
            kind_lit(slot_for(stream_index)),
            settled ? logging::lit("no longer SETTLED") : logging::lit("DISCONNECTED from talker"));
    }
}

void ListenerStreams::map_receive_rooms(nanoavb::MemoryMap& map, std::string_view const at) const
{
    using nanoavb::MemoryKind;
    map.member(at, "receive buffer", sizeof(rx_buf_), MemoryKind::fixed, "one frame");
}

void ListenerStreams::map_memory(nanoavb::MemoryMap& map, std::string_view const at) const
{
    using nanoavb::MemoryKind;
    map.table(at, "input slots", slots_, MemoryKind::model, "the model's stream inputs");
    map_receive_rooms(map, at);
    map.member(
        at,
        "channel routes",
        sizeof(channel_source_) + sizeof(channels_routed_),
        MemoryKind::build,
        "STATUSBAR_MAX_ENTITY_STREAMS x MAX_ROUTED_CHANNELS");
    map.member(
        at,
        "pending consumers",
        sizeof(pending_consume_) + sizeof(pending_crf_) + sizeof(pending_clock_),
        MemoryKind::build,
        "STATUSBAR_MAX_ENTITY_STREAMS");
    map.member(
        at,
        "per-stream flags and formats",
        sizeof(stream_stopped_) + sizeof(stream_format_),
        MemoryKind::build,
        "STATUSBAR_MAX_ENTITY_STREAMS");
}

}  // namespace statusbar::avb_entity
