// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avtp_tools/avtp_audio_stream_decoder.hpp"

#include "statusbar/avtp_tools/avtp_channel_interleaver.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/tsn/tsn_stream_id.hpp"

#include <algorithm>
#include <format>
#include <string>

namespace statusbar::avtp_tools {

auto AvtpAudioStreamDecoder::feed(std::span<uint8_t const> payload, uint64_t gptp_now_ns) -> FeedResult
{
    if (!initialized()) {
        if (!initialize_from_payload(payload)) {
            return FeedResult{.status = FeedStatus::format_error};
        }
    }

    if (format_.kind == StreamKind::aaf) {
        if (!payload_is_aaf(payload)) {
            return FeedResult{.status = FeedStatus::wrong_kind};
        }
        return decode_aaf_payload(payload, gptp_now_ns);
    }
    if (!payload_is_am824(payload)) {
        return FeedResult{.status = FeedStatus::wrong_kind};
    }
    return decode_am824_payload(payload, gptp_now_ns);
}

auto AvtpAudioStreamDecoder::initialize_from_payload(std::span<uint8_t const> payload) -> bool
{
    if (payload_is_aaf(payload)) {
        avtp::AafPdu pdu;
        span_load(pdu, payload.subspan(0, avtp::AafPdu::HEADER_LENGTH));
        format_.kind = StreamKind::aaf;
        format_.stream_id = pdu.stream_id().to_uint64();
        return initialize_aaf(pdu) && aaf_header_is_decodable(pdu);
    }
    if (payload_is_am824(payload)) {
        avtp::Am824Pdu pdu;
        span_load(pdu, payload.subspan(0, avtp::Am824Pdu::HEADER_LENGTH));
        format_.kind = StreamKind::am824_mbla;
        format_.stream_id = pdu.stream_id().to_uint64();
        return initialize_am824(pdu);
    }
    return false;
}

namespace {

/// Copy an AAF header's format, rate, bit depth and channel count into @p format, with the rate in hertz.
void read_aaf_format(AvtpAudioFormat& format, avtp::AafPdu const& pdu)
{
    format.aaf_format = pdu.get_format();
    format.aaf_rate = pdu.nsr();
    format.aaf_bit_depth = pdu.get_bit_depth();
    format.channel_count = pdu.channels_per_frame();
    format.sample_rate_hz = avtp::aaf_sample_rate_hz(format.aaf_rate);
}

}  // namespace

auto AvtpAudioStreamDecoder::initialize_aaf(avtp::AafPdu const& pdu) -> bool
{
    read_aaf_format(format_, pdu);

    if ((format_.sample_rate_hz == 0) || (format_.channel_count == 0) ||
        (avtp::aaf_codec_bytes_per_sample(format_.aaf_format) == 0)) {
        if (diagnostic_) {
            diagnostic_(std::format(
                "first AAF packet has unusable format (format={}, nsr={}, channels={})",
                avtp::aaf_format_name(format_.aaf_format),
                avtp::aaf_sample_rate_name(format_.aaf_rate),
                format_.channel_count));
        }
        format_.kind = StreamKind::unknown;  // un-initialize so caller can retry
        return false;
    }

    aaf_ctx_.emplace(format_.aaf_format, format_.aaf_rate, format_.channel_count, format_.aaf_bit_depth);
    return true;
}

namespace {

/// The deserializer's capacity as decode_aaf_payload() instantiates it (aaf_stream_deserialize's defaults).
constexpr size_t AAF_DECODE_MAX_CHANNELS = 64;
constexpr size_t AAF_DECODE_MAX_SAMPLES = 256;
/// The class A interval's sample frames are the rate over this (125 us).
constexpr uint32_t CLASS_A_PACKETS_PER_SECOND = 8000;

/// What @p length octets of @p bps-octet samples would be as one class A interval of frames at @p rate_hz:
/// that many channels, or empty when they are no whole number of channels or the rate no whole number of frames.
auto channels_for_length(size_t const length, size_t const bps, uint32_t const rate_hz) -> std::string
{
    size_t const frames = (rate_hz % CLASS_A_PACKETS_PER_SECOND) == 0 ? rate_hz / CLASS_A_PACKETS_PER_SECOND : 0;
    if ((frames == 0) || (length == 0) || ((length % (frames * bps)) != 0)) {
        return {};
    }
    return std::format("; its length is {} channels of {} frames", length / (frames * bps), frames);
}

}  // namespace

auto AvtpAudioStreamDecoder::aaf_header_is_decodable(avtp::AafPdu const& pdu) -> bool
{
    size_t const frame_octets = size_t{format_.channel_count} * avtp::aaf_bytes_per_sample(format_.aaf_format);
    size_t const length = pdu.get_stream_data_length();
    if (aaf_ctx_ && (frame_octets != 0) && ((length % frame_octets) == 0) &&
        (avtp::aaf_samples_in_packet<AAF_DECODE_MAX_CHANNELS, AAF_DECODE_MAX_SAMPLES>(*aaf_ctx_, length) != 0)) {
        return true;
    }
    format_.kind = StreamKind::unknown;  // un-initialize so caller can retry
    notify_impossible_header(pdu);
    return false;
}

void AvtpAudioStreamDecoder::notify_impossible_header(avtp::AafPdu const& pdu)
{
    if ((!diagnostic_) || impossible_header_notified_) {
        return;
    }
    impossible_header_notified_ = true;
    diagnostic_(std::format(
        "stream {}: AAF header unusable: format={} nsr={} bit_depth={} channels_per_frame={} stream_data_length={}: "
        "not one or more whole frames of at most {} channels{}",
        tsn::to_string(pdu.stream_id()),
        avtp::aaf_format_name(format_.aaf_format),
        avtp::aaf_sample_rate_name(format_.aaf_rate),
        format_.aaf_bit_depth,
        format_.channel_count,
        pdu.get_stream_data_length(),
        AAF_DECODE_MAX_CHANNELS,
        channels_for_length(pdu.get_stream_data_length(), avtp::aaf_bytes_per_sample(format_.aaf_format), format_.sample_rate_hz)));
}

auto AvtpAudioStreamDecoder::initialize_am824(avtp::Am824Pdu const& pdu) -> bool
{
    format_.am824_rate = pdu.sample_rate();
    format_.channel_count = pdu.channel_count();
    format_.sample_rate_hz = avtp::am824_sample_rate_hz(format_.am824_rate);

    if ((format_.sample_rate_hz == 0) || (format_.channel_count == 0)) {
        if (diagnostic_) {
            diagnostic_(std::format(
                "first AM824 packet has unusable format (rate={}, channels={})",
                avtp::am824_sample_rate_name(format_.am824_rate),
                format_.channel_count));
        }
        format_.kind = StreamKind::unknown;
        return false;
    }

    am824_ctx_.emplace(format_.am824_rate, format_.channel_count);
    return true;
}

namespace {

auto aaf_header_of(std::span<uint8_t const> payload) -> avtp::AafPdu
{
    avtp::AafPdu pdu;
    span_load(pdu, payload.subspan(0, avtp::AafPdu::HEADER_LENGTH));
    return pdu;
}

/// The audio octets of an AAF packet: what follows the header, no further than the header's stream_data_length.
auto aaf_audio_of(avtp::AafPdu const& pdu, std::span<uint8_t const> payload) -> std::span<uint8_t const>
{
    auto const raw_audio = payload.subspan(avtp::AafPdu::HEADER_LENGTH);
    // stream_data_length is authoritative (IEEE 1722-2016 7.3.9 / 5.4): any
    // Ethernet min-frame padding or extra bytes past it are NOT audio. Trim to it
    // so the scratch sizing (expected_samples) and aaf_stream_deserialize's own
    // sample count agree. Without this, a padded or crafted frame whose captured
    // payload exceeds stream_data_length makes the deserializer report more frames
    // than the scratch was sized for, and the span handed to the sink reads past
    // the heap buffer. min() also covers a truncated frame (declared > captured).
    size_t const valid_bytes = std::min<size_t>(raw_audio.size(), pdu.get_stream_data_length());
    return raw_audio.first(valid_bytes);
}

}  // namespace

auto AvtpAudioStreamDecoder::decode_aaf_payload(std::span<uint8_t const> payload, uint64_t gptp_now_ns) -> FeedResult
{
    // Format validity is established by initialize_aaf() — it emplaces
    // aaf_ctx_ and rejects a zero channel_count / bytes-per-sample — and
    // feed() only dispatches here when format_.kind == aaf. Re-check
    // locally so the invariant is explicit and self-defending.
    size_t const bytes_per_frame = size_t{format_.channel_count} * avtp::aaf_bytes_per_sample(format_.aaf_format);
    if ((!aaf_ctx_) || (bytes_per_frame == 0)) {
        return FeedResult{.status = FeedStatus::format_error};
    }

    auto const pdu = aaf_header_of(payload);
    auto const audio = aaf_audio_of(pdu, payload);
    if ((audio.size() / bytes_per_frame) == 0) {
        return FeedResult{};
    }
    return deliver_aaf(pdu, audio, audio.size() / bytes_per_frame, gptp_now_ns);
}

auto AvtpAudioStreamDecoder::deliver_aaf(
    avtp::AafPdu const& pdu, std::span<uint8_t const> audio, size_t expected_samples, uint64_t gptp_now_ns) -> FeedResult
{
    ChannelInterleaver il{scratch_, format_.channel_count};
    il.prepare(expected_samples);
    DecodedPacket const decoded = run_aaf(pdu, audio, il, gptp_now_ns);
    if (!decoded.fired) {
        return FeedResult{.sequence_gap_observed = decoded.gap_seen};
    }
    return finish_packet(decoded);
}

auto AvtpAudioStreamDecoder::run_aaf(
    avtp::AafPdu const& pdu, std::span<uint8_t const> audio, ChannelInterleaver& il, uint64_t gptp_now_ns) -> DecodedPacket
{
    uint64_t const gaps_before = aaf_ctx_->sequence_gaps;
    DecodedPacket decoded{};
    avtp::aaf_stream_deserialize(
        *aaf_ctx_,
        pdu,
        audio,
        gptp_now_ns,
        [&](uint8_t channel, std::span<float> samples, uint64_t sample_pts_ns, uint64_t /*period*/) {
            decoded.fired = true;
            decoded.got_frames = samples.size();
            il.deposit(channel, samples);
            if (channel == 0) {
                decoded.pts_ns = sample_pts_ns;
            }
        });
    decoded.gap_seen = aaf_ctx_->sequence_gaps > gaps_before;
    if (decoded.gap_seen) {
        ++sequence_gaps_observed_;
        if (diagnostic_) {
            diagnostic_(std::format("gap at AAF packet #{}: +{}", packets_decoded_ + 1, aaf_ctx_->sequence_gaps - gaps_before));
        }
    }
    return decoded;
}

namespace {

auto am824_header_of(std::span<uint8_t const> payload) -> avtp::Am824Pdu
{
    avtp::Am824Pdu pdu;
    span_load(pdu, payload.subspan(0, avtp::Am824Pdu::HEADER_LENGTH));
    return pdu;
}

}  // namespace

auto AvtpAudioStreamDecoder::decode_am824_payload(std::span<uint8_t const> payload, uint64_t gptp_now_ns) -> FeedResult
{
    // Format validity is established by initialize_am824() — it emplaces
    // am824_ctx_ and rejects a zero channel_count — and feed() only
    // dispatches here when format_.kind == am824_mbla. Re-check locally
    // so the invariant is explicit and self-defending.
    size_t const bytes_per_frame = size_t{format_.channel_count} * avtp::Am824Pdu::BYTES_PER_SAMPLE;
    if ((!am824_ctx_) || (bytes_per_frame == 0)) {
        return FeedResult{.status = FeedStatus::format_error};
    }
    auto const pdu = am824_header_of(payload);
    // stream_data_length is the bound, not the frame's tail: a minimum-size Ethernet
    // frame is padded past the declared audio, and padding decoded as quadlets is
    // silent samples that walk the DBC and presentation time ahead one block a packet.
    auto const audio = avtp::am824_get_audio_payload(pdu, payload);
    if ((audio.size() / bytes_per_frame) == 0) {
        return FeedResult{};
    }
    return deliver_am824(pdu, audio, audio.size() / bytes_per_frame, gptp_now_ns);
}

auto AvtpAudioStreamDecoder::deliver_am824(
    avtp::Am824Pdu const& pdu, std::span<uint8_t const> audio, size_t expected_samples, uint64_t gptp_now_ns) -> FeedResult
{
    ChannelInterleaver il{scratch_, format_.channel_count};
    il.prepare(expected_samples);
    DecodedPacket const decoded = run_am824(pdu, audio, il, gptp_now_ns);
    if (!decoded.fired) {
        return FeedResult{.sequence_gap_observed = decoded.gap_seen};
    }
    return finish_packet(decoded);
}

auto AvtpAudioStreamDecoder::run_am824(
    avtp::Am824Pdu const& pdu, std::span<uint8_t const> audio, ChannelInterleaver& il, uint64_t gptp_now_ns) -> DecodedPacket
{
    uint64_t const gaps_before = am824_ctx_->sequence_gaps;
    DecodedPacket decoded{};
    avtp::am824_deserialize_mbla(
        *am824_ctx_,
        pdu,
        audio,
        gptp_now_ns,
        [&](uint8_t channel, std::span<float> samples, uint64_t sample_pts_ns, uint64_t /*period*/) {
            decoded.fired = true;
            decoded.got_frames = samples.size();
            il.deposit(channel, samples);
            if (channel == 0) {
                decoded.pts_ns = sample_pts_ns;
            }
        });
    decoded.gap_seen = am824_ctx_->sequence_gaps > gaps_before;
    if (decoded.gap_seen) {
        ++sequence_gaps_observed_;
        if (diagnostic_) {
            diagnostic_(std::format("gap at AM824 packet #{}: +{}", packets_decoded_ + 1, am824_ctx_->sequence_gaps - gaps_before));
        }
    }
    return decoded;
}

auto AvtpAudioStreamDecoder::finish_packet(DecodedPacket const& decoded) -> FeedResult
{
    if (packets_decoded_ == 0) {
        first_gptp_pts_ns_ = decoded.pts_ns;
    }
    AvtpAudioSamples const out{
        .interleaved = std::span<float const>(scratch_.data(), decoded.got_frames * format_.channel_count),
        .frames = decoded.got_frames,
        .gptp_pts_ns = decoded.pts_ns,
    };
    if (sink_ && (!sink_(out))) {
        return FeedResult{.status = FeedStatus::sink_error, .sequence_gap_observed = decoded.gap_seen};
    }
    ++packets_decoded_;
    sample_frames_delivered_ += decoded.got_frames;
    return FeedResult{.sequence_gap_observed = decoded.gap_seen, .samples_delivered = true};
}

}  // namespace statusbar::avtp_tools
