// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// StreamSpec tests — the blob-driven stream topology layer (Entity
// Construction Kit phase 1). Structured format decode is checked against the
// wire-verified format words the shipped entities use; the spec derivation is
// checked against the committed testdata blobs; the TSpec math is checked
// against the MSRP frame sizes real bridges registered for these streams
// (AAF 8ch/96k/int32 -> 440 bytes, Milan CRF -> 28 bytes).

#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"

#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/buffer/stream_utils.hpp"
#include "statusbar/nanoavb/nanoavb_aem_blob_writer.hpp"
#include "statusbar/nanoavb/nanoavb_interfaces_test_support.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <span>
#include <system_error>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

// The three format words the shipped entities put on the wire (see
// avtp_stream_format.hpp's decoder docs; AAF/CRF byte-verified against
// reference-device captures).
constexpr uint64_t AAF_96K_INT32_8CH = 0x020702200200C000ULL;  // AAF 96k INT_32 8ch 12 samples/frame
constexpr uint64_t AM824_48K_8CH = 0x00A0020840000800ULL;      // AM824 48k 8ch
constexpr uint64_t CRF_MILAN_48K = 0x041060010000BB80ULL;      // CRF AUDIO_SAMPLE 48k interval=96 1 ts/pdu

auto load_file(std::filesystem::path const& path) -> std::vector<uint8_t>
{
    std::ifstream file{path, std::ios::binary | std::ios::ate};
    if (!file) {
        return {};
    }
    auto const size = file.tellg();
    file.seekg(0);
    std::vector<uint8_t> data(static_cast<size_t>(size));
    stream_read(file, data);
    return data;
}

auto testdata(char const* name) -> std::vector<uint8_t>
{
    return load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / name);
}

auto storage_for(std::vector<uint8_t> const& blob) -> atdecc::aem::DescriptorStorage
{
    auto storage = atdecc::aem::DescriptorStorage::create(blob);
    EXPECT_TRUE(storage.has_value());
    return *storage;
}

TEST(stream_spec_decode, aaf_fields)
{
    constexpr auto f = decode_stream_format(AAF_96K_INT32_8CH);
    static_assert(f.kind == StreamKind::aaf);
    EXPECT_EQ(f.sample_rate_hz, 96'000U);
    EXPECT_EQ(f.channels, 8);
    EXPECT_EQ(f.aaf_format, avtp::AafFormat::int_32bit);
    EXPECT_EQ(f.bit_depth, 32);
    EXPECT_EQ(f.aaf_samples_per_frame, 12);
}

TEST(stream_spec_decode, am824_fields)
{
    constexpr auto f = decode_stream_format(AM824_48K_8CH);
    static_assert(f.kind == StreamKind::am824);
    EXPECT_EQ(f.sample_rate_hz, 48'000U);
    EXPECT_EQ(f.channels, 8);
    EXPECT_EQ(f.bit_depth, 24);
}

TEST(stream_spec_decode, crf_fields)
{
    constexpr auto f = decode_stream_format(CRF_MILAN_48K);
    static_assert(f.kind == StreamKind::crf);
    EXPECT_EQ(f.crf_base_frequency_hz, 48'000U);
    EXPECT_EQ(f.crf_timestamp_interval, 96);
    EXPECT_EQ(f.crf_timestamps_per_pdu, 1);
    EXPECT_EQ(f.crf_pull, 0);
    EXPECT_EQ(f.crf_type, 1);  // AUDIO_SAMPLE
}

TEST(stream_spec_decode, non_am824_61883_is_other)
{
    // 61883 subtype but not sf=1/fmt=0x10 (e.g. 61883-4 MPEG-TS): must not be
    // mislabeled as AM824 audio.
    constexpr auto f = decode_stream_format(0x00C0000000000000ULL);
    static_assert(f.kind == StreamKind::other);
    EXPECT_EQ(f.channels, 0);
}

TEST(stream_spec_decode, unknown_subtype_is_other)
{
    EXPECT_EQ(decode_stream_format(0xFF00000000000000ULL).kind, StreamKind::other);
    EXPECT_EQ(decode_stream_format(0).kind, StreamKind::other);
}

TEST(stream_spec_derive, tone_aaf_crf_blob)
{
    auto const blob = testdata("entity_tone_aaf_crf.bin");
    EXPECT_FALSE(blob.empty());
    auto const storage = storage_for(blob);

    auto const talkers = talker_stream_specs(storage, 0);
    EXPECT_TRUE(talkers.has_value());
    EXPECT_EQ(talkers->size(), 2U);
    EXPECT_EQ((*talkers)[0].index, 0);
    EXPECT_EQ((*talkers)[0].format.kind, StreamKind::aaf);
    EXPECT_EQ((*talkers)[0].format.sample_rate_hz, 96'000U);
    EXPECT_EQ((*talkers)[0].format.channels, 8);
    EXPECT_EQ((*talkers)[1].index, 1);
    EXPECT_EQ((*talkers)[1].format.kind, StreamKind::crf);
    EXPECT_EQ((*talkers)[1].format.crf_base_frequency_hz, 48'000U);

    // One CRF clock input (the media clock can slave to a remote CRF).
    auto const listeners = listener_stream_specs(storage, 0);
    EXPECT_TRUE(listeners.has_value());
    EXPECT_EQ(listeners->size(), 1U);
    EXPECT_EQ(listeners->front().index, 0);
    EXPECT_EQ(listeners->front().format.kind, StreamKind::crf);
    EXPECT_EQ(listeners->front().format.crf_base_frequency_hz, 48'000U);

    // The hardcoded index constants this layer replaces.
    EXPECT_EQ(find_stream(*talkers, StreamKind::aaf), std::optional<uint16_t>{0});
    EXPECT_EQ(find_stream(*talkers, StreamKind::crf), std::optional<uint16_t>{1});
    EXPECT_EQ(find_stream(*talkers, StreamKind::am824), std::nullopt);

    // One media clock rate for the table (CRF does not constrain it).
    auto const rate = common_audio_sample_rate(*talkers);
    EXPECT_TRUE(rate.has_value());
    EXPECT_EQ(*rate, 96'000U);
}

TEST(stream_spec_derive, audio_blob_three_out_three_in)
{
    auto const blob = testdata("entity_audio.bin");
    EXPECT_FALSE(blob.empty());
    auto const storage = storage_for(blob);

    auto const talkers = talker_stream_specs(storage, 0);
    EXPECT_TRUE(talkers.has_value());
    EXPECT_EQ(talkers->size(), 3U);
    EXPECT_EQ((*talkers)[0].format.kind, StreamKind::am824);
    EXPECT_EQ((*talkers)[1].format.kind, StreamKind::aaf);
    EXPECT_EQ((*talkers)[2].format.kind, StreamKind::crf);

    auto const listeners = listener_stream_specs(storage, 0);
    EXPECT_TRUE(listeners.has_value());
    EXPECT_EQ(listeners->size(), 3U);
    EXPECT_EQ((*listeners)[0].format.kind, StreamKind::am824);
    EXPECT_EQ((*listeners)[1].format.kind, StreamKind::aaf);
    EXPECT_EQ((*listeners)[2].format.kind, StreamKind::crf);  // media-clock input (kit 3c)

    // All audio streams in this model run 96 kHz.
    auto const rate = common_audio_sample_rate(*talkers);
    EXPECT_TRUE(rate.has_value());
    EXPECT_EQ(*rate, 96'000U);
}

TEST(stream_spec_tspec, matches_wire_registered_sizes)
{
    // These are the MSRP TSpec frame sizes real bridges registered for the
    // tone entity's streams (talker declarations observed on an AVB switch):
    // AAF 8ch 96 kHz int32 -> 440 bytes; Milan CRF 1 ts/pdu -> 28 bytes.
    EXPECT_EQ(srp_max_frame_size(decode_stream_format(AAF_96K_INT32_8CH)), 440);
    EXPECT_EQ(srp_max_frame_size(decode_stream_format(CRF_MILAN_48K)), 28);

    // AM824 48k 8ch: 32-byte header + (6+1 samples * 8ch * 4B) = 256.
    EXPECT_EQ(srp_max_frame_size(decode_stream_format(AM824_48K_8CH)), 256);

    // Unknown formats size to 0 (callers must treat as authoring error).
    EXPECT_EQ(srp_max_frame_size(decode_stream_format(0)), 0);
}

// IEEE 1722-2025 Table 18 (1722-2016 Table 17): the 44.1 kHz family carries
// the 48 kHz family's sample frames per AAF AVTPDU, 6/12/24, one AVTPDU every
// ~136 us -- not floor(rate/8000) = 5/11/22. Every other rate is one AVTPDU per
// 125 us observation interval, which rate/8000 does give.
TEST(stream_spec_tspec, aaf_frames_per_pdu_follow_table_18_not_the_rate_over_8000)
{
    EXPECT_EQ(aaf_table_samples_per_pdu(44'100), 6U);
    EXPECT_EQ(aaf_table_samples_per_pdu(88'200), 12U);
    EXPECT_EQ(aaf_table_samples_per_pdu(176'400), 24U);
    EXPECT_EQ(aaf_table_samples_per_pdu(48'000), 6U);
    EXPECT_EQ(aaf_table_samples_per_pdu(96'000), 12U);
    EXPECT_EQ(aaf_table_samples_per_pdu(192'000), 24U);
    EXPECT_EQ(aaf_table_samples_per_pdu(32'000), 4U);
    EXPECT_EQ(aaf_table_samples_per_pdu(8'000), 1U);
    EXPECT_EQ(aaf_table_samples_per_pdu(0), 0U);  // an unknown rate code
}

// The format word's own samples_per_frame wins over the table when it names
// one; a word that leaves it 0 is sized by the table for its rate.
TEST(stream_spec_tspec, aaf_is_sized_by_its_format_word_then_by_table_18)
{
    constexpr uint64_t AAF_44K1_INT32_8CH = 0x0204022002000000ULL;       // 44.1k, samples_per_frame unspecified
    constexpr uint64_t AAF_44K1_INT32_8CH_6SPF = 0x0204022002006000ULL;  // 44.1k, 6 named
    constexpr uint64_t AAF_48K_INT32_8CH_5SPF = 0x0205022002005000ULL;   // 48k, 5 named: not the table's 6

    EXPECT_EQ(decode_stream_format(AAF_44K1_INT32_8CH).aaf_samples_per_frame, 0U);
    EXPECT_EQ(aaf_samples_per_pdu(decode_stream_format(AAF_44K1_INT32_8CH)), 6U);
    EXPECT_EQ(aaf_samples_per_pdu(decode_stream_format(AAF_44K1_INT32_8CH_6SPF)), 6U);
    EXPECT_EQ(aaf_samples_per_pdu(decode_stream_format(AAF_48K_INT32_8CH_5SPF)), 5U);
    EXPECT_EQ(aaf_samples_per_pdu(decode_stream_format(AAF_96K_INT32_8CH)), 12U);

    // The TSpec frame follows: 24-byte header + (frames+1) * 8ch * 4B.
    EXPECT_EQ(srp_max_frame_size(decode_stream_format(AAF_44K1_INT32_8CH)), 24 + (7 * 8 * 4));      // 248, was 216 at 5
    EXPECT_EQ(srp_max_frame_size(decode_stream_format(AAF_48K_INT32_8CH_5SPF)), 24 + (6 * 8 * 4));  // 216
    EXPECT_EQ(srp_max_frame_size(decode_stream_format(AAF_96K_INT32_8CH)), 440);                    // unchanged
}

// Milan v1.3 Table 4.4 (4.3.3.2): the Talker's TSpec MaxFrameSize is the
// AVTPDU header plus the nominal payload, exactly. AAF PCM32 at 48/44.1 kHz
// is 24N + 24 bytes for N channels, at 96/88.2 kHz 48N + 24, CRF with one
// timestamp per PDU 28. The classic size keeps its one sample of headroom.
TEST(stream_spec_tspec, milan_frame_sizes_follow_table_4_4_exactly)
{
    constexpr uint64_t AAF_48K_INT32_2CH = 0x0205022000806000ULL;   // 48k, 2ch, 6 named
    constexpr uint64_t AAF_48K_INT32_8CH = 0x0205022002006000ULL;   // 48k, 8ch, 6 named
    constexpr uint64_t AAF_96K_INT32_2CH = 0x020702200080C000ULL;   // 96k, 2ch, 12 named
    constexpr uint64_t AAF_44K1_INT32_8CH = 0x0204022002000000ULL;  // 44.1k, 8ch, sized by Table 18
    EXPECT_EQ(decode_stream_format(AAF_48K_INT32_2CH).channels, 2U);
    EXPECT_EQ(decode_stream_format(AAF_96K_INT32_2CH).channels, 2U);

    EXPECT_EQ(milan_srp_max_frame_size(decode_stream_format(AAF_48K_INT32_2CH)), (24 * 2) + 24);   // 72
    EXPECT_EQ(milan_srp_max_frame_size(decode_stream_format(AAF_48K_INT32_8CH)), (24 * 8) + 24);   // 216
    EXPECT_EQ(milan_srp_max_frame_size(decode_stream_format(AAF_44K1_INT32_8CH)), (24 * 8) + 24);  // 216
    EXPECT_EQ(milan_srp_max_frame_size(decode_stream_format(AAF_96K_INT32_2CH)), (48 * 2) + 24);   // 120
    EXPECT_EQ(milan_srp_max_frame_size(decode_stream_format(AAF_96K_INT32_8CH)), (48 * 8) + 24);   // 408
    EXPECT_EQ(milan_srp_max_frame_size(decode_stream_format(CRF_MILAN_48K)), 28);

    // AM824 is not in Table 4.4: sized the same exact way, 32 + 6 * 8 * 4.
    EXPECT_EQ(milan_srp_max_frame_size(decode_stream_format(AM824_48K_8CH)), 224);
    EXPECT_EQ(milan_srp_max_frame_size(decode_stream_format(0)), 0);

    // Classic is unchanged: one extra sample per channel.
    EXPECT_EQ(srp_max_frame_size(decode_stream_format(AAF_48K_INT32_8CH)), (28 * 8) + 24);  // 248
    EXPECT_EQ(srp_max_frame_size(decode_stream_format(AAF_96K_INT32_8CH)), 440);
    EXPECT_EQ(srp_max_frame_size(decode_stream_format(AM824_48K_8CH)), 256);
}

TEST(stream_spec_rate, mixed_audio_rates_rejected)
{
    StreamSpecs specs{};
    StreamSpec a{};
    a.format = decode_stream_format(AAF_96K_INT32_8CH);  // 96 kHz
    StreamSpec b{};
    b.index = 1;
    b.format = decode_stream_format(AM824_48K_8CH);  // 48 kHz
    specs.push_back(a);
    specs.push_back(b);
    EXPECT_FALSE(common_audio_sample_rate(specs).has_value());

    // CRF alongside audio never conflicts.
    StreamSpecs ok{};
    ok.push_back(a);
    StreamSpec c{};
    c.index = 1;
    c.format = decode_stream_format(CRF_MILAN_48K);
    ok.push_back(c);
    auto const rate = common_audio_sample_rate(ok);
    EXPECT_TRUE(rate.has_value());
    EXPECT_EQ(*rate, 96'000U);

    // CRF-only tables take the fallback; no fallback is an error.
    StreamSpecs crf_only{};
    crf_only.push_back(c);
    auto const fb = common_audio_sample_rate(crf_only, 96'000U);
    EXPECT_TRUE(fb.has_value());
    EXPECT_EQ(*fb, 96'000U);
    EXPECT_FALSE(common_audio_sample_rate(crf_only).has_value());
}

TEST(stream_spec_rate, an_aaf_format_is_retimed_with_its_layout_kept)
{
    // The rate and its Table 18 frame change; sample format, depth and channels stay.
    EXPECT_EQ(aaf_format_at_rate(0x0205022002006000ULL, 96'000U).value_or(0), AAF_96K_INT32_8CH);
    EXPECT_EQ(aaf_format_at_rate(AAF_96K_INT32_8CH, 48'000U).value_or(0), 0x0205022002006000ULL);
    uint64_t const int24_48k = 0x0205031800000000ULL | (uint64_t{32} << 22) | (uint64_t{6} << 12);
    uint64_t const int24_96k = 0x0207031800000000ULL | (uint64_t{32} << 22) | (uint64_t{12} << 12);
    EXPECT_EQ(aaf_format_at_rate(int24_48k, 96'000U).value_or(0), int24_96k);
    EXPECT_EQ(aaf_format_at_rate(0x0205022002006000ULL, 44'100U).value_or(0), 0x0204022002006000ULL);  // 6, not 5
    EXPECT_EQ(aaf_format_at_rate(0x0205022002000000ULL, 96'000U).value_or(0), 0x0207022002000000ULL);  // none named stays so
}

TEST(stream_spec_rate, a_word_not_aaf_or_a_rate_without_a_code_is_not_retimed)
{
    EXPECT_FALSE(aaf_format_at_rate(CRF_MILAN_48K, 96'000U).has_value());
    EXPECT_FALSE(aaf_format_at_rate(AM824_48K_8CH, 96'000U).has_value());
    EXPECT_FALSE(aaf_format_at_rate(0x0205022002006000ULL, 12'345U).has_value());
}

// with_format re-decodes the word it is given, keeping the spec's index
TEST(stream_spec_rate, with_format_redecodes)
{
    StreamSpec spec{};
    spec.index = 3;
    auto const moved = with_format(spec, 0x020702200200C000ULL);
    EXPECT_EQ(moved.index, uint16_t{3});
    EXPECT_EQ(moved.format.sample_rate_hz, 96'000U);
    EXPECT_EQ(moved.format.aaf_samples_per_frame, uint16_t{12});
}

}  // namespace

// The 16A's input (nb + ut) and output (nb + ut + sc) words are carried as DBS channels.
TEST(stream_spec_decode, am824_motu_16a_words_are_accepted)
{
    constexpr auto in = decode_stream_format(0x00A0040860000800ULL);
    static_assert(in.kind == StreamKind::am824);
    EXPECT_EQ(in.sample_rate_hz, 96'000U);
    EXPECT_EQ(in.channels, 8);
    constexpr auto out = decode_stream_format(0x00A0020870000800ULL);
    static_assert(out.kind == StreamKind::am824);
    EXPECT_EQ(out.sample_rate_hz, 48'000U);
    EXPECT_EQ(out.channels, 8);
    EXPECT_EQ(decode_stream_format(0x00A0060140000100ULL).kind, StreamKind::am824);  // 192 kHz, 1 ch
}

// The kit carries AM824 at any channel count whose frame fits the MTU (7 samples at 48 kHz: 1 to
// 52 channels); 0, or a frame past it, is other.
TEST(stream_spec_decode, am824_channel_counts_past_the_mtu_are_other)
{
    for (uint8_t ch = 0; ch <= 65; ++ch) {
        auto const f = decode_stream_format(0x00a0020040000000ULL | (uint64_t{ch} << 32U) | (uint64_t{ch} << 8U));
        bool const carried = ch >= 1 && ch <= 52;
        EXPECT_EQ(f.kind == StreamKind::am824, carried);
        EXPECT_EQ(f.channels, carried ? ch : 0);
    }
}

// Blocking, mixed-label, mismatched-DBS, non-AM824 event and unknown-rate words are refused.
TEST(stream_spec_decode, am824_blocking_mixed_and_odd_words_are_other)
{
    EXPECT_EQ(decode_stream_format(0x00A0020880000800ULL).kind, StreamKind::other);  // blocking
    EXPECT_EQ(decode_stream_format(0x00A0020800000800ULL).kind, StreamKind::other);  // neither b nor nb
    EXPECT_EQ(decode_stream_format(0x00A0020840020600ULL).kind, StreamKind::other);  // 2 IEC 60958 + 6 MBLA
    EXPECT_EQ(decode_stream_format(0x00A0020940000810ULL).kind, StreamKind::other);  // 8 MBLA + 1 MIDI
    EXPECT_EQ(decode_stream_format(0x00A0020840000600ULL).kind, StreamKind::other);  // DBS 8, 6 MBLA
    EXPECT_EQ(decode_stream_format(0x00A00A0840000800ULL).kind, StreamKind::other);  // FDF evt 1
    EXPECT_EQ(decode_stream_format(0x00A0070840000800ULL).kind, StreamKind::other);  // SFC 7
    EXPECT_EQ(decode_stream_format(0x00A0024140004100ULL).kind, StreamKind::other);  // 65 MBLA
}

//
// Redundant pairs - Milan v1.3 8.2, IEEE 1722.1-2021 Table 7-8
//

namespace {

constexpr uint64_t AAF_48K_2CH = 0x0205021800806000ULL;
constexpr uint64_t AAF_96K_2CH = 0x0207021800806000ULL;

/// A STREAM_OUTPUT on AVB_INTERFACE @p interface in @p format, with @p peers as its redundant_streams.
struct Output
{
    uint16_t interface{0};
    uint64_t format{AAF_48K_2CH};
    std::vector<uint16_t> peers{};
};

/// A blob with @p interfaces AVB_INTERFACE descriptors and @p outputs as STREAM_OUTPUT 0, 1, ...
auto pair_blob(uint16_t const interfaces, std::span<Output const> const outputs) -> std::vector<uint8_t>
{
    nanoavb::AemBlobWriter writer;
    for (size_t i = 0; i < outputs.size(); ++i) {
        atdecc::aem::DescriptorStream d{.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
        d.descriptor_index = static_cast<uint16_t>(i);
        d.current_format = ieee::Eui64{}.from_uint64(outputs[i].format);
        (void)d.push_stream_format(d.current_format);
        d.avb_interface_index = outputs[i].interface;
        (void)d.set_redundant_streams(outputs[i].peers);
        auto const octets = make_const_span(d).first(d.wire_size());
        writer.add(
            0, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, static_cast<uint16_t>(i), std::vector<uint8_t>(octets.begin(), octets.end()));
    }
    for (uint16_t i = 0; i < interfaces; ++i) {
        writer.add(0, atdecc::aem::DESCRIPTOR_AVB_INTERFACE, i, std::vector<uint8_t>(atdecc::aem::DescriptorAvbInterface::LENGTH));
    }
    return writer.write();
}

auto talker_specs_of(uint16_t const interfaces, std::span<Output const> const outputs) -> StatusValue<StreamSpecs>
{
    auto const blob = pair_blob(interfaces, outputs);  // the storage reads it in place: it outlives the lookups
    auto const storage = atdecc::aem::DescriptorStorage::create(blob);
    if (!storage) {
        return failure(storage.error());
    }
    return talker_stream_specs(*storage, 0);
}

auto refused(StatusValue<StreamSpecs> const& specs) -> bool
{
    return (!specs.has_value()) && (specs.error() == std::make_error_code(std::errc::invalid_argument));
}

}  // namespace

// A primary on AVB_INTERFACE 0 and its secondary on 1, each naming the other, in one format: a pair.
TEST(stream_spec_redundancy, a_pair_names_each_other_across_the_two_interfaces)
{
    std::array<Output, 3> const outputs{
        Output{.interface = 0, .peers = {1}}, Output{.interface = 1, .peers = {0}}, Output{.interface = 0}};
    auto const specs = talker_specs_of(2, outputs);
    EXPECT_TRUE(specs.has_value());
    if ((!specs) || (specs->size() != 3)) {
        EXPECT_TRUE(false);
        return;
    }
    EXPECT_TRUE((*specs)[0].redundant_peer == std::optional<uint16_t>{1});
    EXPECT_TRUE((*specs)[1].redundant_peer == std::optional<uint16_t>{0});
    EXPECT_EQ((*specs)[1].avb_interface_index, 1);
    EXPECT_FALSE((*specs)[2].redundant_peer.has_value());
}

// A model whose pairs are not pairs is refused: one-sided, on one interface, in two formats, or naming no stream.
TEST(stream_spec_redundancy, a_pair_that_is_not_one_is_refused)
{
    std::array<Output, 2> const one_sided{Output{.interface = 0, .peers = {1}}, Output{.interface = 1}};
    std::array<Output, 2> const one_interface{Output{.interface = 0, .peers = {1}}, Output{.interface = 0, .peers = {0}}};
    std::array<Output, 2> const two_formats{
        Output{.interface = 0, .peers = {1}}, Output{.interface = 1, .format = AAF_96K_2CH, .peers = {0}}};
    std::array<Output, 1> const nobody{Output{.interface = 0, .peers = {5}}};
    EXPECT_TRUE(refused(talker_specs_of(2, one_sided)));
    EXPECT_TRUE(refused(talker_specs_of(2, one_interface)));
    EXPECT_TRUE(refused(talker_specs_of(2, two_formats)));
    EXPECT_TRUE(refused(talker_specs_of(2, nobody)));
}

// IEEE 1722.1-2021 7.2.6: avb_interface_index names an AVB_INTERFACE of the configuration. A model with none is
// not held to it.
TEST(stream_spec_redundancy, a_stream_on_an_interface_the_model_lacks_is_refused)
{
    std::array<Output, 2> const outputs{Output{.interface = 0, .peers = {1}}, Output{.interface = 1, .peers = {0}}};
    EXPECT_TRUE(refused(talker_specs_of(1, outputs)));
    EXPECT_TRUE(talker_specs_of(0, outputs).has_value());
    EXPECT_TRUE(talker_specs_of(2, outputs).has_value());
}

TEST(stream_spec_redundancy, check_redundant_pairs_takes_a_table_without_pairs)
{
    StreamSpecs specs{};
    specs.push_back(StreamSpec{.index = 0});
    specs.push_back(StreamSpec{.index = 1, .avb_interface_index = 1});
    EXPECT_TRUE(check_redundant_pairs(specs).has_value());
    specs[0].redundant_peer = 1;
    EXPECT_FALSE(check_redundant_pairs(specs).has_value());
    specs[1].redundant_peer = 0;
    EXPECT_TRUE(check_redundant_pairs(specs).has_value());
}

// The stream table holds MAX_ENTITY_STREAMS streams, the build's STATUSBAR_MAX_ENTITY_STREAMS (srp_capacity.hpp);
// a model with more is refused, not cut short.
TEST(stream_spec_capacity, a_table_of_max_entity_streams_loads_and_one_more_is_refused)
{
    std::vector<Output> outputs(MAX_ENTITY_STREAMS);
    auto const full = talker_specs_of(1, outputs);
    EXPECT_TRUE(full.has_value() && (full->size() == MAX_ENTITY_STREAMS));
    outputs.emplace_back();
    auto const over = talker_specs_of(1, outputs);
    EXPECT_TRUE((!over.has_value()) && (over.error() == std::make_error_code(std::errc::result_out_of_range)));
}

// A frame held for its departure has room for the largest AVTPDU the outputs on its interface send: the
// tones model's 8-channel 96 kHz AAF output (one sample of headroom) on its one interface, nothing on a
// second; the redundant bridge's on each of its two interfaces.
TEST(stream_spec_frames, a_held_frame_has_room_for_the_largest_its_interface_sends)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto const tones_blob = testdata("entity_audio_tones_aaf.bin");
    auto const tones = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{tones_blob});
    auto const tones_specs = talker_stream_specs(*tones, 0);
    EXPECT_TRUE(tones_specs.has_value());
    auto const per_interface = largest_talker_frames(*tones_specs, *tones, 0);
    EXPECT_EQ(per_interface[0], uint16_t{24 + (13 * 8 * 4)});
    EXPECT_EQ(per_interface[1], uint16_t{0});

    auto const bridge_blob = testdata("entity_am824_aaf_bridge_redundant.bin");
    auto const bridge = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{bridge_blob});
    auto const bridge_specs = talker_stream_specs(*bridge, 0);
    auto const both = largest_talker_frames(*bridge_specs, *bridge, 0);
    EXPECT_TRUE((both[0] > 0) && (both[1] > 0));
}

// AAF 48 kHz INT_32, 862 channels, 18 samples a frame: with the sample of headroom the frame is
// 24 + 4 x 862 x 19 = 65536 octets, one more than 16 bits say. It used to be reserved as 0.
constexpr uint64_t AAF_48K_862CH_18SPF = 0x02050220D7812000ULL;

TEST(stream_spec_frames, a_format_fits_when_its_kind_holds_its_channels_and_16_bits_its_frame)
{
    EXPECT_TRUE(stream_frame_fits(decode_stream_format(AAF_96K_INT32_8CH)));
    EXPECT_TRUE(stream_frame_fits(decode_stream_format(AM824_48K_8CH)));
    EXPECT_TRUE(stream_frame_fits(decode_stream_format(CRF_MILAN_48K)));
    EXPECT_TRUE(stream_frame_fits(StreamFormatFields{}));  // of no kind: no stream is made of it

    auto aaf = decode_stream_format(AAF_48K_862CH_18SPF);
    EXPECT_EQ(aaf.channels, uint16_t{862});
    EXPECT_FALSE(stream_frame_fits(aaf));
    aaf.channels = 861;  // 24 + 4 x 861 x 19 = 65460
    EXPECT_TRUE(stream_frame_fits(aaf));
    EXPECT_EQ(srp_max_frame_size(aaf), uint16_t{65460});

    // The ten bits of an AAF AVTPDU hold 1023 channels, the octet of an AM824 one 255.
    auto wide = decode_stream_format(AAF_96K_INT32_8CH);
    wide.aaf_samples_per_frame = 1;
    wide.channels = 1023;
    EXPECT_TRUE(stream_frame_fits(wide));
    wide.channels = 1024;
    EXPECT_FALSE(stream_frame_fits(wide));
    auto am824 = decode_stream_format(AM824_48K_8CH);
    am824.channels = 255;
    EXPECT_TRUE(stream_frame_fits(am824));
    am824.channels = 256;
    EXPECT_FALSE(stream_frame_fits(am824));
}

/// AAF_96K_INT32_8CH with @p channels channels.
constexpr auto aaf_96k_of(uint64_t const channels) noexcept -> uint64_t
{
    return (AAF_96K_INT32_8CH & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) | (channels << 22);
}

/// The stream table of a model of one stream of @p descriptor_type in the AAF format @p word, which it also lists.
auto table_of_one(uint16_t const descriptor_type, uint64_t const word) -> StatusValue<StreamSpecs>
{
    nanoavb::AemBlobWriter writer;
    atdecc::aem::DescriptorStream d{.descriptor_type = descriptor_type};
    d.current_format = ieee::Eui64{}.from_uint64(word);
    if (!d.push_stream_format(d.current_format)) {
        return failure(std::errc::not_enough_memory);
    }
    auto const octets = make_const_span(d).first(d.wire_size());
    writer.add(0, descriptor_type, 0, std::vector<uint8_t>(octets.begin(), octets.end()));
    auto const blob = writer.write();
    auto const storage = atdecc::aem::DescriptorStorage::create(blob);
    if (!storage) {
        return failure(storage.error());
    }
    return (descriptor_type == atdecc::aem::DESCRIPTOR_STREAM_INPUT) ? listener_stream_specs(*storage, 0)
                                                                     : talker_stream_specs(*storage, 0);
}

// A consumer of a stream input is told its channel by an octet. An input of 300 channels offered
// channel 256 as lane 0, over the stream's audio.
TEST(stream_spec_frames, a_stream_input_fits_when_each_of_its_channels_has_a_lane)
{
    auto format = decode_stream_format(aaf_96k_of(256));
    EXPECT_EQ(format.channels, uint16_t{256});
    EXPECT_TRUE(stream_input_fits(format));
    format.channels = 257;
    EXPECT_TRUE(stream_frame_fits(format));  // a stream output can be made of it
    EXPECT_FALSE(stream_input_fits(format));
    format.channels = 1024;  // more than an AAF AVTPDU says: no stream at all
    EXPECT_FALSE(stream_input_fits(format));
}

TEST(stream_spec_frames, a_model_with_a_stream_input_of_more_channels_than_lanes_is_refused)
{
    auto const widest = table_of_one(atdecc::aem::DESCRIPTOR_STREAM_INPUT, aaf_96k_of(256));
    EXPECT_TRUE(widest.has_value());
    EXPECT_TRUE(refused(table_of_one(atdecc::aem::DESCRIPTOR_STREAM_INPUT, aaf_96k_of(257))));
    // A stream output's channels are not given to consumers by lane: the same format is one it is in.
    EXPECT_TRUE(table_of_one(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, aaf_96k_of(257)).has_value());
}

TEST(stream_spec_frames, a_model_with_a_format_whose_frame_does_not_fit_is_refused)
{
    std::array const fits{Output{.format = AAF_96K_INT32_8CH}};
    EXPECT_TRUE(talker_specs_of(1, fits).has_value());
    std::array const current{Output{.format = AAF_48K_862CH_18SPF}};
    EXPECT_TRUE(refused(talker_specs_of(1, current)));

    // The same for a format the stream lists and is not in: a controller can set it.
    nanoavb::AemBlobWriter writer;
    atdecc::aem::DescriptorStream d{.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT};
    d.current_format = ieee::Eui64{}.from_uint64(AAF_96K_INT32_8CH);
    EXPECT_TRUE(d.push_stream_format(d.current_format));
    EXPECT_TRUE(d.push_stream_format(ieee::Eui64{}.from_uint64(AAF_48K_862CH_18SPF)));
    auto const octets = make_const_span(d).first(d.wire_size());
    writer.add(0, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, 0, std::vector<uint8_t>(octets.begin(), octets.end()));
    auto const blob = writer.write();
    auto const storage = atdecc::aem::DescriptorStorage::create(blob);
    EXPECT_TRUE(storage.has_value());
    EXPECT_TRUE(storage.has_value() && refused(talker_stream_specs(*storage, 0)));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_stream_spec_test)
