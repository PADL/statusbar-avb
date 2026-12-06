// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// AvbEntityAm824AafBridge tests: which models it takes, and the audio of each input reaching the
// other format's output through the listener and the media tick. The kit is started on an
// interface that does not exist (every socket fails to open, no frame leaves the test); packets
// are handed to the listener by hand and the media tick is called with the time it runs at.

#include "statusbar/avb_entity/avb_entity_am824_aaf_bridge.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avtp/avtp_aaf_stream_output.hpp"
#include "statusbar/avtp/avtp_am824_stream_output.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

auto load_file(std::filesystem::path const& path) -> std::vector<uint8_t>
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

/// A configuration over the test blob @p name (testdata/).
auto config_with(char const* const name) -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig config{};
    config.entity_id = ieee::Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    config.entity_model_id = ieee::Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    config.descriptor_storage_blob = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / name);
    config.atdecc_profile = "classic";
    config.interface_name = "no-such-interface-0";
    config.stream_address_mode = "static";  // no MAAP socket on the fixture's interface
    config.packets_per_wake = 1;
    return config;
}

/// The reactor's clock for an entity started in a test: deterministic, 1 ms a read.
struct FakeClock
{
    std::atomic<int64_t>* now_ns;
    auto operator()() noexcept -> int64_t { return now_ns->fetch_add(1'000'000LL); }
};

constexpr ieee::Eui64 AM824_TALKER{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x01};
constexpr ieee::Eui64 AAF_TALKER{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x02};
constexpr ieee::Eui48 GROUP{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x34};
constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
constexpr avtp::Nanoseconds AHEAD{2'000'000};
constexpr int64_t PACKET_NS = 125'000;  // twelve samples at 96 kHz
constexpr size_t FRAMES = 12;

/// The value channel @p ch carries in the test streams: the same in every frame.
auto level(size_t const ch) -> float
{
    return 0.0625F * static_cast<float>(ch + 1);
}

/// A bridge over the test model @p blob (the dual-format one unless named), started, with its
/// AM824 and AAF inputs connected.
class BridgeUnderTest
{
  public:
    explicit BridgeUnderTest(char const* const blob = "entity_audio.bin")
        : BridgeUnderTest{config_with(blob), false}
    {}

    /// A bridge of @p config; with @p test_ports, each of its AVB interfaces sends through an
    /// in-process test port opened before the start (StreamPort::open_test), port i's address
    /// port_mac(i).
    BridgeUnderTest(AvbEntityAudioIOConfig config, bool const test_ports)
        : bridge_{std::move(*AvbEntityAm824AafBridge::create(std::move(config)))}
    {
        for (uint16_t i = 0; test_ports && i < bridge_->avb_interface_count(); ++i) {
            (void)bridge_->kit().stream_port(i).open_test({.hardware_address = port_mac(i), .interface_index = i + 1U});
        }
        started_ = bridge_->start(reactor_, sm::TimePoint{std::chrono::seconds{1}}).has_value();
        auto* const listener = bridge_->kit().listener();
        listener->on_listener_connected(bridge_->streams().am824_in, AM824_TALKER, GROUP, sm::TimePoint{});
        listener->on_listener_connected(bridge_->streams().aaf_in, AAF_TALKER, GROUP, sm::TimePoint{});
    }

    [[nodiscard]] auto started() const noexcept -> bool { return started_; }
    [[nodiscard]] static auto port_mac(uint16_t const i) -> ieee::Eui48
    {
        return ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, static_cast<uint8_t>(0x20U + i)};
    }
    auto operator->() noexcept -> AvbEntityAm824AafBridge* { return bridge_.get(); }

    /// AM824 packet @p k of eight channels, presented AHEAD after it is received.
    void send_am824(int64_t const k)
    {
        avtp::Am824Pdu pdu{};
        pdu.init(tsn::StreamId{}, 8, avtp::Am824SampleRate::rate_96_khz);
        std::array<uint8_t, avtp::Am824Pdu::HEADER_LENGTH + (FRAMES * 8 * 4)> frame{};
        auto const payload = std::span<uint8_t>{frame}.subspan(avtp::Am824Pdu::HEADER_LENGTH);
        avtp::Nanoseconds const at{NOW.count() + (k * PACKET_NS)};
        (void)avtp::am824_serialize_mbla(am824_talker_, pdu, payload, FRAMES, at + AHEAD, fill);
        span_store(std::span<uint8_t>{frame}.first(avtp::Am824Pdu::HEADER_LENGTH), pdu);
        span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(AM824_TALKER));
        bridge_->kit().listener()->on_stream_rx_frame(frame, at);
    }

    /// AAF packet @p k of @p talker's channels, presented AHEAD after it is received.
    void send_aaf(avtp::AafStreamOutputContext& talker, size_t const channels, int64_t const k)
    {
        avtp::AafPdu pdu{};
        std::vector<uint8_t> frame(avtp::AafPdu::HEADER_LENGTH + (FRAMES * channels * 4), 0);
        auto const payload = std::span<uint8_t>{frame}.subspan(avtp::AafPdu::HEADER_LENGTH);
        avtp::Nanoseconds const at{NOW.count() + (k * PACKET_NS)};
        (void)avtp::aaf_stream_serialize(talker, pdu, payload, FRAMES, at + AHEAD, fill);
        span_store(std::span<uint8_t>{frame}.first(avtp::AafPdu::HEADER_LENGTH), pdu);
        span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(AAF_TALKER));
        bridge_->kit().listener()->on_stream_rx_frame(frame, at);
    }

    /// The media tick at gPTP time @p t.
    void tick_at(int64_t const t) { bridge_->process_audio(sm::TimePoint{std::chrono::nanoseconds{t}}, {}); }

  private:
    static void fill(uint8_t const ch, std::span<float> const samples) { std::ranges::fill(samples, level(ch)); }

    itc::StopToken stop_{};
    std::atomic<int64_t> now_ns_{1};
    net::MessageReactor reactor_{stop_, FakeClock{&now_ns_}, 5};
    std::unique_ptr<AvbEntityAm824AafBridge> bridge_;
    bool started_{false};
    avtp::Am824StreamOutputContext am824_talker_{tsn::StreamId{}, avtp::Am824SampleRate::rate_96_khz, 8, 0};
};

/// An AAF talker of the stream format @p format_word.
auto aaf_talker(uint64_t const format_word) -> avtp::AafStreamOutputContext
{
    auto const format = decode_stream_format(format_word);
    return avtp::AafStreamOutputContext{
        tsn::StreamId{},
        format.aaf_format,
        *avtp::aaf_sample_rate_from_hz(format.sample_rate_hz),
        format.channels,
        format.bit_depth,
        0};
}

}  // namespace

// The dual-format model has every stream the bridge needs: its indices are found, and the kit finds
// the AM824 input's clock source beside the CRF input's.
TEST(am824_aaf_bridge, the_dual_model_is_one_the_bridge_runs)
{
    auto bridge = AvbEntityAm824AafBridge::create(config_with("entity_audio.bin"));
    EXPECT_TRUE(bridge.has_value());
    if (!bridge) {
        return;
    }
    auto const& s = (*bridge)->streams();
    EXPECT_EQ(s.am824_in, 0U);
    EXPECT_EQ(s.aaf_in, 1U);
    EXPECT_TRUE(s.crf_in == std::optional<uint16_t>{2});
    EXPECT_EQ(s.am824_out, 0U);
    EXPECT_EQ(s.aaf_out, 1U);
    EXPECT_TRUE((*bridge)->kit().am824_clock_source() == std::optional<uint16_t>{1});
    EXPECT_TRUE((*bridge)->kit().crf_clock_source_index() == std::optional<uint16_t>{2});
}

// A model without an AM824 and an AAF input is not one: the tone generator's has no audio input.
TEST(am824_aaf_bridge, a_model_without_audio_inputs_is_refused)
{
    auto bridge = AvbEntityAm824AafBridge::create(config_with("entity_tone.bin"));
    EXPECT_FALSE(bridge.has_value());
}

namespace {

/// Two AM824 packets into @p bridge, and the AAF output's frames at the first one's presentation
/// time: each channel's level in every frame.
void expect_am824_audio_on_the_aaf_output(BridgeUnderTest& bridge)
{
    EXPECT_TRUE(bridge.started());
    bridge.send_am824(0);
    bridge.send_am824(1);  // queues packet 0
    bridge.tick_at((NOW + AHEAD).count());
    auto const out = bridge->aaf_out_frames();
    EXPECT_EQ(out.size(), FRAMES * AvbEntityAm824AafBridge::CHANNELS);
    for (size_t i = 0; i < FRAMES; ++i) {
        for (size_t ch = 0; ch < AvbEntityAm824AafBridge::CHANNELS; ++ch) {
            EXPECT_TRUE(std::abs(out[(i * AvbEntityAm824AafBridge::CHANNELS) + ch] - level(ch)) < 1e-5F);
        }
    }
}

}  // namespace

// The redundant model (Milan v1.3 8.2) pairs its AAF output and its CRF output with copies on
// AVB_INTERFACE 1: the bridge takes the AAF pair, its primary the one on interface 0.
TEST(am824_aaf_bridge, the_redundant_model_pairs_its_aaf_output)
{
    auto bridge = AvbEntityAm824AafBridge::create(config_with("entity_am824_aaf_bridge_redundant.bin"));
    EXPECT_TRUE(bridge.has_value());
    if (!bridge) {
        return;
    }
    auto const& s = (*bridge)->streams();
    EXPECT_EQ(s.aaf_out, 1U);
    EXPECT_TRUE(s.aaf_out_secondary == std::optional<uint16_t>{3});
    EXPECT_EQ(s.am824_out, 0U);
    EXPECT_FALSE(s.am824_out_secondary.has_value());
    auto plain = AvbEntityAm824AafBridge::create(config_with("entity_audio.bin"));
    EXPECT_TRUE(plain.has_value() && !(*plain)->streams().aaf_out_secondary.has_value());
}

namespace {

/// The redundant model's blob, each STREAM_OUTPUT descriptor of it handed to @p patch with its index,
/// in index order, to change in place.
template <typename Patch>
auto patched_redundant_blob(Patch const& patch) -> std::vector<uint8_t>
{
    auto blob = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_am824_aaf_bridge_redundant.bin");
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{blob});  // reads the blob in place
    for (uint16_t i = 0; storage.has_value(); ++i) {
        auto const d = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, i);
        if (!d) {
            break;
        }
        patch(i, std::span<uint8_t>{blob}.subspan(static_cast<size_t>(d->data() - blob.data()), d->size()));
    }
    return blob;
}

/// IEEE 1722.1-2021 Table 7-8: a STREAM descriptor's number_of_redundant_streams, and its current_format.
constexpr size_t NUMBER_OF_REDUNDANT_STREAMS = 134;
constexpr size_t CURRENT_FORMAT = 74;

void name_no_redundant_stream(std::span<uint8_t> const descriptor)
{
    descriptor[NUMBER_OF_REDUNDANT_STREAMS] = 0;
    descriptor[NUMBER_OF_REDUNDANT_STREAMS + 1] = 0;
}

}  // namespace

// AAF outputs that are no redundant pair are no model the bridge runs: two that name no pair, or a
// third beside a pair.
TEST(am824_aaf_bridge, aaf_outputs_that_are_no_pair_are_refused)
{
    auto config = config_with("entity_am824_aaf_bridge_redundant.bin");
    EXPECT_TRUE(AvbEntityAm824AafBridge::create(config).has_value());

    config.descriptor_storage_blob = patched_redundant_blob([](uint16_t const i, std::span<uint8_t> const d) {
        if (i == 1 || i == 3) {
            name_no_redundant_stream(d);
        }
    });
    EXPECT_FALSE(AvbEntityAm824AafBridge::create(config).has_value());

    std::array<uint8_t, 8> aaf_format{};
    config.descriptor_storage_blob = patched_redundant_blob([&aaf_format](uint16_t const i, std::span<uint8_t> const d) {
        if (i == 1) {
            std::ranges::copy(d.subspan(CURRENT_FORMAT, 8), aaf_format.begin());
        }
        if (i == 2 || i == 4) {
            name_no_redundant_stream(d);  // the CRF pair undone, and its secondary made a third AAF output
        }
        if (i == 4) {
            std::ranges::copy(aaf_format, d.subspan(CURRENT_FORMAT, 8).begin());
        }
    });
    EXPECT_FALSE(AvbEntityAm824AafBridge::create(config).has_value());
}

namespace {

/// The AAF AVTPDUs @p wire sent: the payload behind the AAF header of each.
auto aaf_payloads(net::TestPortContext& wire) -> std::vector<std::vector<uint8_t>>
{
    constexpr size_t TAGGED_HEADER_LENGTH = 18;
    std::vector<std::vector<uint8_t>> payloads{};
    for (auto sent = wire.pop_tx(); sent.has_value(); sent = wire.pop_tx()) {
        auto const pdu = std::span<uint8_t const>{sent->frame.data(), sent->frame.size()}.subspan(TAGGED_HEADER_LENGTH);
        if (avtp::aaf_parse_header(pdu).has_value()) {
            payloads.emplace_back(pdu.begin() + avtp::AafPdu::HEADER_LENGTH, pdu.end());
        }
    }
    return payloads;
}

}  // namespace

// On two AVB interfaces the AAF output's primary and secondary send the same audio, each out of
// the stream port of its interface.
TEST(am824_aaf_bridge, a_redundant_pair_sends_the_same_audio_on_both_interfaces)
{
    auto config = config_with("entity_am824_aaf_bridge_redundant.bin");
    config.interface_mac = BridgeUnderTest::port_mac(0);
    config.further_interfaces.push_back({.name = "no-such-interface-1", .mac = BridgeUnderTest::port_mac(1)});
    config.gate_talker_on_listener = false;
    BridgeUnderTest bridge{std::move(config), true};
    EXPECT_TRUE(bridge.started());
    auto* const wire0 = bridge->kit().stream_port(0).test_port();
    auto* const wire1 = bridge->kit().stream_port(1).test_port();
    EXPECT_TRUE(wire0 != nullptr && wire1 != nullptr);
    if (wire0 == nullptr || wire1 == nullptr) {
        return;
    }
    bridge.send_am824(0);
    bridge.send_am824(1);
    bridge.tick_at((NOW + AHEAD).count());
    auto const primary = aaf_payloads(*wire0);
    auto const secondary = aaf_payloads(*wire1);
    EXPECT_EQ(primary.size(), size_t{1});
    EXPECT_EQ(secondary.size(), size_t{1});
    EXPECT_TRUE(!primary.empty() && primary == secondary);
}

// The AM824 input's audio goes out on the AAF output once its presentation time comes.
TEST(am824_aaf_bridge, the_am824_inputs_audio_reaches_the_aaf_output)
{
    BridgeUnderTest bridge;
    expect_am824_audio_on_the_aaf_output(bridge);
}

// The Mac-compatible model maps its AM824 input port with a static AUDIO_MAP, which a Mac reads,
// and keeps the AAF input port's mappings dynamic, as Milan has them.
TEST(am824_aaf_bridge, the_mac_model_maps_its_am824_input_statically_and_its_aaf_input_dynamically)
{
    BridgeUnderTest bridge{"entity_am824_aaf_bridge_mac.bin"};
    EXPECT_TRUE(bridge.started());
    auto const& aem = bridge->components().aem_handler;
    EXPECT_FALSE(aem.has_dynamic_map(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 0));
    EXPECT_TRUE(aem.has_dynamic_map(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 1));
}

// Under the Mac-compatible model the AM824 input's audio reaches the AAF output as under the other.
TEST(am824_aaf_bridge, under_the_mac_model_the_am824_inputs_audio_reaches_the_aaf_output)
{
    BridgeUnderTest bridge{"entity_am824_aaf_bridge_mac.bin"};
    expect_am824_audio_on_the_aaf_output(bridge);
}

// The AAF input's audio goes out on the AM824 output; an input of two channels fills the first two
// and leaves the other six silent.
TEST(am824_aaf_bridge, an_aaf_input_of_two_channels_fills_two_of_the_am824_outputs_eight)
{
    BridgeUnderTest bridge;
    auto* const listener = bridge->kit().listener();
    uint64_t const eight = listener->stream_format(bridge->streams().aaf_in);
    uint64_t const two = (eight & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) | (uint64_t{2} << 22);
    EXPECT_TRUE(listener->set_stream_format(bridge->streams().aaf_in, two));
    auto talker = aaf_talker(two);
    bridge.send_aaf(talker, 2, 0);  // the RX thread takes up the new format with the first AVTPDU
    bridge.send_aaf(talker, 2, 1);
    bridge.tick_at((NOW + AHEAD).count());
    auto const out = bridge->am824_out_frames();
    EXPECT_EQ(out.size(), FRAMES * AvbEntityAm824AafBridge::CHANNELS);
    for (size_t i = 0; i < FRAMES; ++i) {
        for (size_t ch = 0; ch < AvbEntityAm824AafBridge::CHANNELS; ++ch) {
            float const want = ch < 2 ? level(ch) : 0.0F;
            EXPECT_TRUE(std::abs(out[(i * AvbEntityAm824AafBridge::CHANNELS) + ch] - want) < 1e-5F);
        }
    }
}

namespace {

/// SET_CLOCK_SOURCE of clock domain 0 to @p source, as a controller asks it; the status answered.
auto set_clock_source(BridgeUnderTest& bridge, uint16_t const source) -> uint8_t
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, atdecc::aem::AemClockSourcePayload::LENGTH);
    header.controller_entity_id = ieee::Eui64{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x99};
    atdecc::aem::AemClockSourcePayload const asked{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, .descriptor_index = 0, .clock_source_index = source};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return bridge->components().aem_handler.handle_command(header, make_const_span(asked), out).status;
}

}  // namespace

// The media tick runs the media clock at the rate of the clock source in force: the local clock by
// default, the AM824 talker's once a controller picks the AM824 input.
TEST(am824_aaf_bridge, the_media_clock_runs_at_the_am824_talkers_rate_under_its_clock_source)
{
    BridgeUnderTest bridge;
    auto* const slot = bridge->kit().listener()->slot_for(bridge->streams().am824_in);
    EXPECT_TRUE(slot != nullptr && static_cast<bool>(slot->on_media_timestamp));
    if (slot == nullptr || !slot->on_media_timestamp) {
        return;
    }
    double const ratio = 1.0 - 30e-6;
    for (int k = 0; k < 2000; ++k) {  // a third of a second of a 96 kHz talker 30 ppm slow, SYT_INTERVAL 16
        double const nominal_ns = static_cast<double>(k * 16) * 1e9 / 96'000.0;
        auto const ts = static_cast<uint64_t>(NOW.count() + std::llround(nominal_ns * ratio));
        slot->on_media_timestamp(ts, static_cast<uint32_t>(k * 16), static_cast<int64_t>(ts) - AHEAD.count(), false, 1);
    }
    bridge.tick_at(NOW.count());
    EXPECT_TRUE(bridge->last_media_rate() == 1.0);
    EXPECT_EQ(set_clock_source(bridge, 1), atdecc::AEM_STATUS_SUCCESS);
    bridge.tick_at(NOW.count() + PACKET_NS);
    // The recovered rate, trimmed by the phase follower toward the talker's samples by at most
    // CrfPhaseFollower::MAX_TRIM: well clear of the local clock's 1.0.
    EXPECT_TRUE(std::abs(bridge->last_media_rate() - ratio) <= (CrfPhaseFollower::MAX_TRIM * ratio) + 1e-9);
    EXPECT_TRUE(bridge->last_media_rate() < 1.0 - 15e-6);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_am824_aaf_bridge_test)
