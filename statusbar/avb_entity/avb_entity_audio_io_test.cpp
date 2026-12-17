// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AVB Entity Audio I/O (dual-format AM824 + AAF) Unit Tests
///
/// Covers the two things specific to the dual entity:
///  - the AAF int32 data plane round-trips (serialize -> parse -> deserialize)
///    and recovers the input samples, mirroring the AM824 path;
///  - the entity builds from a dual-format descriptor blob (2 stream inputs +
///    2 stream outputs) and drives both talkers from process_audio().

#include "statusbar/avb_entity/avb_entity_audio_io.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_aem_children.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_tone_controls.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_refusal.hpp"
#include "statusbar/avtp/avtp_aaf.hpp"
#include "statusbar/avtp/avtp_aaf_stream_input.hpp"
#include "statusbar/avtp/avtp_aaf_stream_output.hpp"
#include "statusbar/avtp/avtp_stream_format.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/buffer/stream_utils.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/nanoavb/nanoavb_test_support.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <limits>
#include <span>
#include <string_view>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;
using namespace statusbar::ieee;

namespace {

/// The media wake the gate is told in these tests: any instant, the grace
/// window is measured from it.
constexpr auto RAW_NOW = realtime::MonotonicRawClock::from_ns(1'000'000'000);
/// The reactor's time these tests tell the entity: any instant will do, none is read from a clock.
constexpr auto SM_NOW = sm::TimePoint{std::chrono::seconds{100}};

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

// Dual-format descriptor blob (committed fixture; source: examples/dual.json).
auto entity_audio_bin_path() -> std::filesystem::path
{
    return std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_audio.bin";
}

/// @p blob with the first AUDIO_CLUSTER of its STREAM_PORT_INPUT 0 given @p channels channels.
auto with_first_cluster_channels(std::vector<uint8_t> blob, uint16_t const channels) -> std::vector<uint8_t>
{
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{blob});
    auto const port = load_descriptor<atdecc::aem::DescriptorStreamPort>(*storage, 0, atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 0);
    auto const cluster = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER, port->base_cluster.get());
    auto const at =
        static_cast<size_t>(cluster->data() - blob.data()) + offsetof(atdecc::aem::DescriptorAudioCluster, channel_count);
    span_store(std::span<uint8_t>{blob}.subspan(at, 2), ieee::doublet_t{channels});
    return blob;
}

auto make_config_with_blob(std::vector<uint8_t> blob) -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig config{};
    config.entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    config.entity_model_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    config.descriptor_storage_blob = std::move(blob);
    // The ACMP tests below drive the classic 1722.1 listener (CONNECT_RX
    // relayed as CONNECT_TX); the Milan listener has its own tests.
    config.descriptor_storage_blob = nanoavb::with_classic_profile(config.descriptor_storage_blob);
    // The interface's address is told, so creating the entity asks the system for nothing.
    config.interface_mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    // No sensor of the host the test runs on is read: a test of the readings names files of its own.
    config.sensors_hwmon.clear();
    config.sensors_cpu_times.clear();
    return config;
}

// Build a controller CONNECT_RX_COMMAND addressed at this entity's listener.
auto make_connect_rx(Eui64 talker_id, uint16_t talker_uid, Eui64 listener_id, uint16_t listener_uid, uint16_t seq = 1)
    -> atdecc::AcmpCommandResponse
{
    atdecc::AcmpCommandResponse cmd{};
    cmd.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND);
    cmd.talker_entity_id = talker_id;
    cmd.talker_unique_id = talker_uid;
    cmd.listener_entity_id = listener_id;
    cmd.listener_unique_id = listener_uid;
    cmd.sequence_id = seq;
    return cmd;
}

// The ENTITY descriptor as a controller's READ_DESCRIPTOR reads it.
auto served_entity(AvbEntityAudioIO& entity) -> atdecc::aem::DescriptorEntity
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, 12);
    std::array<uint8_t, 8> const cmd{0, 0, 0, 0, 0, 0, 0, 0};  // config 0, ENTITY (type 0), index 0
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> buf{};
    auto const resp = entity.components().aem_handler.handle_command(header, cmd, buf);
    atdecc::aem::DescriptorEntity desc{};
    constexpr size_t hdr = atdecc::aem::AemReadDescriptorResponsePayload::LENGTH;
    if (resp.status == atdecc::AEM_STATUS_SUCCESS && resp.size > hdr) {
        span_load_padded(desc, std::span<uint8_t const>{buf.data() + hdr, resp.size - hdr});
    }
    return desc;
}

}  // namespace

//
// AAF int32 data-plane round-trip (no network, no blob)
//

TEST(audio_io_aaf, int32_roundtrip_recovers_samples)
{
    constexpr uint16_t kChannels = 8;
    constexpr uint16_t kSamples = 6;
    constexpr uint8_t kDepth = 32;

    avtp::AafStreamOutputContext out{
        avtp::StreamId{}, avtp::AafFormat::int_32bit, avtp::AafSampleRate::rate_96_khz, kChannels, kDepth, 2'000'000};

    // Distinct constant per channel, well inside [-1, 1].
    std::array<float, kChannels> in_vals{};
    for (uint16_t ch = 0; ch < kChannels; ++ch) {
        in_vals[ch] = -0.9F + (static_cast<float>(ch) * 0.2F);
    }

    std::array<uint8_t, 1024> frame{};
    avtp::AafPdu pdu{};
    auto payload = std::span<uint8_t>{frame}.subspan(avtp::AafPdu::HEADER_LENGTH);
    size_t const n = avtp::aaf_stream_serialize(out, pdu, payload, kSamples, 1'000'000, [&](uint8_t ch, std::span<float> dest) {
        for (auto& d : dest) {
            d = in_vals[ch];
        }
    });
    EXPECT_EQ(n, static_cast<size_t>(kSamples) * kChannels * 4U);

    span_store(std::span<uint8_t>{frame}.first(avtp::AafPdu::HEADER_LENGTH), pdu);
    size_t const frame_len = avtp::AafPdu::HEADER_LENGTH + n;
    std::span<uint8_t const> const packet{frame.data(), frame_len};

    // Frame must be recognizable as AAF on the wire.
    EXPECT_EQ(frame[0], avtp::AvtpSubtype::aaf);

    auto parsed = avtp::aaf_parse_header(packet);
    EXPECT_TRUE(parsed.has_value());

    auto const audio = avtp::aaf_get_audio_payload(packet);
    avtp::AafStreamInputContext in{avtp::AafFormat::int_32bit, avtp::AafSampleRate::rate_96_khz, kChannels, kDepth};

    std::array<float, kChannels> recovered{};
    bool count_ok = true;
    avtp::aaf_stream_deserialize(
        in, *parsed, audio, 1'000'000, [&](uint8_t ch, std::span<float> s, uint64_t /*pts*/, uint64_t /*period*/) {
            if (s.size() != kSamples) {
                count_ok = false;
            }
            if ((ch < kChannels) && (!s.empty())) {
                recovered[ch] = s[0];
            }
        });

    EXPECT_TRUE(count_ok);
    for (uint16_t ch = 0; ch < kChannels; ++ch) {
        EXPECT_TRUE(std::abs(recovered[ch] - in_vals[ch]) < 1.0e-4F);
    }
}

TEST(audio_io_aaf, format_constants)
{
    EXPECT_EQ(AvbEntityAudioIO::AAF_FORMAT, avtp::AafFormat::int_32bit);
    EXPECT_EQ(AvbEntityAudioIO::AAF_BIT_DEPTH, 32U);
    EXPECT_EQ(AvbEntityAudioIO::SAMPLE_RATE, 96000U);
    EXPECT_EQ(AvbEntityAudioIO::SAMPLES_PER_PACKET, 12U);
    EXPECT_EQ(AvbEntityAudioIO::AM824_STREAM_INDEX, 0U);
    EXPECT_EQ(AvbEntityAudioIO::AAF_STREAM_INDEX, 1U);
    // CRF media clock is the Milan 48 kHz reference (48/96 kHz clients lock to it);
    // it must divide the audio sample rate so each CRF event spans a whole number
    // of audio samples (96000/48000 = 2).
    EXPECT_EQ(AvbEntityAudioIO::CRF_BASE_FREQUENCY, 48000U);
    EXPECT_EQ(AvbEntityAudioIO::SAMPLE_RATE % AvbEntityAudioIO::CRF_BASE_FREQUENCY, 0U);
}

//
// Entity construction from the dual-format blob
//

// The model has 8 channels of int32: an ingest packet holds 4096 octets, 128 frames, and an egress
// slot 1536 octets, 48 frames.
TEST(audio_io_create, a_tunnel_whose_packets_do_not_fit_is_refused)
{
    auto const blob = load_file(entity_audio_bin_path());
    struct Case
    {
        bool ingest;
        bool egress;
        uint16_t frames;
        bool made;
    };
    for (auto const& c :
         {Case{true, false, 44, true},
          Case{true, false, 128, true},
          Case{true, false, 129, false},
          Case{true, false, 1023, false},
          Case{false, true, 48, true},
          Case{false, true, 49, false},
          Case{true, true, 48, true},
          Case{true, true, 128, false},
          Case{false, false, 1023, true}}) {
        auto config = make_config_with_blob(blob);
        config.udptun_enable = c.ingest;
        config.udptun_egress = c.egress;
        config.udptun_frames_per_packet = c.frames;
        auto const result = AvbEntityAudioIO::create(std::move(config));
        EXPECT_EQ(result.has_value(), c.made);
        EXPECT_TRUE(c.made || (result.error() == std::make_error_code(std::errc::message_size)));
    }
}

// The plan is shared with kinds of entity that have no tunnel, so it plans a model whatever tunnel the
// configuration asks for. The kind that has a tunnel asks udptun_refusal() of the plan.
TEST(audio_io_create, the_plan_says_nothing_of_a_tunnel_and_the_refusal_names_why)
{
    auto config = make_config_with_blob(load_file(entity_audio_bin_path()));
    config.udptun_enable = true;
    config.udptun_frames_per_packet = 1023;
    auto const storage = checked_audio_storage(config);
    EXPECT_TRUE(storage.has_value());
    if (!storage.has_value()) {
        return;
    }
    auto const plan = plan_audio_io(config, *storage);
    EXPECT_TRUE(plan.has_value());
    if (!plan.has_value()) {
        return;
    }
    EXPECT_TRUE(udptun_refusal(config, plan->channels, plan->sample_rate_hz) == std::optional{std::errc::message_size});
    config.udptun_frames_per_packet = 44;
    EXPECT_TRUE(udptun_refusal(config, plan->channels, plan->sample_rate_hz) == std::nullopt);
    config.udptun_redundant = true;
    config.udptun_temporal_shift_ms = -1;
    EXPECT_TRUE(udptun_refusal(config, plan->channels, plan->sample_rate_hz) == std::optional{std::errc::invalid_argument});
    config.udptun_enable = false;
    EXPECT_TRUE(udptun_refusal(config, plan->channels, plan->sample_rate_hz) == std::nullopt);
}

// The model's input port is eight clusters of one channel. Its AM824 stream sends the count in an
// octet, its AAF stream in ten bits, and the format holds it in 16.
TEST(audio_io_create, a_model_with_more_channels_than_its_streams_can_say_is_refused)
{
    auto const blob = load_file(entity_audio_bin_path());
    EXPECT_TRUE(AvbEntityAudioIO::create(make_config_with_blob(with_first_cluster_channels(blob, 1))).has_value());
    // 256 channels went out as 0 on the AM824 stream, 300 as 44, and 65537 opened streams of 1.
    for (uint16_t const first : {uint16_t{249}, uint16_t{293}, uint16_t{1017}, uint16_t{65530}}) {
        auto const result = AvbEntityAudioIO::create(make_config_with_blob(with_first_cluster_channels(blob, first)));
        EXPECT_FALSE(result.has_value());
        EXPECT_TRUE((!result.has_value()) && (result.error() == std::make_error_code(std::errc::invalid_argument)));
    }
}

TEST(audio_io_create, a_redundant_copy_whose_shift_is_out_of_range_is_refused)
{
    auto const blob = load_file(entity_audio_bin_path());
    AvbEntityAudioIOConfig plain{};
    plain.udptun_temporal_shift_ms = -5;
    EXPECT_TRUE(udptun_redundancy_fits(plain));  // no ingest, no copy: the shift is not used
    plain.udptun_enable = true;
    EXPECT_TRUE(udptun_redundancy_fits(plain));
    plain.udptun_redundant = true;
    EXPECT_FALSE(udptun_redundancy_fits(plain));
    plain.udptun_enable = false;
    EXPECT_TRUE(udptun_redundancy_fits(plain));

    for (int64_t const shift_ms : {int64_t{-5}, int64_t{-1}, int64_t{10'001}, int64_t{9'223'372'036'854'776}}) {
        auto config = make_config_with_blob(blob);
        config.udptun_enable = true;
        config.udptun_redundant = true;
        config.udptun_temporal_shift_ms = shift_ms;
        auto const result = AvbEntityAudioIO::create(std::move(config));
        EXPECT_FALSE(result.has_value());
        EXPECT_TRUE((!result.has_value()) && (result.error() == std::make_error_code(std::errc::invalid_argument)));
    }
    auto config = make_config_with_blob(blob);
    config.udptun_enable = true;
    config.udptun_redundant = true;
    config.udptun_temporal_shift_ms = 10'000;
    EXPECT_TRUE(AvbEntityAudioIO::create(std::move(config)).has_value());
}

TEST(audio_io_create, tunnel_packets_fit_when_each_part_asked_for_can_hold_them)
{
    AvbEntityAudioIOConfig config{};
    // No tunnel asked for: any entity fits.
    EXPECT_TRUE(udptun_packets_fit(config, 8, 96'000));
    EXPECT_TRUE(udptun_packets_fit(config, 70'000, 96'000));
    // The default of 44 frames: an ingest takes 23 channels and not 24, an egress 8 and not 9.
    config.udptun_enable = true;
    EXPECT_TRUE(udptun_packets_fit(config, 23, 96'000));
    EXPECT_FALSE(udptun_packets_fit(config, 24, 96'000));
    EXPECT_FALSE(udptun_packets_fit(config, 65'537, 96'000));  // not taken as 1 channel
    EXPECT_FALSE(udptun_packets_fit(config, 0, 96'000));
    EXPECT_FALSE(udptun_packets_fit(config, 8, 0));
    config.udptun_egress = true;
    EXPECT_TRUE(udptun_packets_fit(config, 8, 96'000));
    EXPECT_FALSE(udptun_packets_fit(config, 9, 96'000));
    config.udptun_enable = false;
    EXPECT_FALSE(udptun_packets_fit(config, 65'544, 96'000));  // not taken as 8 channels
    // No count of frames named: the ingest makes packets of 48, the egress looks for 44.
    config.udptun_frames_per_packet = 0;
    EXPECT_TRUE(udptun_packets_fit(config, 8, 96'000));
    EXPECT_FALSE(udptun_packets_fit(config, 9, 96'000));
}

TEST(audio_io_create, dual_blob_succeeds)
{
    auto blob = load_file(entity_audio_bin_path());
    EXPECT_TRUE(blob.size() > 0);
    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());
}

// The configured serial_number is served in the ENTITY descriptor (IEEE 1722.1-2021 Clause 7.2.1),
// the blob's without one; the model ID is the configured one either way.
TEST(audio_io_create, the_configured_serial_number_is_served)
{
    auto const blob = load_file(entity_audio_bin_path());
    auto const authored = AvbEntityAudioIO::create(make_config_with_blob(blob));
    auto config = make_config_with_blob(blob);
    config.serial_number = "SGH733SYJ3";
    auto const configured = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(authored.has_value() && configured.has_value());
    if (!authored || !configured) {
        return;
    }
    auto const served = served_entity(**configured);
    EXPECT_EQ(served.serial_number.as_string_view(), std::string_view{"SGH733SYJ3"});
    EXPECT_EQ(served.entity_model_id, served_entity(**authored).entity_model_id);
    EXPECT_NE(served_entity(**authored).serial_number.as_string_view(), std::string_view{"SGH733SYJ3"});
}

// A told interface address names the talker streams, whatever the system has under the interface's name.
TEST(audio_io_create, talker_stream_ids_follow_the_told_interface_address)
{
    auto config = make_config_with_blob(load_file(entity_audio_bin_path()));
    ieee::Eui48 const told = config.interface_mac.value_or(ieee::Eui48{});
    auto const result = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(result.has_value());
    if (!result) {
        return;
    }
    auto const* stream = (*result)->components().acmp_talker.get_stream(0);
    EXPECT_TRUE(stream != nullptr);
    EXPECT_TRUE(stream != nullptr && stream->stream_id == stream_id_for(told, 0));
}

TEST(audio_io_create, empty_blob_fails)
{
    auto result = AvbEntityAudioIO::create(make_config_with_blob({}));
    EXPECT_FALSE(result.has_value());
}

TEST(audio_io_create, a_crf_cadence_fits_when_a_stream_can_have_it)
{
    AvbEntityAudioIOConfig config{};
    EXPECT_TRUE(crf_cadence_fits(config));  // the Milan cadence: interval 96, 1 timestamp
    for (uint16_t const timestamps : {uint16_t{0}, uint16_t{65}, uint16_t{255}, uint16_t{256}, uint16_t{300}, uint16_t{65535}}) {
        config.crf_timestamps_per_packet = timestamps;
        EXPECT_FALSE(crf_cadence_fits(config));
    }
    for (uint16_t const timestamps : {uint16_t{1}, uint16_t{2}, uint16_t{64}}) {
        config.crf_timestamps_per_packet = timestamps;
        EXPECT_TRUE(crf_cadence_fits(config));
    }
    for (uint16_t const interval : {uint16_t{0}, uint16_t{4096}, uint16_t{65535}}) {
        config.crf_timestamp_interval = interval;
        EXPECT_FALSE(crf_cadence_fits(config));
    }
    for (uint16_t const interval : {uint16_t{1}, uint16_t{96}, uint16_t{4095}}) {
        config.crf_timestamp_interval = interval;
        EXPECT_TRUE(crf_cadence_fits(config));
    }
}

TEST(audio_io_create, a_crf_cadence_no_stream_can_have_is_refused_and_not_cut_to_fit)
{
    auto const blob = load_file(entity_audio_bin_path());
    // 300 timestamps in a PDU used to become 44, and 256 none at all.
    for (uint16_t const timestamps : {uint16_t{0}, uint16_t{65}, uint16_t{256}, uint16_t{300}}) {
        auto config = make_config_with_blob(blob);
        config.crf_timestamps_per_packet = timestamps;
        auto const result = AvbEntityAudioIO::create(std::move(config));
        EXPECT_FALSE(result.has_value());
        EXPECT_TRUE((!result.has_value()) && (result.error() == std::make_error_code(std::errc::invalid_argument)));
    }
    auto wide = make_config_with_blob(blob);
    wide.crf_timestamp_interval = 4096;
    EXPECT_FALSE(AvbEntityAudioIO::create(std::move(wide)).has_value());

    auto most = make_config_with_blob(blob);
    most.crf_timestamps_per_packet = MAX_CRF_TIMESTAMPS_PER_PACKET;
    most.crf_timestamp_interval = MAX_CRF_TIMESTAMP_INTERVAL;
    EXPECT_TRUE(AvbEntityAudioIO::create(std::move(most)).has_value());
}

TEST(audio_io_udptun, redundancy_bit_is_collision_proof_and_owlm_maskable)
{
    // The tunnel redundancy flag bit must (1) be a single bit, (2) live in the
    // EUI-64 middle bytes b3/b4 that owlm_analyze masks when grouping primary +
    // redundant into one logical sender, and (3) yield a DISTINCT redundant id for
    // ANY entity_id — including ones whose MAC half has that region set. (The old
    // 1<<23 was in the NIC half: it could equal a set MAC bit -> redundant == primary
    // -> every packet mis-tagged redundant, AND it was outside owlm's mask -> the two
    // copies would split into different pair_ids. This pins both invariants.)
    constexpr uint64_t BIT = AvbEntityAudioIO::UDPTUN_REDUN_BIT;
    constexpr uint64_t MID = AvbEntityAudioIO::OWLM_PAIR_MASK_MIDBYTES;  // b3/b4 owlm zeroes
    EXPECT_EQ(BIT & (BIT - 1), uint64_t{0});                             // exactly one bit
    EXPECT_EQ(BIT & ~MID, uint64_t{0});                                  // inside owlm's masked middle bytes
    for (uint64_t const eid :
         {0x020000fffedfd196ULL,              // node-a (b4 = 0xFE)
          0x020000fffee01360ULL,              // node-e
          0xFFFFFFFFFFFFFFFFULL}) {           // adversarial: every bit set
        uint64_t const primary = eid & ~BIT;  // entity force-clears the flag
        uint64_t const redundant = primary | BIT;
        EXPECT_EQ(primary & BIT, uint64_t{0});        // primary: flag clear
        EXPECT_EQ(redundant & BIT, BIT);              // redundant: flag set
        EXPECT_NE(primary, redundant);                // always distinct on the wire
        EXPECT_EQ(primary & ~MID, redundant & ~MID);  // same owlm pair_id (mask b3/b4)
    }
}

TEST(audio_io_model, declares_streams_and_ports)
{
    // The symbol-aware entity serves descriptors straight from the .aem blob, so
    // verify the fixture's shape via the DescriptorStorage (the source of truth).
    auto blob = load_file(entity_audio_bin_path());
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    auto const count = [&](uint16_t type) -> size_t {
        size_t n = 0;
        while (storage->get_descriptor(0, type, static_cast<uint16_t>(n)).has_value()) {
            ++n;
        }
        return n;
    };
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_STREAM_INPUT), 3u);   // AM824 + AAF + CRF media-clock input
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT), 3u);  // AM824 + AAF + CRF media clock
    // Two stream ports each way, each of eight one-channel clusters (Milan
    // v1.3 5.3.3.8). An output port has one map; an input port has none, its
    // mappings being dynamic (5.3.3.7).
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER), 32u);
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_AUDIO_MAP), 2u);
}

// Milan v1.3 6.5: a Stream Input that supports one Base format at a rate supports all of them, and the model's
// AAF input lists its format as "up to" its channels. This entity opens the input from fields alone, and what it
// opens takes each of the five Base channel counts of the format the model has in force.
TEST(audio_io_model, the_aaf_input_this_entity_opens_takes_every_base_channel_count_of_its_models_format)
{
    auto blob = load_file(entity_audio_bin_path());
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    auto const desc = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_STREAM_INPUT, AvbEntityAudioIO::AAF_STREAM_INDEX);
    EXPECT_TRUE(desc.has_value());
    if (!desc.has_value()) {
        return;
    }
    // Read here: desc is a view into the blob, and the blob is the entity's from the next line on.
    atdecc::aem::DescriptorStream input{};
    span_load_padded(input, *desc);
    uint64_t const in_force = input.current_format.to_uint64();
    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());
    if (!result.has_value()) {
        return;
    }

    auto const& specs = (*result)->listener_specs();
    auto const* const opened = std::ranges::find(specs, AvbEntityAudioIO::AAF_STREAM_INDEX, &StreamSpec::index);
    EXPECT_TRUE(opened != specs.end());
    if (opened == specs.end()) {
        return;
    }
    for (uint64_t const channels : {1U, 2U, 4U, 6U, 8U}) {
        uint64_t const word = (in_force & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) | (channels << 22);
        EXPECT_TRUE(aaf_input_can_take(opened->format, word));
    }
}

// The entity takes its streams from its model, each at the model's index and in the entity's own format for
// the stream's kind. The model it ships with gives AM824 at 0, AAF at 1 and CRF at 2, each way.
TEST(audio_io_model, the_entity_runs_the_streams_of_its_model_at_the_models_indexes)
{
    auto result = AvbEntityAudioIO::create(make_config_with_blob(load_file(entity_audio_bin_path())));
    EXPECT_TRUE(result.has_value());
    if (!result.has_value()) {
        return;
    }
    auto const& specs = (*result)->listener_specs();
    EXPECT_EQ(specs.size(), size_t{3});
    if (specs.size() != 3) {
        return;
    }
    EXPECT_EQ(specs[0].index, AvbEntityAudioIO::AM824_STREAM_INDEX);
    EXPECT_TRUE(specs[0].format.kind == StreamKind::am824);
    EXPECT_EQ(specs[1].index, AvbEntityAudioIO::AAF_STREAM_INDEX);
    EXPECT_TRUE(specs[1].format.kind == StreamKind::aaf);
    EXPECT_EQ(specs[2].index, AvbEntityAudioIO::CRF_INPUT_STREAM_INDEX);
    EXPECT_TRUE(specs[2].format.kind == StreamKind::crf);
    for (auto const& spec : specs) {
        EXPECT_EQ(spec.format.sample_rate_hz, AvbEntityAudioIO::SAMPLE_RATE);
        EXPECT_EQ(spec.format_word, uint64_t{0});  // the entity's own format, from fields alone
    }
    EXPECT_TRUE((*result)->crf_clock_source_index().has_value());
    EXPECT_EQ(*(*result)->crf_clock_source_index(), uint16_t{2});
}

// examples/audio-aaf.json is the entity's model with no AM824 stream: an AAF and a CRF stream each way, and one
// stream port each way. The entity made from it runs those streams where that model has them, AAF at 0 and CRF at
// 1; its AAF input takes the five Base channel counts (Milan v1.3 6.5); and the clock source behind its CRF input
// is the model's second.
TEST(audio_io_model, the_model_with_no_am824_stream_makes_an_aaf_and_crf_entity)
{
    auto const path = std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_audio_aaf.bin";
    auto blob = load_file(path);
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    auto const count = [&](uint16_t type) -> size_t {
        size_t n = 0;
        while (storage->get_descriptor(0, type, static_cast<uint16_t>(n)).has_value()) {
            ++n;
        }
        return n;
    };
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_STREAM_INPUT), 2u);
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT), 2u);
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT), 1u);
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT), 1u);
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER), 16u);
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_AUDIO_MAP), 1u);  // the output port's; the input port's mappings are dynamic
    EXPECT_EQ(count(atdecc::aem::DESCRIPTOR_CLOCK_SOURCE), 2u);

    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());
    if (!result.has_value()) {
        return;
    }
    auto const& entity = **result;
    auto const& specs = entity.listener_specs();
    EXPECT_EQ(specs.size(), size_t{2});
    if (specs.size() != 2) {
        return;
    }
    EXPECT_EQ(specs[0].index, uint16_t{0});
    EXPECT_TRUE(specs[0].format.kind == StreamKind::aaf);
    EXPECT_EQ(specs[1].index, uint16_t{1});
    EXPECT_TRUE(specs[1].format.kind == StreamKind::crf);
    for (uint64_t const channels : {1U, 2U, 4U, 6U, 8U}) {
        uint64_t const word = (0x020702200200C000ULL & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) | (channels << 22);
        EXPECT_TRUE(aaf_input_can_take(specs[0].format, word));
    }
    EXPECT_TRUE(entity.crf_clock_source_index().has_value());
    EXPECT_EQ(*entity.crf_clock_source_index(), uint16_t{1});
    EXPECT_EQ(entity.active_clock_source(), uint16_t{0});
    entity.print_state();  // with no AM824 stream to speak of
}

// examples/audio-tones-aaf.json has two AAF stream inputs and a CRF one. The first is the Milan input: its
// stream port has no AUDIO_MAP, so its mappings are dynamic (Milan v1.3 5.3.3.7), and it lists every Base
// channel count (6.5). The second is for a controller that reads a listener's channels from static maps
// alone: it lists its one eight-channel format, and has a stream port of its own whose AUDIO_MAP takes each
// channel of that stream to a cluster of that port. The CRF input is the third, and the clock source that
// follows it is located there.
TEST(audio_io_model, the_tones_model_has_a_milan_aaf_input_and_one_with_static_mappings)
{
    auto blob = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_audio_tones_aaf.bin");
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    auto const descriptor = [&](uint16_t const type, uint16_t const index) { return storage->get_descriptor(0, type, index); };
    EXPECT_TRUE(descriptor(atdecc::aem::DESCRIPTOR_STREAM_INPUT, 2).has_value());
    EXPECT_FALSE(descriptor(atdecc::aem::DESCRIPTOR_STREAM_INPUT, 3).has_value());
    EXPECT_TRUE(descriptor(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 1).has_value());
    EXPECT_FALSE(descriptor(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 2).has_value());

    atdecc::aem::DescriptorStream milan_input{};
    atdecc::aem::DescriptorStream static_input{};
    span_load_padded(milan_input, *descriptor(atdecc::aem::DESCRIPTOR_STREAM_INPUT, 0));
    span_load_padded(static_input, *descriptor(atdecc::aem::DESCRIPTOR_STREAM_INPUT, 1));
    EXPECT_TRUE(milan_input.current_format == static_input.current_format);  // AAF, 96 kHz, 8 channels, 32 bit
    EXPECT_EQ(milan_input.number_of_formats.get(), uint16_t{1});             // one "up to" eight channels
    EXPECT_EQ(static_input.number_of_formats.get(), uint16_t{1});            // eight channels and no other count
    EXPECT_FALSE(milan_input.stream_formats[0] == static_input.stream_formats[0]);

    atdecc::aem::DescriptorStreamPort milan_port{};
    atdecc::aem::DescriptorStreamPort static_port{};
    span_load_padded(milan_port, *descriptor(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 0));
    span_load_padded(static_port, *descriptor(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 1));
    EXPECT_EQ(milan_port.number_of_maps.get(), uint16_t{0});
    EXPECT_EQ(milan_port.number_of_clusters.get(), uint16_t{8});
    EXPECT_EQ(static_port.number_of_maps.get(), uint16_t{1});
    EXPECT_EQ(static_port.number_of_clusters.get(), uint16_t{8});
    EXPECT_EQ(static_port.base_cluster.get(), uint16_t{8});  // its own clusters, after the Milan port's

    atdecc::aem::DescriptorAudioMap map{};
    span_load_padded(map, *descriptor(atdecc::aem::DESCRIPTOR_AUDIO_MAP, static_port.base_map.get()));
    EXPECT_EQ(map.number_of_mappings.get(), uint16_t{8});
    for (uint16_t channel = 0; channel < 8; ++channel) {
        auto const& mapping = map.mappings.at(channel);
        EXPECT_EQ(mapping.mapping_stream_index.get(), uint16_t{1});
        EXPECT_EQ(mapping.mapping_stream_channel.get(), channel);
        EXPECT_EQ(mapping.mapping_cluster_offset.get(), channel);
        EXPECT_EQ(mapping.mapping_cluster_channel.get(), uint16_t{0});
    }

    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());
    if (!result.has_value()) {
        return;
    }
    auto const& entity = **result;
    EXPECT_EQ(entity.channels(), size_t{8});
    auto const& specs = entity.listener_specs();
    EXPECT_EQ(specs.size(), size_t{3});
    if (specs.size() != 3) {
        return;
    }
    EXPECT_TRUE((specs[0].index == 0) && (specs[0].format.kind == StreamKind::aaf));
    EXPECT_TRUE((specs[1].index == 1) && (specs[1].format.kind == StreamKind::aaf));
    EXPECT_TRUE((specs[2].index == 2) && (specs[2].format.kind == StreamKind::crf));
    EXPECT_TRUE(entity.crf_clock_source_index().has_value());
    EXPECT_EQ(*entity.crf_clock_source_index(), uint16_t{1});
    entity.print_state();  // with two AAF inputs to speak of
}

TEST(audio_io_model, crf_stream_output_is_milan_48k)
{
    // The CRF (STREAM_OUTPUT[2]) descriptor must advertise the exact Milan Clock
    // Reference Format (Milan v1.3 §7.3.1 Table 7.1): interval=96, 1 ts/pdu, pull=0,
    // base_frequency=48000 -> ATDECC format string 0x041060010000BB80. Anything else
    // (e.g. a 96 kHz base, or the right base with a wrong interval) is rejected by
    // Milan listeners as UNSUPPORTED_FORMAT. This pins the fixture so it cannot drift.
    auto blob = load_file(entity_audio_bin_path());
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    auto const desc = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, AvbEntityAudioIO::CRF_STREAM_INDEX);
    EXPECT_TRUE(desc.has_value());
    if (!desc.has_value()) {
        return;
    }
    atdecc::aem::DescriptorStream so{};
    span_load_padded(so, *desc);
    std::array<uint8_t, 8> const milan_crf{0x04, 0x10, 0x60, 0x01, 0x00, 0x00, 0xBB, 0x80};
    auto const fmt = so.current_format.span();
    EXPECT_EQ(fmt.size(), milan_crf.size());  // Eui64 span is 8 bytes
    bool bytes_match = fmt.size() == milan_crf.size();
    for (size_t i = 0; i < milan_crf.size(); ++i) {
        bytes_match = bytes_match && (fmt[i] == milan_crf[i]);
    }
    EXPECT_TRUE(bytes_match);  // CRF STREAM_OUTPUT format == Milan 0x041060010000BB80
}

TEST(audio_io_channels, extracts_8_channels)
{
    auto blob = load_file(entity_audio_bin_path());
    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());
    EXPECT_EQ((*result)->channels(), 8U);
}

TEST(audio_io_audio, process_audio_drives_both_formats)
{
    auto blob = load_file(entity_audio_bin_path());
    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());

    size_t callback_buffer_size = 0;
    (*result)->set_audio_callback([&](std::span<float> samples, size_t /*count*/) { callback_buffer_size = samples.size(); });

    auto const now = SM_NOW;
    (*result)->process_audio(now, RAW_NOW);  // not started: serialize is skipped, audio engine still runs
    EXPECT_EQ(callback_buffer_size, AvbEntityAudioIO::SAMPLES_PER_PACKET * 8U);
    EXPECT_FALSE((*result)->is_running());
}

// The entity tells its kit each wake's gPTP time: none before the first wake, then that wake's.
TEST(audio_io_audio, a_wake_tells_the_kit_its_gptp_time)
{
    auto blob = load_file(entity_audio_bin_path());
    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());
    if (!result.has_value()) {
        return;
    }
    EXPECT_FALSE((*result)->kit().last_gptp_wake().has_value());
    (*result)->process_audio(SM_NOW, RAW_NOW);
    auto const told = (*result)->kit().last_gptp_wake();
    auto const wake = MediaGptpClock::from_ns(SM_NOW.time_since_epoch().count());
    EXPECT_TRUE(told.has_value() && (*told >= wake) && (*told < (wake + std::chrono::milliseconds{1})));
}

TEST(audio_io_state, initial_state)
{
    auto blob = load_file(entity_audio_bin_path());
    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());
    EXPECT_FALSE((*result)->is_running());
    EXPECT_EQ((*result)->state_string(), "Start");
}

TEST(audio_io_print, print_state_does_not_crash)
{
    auto blob = load_file(entity_audio_bin_path());
    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());
    (*result)->print_state();
    EXPECT_FALSE((*result)->is_running());
}

//
// Talker-on-listener transmit gate (don't put a stream on the wire when no
// listener is ready/connected). Hardware-verified on node-a: gate on + no
// listener -> AM824/AAF tx=0; gate off -> tx climbs at the Class-A rate.
//

TEST(audio_io_gate, default_suppresses_all_talkers_without_listener)
{
    // Default config gates on listener readiness. Fresh entity has no MSRP
    // Listener Ready on any stream, so every talker
    // (AM824, AAF, CRF) must stay off the wire.
    auto blob = load_file(entity_audio_bin_path());
    auto config = make_config_with_blob(std::move(blob));
    EXPECT_TRUE(config.gate_talker_on_listener);  // gated by default
    auto result = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(result.has_value());

    EXPECT_FALSE((*result)->talker_should_transmit(AvbEntityAudioIO::AM824_STREAM_INDEX, RAW_NOW));
    EXPECT_FALSE((*result)->talker_should_transmit(AvbEntityAudioIO::AAF_STREAM_INDEX, RAW_NOW));
    EXPECT_FALSE((*result)->talker_should_transmit(AvbEntityAudioIO::CRF_STREAM_INDEX, RAW_NOW));
}

TEST(audio_io_gate, disabled_allows_all_talkers)
{
    // The escape hatch: --gate.talker_on_listener=false restores the legacy
    // link-up-driven unconditional transmit for every stream.
    auto blob = load_file(entity_audio_bin_path());
    auto config = make_config_with_blob(std::move(blob));
    config.gate_talker_on_listener = false;
    auto result = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(result.has_value());

    EXPECT_TRUE((*result)->talker_should_transmit(AvbEntityAudioIO::AM824_STREAM_INDEX, RAW_NOW));
    EXPECT_TRUE((*result)->talker_should_transmit(AvbEntityAudioIO::AAF_STREAM_INDEX, RAW_NOW));
    EXPECT_TRUE((*result)->talker_should_transmit(AvbEntityAudioIO::CRF_STREAM_INDEX, RAW_NOW));
}

//
// ACMP CONNECT_RX relay (regression guard).
//
// When a controller connects a remote talker (e.g. a third-party devices output) to this
// entity, it sends a CONNECT_RX_COMMAND to OUR listener; our listener must relay
// a CONNECT_TX_COMMAND to that talker, and on the talker's CONNECT_TX_RESPONSE
// answer the controller with CONNECT_RX_RESPONSE(Success) and mark the sink
// connected. Hardware symptom this guards against: a "connect the audio interface -> node-a"
// timing out because our listener never emitted the CONNECT_TX relay. The entity
// MUST construct a listener whose entity id matches what it advertises (so the
// listener_entity_id in the command matches) and whose stream count covers the
// AM824/AAF sink indices -- both verified end-to-end here against a real blob.
//

TEST(audio_io_acmp, connect_rx_relays_connect_tx_to_talker)
{
    auto blob = load_file(entity_audio_bin_path());
    auto config = make_config_with_blob(std::move(blob));
    Eui64 const listener_id = config.entity_id;  // what the entity advertises + targets
    auto result = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(result.has_value());

    auto& listener = (*result)->components().acmp_listener;
    // The listener must answer to the SAME id the entity advertises, else every
    // CONNECT_RX is silently dropped as "not for us".
    EXPECT_EQ(listener.entity_id(), listener_id);

    atdecc::AcmpCommandResponse captured{};
    bool relayed = false;
    nanoavb::AcmpListenerCallbacks cb;
    cb.tx_command = [&](atdecc::AcmpCommandResponse const& c) {
        captured = c;
        relayed = true;
        return true;
    };
    listener.set_callbacks(cb);
    // NOTE: deliberately NO listener.start() here -- the production entity never
    // starts the listener SM, relying on the SM engine's auto-UCT chain to leave
    // the initial Start state on the first received command. This reproduces the
    // exact production state so the first CONNECT_RX must NOT be silently dropped.

    Eui64 const talker_id{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0x11, 0x22, 0x33};  // remote talker (e.g. the audio interface)
    auto cmd = make_connect_rx(talker_id, 0, listener_id, AvbEntityAudioIO::AM824_STREAM_INDEX);
    auto const now = sm::TimePoint{};

    EXPECT_TRUE(listener.receive_controller_command(cmd, now));
    EXPECT_TRUE(relayed);
    EXPECT_EQ(captured.message_type(), atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    EXPECT_EQ(captured.talker_entity_id, talker_id);
    EXPECT_EQ(captured.listener_entity_id, listener_id);
    EXPECT_TRUE(listener.has_pending());
}

TEST(audio_io_acmp, connect_rx_relays_after_wire_parse)
{
    // Faithful to the on-wire dispatch path: a controller serializes CONNECT_RX to
    // the 56-byte L2 short form, and the entity span_loads an AcmpDu and rebuilds
    // the command via acmp_command_response_from_pdu before relaying. Guards a
    // serialize/parse regression that would silently drop the command on the wire
    // even though the in-memory SM relay (above) stays green.
    auto blob = load_file(entity_audio_bin_path());
    auto config = make_config_with_blob(std::move(blob));
    Eui64 const listener_id = config.entity_id;
    auto result = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(result.has_value());

    auto& listener = (*result)->components().acmp_listener;
    atdecc::AcmpCommandResponse captured{};
    bool relayed = false;
    nanoavb::AcmpListenerCallbacks cb;
    cb.tx_command = [&](atdecc::AcmpCommandResponse const& c) {
        captured = c;
        relayed = true;
        return true;
    };
    listener.set_callbacks(cb);
    listener.start();

    Eui64 const talker_id{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0x11, 0x22, 0x33};
    auto cmd = make_connect_rx(talker_id, 0, listener_id, AvbEntityAudioIO::AM824_STREAM_INDEX, 7);

    // Controller serializes to the wire; entity parses exactly as dispatch_frame does.
    std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> wire{};
    auto const bytes = atdecc::acmp_serialize_2016(cmd, wire);
    atdecc::AcmpDu pdu{};
    span_load(pdu, bytes);
    auto const parsed = atdecc::acmp_command_response_from_pdu(pdu);

    EXPECT_EQ(parsed.message_type(), atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND);
    EXPECT_EQ(parsed.listener_entity_id, listener_id);
    EXPECT_EQ(parsed.talker_entity_id, talker_id);

    EXPECT_TRUE(listener.receive_controller_command(parsed, sm::TimePoint{}));
    EXPECT_TRUE(relayed);
    EXPECT_EQ(captured.message_type(), atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    EXPECT_EQ(captured.talker_entity_id, talker_id);
    EXPECT_EQ(captured.sequence_id, 7);
}

TEST(audio_io_acmp, connect_rx_full_handshake_connects_sink)
{
    auto blob = load_file(entity_audio_bin_path());
    auto config = make_config_with_blob(std::move(blob));
    Eui64 const listener_id = config.entity_id;
    auto result = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(result.has_value());

    auto& listener = (*result)->components().acmp_listener;

    atdecc::AcmpCommandResponse to_controller{};
    bool responded = false;
    nanoavb::AcmpListenerCallbacks cb;
    cb.tx_command = [](atdecc::AcmpCommandResponse const&) { return true; };  // relay to talker (ignored here)
    cb.tx_response = [&](atdecc::AcmpCommandResponse const& resp) {
        to_controller = resp;
        responded = true;
        return true;
    };
    listener.set_callbacks(cb);
    listener.start();

    Eui64 const talker_id{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0x11, 0x22, 0x33};
    constexpr uint16_t kSink = AvbEntityAudioIO::AAF_STREAM_INDEX;
    auto cmd = make_connect_rx(talker_id, 0, listener_id, kSink);
    auto const now = sm::TimePoint{};
    EXPECT_TRUE(listener.receive_controller_command(cmd, now));
    EXPECT_TRUE(listener.has_pending());

    // Talker answers our relayed CONNECT_TX with success.
    atdecc::AcmpCommandResponse talker_resp{};
    talker_resp.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    talker_resp.set_status(atdecc::ACMP_STATUS_SUCCESS);
    talker_resp.talker_entity_id = talker_id;
    talker_resp.talker_unique_id = 0;
    talker_resp.listener_entity_id = listener_id;
    talker_resp.listener_unique_id = kSink;
    talker_resp.sequence_id = cmd.sequence_id;
    talker_resp.stream_dest_mac = ieee::Eui48{0x91, 0xE0, 0xF0, 0x00, 0x00, 0x01};

    EXPECT_TRUE(listener.receive_talker_response(talker_resp, now));
    EXPECT_TRUE(responded);
    EXPECT_EQ(to_controller.message_type(), atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE);
    EXPECT_EQ(to_controller.status(), atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_FALSE(listener.has_pending());
    EXPECT_TRUE(listener.is_connected(kSink));
}

//
// Media-clock source selection (kit phase 3c): the model authors three clock
// sources (Internal, InputStream@0, CRFInput = INPUT_STREAM at the CRF stream
// input); a controller's SET_CLOCK_SOURCE — via the real AECP command path —
// switches the entity's active rate source, and invalid selections leave it
// untouched. The CRF recovery itself is unit-tested in
// avb_entity_crf_clock_recovery_test.
//

// Milan v1.3 5.4.2.15, SET_CLOCK_SOURCE: as IEEE 1722.1-2021 7.4.23, the source chosen put in force.
TEST(audio_io_clocking, set_clock_source_switches_active_rate_source)
{
    auto blob = load_file(entity_audio_bin_path());
    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());
    auto& entity = **result;

    // The blob's CRF-input clock source resolved at create; default = Internal (0).
    EXPECT_TRUE(entity.crf_clock_source_index().has_value());
    EXPECT_EQ(*entity.crf_clock_source_index(), static_cast<uint16_t>(2));
    EXPECT_EQ(entity.active_clock_source(), static_cast<uint16_t>(0));

    auto const run_set = [&entity](uint16_t clock_source) -> uint8_t {
        atdecc::aem::AemClockSourcePayload const payload{
            .descriptor_type = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN,
            .descriptor_index = 0,
            .clock_source_index = clock_source,
            .reserved = 0};
        std::vector<uint8_t> body(atdecc::aem::AemClockSourcePayload::LENGTH, 0);
        span_store(std::span<uint8_t>{body}, payload);
        atdecc::AemDu header{};
        header.init_command(
            atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
        std::array<uint8_t, 128> out{};
        auto const resp = entity.components().aem_handler.handle_command(header, body, std::span<uint8_t>{out});
        return resp.status;
    };

    // The apply callback that flips active_clock_source_ registers in start()
    // (needs a network interface); the built-in's validate/store/reflect runs
    // regardless, which is what this exercises end-to-end over real AECP.
    EXPECT_EQ(run_set(2), atdecc::AEM_STATUS_SUCCESS);  // CRFInput: authored, accepted

    // Invalid selection: not one of the domain's authored sources.
    EXPECT_EQ(run_set(5), atdecc::AEM_STATUS_BAD_ARGUMENTS);
}

//
// Tone controls (avb_entity_tone_controls.hpp): a frequency and a gain CONTROL for each tone of the model,
// set by SET_CONTROL while the tone plays.
//

namespace {

auto testdata_blob(char const* const name) -> std::vector<uint8_t>
{
    return load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / name);
}

/// An entity played on told time: each wake one packet interval after the one before, none read from a clock.
struct TonePlayer
{
    AvbEntityAudioIO& entity;
    std::vector<float> heard{};
    sm::TimePoint time{SM_NOW};

    /// At least @p frames more frames of every channel, interleaved.
    auto play(size_t const frames) -> std::vector<float>
    {
        heard.clear();
        entity.set_audio_callback(
            [this](std::span<float> const samples, size_t) { heard.insert(heard.end(), samples.begin(), samples.end()); });
        while (heard.size() < (frames * entity.channels())) {
            entity.process_audio(time, RAW_NOW);
            time += std::chrono::microseconds{125};
        }
        return heard;
    }

    /// The next second of channel @p channel.
    auto second_of(size_t const channel) -> std::vector<float>
    {
        auto const all = play(AvbEntityAudioIO::SAMPLE_RATE);
        std::vector<float> one(AvbEntityAudioIO::SAMPLE_RATE);
        for (size_t i = 0; i < one.size(); ++i) {
            one[i] = all[(i * entity.channels()) + channel];
        }
        return one;
    }
};

/// The frequency of the tone in @p samples: its whole cycles, from the first rise through zero to the last.
auto tone_frequency(std::span<float const> const samples) -> double
{
    size_t rises = 0;
    size_t first = 0;
    size_t last = 0;
    for (size_t i = 1; i < samples.size(); ++i) {
        if ((samples[i - 1] < 0.0F) && (samples[i] >= 0.0F)) {
            first = rises == 0 ? i : first;
            last = i;
            ++rises;
        }
    }
    return rises < 2 ? 0.0 : static_cast<double>(rises - 1) * AvbEntityAudioIO::SAMPLE_RATE / static_cast<double>(last - first);
}

/// The peak amplitude of the sine in @p samples, from its mean square.
auto tone_amplitude(std::span<float const> const samples) -> double
{
    double sum = 0.0;
    for (float const s : samples) {
        sum += static_cast<double>(s) * static_cast<double>(s);
    }
    return std::sqrt(2.0 * sum / static_cast<double>(samples.size()));
}

/// Whether the tone in @p samples is at @p hz to a part in a thousand: what the oscillator's single precision gives.
auto plays_at(std::span<float const> const samples, double const hz) -> bool
{
    return std::abs(tone_frequency(samples) - hz) <= (hz * 0.001);
}

/// Whether the tone in @p samples has the peak amplitude @p amplitude to a part in a hundred.
auto as_loud_as(std::span<float const> const samples, double const amplitude) -> bool
{
    return std::abs(tone_amplitude(samples) - amplitude) <= (amplitude * 0.01);
}

/// A SET_CONTROL of CONTROL @p index to the one float @p value: the status the entity answers.
auto set_float_control(AvbEntityAudioIO& entity, uint16_t const index, float const value) -> uint8_t
{
    atdecc::aem::AemControlPayloadHeader const payload{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = index};
    std::vector<uint8_t> body(atdecc::aem::AemControlPayloadHeader::LENGTH + sizeof(float), 0);
    span_store(std::span<uint8_t>{body}, payload);
    span_store(
        std::span<uint8_t>{body}.subspan(atdecc::aem::AemControlPayloadHeader::LENGTH),
        ieee::quadlet_t{std::bit_cast<uint32_t>(value)});
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_CONTROL, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
    std::array<uint8_t, 128> out{};
    return entity.components().aem_handler.handle_command(header, body, std::span<uint8_t>{out}).status;
}

/// The one float a GET_CONTROL of CONTROL @p index answers; not a number when it answers anything else.
auto get_float_control(AvbEntityAudioIO& entity, uint16_t const index) -> float
{
    atdecc::aem::AemControlPayloadHeader const payload{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = index};
    std::vector<uint8_t> body(atdecc::aem::AemControlPayloadHeader::LENGTH, 0);
    span_store(std::span<uint8_t>{body}, payload);
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_CONTROL, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
    std::array<uint8_t, 128> out{};
    auto const response = entity.components().aem_handler.handle_command(header, body, std::span<uint8_t>{out});
    auto const values = std::span<uint8_t const>{out}.first(response.size).subspan(atdecc::aem::AemControlPayloadHeader::LENGTH);
    return tone_control_payload(values).value_or(std::numeric_limits<float>::quiet_NaN());
}

/// A SET_CONTROL of CONTROL @p index to the one octet @p value: the status the entity answers.
auto set_octet_control(AvbEntityAudioIO& entity, uint16_t const index, uint8_t const value) -> uint8_t
{
    atdecc::aem::AemControlPayloadHeader const payload{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = index};
    std::vector<uint8_t> body(atdecc::aem::AemControlPayloadHeader::LENGTH + 1, value);
    span_store(std::span<uint8_t>{body}.first(atdecc::aem::AemControlPayloadHeader::LENGTH), payload);
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_CONTROL, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
    std::array<uint8_t, 128> out{};
    return entity.components().aem_handler.handle_command(header, body, std::span<uint8_t>{out}).status;
}

/// The one octet a GET_CONTROL of CONTROL @p index answers; none when it answers anything else.
auto get_octet_control(AvbEntityAudioIO& entity, uint16_t const index) -> std::optional<uint8_t>
{
    atdecc::aem::AemControlPayloadHeader const payload{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = index};
    std::vector<uint8_t> body(atdecc::aem::AemControlPayloadHeader::LENGTH, 0);
    span_store(std::span<uint8_t>{body}, payload);
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_CONTROL, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
    std::array<uint8_t, 128> out{};
    auto const response = entity.components().aem_handler.handle_command(header, body, std::span<uint8_t>{out});
    auto const values = std::span<uint8_t const>{out}.first(response.size).subspan(atdecc::aem::AemControlPayloadHeader::LENGTH);
    return values.size() == 1 ? std::optional{values[0]} : std::nullopt;
}

/// Whether @p samples are silence: a tone at 0 amplitude, to what single precision leaves of one.
auto is_silent(std::span<float const> const samples) -> bool
{
    return tone_amplitude(samples) < 1e-6;
}

/// CONTROL indexes in examples/audio-tones-aaf.json. The configuration's own come first: IDENTIFY is 0.
/// Then the two of its Host block, the host's readings: the temperatures are 1 and the usage of the CPUs
/// is 2. Then the audio unit's blocks': tone n's frequency, gain and mute (n from 1), from CONTROL 3 on.
constexpr uint16_t TEMPERATURE_CONTROL = 1;
constexpr uint16_t CPU_USAGE_CONTROL = 2;
constexpr auto frequency_control(uint16_t const n) -> uint16_t
{
    return static_cast<uint16_t>(3 * n);
}
constexpr auto gain_control(uint16_t const n) -> uint16_t
{
    return static_cast<uint16_t>((3 * n) + 1);
}
constexpr auto mute_control(uint16_t const n) -> uint16_t
{
    return static_cast<uint16_t>((3 * n) + 2);
}

/// CONTROL_BLOCK indexes there: the configuration's Host block is 0, and tone n's block, the audio
/// unit's, is n.
constexpr uint16_t HOST_BLOCK = 0;
constexpr auto tone_block(uint16_t const n) -> uint16_t
{
    return n;
}

}  // namespace

// examples/audio-tones-aaf.json groups the three controls of each tone in a CONTROL_BLOCK of the tone's name
// (IEEE 1722.1-2021 7.2.33: "a grouping of Controls within the Configuration or Unit"), so a controller
// shows a tone as one thing. A block holds controls and no block, so the eight stand side by side.
// The store of the dynamic mappings takes the room its model needs when the entity is made: the
// tones model's Milan input (STREAM_PORT_INPUT 0) maps its one 8-channel cluster dynamically, and its
// other input and its outputs map statically, so 8 mappings, all of one port.
TEST(audio_io_tones, the_store_of_the_dynamic_mappings_has_the_room_of_the_milan_input)
{
    auto entity = AvbEntityAudioIO::create(make_config_with_blob(testdata_blob("entity_audio_tones_aaf.bin")));
    EXPECT_TRUE(entity.has_value());
    if (!entity.has_value()) {
        return;
    }
    auto const* const maps = (*entity)->components().aem_handler.dynamic_audio_maps();
    EXPECT_TRUE(maps != nullptr);
    EXPECT_EQ(
        maps != nullptr ? maps->room() : nanoavb::DynamicAudioMapRoom{}, (nanoavb::DynamicAudioMapRoom{.total = 8, .port = 8}));
}

TEST(audio_io_tones, the_tones_model_groups_each_tones_controls_in_a_control_block)
{
    auto blob = testdata_blob("entity_audio_tones_aaf.bin");
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    for (uint16_t n = 1; n <= MAX_TONE_CONTROLS; ++n) {
        auto const raw = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL_BLOCK, tone_block(n));
        EXPECT_TRUE(raw.has_value());
        atdecc::aem::DescriptorControlBlock block{};
        if (raw.has_value()) {
            span_load_padded(block, *raw);
        }
        EXPECT_EQ(block.object_name.as_string_view(), "Tone " + std::to_string(n));
        EXPECT_EQ(block.number_of_controls.get(), 3);
        EXPECT_EQ(block.base_control.get(), frequency_control(n));
        // The three in the block are the tone's own, in the order every block has them.
        EXPECT_EQ(gain_control(n), block.base_control.get() + 1);
        EXPECT_EQ(mute_control(n), block.base_control.get() + 2);
    }
    EXPECT_FALSE(storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL_BLOCK, tone_block(MAX_TONE_CONTROLS) + 1).has_value());

    // The eight blocks are the audio unit's, which names them; the tone controls are the blocks', and the
    // unit has none of its own.
    atdecc::aem::DescriptorAudioUnit unit{};
    span_load_padded(unit, *storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_AUDIO_UNIT, 0));
    EXPECT_EQ(unit.number_of_control_blocks.get(), MAX_TONE_CONTROLS);
    EXPECT_EQ(unit.base_control_block.get(), tone_block(1));
    EXPECT_EQ(unit.number_of_controls.get(), 0);
}

// The host's readings act on no signal, so their block is the configuration's (IEEE 1722.1-2021 7.2.33:
// "If a Control does not act on a signal ... the signal_type and signal_index are set to INVALID and zero";
// a block with no internal signal chain has a final_control_index of zero). It holds two read-only controls,
// each of an array value type (7.3.6.2.3): the temperatures, an item for each sensor, and the usage of the
// CPUs, an item for each CPU. An item is an INT16, and the power of ten of -1 in the items' units (7.3.3)
// makes it tenths: 3231 is 323.1 K, 1000 is 100.0 percent. The model authors no u bit: whether a reading
// is known is the running entity's to say.
TEST(audio_io_tones, the_tones_models_host_block_holds_the_two_readings_as_arrays)
{
    auto blob = testdata_blob("entity_audio_tones_aaf.bin");
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    atdecc::aem::DescriptorControlBlock block{};
    span_load_padded(block, *storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL_BLOCK, HOST_BLOCK));
    EXPECT_EQ(block.object_name.as_string_view(), "Host");
    EXPECT_EQ(block.number_of_controls.get(), 2);
    EXPECT_EQ(block.base_control.get(), TEMPERATURE_CONTROL);
    EXPECT_EQ(block.final_control_index.get(), 0);
    EXPECT_EQ(block.signal_source.signal_type.get(), atdecc::aem::DESCRIPTOR_INVALID);

    atdecc::aem::DescriptorControl control{};
    span_load_padded(control, *storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, TEMPERATURE_CONTROL));
    EXPECT_TRUE(control.control_type == atdecc::aem::CONTROL_TYPE_TEMPERATURE);
    auto const tenths_of_a_kelvin = atdecc::aem::ControlUnits{-1, atdecc::aem::UNIT_CODE_KELVIN};
    auto const tenths_of_a_percent = atdecc::aem::ControlUnits{-1, atdecc::aem::UNIT_CODE_PERCENT};
    EXPECT_TRUE(atdecc::aem::unpack_control_value_type(control.control_value_type.get()).read_only);
    EXPECT_FALSE(atdecc::aem::unpack_control_value_type(control.control_value_type.get()).unknown);
    auto const kelvin = atdecc::aem::array_view<int16_t>(control);
    EXPECT_TRUE(kelvin.has_value() && (kelvin->current == (std::vector<int16_t>{3231, 3231})));
    EXPECT_TRUE(kelvin.has_value() && (kelvin->minimum == 2731) && (kelvin->maximum == 3581) && (kelvin->step == 1));
    EXPECT_TRUE(kelvin.has_value() && (kelvin->unit == tenths_of_a_kelvin));
    EXPECT_EQ(control.signal_source.signal_type.get(), atdecc::aem::DESCRIPTOR_INVALID);

    span_load_padded(control, *storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, CPU_USAGE_CONTROL));
    EXPECT_TRUE(control.control_type == atdecc::jdks::CONTROL_CPU_USAGE);
    EXPECT_TRUE(atdecc::aem::unpack_control_value_type(control.control_value_type.get()).read_only);
    EXPECT_FALSE(atdecc::aem::unpack_control_value_type(control.control_value_type.get()).unknown);
    auto const percent = atdecc::aem::array_view<int16_t>(control);
    EXPECT_TRUE(percent.has_value() && (percent->current == (std::vector<int16_t>{0, 0, 0, 0})));
    EXPECT_TRUE(percent.has_value() && (percent->minimum == 0) && (percent->maximum == 1000) && (percent->step == 1));
    EXPECT_TRUE(percent.has_value() && (percent->unit == tenths_of_a_percent));
}

namespace {

/// What the CONFIGURATION @p config counts of @p type: the descriptors it owns itself (IEEE 1722.1-2021 7.2.2).
auto counted_by(std::span<uint8_t const> const config, uint16_t const type) -> uint16_t
{
    atdecc::aem::DescriptorConfiguration descriptor{};
    span_load_padded(descriptor, config);
    auto const counts = descriptor.used_descriptor_counts();
    auto const entry = std::ranges::find_if(counts, [type](auto const& e) { return e.descriptor_type.get() == type; });
    return entry == counts.end() ? uint16_t{0} : entry->count.get();
}

}  // namespace

// Each owner counts what it owns itself and nothing beneath that (IEEE 1722.1-2021 7.2.2, "the counts of the
// top level descriptors"). The configuration owns one control, IDENTIFY, and one block, the Host block of
// the host's readings. The audio unit owns the eight tone blocks and no control. A block's controls are the
// block's alone and are counted by nobody else.
TEST(audio_io_tones, the_tones_models_configuration_counts_only_the_control_and_the_block_it_owns)
{
    auto blob = testdata_blob("entity_audio_tones_aaf.bin");
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    auto const config = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONFIGURATION, 0);
    EXPECT_EQ(counted_by(*config, atdecc::aem::DESCRIPTOR_CONTROL_BLOCK), 1);
    EXPECT_EQ(counted_by(*config, atdecc::aem::DESCRIPTOR_CONTROL), 1);
    auto const unit = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_AUDIO_UNIT, 0);
    auto const owned = atdecc::aem::child_descriptor_ranges(*unit);
    EXPECT_TRUE(std::ranges::contains(
        owned, atdecc::aem::DescriptorRange{atdecc::aem::DESCRIPTOR_CONTROL_BLOCK, tone_block(1), MAX_TONE_CONTROLS}));
    EXPECT_TRUE(std::ranges::none_of(owned, [](auto const& range) { return range.type == atdecc::aem::DESCRIPTOR_CONTROL; }));
}

// A walk from each block to what it owns reaches its controls, so a controller that reads the counted
// descriptors and follows each to the ones beneath it sees all twenty-seven controls, each one once.
TEST(audio_io_tones, each_block_of_the_tones_model_names_its_controls)
{
    auto blob = testdata_blob("entity_audio_tones_aaf.bin");
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    for (uint16_t n = 1; n <= MAX_TONE_CONTROLS; ++n) {
        auto const block = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL_BLOCK, tone_block(n));
        auto const owned = atdecc::aem::child_descriptor_ranges(*block);
        EXPECT_EQ(owned.size(), 1U);
        EXPECT_TRUE(owned.front() == (atdecc::aem::DescriptorRange{atdecc::aem::DESCRIPTOR_CONTROL, frequency_control(n), 3}));
    }
    auto const host =
        atdecc::aem::child_descriptor_ranges(*storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL_BLOCK, HOST_BLOCK));
    EXPECT_EQ(host.size(), 1U);
    EXPECT_TRUE(host.front() == (atdecc::aem::DescriptorRange{atdecc::aem::DESCRIPTOR_CONTROL, TEMPERATURE_CONTROL, 2}));
    EXPECT_FALSE(storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, mute_control(MAX_TONE_CONTROLS) + 1).has_value());
}

// examples/audio-tones-aaf.json gives each of its eight tones a FREQUENCY control in hertz and a GAIN control in
// dBFS (IEEE 1722.1-2021 7.3.5.66, 7.3.5.5), each one LINEAR_FLOAT value, and a MUTE control (7.3.5.3), under
// the symbols the entity binds.
TEST(audio_io_tones, the_tones_model_has_a_frequency_a_gain_and_a_mute_control_for_each_of_its_eight_tones)
{
    auto blob = testdata_blob("entity_audio_tones_aaf.bin");
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    for (uint16_t n = 1; n <= MAX_TONE_CONTROLS; ++n) {
        auto const frequency = storage->find_by_symbol(symbol_code(TONE_SYMBOLS[n - 1U].frequency_hz));
        auto const gain = storage->find_by_symbol(symbol_code(TONE_SYMBOLS[n - 1U].gain_dbfs));
        EXPECT_TRUE(frequency.has_value() && gain.has_value());
        if ((!frequency.has_value()) || (!gain.has_value())) {
            return;
        }
        EXPECT_EQ(frequency->descriptor_type.get(), atdecc::aem::DESCRIPTOR_CONTROL);
        EXPECT_EQ(frequency->descriptor_index.get(), frequency_control(n));
        EXPECT_EQ(gain->descriptor_type.get(), atdecc::aem::DESCRIPTOR_CONTROL);
        EXPECT_EQ(gain->descriptor_index.get(), gain_control(n));

        atdecc::aem::DescriptorControl control{};
        span_load_padded(control, *storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, frequency_control(n)));
        EXPECT_TRUE(control.control_type == atdecc::aem::CONTROL_TYPE_FREQUENCY);
        auto const hertz = atdecc::aem::linear_entry<float>(control, 0);
        EXPECT_TRUE(hertz.has_value() && (hertz->minimum() == 20.0F) && (hertz->maximum() == 20'000.0F));
        // Each tone a hertz above the one before, 1000 Hz to 1007 Hz: eight tones that are heard to be eight.
        EXPECT_EQ(hertz.has_value() ? hertz->current() : 0.0F, 999.0F + static_cast<float>(n));
        span_load_padded(control, *storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, gain_control(n)));
        EXPECT_TRUE(control.control_type == atdecc::aem::CONTROL_TYPE_GAIN);
        auto const dbfs = atdecc::aem::linear_entry<float>(control, 0);
        EXPECT_TRUE(dbfs.has_value() && (dbfs->minimum() == -100.0F) && (dbfs->maximum() == 0.0F) && (dbfs->current() == -20.0F));

        // "a boolean value implemented using a CONTROL_LINEAR_UINT8 value type with a minimum of zero, a
        // maximum of 255, a step of 255 and a unit with a multiplier of zero and a code of UNITLESS".
        auto const mute = storage->find_by_symbol(symbol_code(TONE_SYMBOLS[n - 1U].mute));
        EXPECT_TRUE(mute.has_value() && (mute->descriptor_index.get() == mute_control(n)));
        span_load_padded(control, *storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, mute_control(n)));
        EXPECT_TRUE(control.control_type == atdecc::aem::CONTROL_TYPE_MUTE);
        auto const muted = atdecc::aem::linear_entry<uint8_t>(control, 0);
        EXPECT_TRUE(muted.has_value() && (muted->minimum() == 0) && (muted->maximum() == 255) && (muted->step() == 255));
        EXPECT_TRUE(muted.has_value() && (muted->current() == 0));
        EXPECT_TRUE(muted.has_value() && (muted->unit == atdecc::aem::ControlUnits(0, atdecc::aem::UNIT_CODE_UNITLESS)));
    }
    // IDENTIFY, the two readings of the Host block, and the tones' twenty-four after them.
    EXPECT_EQ(mute_control(MAX_TONE_CONTROLS), 26);
    EXPECT_FALSE(storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, 27).has_value());
    EXPECT_TRUE(storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, 26).has_value());

    auto result = AvbEntityAudioIO::create(make_config_with_blob(std::move(blob)));
    EXPECT_TRUE(result.has_value());
    auto const counts = (*result)->tone_control_counts();
    EXPECT_EQ(counts.frequency, size_t{8});
    EXPECT_EQ(counts.gain, size_t{8});
    EXPECT_EQ(counts.mute, size_t{8});
    EXPECT_EQ(counts.unusable, size_t{0});
}

// A muted tone is silent, and no other tone is. Its frequency and its gain stay its own through the mute, a
// SET of either while it is muted included, and are what it plays with when it is unmuted.
TEST(audio_io_tones, a_muted_tone_is_silent_and_plays_as_its_controls_say_when_it_is_unmuted)
{
    auto result = AvbEntityAudioIO::create(make_config_with_blob(testdata_blob("entity_audio_tones_aaf.bin")));
    EXPECT_TRUE(result.has_value());
    auto& entity = **result;
    TonePlayer player{entity};
    EXPECT_EQ(get_octet_control(entity, mute_control(3)).value_or(1), 0);
    EXPECT_FALSE(is_silent(player.second_of(2)));

    EXPECT_EQ(set_octet_control(entity, mute_control(3), 255), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(get_octet_control(entity, mute_control(3)).value_or(1), 255);
    (void)player.play(AvbEntityAudioIO::SAMPLE_RATE / 100);
    EXPECT_TRUE(is_silent(player.second_of(2)));
    EXPECT_TRUE(as_loud_as(player.second_of(1), 0.1));  // tone 2 plays on at -20 dBFS
    EXPECT_TRUE(as_loud_as(player.second_of(3), 0.1));

    // Set while muted: kept, heard of only through GET_CONTROL.
    EXPECT_EQ(set_float_control(entity, gain_control(3), -6.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_float_control(entity, frequency_control(3), 440.0F), atdecc::AEM_STATUS_SUCCESS);
    (void)player.play(AvbEntityAudioIO::SAMPLE_RATE / 100);
    EXPECT_TRUE(is_silent(player.second_of(2)));
    EXPECT_EQ(get_float_control(entity, gain_control(3)), -6.0F);

    EXPECT_EQ(set_octet_control(entity, mute_control(3), 0), atdecc::AEM_STATUS_SUCCESS);
    (void)player.play(AvbEntityAudioIO::SAMPLE_RATE / 100);
    auto const heard = player.second_of(2);
    EXPECT_TRUE(plays_at(heard, 440.0));
    EXPECT_TRUE(as_loud_as(heard, 0.501187));
}

// What a controller set a tone to is the tone's after a restart: the entity has the kit keep the value of
// each tone control it took. IDENTIFY is of the moment and is not kept, nor is a control it left out.
TEST(audio_io_tones, the_entity_keeps_the_value_of_each_tone_control_it_took_and_of_no_other)
{
    auto tones = AvbEntityAudioIO::create(make_config_with_blob(testdata_blob("entity_audio_tones_aaf.bin")));
    EXPECT_TRUE(tones.has_value());
    EXPECT_FALSE((*tones)->keeps_control_value(0));
    // A reading is of the moment too: the temperatures and the usage are measured again, not remembered.
    EXPECT_FALSE((*tones)->keeps_control_value(TEMPERATURE_CONTROL));
    EXPECT_FALSE((*tones)->keeps_control_value(CPU_USAGE_CONTROL));
    for (uint16_t control = frequency_control(1); control <= mute_control(MAX_TONE_CONTROLS); ++control) {
        EXPECT_TRUE((*tones)->keeps_control_value(control));
    }
    EXPECT_FALSE((*tones)->keeps_control_value(mute_control(MAX_TONE_CONTROLS) + 1));

    // testdata/entity_tone_controls.json: CONTROL 1, 2, 4, 5 and 8 are the ones a tone took.
    auto some = AvbEntityAudioIO::create(make_config_with_blob(testdata_blob("entity_tone_controls.bin")));
    EXPECT_TRUE(some.has_value());
    for (uint16_t control = 0; control <= 11; ++control) {
        bool const taken = (control == 1) || (control == 2) || (control == 4) || (control == 5) || (control == 8);
        EXPECT_EQ((*some)->keeps_control_value(control), taken);
    }
}

// "Zero (0) is used to indicate unmuted, and 255 is used to indicate muted" (IEEE 1722.1-2021 7.3.5.3): no
// other number is a mute, and a value of another size is not one either.
TEST(audio_io_tones, a_mute_takes_0_and_255_and_nothing_else)
{
    auto result = AvbEntityAudioIO::create(make_config_with_blob(testdata_blob("entity_audio_tones_aaf.bin")));
    EXPECT_TRUE(result.has_value());
    auto& entity = **result;
    for (uint8_t const value : {uint8_t{1}, uint8_t{127}, uint8_t{254}}) {
        EXPECT_EQ(set_octet_control(entity, mute_control(1), value), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    }
    EXPECT_EQ(set_float_control(entity, mute_control(1), 255.0F), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(get_octet_control(entity, mute_control(1)).value_or(1), 0);
    TonePlayer player{entity};
    EXPECT_TRUE(as_loud_as(player.second_of(0), 0.1));
}

// examples/audio-aaf.json is the model as the Milan tests ran it, and stays so: its one CONTROL is IDENTIFY, it
// carries no tone's symbol, and its tones play as the entity is configured. examples/audio-tones-aaf.json is that
// model with the tone controls and a second AAF input after the first: what the tested model has is in the tones
// model unchanged, its CRF input one index further on.
TEST(audio_io_tones, the_tested_aaf_model_has_no_tone_controls_and_what_it_has_is_in_the_tones_model_unchanged)
{
    auto blob = testdata_blob("entity_audio_aaf.bin");
    auto tones_blob = testdata_blob("entity_audio_tones_aaf.bin");
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    auto tones_storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(tones_blob));
    EXPECT_TRUE(storage.has_value() && tones_storage.has_value());
    EXPECT_TRUE(storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, 0).has_value());
    EXPECT_FALSE(storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, 1).has_value());
    for (auto const& tone : TONE_SYMBOLS) {
        EXPECT_FALSE(storage->find_by_symbol(symbol_code(tone.frequency_hz)).has_value());
        EXPECT_FALSE(storage->find_by_symbol(symbol_code(tone.gain_dbfs)).has_value());
        EXPECT_FALSE(storage->find_by_symbol(symbol_code(tone.mute)).has_value());
    }
    // Each of these descriptors of the tested model is the tones model's, octet for octet but for its own
    // index: both streams each way, the Milan input's stream port and its clusters, the Internal clock
    // source, the clock domain and the AVB interface.
    struct Same
    {
        uint16_t type;
        uint16_t tested;
        uint16_t tones;
    };
    std::vector<Same> same{
        {atdecc::aem::DESCRIPTOR_STREAM_INPUT, 0, 0},
        {atdecc::aem::DESCRIPTOR_STREAM_INPUT, 1, 2},
        {atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, 0, 0},
        {atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, 1, 1},
        {atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 0, 0},
        {atdecc::aem::DESCRIPTOR_CLOCK_SOURCE, 0, 0},
        {atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, 0, 0},
        {atdecc::aem::DESCRIPTOR_AVB_INTERFACE, 0, 0}};
    for (uint16_t cluster = 0; cluster < 8; ++cluster) {
        same.push_back({atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER, cluster, cluster});
    }
    for (auto const& one : same) {
        auto const tested = storage->get_descriptor(0, one.type, one.tested);
        auto const tones = tones_storage->get_descriptor(0, one.type, one.tones);
        EXPECT_TRUE(tested.has_value() && tones.has_value());
        // Octets 2 and 3 are the descriptor's own index.
        EXPECT_TRUE(tested.has_value() && tones.has_value() && std::ranges::equal(tested->subspan(4), tones->subspan(4)));
    }

    auto config = make_config_with_blob(std::move(blob));
    config.tone_freq_hz = 440.0;
    auto result = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(result.has_value());
    auto const counts = (*result)->tone_control_counts();
    EXPECT_EQ(counts.frequency + counts.gain + counts.mute + counts.unusable, size_t{0});
    TonePlayer player{**result};
    auto const heard = player.second_of(5);
    EXPECT_TRUE(plays_at(heard, 440.0));
    EXPECT_TRUE(as_loud_as(heard, 0.5));
}

// A tone with controls starts at what they hold in the model, whatever the entity was configured with.
TEST(audio_io_tones, a_tone_starts_at_the_frequency_and_level_its_controls_hold)
{
    auto result = AvbEntityAudioIO::create(make_config_with_blob(testdata_blob("entity_audio_tones_aaf.bin")));
    EXPECT_TRUE(result.has_value());
    TonePlayer player{**result};
    for (size_t const channel : {size_t{0}, size_t{1}, size_t{7}}) {
        auto const heard = player.second_of(channel);
        // To a quarter of a hertz: the tones are a hertz apart, and each is its own.
        EXPECT_TRUE(std::abs(tone_frequency(heard) - (1000.0 + static_cast<double>(channel))) < 0.25);
        EXPECT_TRUE(as_loud_as(heard, 0.1));  // -20 dBFS
    }
    EXPECT_EQ(get_float_control(**result, frequency_control(1)), 1000.0F);
    EXPECT_EQ(get_float_control(**result, frequency_control(8)), 1007.0F);
    EXPECT_EQ(get_float_control(**result, gain_control(1)), -20.0F);
}

// A model with no tone controls (examples/dual.json) leaves every tone as the entity was configured.
TEST(audio_io_tones, a_model_with_no_tone_controls_plays_the_configured_tone)
{
    auto config = make_config_with_blob(load_file(entity_audio_bin_path()));
    config.tone_freq_hz = 2000.0;
    config.tone_amplitude = 0.25F;
    auto result = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(result.has_value());
    auto const counts = (*result)->tone_control_counts();
    EXPECT_EQ(counts.frequency + counts.gain + counts.unusable, size_t{0});
    TonePlayer player{**result};
    auto const heard = player.second_of(3);
    EXPECT_TRUE(plays_at(heard, 2000.0));
    EXPECT_TRUE(as_loud_as(heard, 0.25));
}

TEST(audio_io_tones, a_set_control_moves_its_tone_and_no_other)
{
    auto result = AvbEntityAudioIO::create(make_config_with_blob(testdata_blob("entity_audio_tones_aaf.bin")));
    EXPECT_TRUE(result.has_value());
    auto& entity = **result;
    TonePlayer player{entity};
    (void)player.play(1000);

    EXPECT_EQ(set_float_control(entity, frequency_control(3), 440.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_float_control(entity, gain_control(3), -6.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(get_float_control(entity, frequency_control(3)), 440.0F);
    EXPECT_EQ(get_float_control(entity, gain_control(3)), -6.0F);
    // The last tone's controls are the sixteenth pair the entity binds.
    EXPECT_EQ(set_float_control(entity, frequency_control(8), 5000.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_float_control(entity, gain_control(8), -40.0F), atdecc::AEM_STATUS_SUCCESS);
    // The media thread takes what the controls ask for at its next packet.
    (void)player.play(AvbEntityAudioIO::SAMPLE_RATE / 100);

    auto const all = player.play(AvbEntityAudioIO::SAMPLE_RATE);
    auto const channel = [&all, &entity](size_t const ch) {
        std::vector<float> one(AvbEntityAudioIO::SAMPLE_RATE);
        for (size_t i = 0; i < one.size(); ++i) {
            one[i] = all[(i * entity.channels()) + ch];
        }
        return one;
    };
    EXPECT_TRUE(plays_at(channel(2), 440.0));
    EXPECT_TRUE(as_loud_as(channel(2), 0.501187));  // -6 dBFS
    EXPECT_TRUE(plays_at(channel(7), 5000.0));
    EXPECT_TRUE(as_loud_as(channel(7), 0.01));  // -40 dBFS
    for (size_t const other : {size_t{0}, size_t{1}, size_t{3}, size_t{6}}) {
        EXPECT_TRUE(std::abs(tone_frequency(channel(other)) - (1000.0 + static_cast<double>(other))) < 0.25);
        EXPECT_TRUE(as_loud_as(channel(other), 0.1));
    }
}

// The model's range is checked before the entity sees the value (IEEE 1722.1-2021 7.3.5.2.1), and a value
// that is refused leaves the tone and the control as they were.
TEST(audio_io_tones, a_value_outside_the_models_range_is_refused_and_changes_nothing)
{
    auto result = AvbEntityAudioIO::create(make_config_with_blob(testdata_blob("entity_audio_tones_aaf.bin")));
    EXPECT_TRUE(result.has_value());
    auto& entity = **result;
    for (float const hz : {0.0F, 19.0F, 20'001.0F, -1000.0F, std::numeric_limits<float>::quiet_NaN()}) {
        EXPECT_EQ(set_float_control(entity, frequency_control(1), hz), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    }
    for (float const dbfs : {0.5F, -100.5F, std::numeric_limits<float>::quiet_NaN()}) {
        EXPECT_EQ(set_float_control(entity, gain_control(1), dbfs), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    }
    EXPECT_EQ(get_float_control(entity, frequency_control(1)), 1000.0F);
    EXPECT_EQ(get_float_control(entity, gain_control(1)), -20.0F);
    TonePlayer player{entity};
    auto const heard = player.second_of(0);
    EXPECT_TRUE(plays_at(heard, 1000.0));
    EXPECT_TRUE(as_loud_as(heard, 0.1));

    // The ends of the range are in it.
    EXPECT_EQ(set_float_control(entity, frequency_control(1), 20.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_float_control(entity, frequency_control(1), 20'000.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_float_control(entity, gain_control(1), 0.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_float_control(entity, gain_control(1), -100.0F), atdecc::AEM_STATUS_SUCCESS);
}

// testdata/entity_tone_controls.json: tone 1 with ranges wider than a tone can play (CONTROL 1 and 2); tone 2
// with a LINEAR_UINT16 frequency control (3) and a usable gain control (4); tone 3 with a usable frequency
// control (5) and a gain control in dB, not dBFS (6); tone 4 with a frequency control holding 0 Hz (7) and no
// gain control; tones 5 to 8 with a mute control alone: tone 5's holds 255 (8), tone 6's is a LINEAR_UINT16
// (9), tone 7's has a unit (10) and tone 8's holds 7, which is no mute (11).
TEST(audio_io_tones, a_control_a_tone_cannot_be_set_by_is_left_out_and_its_tone_plays_as_configured)
{
    auto config = make_config_with_blob(testdata_blob("entity_tone_controls.bin"));
    config.tone_freq_hz = 2000.0;
    config.tone_amplitude = 0.25F;
    auto result = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(result.has_value());
    auto& entity = **result;
    auto const counts = entity.tone_control_counts();
    EXPECT_EQ(counts.frequency, size_t{2});  // tones 1 and 3
    EXPECT_EQ(counts.gain, size_t{2});       // tones 1 and 2
    EXPECT_EQ(counts.mute, size_t{1});       // tone 5
    EXPECT_EQ(counts.unusable, size_t{6});   // CONTROL 3, 6, 7, 9, 10 and 11

    TonePlayer player{entity};
    auto const all = player.play(AvbEntityAudioIO::SAMPLE_RATE);
    auto const channel = [&all, &entity](size_t const ch) {
        std::vector<float> one(AvbEntityAudioIO::SAMPLE_RATE);
        for (size_t i = 0; i < one.size(); ++i) {
            one[i] = all[(i * entity.channels()) + ch];
        }
        return one;
    };
    struct Expected
    {
        size_t channel;
        double hz;
        double amplitude;
    };
    for (auto const& tone :
         {Expected{.channel = 0, .hz = 440.0, .amplitude = 0.501187},  // both from its controls
          Expected{.channel = 1, .hz = 2000.0, .amplitude = 0.01},     // -40 dBFS from its gain control
          Expected{.channel = 2, .hz = 250.0, .amplitude = 0.25},      // 250 Hz from its frequency control
          Expected{.channel = 3, .hz = 2000.0, .amplitude = 0.25},     // neither
          Expected{.channel = 5, .hz = 2000.0, .amplitude = 0.25},     // a mute that is no mute: never muted
          Expected{.channel = 6, .hz = 2000.0, .amplitude = 0.25},
          Expected{.channel = 7, .hz = 2000.0, .amplitude = 0.25}}) {
        EXPECT_TRUE(plays_at(channel(tone.channel), tone.hz));
        EXPECT_TRUE(as_loud_as(channel(tone.channel), tone.amplitude));
    }
    // Tone 5 begins muted, as its control holds it, and plays as configured once unmuted.
    EXPECT_TRUE(is_silent(channel(4)));
    EXPECT_EQ(set_octet_control(entity, 8, 0), atdecc::AEM_STATUS_SUCCESS);
    (void)player.play(AvbEntityAudioIO::SAMPLE_RATE / 100);
    auto const unmuted = player.second_of(4);
    EXPECT_TRUE(plays_at(unmuted, 2000.0));
    EXPECT_TRUE(as_loud_as(unmuted, 0.25));
}

// Whatever range the model gives a control, its tone takes a frequency below half the sample rate and a
// level at or below full scale alone.
TEST(audio_io_tones, a_value_the_model_allows_and_no_tone_can_play_is_refused)
{
    auto result = AvbEntityAudioIO::create(make_config_with_blob(testdata_blob("entity_tone_controls.bin")));
    EXPECT_TRUE(result.has_value());
    auto& entity = **result;
    // Tone 1's frequency control allows 1 Hz to 100 kHz, its gain control -100 to +20 dBFS.
    EXPECT_EQ(set_float_control(entity, 1, 60'000.0F), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(set_float_control(entity, 1, 48'000.0F), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(set_float_control(entity, 2, 6.0F), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(get_float_control(entity, 1), 440.0F);
    EXPECT_EQ(get_float_control(entity, 2), -6.0F);
    EXPECT_EQ(set_float_control(entity, 1, 47'000.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_float_control(entity, 2, 0.0F), atdecc::AEM_STATUS_SUCCESS);

    TonePlayer player{entity};
    (void)player.play(AvbEntityAudioIO::SAMPLE_RATE / 100);
    auto const heard = player.second_of(0);
    EXPECT_TRUE(plays_at(heard, 47'000.0));
    EXPECT_TRUE(as_loud_as(heard, 1.0));

    // A control that was left out is still a control of the model: it keeps the value it is given, and its
    // tone does not move (tone 3's gain control, in dB).
    EXPECT_EQ(set_float_control(entity, 6, -60.0F), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(get_float_control(entity, 6), -60.0F);
    (void)player.play(AvbEntityAudioIO::SAMPLE_RATE / 100);
    EXPECT_TRUE(as_loud_as(player.second_of(2), 0.5));  // the default tone_amplitude
}

TEST_MAIN(statusbar_avb_entity, avb_entity_audio_io_test)
