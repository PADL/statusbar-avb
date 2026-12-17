// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avtp/avtp_aaf_stream_output.hpp"

#include "statusbar/avtp/avtp_aaf_stream_input.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <optional>
#include <span>
#include <vector>

using namespace statusbar;
using namespace statusbar::avtp;
using namespace statusbar::tsn;

// ============================================================================
// AafStreamOutputContext construction and reset
// ============================================================================

TEST(aaf_stream_output_ctx, construction)
{
    StreamId sid{};
    AafStreamOutputContext ctx{sid, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 2'000'000};
    EXPECT_EQ(ctx.channel_count, 2);
    EXPECT_EQ(ctx.bit_depth, 24);
    EXPECT_EQ(ctx.sample_period_ns, 20833U);
    EXPECT_EQ(ctx.presentation_offset_ns, 2'000'000U);
    EXPECT_EQ(ctx.sequence_num, 0);
    EXPECT_EQ(ctx.packets_sent, 0U);
}

TEST(aaf_stream_output_ctx, reset)
{
    StreamId sid{};
    AafStreamOutputContext ctx{sid, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 2'000'000};
    ctx.running_sample_count = 100;
    ctx.packets_sent = 10;
    ctx.sequence_num = 5;
    ctx.reset();
    EXPECT_EQ(ctx.running_sample_count, 0U);
    EXPECT_EQ(ctx.packets_sent, 0U);
    EXPECT_EQ(ctx.sequence_num, 0);
}

// ============================================================================
// build_packet_header
// ============================================================================

TEST(aaf_stream_output_ctx, header_has_timestamp)
{
    StreamId sid{};
    AafStreamOutputContext ctx{sid, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 2'000'000};
    AafPdu pdu{};

    ctx.build_packet_header(pdu, 6, 100'000'000U);

    EXPECT_TRUE(pdu.tv());
    EXPECT_FALSE(pdu.sp());
    EXPECT_EQ(pdu.get_sequence_num(), 0);
    EXPECT_EQ(pdu.channels_per_frame(), 2);
    EXPECT_EQ(pdu.sample_count(), 6);
    EXPECT_EQ(ctx.packets_sent, 1U);
    EXPECT_EQ(ctx.sequence_num, 1);

    // AVTP timestamp = lower 32 bits of (gptp_now + offset)
    uint64_t const expected_pts = 100'000'000U + 2'000'000U;
    EXPECT_EQ(pdu.get_avtp_timestamp(), static_cast<uint32_t>(expected_pts & 0xFFFF'FFFFU));
}

TEST(aaf_stream_output_ctx, sequence_wraps)
{
    StreamId sid{};
    AafStreamOutputContext ctx{sid, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 2'000'000};
    AafPdu pdu{};

    for (int i = 0; i < 260; ++i) {
        ctx.build_packet_header(pdu, 6, 100'000'000U + static_cast<uint64_t>(i) * 125'000);
    }
    EXPECT_EQ(ctx.sequence_num, static_cast<uint8_t>(260 & 0xFF));
    EXPECT_EQ(ctx.packets_sent, 260U);
}

// ============================================================================
// aaf_stream_serialize — int24 format
// ============================================================================

TEST(aaf_stream_output_ser, int24_stereo_6_samples)
{
    StreamId sid{};
    AafStreamOutputContext ctx{sid, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 2'000'000};
    AafPdu pdu{};

    std::array<uint8_t, 2 * 6 * 3> payload{};
    float const test_val = 0.5f;

    size_t const bytes = aaf_stream_serialize(ctx, pdu, std::span{payload}, 6, 100'000'000U, [&](uint8_t, std::span<float> dest) {
        std::fill(dest.begin(), dest.end(), test_val);
    });

    EXPECT_EQ(bytes, 2U * 6U * 3U);
    EXPECT_EQ(ctx.packets_sent, 1U);
    EXPECT_TRUE(pdu.tv());

    // Verify first sample decodes back
    float const decoded = decode_aaf_sample(std::span<uint8_t const>{payload}, 0, AafFormat::int_24bit);
    EXPECT_TRUE(std::abs(decoded - test_val) < 0.001f);
}

// ============================================================================
// aaf_stream_serialize — float32 format
// ============================================================================

TEST(aaf_stream_output_ser, float32_mono_8_samples)
{
    StreamId sid{};
    AafStreamOutputContext ctx{sid, AafFormat::float_32bit, AafSampleRate::rate_48_khz, 1, 32, 2'000'000};
    AafPdu pdu{};

    std::array<uint8_t, 1 * 8 * 4> payload{};
    float const test_val = -0.75f;

    size_t const bytes = aaf_stream_serialize(ctx, pdu, std::span{payload}, 8, 100'000'000U, [&](uint8_t, std::span<float> dest) {
        std::fill(dest.begin(), dest.end(), test_val);
    });

    EXPECT_EQ(bytes, 1U * 8U * 4U);

    // float32 should be bit-exact
    float const decoded = decode_aaf_sample(std::span<uint8_t const>{payload}, 0, AafFormat::float_32bit);
    EXPECT_TRUE(decoded == test_val);
}

// ============================================================================
// aaf_stream_serialize — int16 format
// ============================================================================

TEST(aaf_stream_output_ser, int16_stereo_6_samples)
{
    StreamId sid{};
    AafStreamOutputContext ctx{sid, AafFormat::int_16bit, AafSampleRate::rate_48_khz, 2, 16, 2'000'000};
    AafPdu pdu{};

    std::array<uint8_t, 2 * 6 * 2> payload{};

    size_t const bytes = aaf_stream_serialize(ctx, pdu, std::span{payload}, 6, 100'000'000U, [](uint8_t, std::span<float> dest) {
        std::fill(dest.begin(), dest.end(), 0.25f);
    });

    EXPECT_EQ(bytes, 2U * 6U * 2U);

    float const decoded = decode_aaf_sample(std::span<uint8_t const>{payload}, 0, AafFormat::int_16bit);
    EXPECT_TRUE(std::abs(decoded - 0.25f) < 0.01f);
}

// ============================================================================
// Variable sample counts
// ============================================================================

TEST(aaf_stream_output_ser, variable_sample_counts)
{
    StreamId sid{};
    AafStreamOutputContext ctx{sid, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 2'000'000};
    AafPdu pdu{};

    std::array<uint8_t, 64 * 256 * 4> payload{};
    auto silent = [](uint8_t, std::span<float> dest) { std::fill(dest.begin(), dest.end(), 0.0f); };

    uint16_t const counts[] = {6, 6, 5, 6, 6, 7};
    uint32_t total = 0;
    for (uint16_t count : counts) {
        size_t const bytes = aaf_stream_serialize(ctx, pdu, std::span{payload}, count, 100'000'000U, silent);
        EXPECT_EQ(bytes, static_cast<size_t>(count) * 2U * 3U);
        total += count;
    }
    EXPECT_EQ(ctx.running_sample_count, total);
    EXPECT_EQ(ctx.packets_sent, 6U);
}

TEST(aaf_stream_output_ser, insufficient_payload_returns_zero)
{
    StreamId sid{};
    AafStreamOutputContext ctx{sid, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 2'000'000};
    AafPdu pdu{};

    std::array<uint8_t, 10> too_small{};  // Need 2*6*3=36 bytes
    size_t const bytes = aaf_stream_serialize(ctx, pdu, std::span{too_small}, 6, 100'000'000U, [](uint8_t, std::span<float> dest) {
        std::fill(dest.begin(), dest.end(), 0.0f);
    });
    EXPECT_EQ(bytes, 0U);
    EXPECT_EQ(ctx.packets_sent, 0U);
}

// aaf_stream_serialize_with() gathers the samples in the caller's scratch, not on the stack: the same
// octets as aaf_stream_serialize() with a scratch of exactly channels x samples, and nothing written,
// no header built, with one float less.
TEST(aaf_stream_output_ser, a_callers_scratch_of_the_frames_samples_serializes_the_same)
{
    auto ramp = [](uint8_t ch, std::span<float> dest) {
        for (size_t s = 0; s < dest.size(); ++s) {
            dest[s] = (static_cast<float>(ch) * 0.1f) - (static_cast<float>(s) * 0.01f);
        }
    };
    using Payload = std::array<uint8_t, 8 * 12 * 4>;
    AafStreamOutputContext reference_ctx{StreamId{}, AafFormat::int_32bit, AafSampleRate::rate_96_khz, 8, 32, 2'000'000};
    AafPdu reference_pdu{};
    Payload reference{};
    EXPECT_EQ(aaf_stream_serialize(reference_ctx, reference_pdu, std::span{reference}, 12, 100'000'000U, ramp), reference.size());
    for (size_t const floats : {size_t{8 * 12}, size_t{(8 * 12) - 1}}) {
        AafStreamOutputContext ctx{StreamId{}, AafFormat::int_32bit, AafSampleRate::rate_96_khz, 8, 32, 2'000'000};
        AafPdu pdu{};
        Payload payload{};
        std::vector<float> scratch(floats);
        size_t const bytes = aaf_stream_serialize_with(ctx, pdu, std::span{payload}, 12, 100'000'000U, ramp, std::span{scratch});
        bool const room = floats == size_t{8 * 12};
        EXPECT_EQ(bytes, room ? payload.size() : size_t{0});
        EXPECT_TRUE(room ? payload == reference : payload == Payload{});
        EXPECT_EQ(ctx.packets_sent, room ? 1U : 0U);
    }
}

// ============================================================================
// Roundtrip: serialize -> deserialize
// ============================================================================

TEST(aaf_stream_roundtrip, int24_encode_decode)
{
    StreamId sid{};
    AafStreamOutputContext out_ctx{sid, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 2'000'000};
    AafPdu pdu{};

    std::array<uint8_t, 2 * 6 * 3> payload{};
    float const ch0_val = 0.3f;
    float const ch1_val = -0.6f;

    aaf_stream_serialize(out_ctx, pdu, std::span{payload}, 6, 100'000'000U, [&](uint8_t ch, std::span<float> dest) {
        std::fill(dest.begin(), dest.end(), ch == 0 ? ch0_val : ch1_val);
    });

    // Now deserialize
    AafStreamInputContext in_ctx{AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24};

    float received_ch0 = 0;
    float received_ch1 = 0;

    aaf_stream_deserialize(
        in_ctx,
        pdu,
        std::span<uint8_t const>{payload},
        100'000'000U,
        [&](uint8_t ch, std::span<float> samples, uint64_t, uint64_t) {
            EXPECT_EQ(samples.size(), 6U);
            if (ch == 0) {
                received_ch0 = samples[0];
            }
            if (ch == 1) {
                received_ch1 = samples[0];
            }
        });

    // 24-bit quantization: tolerance ~1/2^23 ≈ 1.2e-7
    EXPECT_TRUE(std::abs(received_ch0 - ch0_val) < 0.001f);
    EXPECT_TRUE(std::abs(received_ch1 - ch1_val) < 0.001f);
}

TEST(aaf_stream_roundtrip, float32_bit_exact)
{
    StreamId sid{};
    AafStreamOutputContext out_ctx{sid, AafFormat::float_32bit, AafSampleRate::rate_48_khz, 1, 32, 2'000'000};
    AafPdu pdu{};

    std::array<uint8_t, 1 * 4 * 4> payload{};
    float const values[] = {0.1f, -0.2f, 0.999f, -1.0f};

    aaf_stream_serialize(out_ctx, pdu, std::span{payload}, 4, 100'000'000U, [&](uint8_t, std::span<float> dest) {
        for (size_t i = 0; i < 4; ++i) {
            dest[i] = values[i];
        }
    });

    AafStreamInputContext in_ctx{AafFormat::float_32bit, AafSampleRate::rate_48_khz, 1, 32};
    aaf_stream_deserialize(
        in_ctx, pdu, std::span<uint8_t const>{payload}, 100'000'000U, [&](uint8_t, std::span<float> samples, uint64_t, uint64_t) {
            EXPECT_EQ(samples.size(), 4U);
            for (size_t i = 0; i < 4; ++i) {
                EXPECT_TRUE(samples[i] == values[i]);
            }
        });
}

// ============================================================================
// Header octets on the wire - IEEE 1722-2016 Figure 26
// ============================================================================

namespace {

/// Octets of the AAF PCM header (IEEE 1722-2016 Figure 26).
constexpr size_t OCTET_FORMAT = 16;
constexpr size_t OCTET_NSR_CPF_HIGH = 17;  // nsr[7:4] rsv[3:2] channels_per_frame[9:8]
constexpr size_t OCTET_CPF_LOW = 18;       // channels_per_frame[7:0]
constexpr size_t OCTET_BIT_DEPTH = 19;
constexpr size_t OCTET_LENGTH = 20;  // stream_data_length, big-endian

/// The 24 header octets the talker's serializer builds for @p frames frames of @p ctx's stream;
/// nullopt when it refuses them.
auto talker_header(AafStreamOutputContext& ctx, uint16_t const frames) -> std::optional<std::array<uint8_t, AafPdu::HEADER_LENGTH>>
{
    AafPdu pdu{};
    std::array<uint8_t, 64 * 6 * 4> payload{};
    auto const silence = [](uint8_t, std::span<float> dest) { std::ranges::fill(dest, 0.0F); };
    if (aaf_stream_serialize(ctx, pdu, std::span{payload}, frames, 100'000'000U, silence) == 0) {
        return std::nullopt;
    }
    std::array<uint8_t, AafPdu::HEADER_LENGTH> octets{};
    span_store(octets, pdu);
    return octets;
}

}  // namespace

// 32 channels: channels_per_frame is ten bits after nsr and two reserved bits, not shifted by four.
TEST(aaf_stream_output_wire, a_32_channel_int32_48k_header_packs_nsr_and_channels_as_figure_26_does)
{
    AafStreamOutputContext ctx{StreamId{}, AafFormat::int_32bit, AafSampleRate::rate_48_khz, 32, 32, 2'000'000};
    auto const octets = talker_header(ctx, 6);
    EXPECT_TRUE(octets.has_value());
    EXPECT_EQ((*octets)[0], uint8_t{0x02});                   // subtype AAF
    EXPECT_EQ((*octets)[OCTET_FORMAT], uint8_t{0x02});        // INT_32BIT
    EXPECT_EQ((*octets)[OCTET_NSR_CPF_HIGH], uint8_t{0x50});  // nsr 5 (48 kHz), channels_per_frame[9:8] 0
    EXPECT_EQ((*octets)[OCTET_CPF_LOW], uint8_t{0x20});       // 32 channels
    EXPECT_EQ((*octets)[OCTET_BIT_DEPTH], uint8_t{32});
    EXPECT_EQ((*octets)[OCTET_LENGTH], uint8_t{0x03});  // 32 x 6 x 4 = 768
    EXPECT_EQ((*octets)[OCTET_LENGTH + 1], uint8_t{0x00});
}

TEST(aaf_stream_output_wire, an_8_channel_int24_96k_header_packs_nsr_and_channels_as_figure_26_does)
{
    AafStreamOutputContext ctx{StreamId{}, AafFormat::int_24bit, AafSampleRate::rate_96_khz, 8, 24, 2'000'000};
    auto const octets = talker_header(ctx, 12);
    EXPECT_TRUE(octets.has_value());
    EXPECT_EQ((*octets)[OCTET_FORMAT], uint8_t{0x03});        // INT_24BIT
    EXPECT_EQ((*octets)[OCTET_NSR_CPF_HIGH], uint8_t{0x70});  // nsr 7 (96 kHz)
    EXPECT_EQ((*octets)[OCTET_CPF_LOW], uint8_t{0x08});
    EXPECT_EQ((*octets)[OCTET_BIT_DEPTH], uint8_t{24});
    EXPECT_EQ((*octets)[OCTET_LENGTH], uint8_t{0x01});  // 8 x 12 x 3 = 288
    EXPECT_EQ((*octets)[OCTET_LENGTH + 1], uint8_t{0x20});
}

// A count past 255 puts its two high bits in the low bits of octet 17, under nsr.
TEST(aaf_stream_output_wire, channels_past_255_fill_the_low_bits_of_octet_17)
{
    AafPdu pdu{};
    pdu.init(StreamId{}, AafFormat::int_16bit, AafSampleRate::rate_48_khz, 513, 16);
    std::array<uint8_t, AafPdu::HEADER_LENGTH> octets{};
    span_store(octets, pdu);
    EXPECT_EQ(octets[OCTET_NSR_CPF_HIGH], uint8_t{0x52});
    EXPECT_EQ(octets[OCTET_CPF_LOW], uint8_t{0x01});
}

// A packet get_audio leaves unfilled is silence, also right after a full one whose samples the
// scratch on the stack still holds.
TEST(aaf_stream_output_ser, a_source_that_fills_nothing_sends_silence)
{
    AafStreamOutputContext ctx{StreamId{}, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 2'000'000};
    AafPdu pdu{};
    std::array<uint8_t, 2 * 6 * 3> payload{};
    for (float const level : {0.5F, 0.0F}) {
        size_t const bytes =
            aaf_stream_serialize(ctx, pdu, std::span{payload}, 6, 100'000'000U, [&](uint8_t, std::span<float> dest) {
                if (level != 0.0F) {
                    std::ranges::fill(dest, level);
                }
            });
        EXPECT_EQ(bytes, payload.size());
        EXPECT_EQ(std::ranges::all_of(payload, [](uint8_t const octet) { return octet == 0; }), level == 0.0F);
    }
}

TEST_MAIN(statusbar_avtp, avtp_aaf_stream_output_test)
