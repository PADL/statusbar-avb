#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AAF stream input (listener/receiver) — callback-based deserialization
///
/// Provides AafStreamInputContext for per-stream receive state (sequence tracking,
/// timestamp reconstruction) and a callback-based deserializer that decodes any
/// AAF PCM format (int16, int24, int32, float32) to float.
///
/// References:
///   IEEE Std 1722-2016 Clause 7 (AVTP Audio Format)

#include "statusbar/avtp/avtp_aaf.hpp"
#include "statusbar/avtp/avtp_stream_common.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>

namespace statusbar::avtp {

/// Check if AAF deserialize frame parameters are valid
template <size_t MaxChannels>
[[nodiscard]] constexpr auto is_valid_aaf_deserialize_params(uint16_t channels, size_t bps) noexcept -> bool
{
    return (channels != 0) && (bps != 0) && (channels <= MaxChannels);
}

/// Per-stream state for AAF deserialization (listener/receiver side).
/// One instance per received AAF stream.
///
/// AAF is simpler than AM824: no DBC, no syt_interval. Each packet with tv=1
/// carries a direct presentation timestamp; packets with tv=0 have their PTS
/// extrapolated from the last valid timestamp using the sample period.
struct AafStreamInputContext
{
    // Config
    AafFormat format;
    AafSampleRate sample_rate;
    uint16_t channel_count;
    uint8_t bit_depth;
    uint64_t sample_period_ns;
    /// Samples per channel every AVTPDU of the stream carries, when its
    /// format names a count (the samples_per_frame of an IEEE 1722-2025
    /// I.2.4.1 format code); 0 when it names none. Only aaf_pdu_is_of_format()
    /// reads it: the decoder takes whatever whole count a packet holds.
    uint16_t samples_per_pdu{0};

    // Running state
    uint8_t last_sequence_num{0};
    int64_t last_pts_ns{0};        ///< Last reconstructed full presentation time (signed, see Nanoseconds)
    int64_t last_gptp_time_ns{0};  ///< Approximate time of the last received packet, on the stream's timeline
    uint64_t samples_since_ts{0};  ///< Samples received since last valid timestamp
    bool has_valid_timestamp{false};

    // Statistics
    uint32_t packets_received{0};
    uint32_t timestamp_updates{0};
    uint32_t sequence_gaps{0};

    /// Construct with AAF format parameters
    AafStreamInputContext(AafFormat fmt, AafSampleRate rate, uint16_t channels, uint8_t depth);

    /// Reset running state while preserving configuration
    void reset() noexcept;

    /// Update sequence number and detect gaps
    void update_sequence_num(uint8_t seq_num) noexcept;

    /// Process a received packet header — updates timestamp and sequence state.
    /// Call compute_pts_ns() after this but before advance_samples().
    /// @param pdu          The parsed AAF PDU header
    /// @param gptp_now_ns  Approximate gPTP time when the packet was received (full 64-bit)
    void process_packet_header(AafPdu const& pdu, uint64_t gptp_now_ns) noexcept;

    /// process_packet_header() told the time as a signed Nanoseconds value.
    /// Call compute_pts() after this but before advance_samples().
    /// @param pdu  The parsed AAF PDU header
    /// @param now  Approximate time on the stream's timeline when the packet was received
    void process_packet_header(AafPdu const& pdu, Nanoseconds now) noexcept;

    /// Compute presentation time of the first sample in the current packet.
    /// Must be called after process_packet_header() and before advance_samples().
    /// Returns a full 64-bit gPTP-domain timestamp.
    [[nodiscard]] auto compute_pts_ns() const noexcept -> uint64_t;

    /// compute_pts_ns() as a signed Nanoseconds value: the presentation time
    /// of the first sample in the current packet, zero before any timestamp
    /// and zero when the samples since the timestamp are too many for a time.
    [[nodiscard]] auto compute_pts() const noexcept -> Nanoseconds;

    /// The time between two samples.
    [[nodiscard]] auto sample_period() const noexcept -> Nanoseconds { return Nanoseconds{static_cast<int64_t>(sample_period_ns)}; }

    /// Advance the sample counter after processing a packet's audio data. When the
    /// time of the next packet can no longer be formed from the count the context
    /// has no valid timestamp, as before the first one, until a talker sends one.
    /// @param sample_count Number of samples per channel in the packet just processed
    void advance_samples(uint16_t sample_count) noexcept;
};

/// Whether @p payload_size octets of audio are sample frames of @p ctx:
/// samples_per_pdu of them when the context names a count, and one or more
/// whole ones when it names none (IEEE 1722-2025 7.1: "Each AAF AVTPDU
/// consists of one or more audio sample frames"). A context whose frame has
/// no known size, a user specified sample format, has nothing to measure by.
[[nodiscard]] constexpr auto aaf_payload_is_sample_frames(AafStreamInputContext const& ctx, size_t const payload_size) noexcept
    -> bool
{
    size_t const frame = size_t{ctx.channel_count} * aaf_bytes_per_sample(ctx.format);
    if (frame == 0) {
        return true;
    }
    if (ctx.samples_per_pdu != 0) {
        return payload_size == (frame * ctx.samples_per_pdu);
    }
    return (payload_size != 0) && ((payload_size % frame) == 0);
}

/// Whether an AVTPDU is of the format @p ctx was made for: its nsr, format,
/// bit_depth and channels_per_frame are the context's, and its @p payload_size
/// octets of audio are sample frames of it (aaf_payload_is_sample_frames()).
/// A float stream's bit_depth is not compared: its
/// format code carries 0 there (IEEE 1722-2025 I.2.4.1) and its AVTPDUs 32.
/// A listener discards an AVTPDU this refuses (Milan v1.3 4.4.2.2: "A
/// Listener PAAD shall discard the incoming AVTPDUs that don't respect the
/// format which is configured in the associated STREAM_INPUT descriptor").
[[nodiscard]] constexpr auto aaf_pdu_is_of_format(
    AafStreamInputContext const& ctx, AafPdu const& pdu, size_t const payload_size) noexcept -> bool
{
    bool const depth_ok = (ctx.format == AafFormat::float_32bit) || (pdu.get_bit_depth() == ctx.bit_depth);
    return (pdu.nsr() == ctx.sample_rate) && (pdu.get_format() == ctx.format) && depth_ok &&
        (pdu.channels_per_frame() == ctx.channel_count) && aaf_payload_is_sample_frames(ctx, payload_size);
}

/// Copy the sample frames of an AAF payload of @p channels channels into
/// @p out as frames of @p width channels: each frame keeps its first
/// channels, and the channels the payload does not carry are zero, which is
/// silence in every PCM sample format. Returns the octets written; 0, with
/// nothing written, when the payload holds no whole frame, a count is zero
/// or @p out is too small.
[[nodiscard]] constexpr auto aaf_frames_to_width(
    std::span<uint8_t const> const payload,
    size_t const bytes_per_sample,
    uint16_t const channels,
    uint16_t const width,
    std::span<uint8_t> const out) noexcept -> size_t
{
    size_t const from = bytes_per_sample * channels;
    size_t const to = bytes_per_sample * width;
    size_t const frames = from != 0 ? payload.size() / from : 0;
    if ((frames == 0) || (to == 0) || ((frames * to) > out.size())) {
        return 0;
    }
    for (size_t frame = 0; frame < frames; ++frame) {
        size_t const kept = std::min(from, to);
        auto const wide = out.subspan(frame * to, to);
        std::copy_n(payload.subspan(frame * from, kept).begin(), kept, wide.begin());
        std::fill(wide.begin() + static_cast<std::ptrdiff_t>(kept), wide.end(), uint8_t{0});
    }
    return frames * to;
}

/// The shape of a packet the deserializer accepts: its samples per channel, 0 when it
/// is empty, malformed for the context, of a format with no codec or over the scratch's capacity. The scratch is
/// one block of MaxChannels * MaxSamples floats shared by all channels, so the bound is
/// on the packet's sample total, not on samples per channel: a mono int16 packet filling
/// an Ethernet frame (738 samples) fits as well as 64 channels of 11.
template <size_t MaxChannels, size_t MaxSamples>
[[nodiscard]] constexpr auto aaf_samples_in_packet(AafStreamInputContext const& ctx, size_t payload_size) noexcept -> size_t
{
    size_t const bps = aaf_codec_bytes_per_sample(ctx.format);
    if (!is_valid_aaf_deserialize_params<MaxChannels>(ctx.channel_count, bps)) {
        return 0;
    }
    size_t const samples = payload_size / (bps * ctx.channel_count);
    return (samples * ctx.channel_count) <= (MaxChannels * MaxSamples) ? samples : 0;
}

/// Account one accepted packet in the context and return its first sample's PTS:
/// the header first, the PTS while it is this packet's, then the advance.
[[nodiscard]] inline auto aaf_account_packet(
    AafStreamInputContext& ctx, AafPdu const& pdu, uint64_t gptp_now_ns, size_t samples) noexcept -> uint64_t
{
    ctx.process_packet_header(pdu, gptp_now_ns);
    uint64_t const pts = ctx.compute_pts_ns();
    ctx.advance_samples(static_cast<uint16_t>(samples));
    return pts;
}

/// aaf_account_packet() on the signed time.
[[nodiscard]] inline auto aaf_account_packet(
    AafStreamInputContext& ctx, AafPdu const& pdu, Nanoseconds const now, size_t const samples) noexcept -> Nanoseconds
{
    ctx.process_packet_header(pdu, now);
    Nanoseconds const pts = ctx.compute_pts();
    ctx.advance_samples(static_cast<uint16_t>(samples));
    return pts;
}

/// Decode the payload into lanes: lane ch (at ch * samples) holds channel ch's samples
/// in order. AAF wire layout: channel-interleaved, big-endian
///   [ch0_s0, ch1_s0, ..., chN_s0, ch0_s1, ch1_s1, ..., chN_s1, ...]
inline void aaf_decode_lanes(
    std::span<uint8_t const> payload, AafFormat format, uint16_t channels, size_t samples, std::span<float> lanes) noexcept
{
    (void)decode_aaf_lanes(payload, format, channels, samples, lanes);  // the callers checked the sizes and the format
}

/// Deserialize AAF audio stream — decodes any PCM format to float per-channel
///
/// Calls on_audio once per channel with decoded float samples and presentation time.
/// Supports int16, int24, int32, and float32 formats.
///
/// @tparam MaxChannels   Maximum channel count
/// @tparam MaxSamples    Scratch size per channel lane; the scratch (MaxChannels * MaxSamples floats) is
///                      shared by all channels, so a packet may carry up to that many samples in all
/// @param ctx         Stream input context (updated with sequence/timestamp state)
/// @param pdu         Parsed AAF PDU (header already validated)
/// @param payload     Audio payload bytes (after the 24-byte AafPdu header)
/// @param gptp_now_ns Approximate gPTP time when the packet was received (full 64-bit)
/// @param on_audio    Callback: void(uint8_t channel, std::span<float> samples,
///                               uint64_t pts_ns, uint64_t sample_period_ns)
template <size_t MaxChannels = 64, size_t MaxSamples = 256, typename AudioCallback>
void aaf_stream_deserialize(
    AafStreamInputContext& ctx,
    AafPdu const& pdu,
    std::span<uint8_t const> payload,
    uint64_t gptp_now_ns,
    AudioCallback const& on_audio)
{
    size_t const samples = aaf_samples_in_packet<MaxChannels, MaxSamples>(ctx, payload.size());
    if (samples == 0) {
        return;
    }
    uint64_t const pts = aaf_account_packet(ctx, pdu, gptp_now_ns, samples);
    // Not zeroed (64 KB on the stack at the defaults): the decoder writes every sample handed on.
    std::array<float, MaxChannels * MaxSamples> scratch;  // NOLINT(cppcoreguidelines-pro-type-member-init)
    aaf_decode_lanes(payload, ctx.format, ctx.channel_count, samples, scratch);
    for (uint16_t ch = 0; ch < ctx.channel_count; ++ch) {
        on_audio(static_cast<uint8_t>(ch), std::span<float>{scratch.data() + (ch * samples), samples}, pts, ctx.sample_period_ns);
    }
}

/// The samples per channel of a packet of @p payload_size octets whose samples @p scratch_floats floats
/// hold: 0 when it is empty, malformed for the context, of a format with no codec or more than that.
[[nodiscard]] constexpr auto aaf_samples_that_fit(
    AafStreamInputContext const& ctx, size_t payload_size, size_t scratch_floats) noexcept -> size_t
{
    size_t const bps = aaf_codec_bytes_per_sample(ctx.format);
    if ((bps == 0) || (ctx.channel_count == 0)) {
        return 0;
    }
    size_t const samples = payload_size / (bps * ctx.channel_count);
    return (samples * ctx.channel_count) <= scratch_floats ? samples : 0;
}

/// aaf_stream_deserialize() on the signed time with the caller's @p scratch for the samples, so nothing
/// of the packet is on the stack: a packet whose samples @p scratch does not hold is not taken.
///
/// @param now       Approximate time on the stream's timeline when the packet was received
/// @param on_audio  Callback: void(uint8_t channel, std::span<float> samples,
///                             Nanoseconds pts, Nanoseconds sample_period)
/// @param scratch   Room for the packet's samples, all channels
template <typename AudioCallback>
void aaf_stream_deserialize_with(
    AafStreamInputContext& ctx,
    AafPdu const& pdu,
    std::span<uint8_t const> payload,
    Nanoseconds const now,
    AudioCallback const& on_audio,
    std::span<float> scratch)
{
    size_t const samples = aaf_samples_that_fit(ctx, payload.size(), scratch.size());
    if (samples == 0) {
        return;
    }
    Nanoseconds const pts = aaf_account_packet(ctx, pdu, now, samples);
    aaf_decode_lanes(payload, ctx.format, ctx.channel_count, samples, scratch);
    for (uint16_t ch = 0; ch < ctx.channel_count; ++ch) {
        on_audio(static_cast<uint8_t>(ch), scratch.subspan(size_t{ch} * samples, samples), pts, ctx.sample_period());
    }
}

/// aaf_stream_deserialize() on the signed time: told @p now as Nanoseconds, it
/// hands each channel's presentation time and sample period on as Nanoseconds. Its
/// samples are decoded in a scratch array on the stack of MaxChannels x MaxSamples
/// floats (64 KB at the defaults): aaf_stream_deserialize_with() with that array.
///
/// @param now       Approximate time on the stream's timeline when the packet was received
/// @param on_audio  Callback: void(uint8_t channel, std::span<float> samples,
///                             Nanoseconds pts, Nanoseconds sample_period)
template <size_t MaxChannels = 64, size_t MaxSamples = 256, typename AudioCallback>
void aaf_stream_deserialize(
    AafStreamInputContext& ctx,
    AafPdu const& pdu,
    std::span<uint8_t const> payload,
    Nanoseconds const now,
    AudioCallback const& on_audio)
{
    if (aaf_samples_in_packet<MaxChannels, MaxSamples>(ctx, payload.size()) == 0) {
        return;
    }
    // Not zeroed (64 KB on the stack at the defaults): the decoder writes every sample handed on.
    std::array<float, MaxChannels * MaxSamples> scratch;  // NOLINT(cppcoreguidelines-pro-type-member-init)
    aaf_stream_deserialize_with(ctx, pdu, payload, now, on_audio, scratch);
}

}  // namespace statusbar::avtp
