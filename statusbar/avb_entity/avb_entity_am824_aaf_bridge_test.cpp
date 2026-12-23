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
#include "statusbar/avb_entity/avb_entity_choices_test_support.hpp"
#include "statusbar/avb_entity/avb_entity_entity_counters.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_state_dir.hpp"
#include "statusbar/avb_entity/avb_entity_stream_formats_file.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avtp/avtp_aaf_stream_output.hpp"
#include "statusbar/avtp/avtp_am824_stream_output.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nanoavb/nanoavb_interfaces_test_support.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

/// STREAM_INPUT @p slot's clock timestamp consumer told of event @p index at @p event_ns, received at
/// @p received_ns, as the RX path tells it.
void tell_clock(ListenerStreamSlot& slot, int64_t const event_ns, uint32_t const index, int64_t const received_ns)
{
    slot.on_clock(StreamClockTimestamp{
        .event = realtime::GptpClock0::from_ns(event_ns),
        .received = realtime::GptpClock0::from_ns(received_ns),
        .index = index,
        .source = 1});
}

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
    /// @p connect_inputs: its AM824 and AAF inputs connected to their talkers once it is started.
    BridgeUnderTest(AvbEntityAudioIOConfig config, bool const test_ports, bool const connect_inputs = true)
        : bridge_{created(std::move(config))}
    {
        for (uint16_t i = 0; test_ports && i < bridge_->avb_interface_count(); ++i) {
            (void)bridge_->kit().stream_port(i).open_test({.hardware_address = port_mac(i), .interface_index = i + 1U});
        }
        started_ = bridge_->start(reactor_, sm::TimePoint{std::chrono::seconds{1}}).has_value();
        if (!connect_inputs) {
            return;
        }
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

    /// The bridge of @p config; a model the bridge refuses fails the test here and aborts it, which
    /// beats running on nothing.
    static auto created(AvbEntityAudioIOConfig config) -> std::unique_ptr<AvbEntityAm824AafBridge>
    {
        auto result = AvbEntityAm824AafBridge::create(std::move(config));
        if (!result) {
            std::fprintf(stderr, "BridgeUnderTest: the model was refused (error %d)\n", result.error().value());
            std::abort();
        }
        return std::move(*result);
    }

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

// A model in bytes the configuration does not own (a microcontroller's flash) is read where it is:
// the entity's descriptors are those bytes, not a copy, and its model ID is the one the bytes give.
TEST(am824_aaf_bridge, a_model_given_as_a_view_is_read_in_place)
{
    auto const owned = config_with("entity_audio.bin");
    std::vector<uint8_t> const flash = owned.descriptor_storage_blob;
    auto config = config_with("entity_audio.bin");
    config.descriptor_storage_blob.clear();
    config.descriptor_storage_view = flash;
    config.entity_model_id = ieee::Eui64{};
    EXPECT_EQ(entity_model_id_of(config), derived_entity_model_id(flash, "2016", false));
    auto bridge = AvbEntityAm824AafBridge::create(std::move(config));
    EXPECT_TRUE(bridge.has_value());
    if (!bridge) {
        return;
    }
    auto const* const storage = (*bridge)->kit().host().descriptor_storage();
    EXPECT_TRUE(storage != nullptr && storage->blob().data() == flash.data());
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

/// The redundant model's blob, each STREAM descriptor of type @p type (the outputs by default) handed to
/// @p patch with its index, in index order, to change in place.
template <typename Patch>
auto patched_redundant_blob(Patch const& patch, uint16_t const type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT) -> std::vector<uint8_t>
{
    auto blob = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_am824_aaf_bridge_redundant.bin");
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{blob});  // reads the blob in place
    for (uint16_t i = 0; storage.has_value(); ++i) {
        auto const d = storage->get_descriptor(0, type, i);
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
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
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

// The bridge's state is the entity's: Ready while either network's interface is, whichever it is.
TEST(am824_aaf_bridge, the_bridge_on_two_interfaces_is_ready_while_either_is)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    auto config = config_with("entity_am824_aaf_bridge_redundant.bin");
    config.interface_mac = BridgeUnderTest::port_mac(0);
    config.further_interfaces.push_back({.name = "no-such-interface-1", .mac = BridgeUnderTest::port_mac(1)});
    BridgeUnderTest bridge{std::move(config), true};
    EXPECT_TRUE(bridge.started());
    for (uint16_t const i : {uint16_t{0}, uint16_t{1}}) {
        bridge->on_link_up(i, sm::TimePoint{seconds{100}});
        bridge->on_gptp_announce(i, sm::TimePoint{seconds{101}}, true);
    }
    EXPECT_TRUE(bridge->state_string() == "Ready");

    bridge->on_link_down(0, sm::TimePoint{seconds{102}});  // interface 0's network fails
    EXPECT_TRUE(bridge->state_string(0) == "Down");
    EXPECT_TRUE(bridge->state_string(1) == "Ready");
    EXPECT_TRUE(bridge->state_string() == "Ready");

    bridge->on_link_down(1, sm::TimePoint{seconds{103}});
    EXPECT_TRUE(bridge->state_string() == "Down");
}

namespace {

/// The redundant bridge model, on two interfaces, its inputs left unconnected.
auto redundant_bridge_config() -> AvbEntityAudioIOConfig
{
    auto config = config_with("entity_am824_aaf_bridge_redundant.bin");
    config.interface_mac = BridgeUnderTest::port_mac(0);
    config.further_interfaces.push_back({.name = "no-such-interface-1", .mac = BridgeUnderTest::port_mac(1)});
    return config;
}

/// SET_STREAM_FORMAT of stream (@p type, @p index) to @p format, as a controller asks it: the status.
auto set_stream_format(BridgeUnderTest& bridge, uint16_t const type, uint16_t const index, uint64_t const format) -> uint8_t
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, atdecc::aem::AemStreamFormatPayload::LENGTH);
    header.controller_entity_id = ieee::Eui64{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x99};
    std::array<uint8_t, atdecc::aem::AemStreamFormatPayload::LENGTH> body{};
    span_store(std::span<uint8_t>{body}, atdecc::aem::AemStreamFormatPayload{.descriptor_type = type, .descriptor_index = index});
    span_store(
        std::span<uint8_t>{body}.subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format)), ieee::octlet_t{format});
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return bridge->components().aem_handler.handle_command(header, body, out).status;
}

/// The format GET_STREAM_FORMAT reports for stream (@p type, @p index).
auto reported_format(BridgeUnderTest& bridge, uint16_t const type, uint16_t const index) -> uint64_t
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_STREAM_FORMAT, atdecc::aem::AemGetStreamFormatCommandPayload::LENGTH);
    header.controller_entity_id = ieee::Eui64{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x99};
    atdecc::aem::AemGetStreamFormatCommandPayload const asked{.descriptor_type = type, .descriptor_index = index};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    EXPECT_EQ(
        bridge->components().aem_handler.handle_command(header, make_const_span(asked), out).status, atdecc::AEM_STATUS_SUCCESS);
    ieee::octlet_t format{0};
    span_load(format, std::span<uint8_t const>{out}.subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format), 8));
    return format.get();
}

/// The body of an ADD/REMOVE_AUDIO_MAPPINGS of @p mappings on stream port input @p port.
auto input_mappings_body(uint16_t const port, std::span<nanoavb::DynamicAudioMapping const> const mappings) -> std::vector<uint8_t>
{
    using atdecc::aem::AemAudioMapping;
    using atdecc::aem::AemAudioMappingsCommandHeader;
    std::vector<uint8_t> body(AemAudioMappingsCommandHeader::LENGTH + (mappings.size() * AemAudioMapping::LENGTH));
    span_store(
        std::span{body},
        AemAudioMappingsCommandHeader{
            .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT,
            .descriptor_index = port,
            .number_of_mappings = static_cast<uint16_t>(mappings.size())});
    for (size_t k = 0; k < mappings.size(); ++k) {
        auto const& m = mappings[k];
        span_store(
            std::span{body}.subspan(AemAudioMappingsCommandHeader::LENGTH + (k * AemAudioMapping::LENGTH)),
            AemAudioMapping{
                .stream_index = m.stream_index,
                .stream_channel = m.stream_channel,
                .cluster_offset = m.cluster_offset,
                .cluster_channel = m.cluster_channel});
    }
    return body;
}

/// Stream @p stream's channel @p channel mapped to the one-channel cluster @p cluster.
constexpr auto channel_to_cluster(uint16_t const stream, uint16_t const channel, uint16_t const cluster)
    -> nanoavb::DynamicAudioMapping
{
    return {.stream_index = stream, .stream_channel = channel, .cluster_offset = cluster, .cluster_channel = 0};
}

/// REMOVE_AUDIO_MAPPINGS of stream input @p stream's channels @p first to 7 from stream port input @p port, as
/// a controller asks it (channel k mapped to cluster k): the status.
auto remove_input_mappings(BridgeUnderTest& bridge, uint16_t const port, uint16_t const stream, uint16_t const first) -> uint8_t
{
    std::vector<nanoavb::DynamicAudioMapping> listed{};
    for (uint16_t k = first; k < 8; ++k) {
        listed.push_back(channel_to_cluster(stream, k, k));
    }
    auto const body = input_mappings_body(port, listed);
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, static_cast<uint16_t>(body.size()));
    header.controller_entity_id = ieee::Eui64{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x99};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return bridge->components().aem_handler.handle_command(header, body, out).status;
}

/// SET_MAX_TRANSIT_TIME of stream output @p index to @p offset_ns, as a controller asks it: the status.
auto set_max_transit_time(BridgeUnderTest& bridge, uint16_t const index, uint64_t const offset_ns) -> uint8_t
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH);
    header.controller_entity_id = ieee::Eui64{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x99};
    atdecc::aem::AemSetMaxTransitTimePayload const asked{
        .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = index, .max_transit_time = offset_ns};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return bridge->components().aem_handler.handle_command(header, make_const_span(asked), out).status;
}

}  // namespace

// Milan v1.3 8.3.2.3.1: a SET_STREAM_FORMAT of either input of a redundant pair changes both; one the
// other cannot take (its input runs) changes neither. The primary's audio mappings hold the format back
// for both (5.4.2.7): the secondary's change would change the primary's channels too.
TEST(am824_aaf_bridge, a_format_set_on_either_input_of_a_pair_is_taken_by_both_or_neither)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using atdecc::aem::DESCRIPTOR_STREAM_INPUT;
    auto config = redundant_bridge_config();
    config.atdecc_profile = "milan13";
    BridgeUnderTest bridge{std::move(config), false, false};
    EXPECT_TRUE(bridge.started());
    auto const primary = bridge->streams().aaf_in;
    auto const secondary = *bridge->streams().aaf_in_secondary;
    uint64_t const eight = reported_format(bridge, DESCRIPTOR_STREAM_INPUT, primary);
    auto const of = [eight](uint64_t const channels) {
        return (eight & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) | (channels << 22);
    };
    EXPECT_EQ(set_stream_format(bridge, DESCRIPTOR_STREAM_INPUT, secondary, of(2)), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(reported_format(bridge, DESCRIPTOR_STREAM_INPUT, secondary), eight);
    EXPECT_EQ(remove_input_mappings(bridge, primary, primary, 2), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_stream_format(bridge, DESCRIPTOR_STREAM_INPUT, secondary, of(2)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(reported_format(bridge, DESCRIPTOR_STREAM_INPUT, primary), of(2));
    EXPECT_EQ(reported_format(bridge, DESCRIPTOR_STREAM_INPUT, secondary), of(2));
    EXPECT_EQ(bridge->kit().listener()->stream_format(primary), of(2));

    EXPECT_TRUE(bridge->components().milan_acmp_listener->restore_binding(
        atdecc::MilanBinding{.listener_unique_id = secondary, .talker_entity_id = AAF_TALKER},
        sm::TimePoint{}));  // the secondary runs
    EXPECT_EQ(set_stream_format(bridge, DESCRIPTOR_STREAM_INPUT, primary, of(4)), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(reported_format(bridge, DESCRIPTOR_STREAM_INPUT, primary), of(2));
    EXPECT_EQ(bridge->kit().listener()->stream_format(primary), of(2));  // put back
}

namespace {

constexpr ieee::Eui64 BRIDGE_ENTITY{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
constexpr ieee::Eui64 WATCHING_CONTROLLER{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x77};

/// An AEM command frame of @p command with @p payload, from WATCHING_CONTROLLER to the bridge.
auto aem_frame(uint16_t const command, std::span<uint8_t const> const payload) -> std::vector<uint8_t>
{
    atdecc::AemDu header{};
    header.init_command(command, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + payload.size()));
    header.target_entity_id = BRIDGE_ENTITY;
    header.controller_entity_id = WATCHING_CONTROLLER;
    std::vector<uint8_t> frame(atdecc::AemDu::LENGTH + payload.size());
    span_store(std::span<uint8_t>{frame}, header);
    span_copy(std::span<uint8_t>{frame}.subspan(atdecc::AemDu::LENGTH), payload);
    return frame;
}

/// A controller registered for the bridge's notifications: (command, descriptor index) of each.
struct Notified
{
    std::vector<std::pair<uint16_t, uint16_t>> told{};
    std::vector<std::pair<uint16_t, nanoavb::DynamicAudioMapping>> mappings_told{};  ///< (command, mapping) of each listed

    explicit Notified(BridgeUnderTest& bridge)
    {
        auto& aem = bridge->components().aem_handler;
        aem.set_send_response([this](ieee::Eui48 const&, std::span<uint8_t const> const frame) {
            atdecc::AemDu header{};
            span_load(header, frame);
            if (header.is_unsolicited() && frame.size() >= atdecc::AemDu::LENGTH + 4) {
                ieee::doublet_t index{};
                span_load(index, frame.subspan(atdecc::AemDu::LENGTH + 2, 2));
                told.emplace_back(header.command_code(), index.get());
                note_mappings(header.command_code(), frame.subspan(atdecc::AemDu::LENGTH));
            }
            return true;
        });
        (void)aem.process_packet(
            ieee::Eui48{0x02, 0, 0, 0, 0, 0x77},
            aem_frame(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, {}),
            BRIDGE_ENTITY);
    }

    void note_mappings(uint16_t const command, std::span<uint8_t const> const body)
    {
        using atdecc::aem::AemAudioMapping;
        using atdecc::aem::AemAudioMappingsCommandHeader;
        if (command != atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS && command != atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS) {
            return;
        }
        AemAudioMappingsCommandHeader header{};
        span_load(header, body.first(AemAudioMappingsCommandHeader::LENGTH));
        for (size_t k = 0; k < header.number_of_mappings.get(); ++k) {
            AemAudioMapping m{};
            span_load(
                m, body.subspan(AemAudioMappingsCommandHeader::LENGTH + (k * AemAudioMapping::LENGTH), AemAudioMapping::LENGTH));
            mappings_told.emplace_back(
                command,
                nanoavb::DynamicAudioMapping{
                    .stream_index = m.stream_index.get(),
                    .stream_channel = m.stream_channel.get(),
                    .cluster_offset = m.cluster_offset.get(),
                    .cluster_channel = m.cluster_channel.get()});
        }
    }

    [[nodiscard]] auto was_told(uint16_t const command, nanoavb::DynamicAudioMapping const& mapping) const -> bool
    {
        return std::ranges::find(mappings_told, std::pair{command, mapping}) != mappings_told.end();
    }

    [[nodiscard]] auto was_told(uint16_t const command, uint16_t const index) const -> bool
    {
        return std::ranges::find(told, std::pair{command, index}) != told.end();
    }
};

}  // namespace

// Milan v1.3 8.3.2.3.1, 8.3.2.3.2: the change a pair's peer takes is notified to the registered controllers, after
// the response to the command.
TEST(am824_aaf_bridge, the_change_a_peer_takes_is_notified)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using atdecc::aem::DESCRIPTOR_STREAM_INPUT;
    BridgeUnderTest bridge{redundant_bridge_config(), false, false};
    Notified notified{bridge};
    auto const primary_in = bridge->streams().aaf_in;
    auto const secondary_in = *bridge->streams().aaf_in_secondary;
    EXPECT_EQ(remove_input_mappings(bridge, primary_in, primary_in, 2), atdecc::AEM_STATUS_SUCCESS);
    uint64_t const two = (reported_format(bridge, DESCRIPTOR_STREAM_INPUT, primary_in) & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) |
        (uint64_t{2} << 22);
    std::array<uint8_t, atdecc::aem::AemStreamFormatPayload::LENGTH> format{};
    span_store(
        std::span<uint8_t>{format},
        atdecc::aem::AemStreamFormatPayload{.descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = secondary_in});
    span_store(
        std::span<uint8_t>{format}.subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format)), ieee::octlet_t{two});
    (void)bridge->components().aem_handler.process_packet(
        ieee::Eui48{0x02, 0, 0, 0, 0, 0x77}, aem_frame(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format), BRIDGE_ENTITY);
    EXPECT_TRUE(notified.was_told(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, primary_in));

    std::array<uint8_t, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH> transit{};
    span_store(
        std::span<uint8_t>{transit},
        atdecc::aem::AemSetMaxTransitTimePayload{
            .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT,
            .descriptor_index = *bridge->streams().aaf_out_secondary,
            .max_transit_time = 3'000'000});
    (void)bridge->components().aem_handler.process_packet(
        ieee::Eui48{0x02, 0, 0, 0, 0, 0x77}, aem_frame(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, transit), BRIDGE_ENTITY);
    EXPECT_TRUE(notified.was_told(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, bridge->streams().aaf_out));
}

// Milan v1.3 8.3.2.1.4, 8.3.2.3.6, 8.3.2.3.7: a mapping of either input of a pair comes with the same one of
// the other; an ADD or a REMOVE of one adds or removes both, the change a controller did not list notified.
TEST(am824_aaf_bridge, the_mappings_of_a_pair_are_mirrored)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS;
    using atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS;
    BridgeUnderTest bridge{redundant_bridge_config(), false, false};
    auto const primary = bridge->streams().aaf_in;
    auto const secondary = *bridge->streams().aaf_in_secondary;
    auto const held = [&bridge, primary] {
        auto const port =
            bridge->components().aem_handler.dynamic_audio_maps()->port(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, primary);
        return std::vector<nanoavb::DynamicAudioMapping>{port.begin(), port.end()};
    };
    auto const holds = [&held](nanoavb::DynamicAudioMapping const& m) { return std::ranges::contains(held(), m); };
    EXPECT_EQ(held().size(), size_t{16});
    for (uint16_t k = 0; k < 8; ++k) {
        EXPECT_TRUE(holds(channel_to_cluster(primary, k, k)) && holds(channel_to_cluster(secondary, k, k)));
    }
    Notified notified{bridge};
    auto const status_of = [&bridge, primary](uint16_t const code, std::vector<nanoavb::DynamicAudioMapping> const& listed) {
        auto const body = input_mappings_body(primary, listed);
        atdecc::AemDu header{};
        header.init_command(code, static_cast<uint16_t>(body.size()));
        header.controller_entity_id = WATCHING_CONTROLLER;
        std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
        return bridge->components().aem_handler.handle_command(header, body, out).status;
    };
    auto const sent = [&bridge, primary](uint16_t const code, std::vector<nanoavb::DynamicAudioMapping> const& listed) {
        (void)bridge->components().aem_handler.process_packet(
            ieee::Eui48{0x02, 0, 0, 0, 0, 0x77}, aem_frame(code, input_mappings_body(primary, listed)), BRIDGE_ENTITY);
    };
    sent(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, {channel_to_cluster(secondary, 7, 7)});
    EXPECT_FALSE(holds(channel_to_cluster(primary, 7, 7)));
    EXPECT_FALSE(holds(channel_to_cluster(secondary, 7, 7)));
    EXPECT_TRUE(notified.was_told(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, channel_to_cluster(primary, 7, 7)));

    sent(AEM_COMMAND_ADD_AUDIO_MAPPINGS, {channel_to_cluster(primary, 7, 7)});
    EXPECT_TRUE(holds(channel_to_cluster(primary, 7, 7)));
    EXPECT_TRUE(holds(channel_to_cluster(secondary, 7, 7)));
    EXPECT_TRUE(notified.was_told(AEM_COMMAND_ADD_AUDIO_MAPPINGS, channel_to_cluster(secondary, 7, 7)));

    // Two mappings that conflict through the pair (its cluster channel fed twice): neither is applied.
    sent(AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, {channel_to_cluster(primary, 6, 6)});
    auto const before = held();
    EXPECT_EQ(
        status_of(AEM_COMMAND_ADD_AUDIO_MAPPINGS, {channel_to_cluster(primary, 6, 6), channel_to_cluster(secondary, 5, 6)}),
        atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(held(), before);

    // A command that lists both of a pair's mappings changed nothing it did not ask for: no more is told
    // (the requester hears nothing of its own command).
    auto const told = notified.mappings_told.size();
    sent(AEM_COMMAND_ADD_AUDIO_MAPPINGS, {channel_to_cluster(primary, 6, 6), channel_to_cluster(secondary, 6, 6)});
    EXPECT_TRUE(holds(channel_to_cluster(primary, 6, 6)));
    EXPECT_EQ(notified.mappings_told.size(), told);
}

// Milan v1.3 5.3.8.1: the formats a pair takes are both saved.
TEST(am824_aaf_bridge, the_formats_a_pair_takes_are_both_saved)
{
    SKIP_WITHOUT_STATE_STORE();
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using atdecc::aem::DESCRIPTOR_STREAM_INPUT;
    auto const dir = std::filesystem::temp_directory_path() / "statusbar_bridge_pair_formats_test";
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);  // the package makes the state directory; the entity, its own in it
    auto config = redundant_bridge_config();
    config.state_dir = dir.string();
    BridgeUnderTest bridge{std::move(config), false, false};
    auto const primary_in = bridge->streams().aaf_in;
    auto const secondary_in = *bridge->streams().aaf_in_secondary;
    EXPECT_EQ(remove_input_mappings(bridge, primary_in, primary_in, 2), atdecc::AEM_STATUS_SUCCESS);
    uint64_t const two = (reported_format(bridge, DESCRIPTOR_STREAM_INPUT, primary_in) & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) |
        (uint64_t{2} << 22);
    EXPECT_EQ(set_stream_format(bridge, DESCRIPTOR_STREAM_INPUT, primary_in, two), atdecc::AEM_STATUS_SUCCESS);
    auto const saved =
        load_stream_formats((dir / entity_state_dir_name(BRIDGE_ENTITY) / entity_state_file::STREAM_FORMATS).string());
    EXPECT_TRUE(saved.has_value());
    if (saved.has_value()) {
        auto const of = [&saved](uint16_t const index) {
            auto const* const found = std::ranges::find(*saved, index, &SavedStreamFormat::descriptor_index);
            return found != saved->end() ? found->format : uint64_t{0};
        };
        EXPECT_EQ(of(primary_in), two);
        EXPECT_EQ(of(secondary_in), two);
    }
    std::filesystem::remove_all(dir);
}

// A format the peer's descriptor does not list is taken by neither (Milan v1.3 8.3.2.3.1).
TEST(am824_aaf_bridge, a_format_the_peer_does_not_list_is_taken_by_neither)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using atdecc::aem::DESCRIPTOR_STREAM_INPUT;
    auto config = redundant_bridge_config();
    config.descriptor_storage_blob = patched_redundant_blob(
        [](uint16_t const i, std::span<uint8_t> const d) {
            if (i == 3) {  // the secondary lists its current format alone, not "up to" its channels
                auto const formats_offset = static_cast<size_t>((d[82] << 8U) | d[83]);
                std::ranges::copy(d.subspan(CURRENT_FORMAT, 8), d.subspan(formats_offset, 8).begin());
            }
        },
        DESCRIPTOR_STREAM_INPUT);
    BridgeUnderTest bridge{std::move(config), false, false};
    EXPECT_TRUE(bridge.started());
    auto const primary_in = bridge->streams().aaf_in;
    EXPECT_EQ(remove_input_mappings(bridge, primary_in, primary_in, 2), atdecc::AEM_STATUS_SUCCESS);
    uint64_t const eight = reported_format(bridge, DESCRIPTOR_STREAM_INPUT, primary_in);
    uint64_t const two = (eight & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) | (uint64_t{2} << 22);
    EXPECT_EQ(set_stream_format(bridge, DESCRIPTOR_STREAM_INPUT, primary_in, two), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(reported_format(bridge, DESCRIPTOR_STREAM_INPUT, primary_in), eight);
    EXPECT_EQ(bridge->kit().listener()->stream_format(primary_in), eight);
}

// Milan v1.3 8.3.2.3.2: a SET_MAX_TRANSIT_TIME of either output of a pair changes both; one the other
// refuses changes neither.
TEST(am824_aaf_bridge, a_presentation_offset_set_on_either_output_of_a_pair_is_taken_by_both_or_neither)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    BridgeUnderTest bridge{redundant_bridge_config(), false, false};
    auto const primary = bridge->streams().aaf_out;
    auto const secondary = *bridge->streams().aaf_out_secondary;
    auto& kit = bridge->kit();
    uint32_t const before = kit.presentation_offset_ns(primary);
    EXPECT_EQ(set_max_transit_time(bridge, secondary, 3'000'000), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(kit.presentation_offset_ns(primary), 3'000'000U);
    EXPECT_EQ(kit.presentation_offset_ns(secondary), 3'000'000U);

    kit.set_on_presentation_offset_changed([secondary](uint16_t const idx, uint32_t) {
        return idx == secondary ? atdecc::AEM_STATUS_STREAM_IS_RUNNING : atdecc::AEM_STATUS_SUCCESS;
    });
    EXPECT_EQ(set_max_transit_time(bridge, primary, 4'000'000), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(kit.presentation_offset_ns(primary), 3'000'000U);  // put back
    EXPECT_EQ(kit.presentation_offset_ns(secondary), 3'000'000U);
    EXPECT_NE(before, 3'000'000U);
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
// The bridge tells its kit each tick's gPTP time: none before the first tick, then that tick's.
TEST(am824_aaf_bridge, a_tick_tells_the_kit_its_gptp_time)
{
    BridgeUnderTest bridge;
    EXPECT_TRUE(bridge.started());
    EXPECT_FALSE(bridge->kit().last_gptp_wake().has_value());
    bridge.tick_at(NOW.count());
    EXPECT_TRUE(bridge->kit().last_gptp_wake() == MediaGptpClock::from_ns(NOW.count()));
    bridge.tick_at((NOW + AHEAD).count());
    EXPECT_TRUE(bridge->kit().last_gptp_wake() == MediaGptpClock::from_ns((NOW + AHEAD).count()));
}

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
    EXPECT_TRUE(slot != nullptr && static_cast<bool>(slot->on_clock));
    if (slot == nullptr || !slot->on_clock) {
        return;
    }
    double const ratio = 1.0 - 30e-6;
    for (int k = 0; k < 2000; ++k) {  // a third of a second of a 96 kHz talker 30 ppm slow, SYT_INTERVAL 16
        double const nominal_ns = static_cast<double>(k * 16) * 1e9 / 96'000.0;
        auto const ts = static_cast<uint64_t>(NOW.count() + std::llround(nominal_ns * ratio));
        tell_clock(*slot, static_cast<int64_t>(ts), static_cast<uint32_t>(k * 16), static_cast<int64_t>(ts) - AHEAD.count());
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

// Milan v1.3 8.3.2.1.3, 8.3.2.3.3: the clock sources of a CRF input pair are one clock. Either in force, the
// media clock follows the pair's recovery; from one to the other restarts nothing, while a move from another
// source toggles mr.
TEST(am824_aaf_bridge, the_clock_sources_of_a_crf_pair_are_one_clock)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    BridgeUnderTest bridge{redundant_bridge_config(), false, false};
    auto& kit = bridge->kit();
    EXPECT_TRUE(bridge->streams().crf_in_secondary.has_value());
    EXPECT_TRUE(kit.is_crf_clock_source(2) && kit.is_crf_clock_source(3));
    EXPECT_FALSE(kit.is_crf_clock_source(0) || kit.is_crf_clock_source(1));
    auto* const slot = kit.listener()->slot_for(*bridge->streams().crf_in);
    EXPECT_TRUE(slot != nullptr && static_cast<bool>(slot->on_clock));
    if (slot == nullptr || !slot->on_clock) {
        return;
    }
    double const ratio = 1.0 - 30e-6;
    for (int k = 0; k < 200; ++k) {  // 0.4 s of a CRF talker 30 ppm slow, a timestamp each 2 ms
        auto const ts = static_cast<uint64_t>(NOW.count() + std::llround(static_cast<double>(k) * 2e6 * ratio));
        tell_clock(*slot, static_cast<int64_t>(ts), 0, static_cast<int64_t>(ts) - AHEAD.count());
    }
    auto const restarts = [&kit, &bridge] { return kit.talker().media_clock_restart_requests(bridge->streams().aaf_out); };
    uint32_t const before = restarts();
    EXPECT_EQ(set_clock_source(bridge, 3), atdecc::AEM_STATUS_SUCCESS);  // the secondary's
    bridge.tick_at(NOW.count());
    EXPECT_TRUE(std::abs(bridge->last_media_rate() - ratio) <= (CrfPhaseFollower::MAX_TRIM * ratio) + 1e-9);
    EXPECT_EQ(restarts(), before + 1);  // from the local clock
    EXPECT_EQ(set_clock_source(bridge, 2), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set_clock_source(bridge, 3), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(restarts(), before + 1);  // within the pair: one clock
    EXPECT_EQ(set_clock_source(bridge, 0), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(restarts(), before + 2);
}

// Milan v1.3 8.3.2.1.3: under a CRF pair's clock source the media clock is locked while either stream of the
// pair is: the primary's network may fail.
TEST(am824_aaf_bridge, the_media_clock_of_a_crf_pair_is_locked_while_either_stream_is)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    BridgeUnderTest bridge{redundant_bridge_config(), false, false};
    auto& kit = bridge->kit();
    auto* const secondary = kit.listener()->slot_for(*bridge->streams().crf_in_secondary);
    EXPECT_TRUE(secondary != nullptr);
    if (secondary == nullptr) {
        return;
    }
    auto const locked = [&bridge] {
        atdecc::AemDu header{};
        header.init_command(atdecc::AEM_COMMAND_GET_COUNTERS, atdecc::aem::AemGetCountersCommandPayload::LENGTH);
        header.controller_entity_id = WATCHING_CONTROLLER;
        atdecc::aem::AemGetCountersCommandPayload const asked{
            .descriptor_type = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, .descriptor_index = 0};
        std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
        (void)bridge->components().aem_handler.handle_command(header, make_const_span(asked), out);
        atdecc::aem::AemCountersPayload counters{};
        span_load(counters, std::span<uint8_t const>{out}.first(atdecc::aem::AemCountersPayload::LENGTH));
        return counters.counters[ClockDomainCounters::LOCKED].get();
    };
    EXPECT_EQ(set_clock_source(bridge, 3), atdecc::AEM_STATUS_SUCCESS);
    kit.end_cycle(NOW.count());
    uint32_t const before = locked();
    secondary->counters.is_locked.store(true);  // the secondary has locked; the primary has nothing
    kit.end_cycle(NOW.count() + PACKET_NS);
    EXPECT_EQ(locked(), before + 1);
}

// Milan v1.3 8.3.5, 5.4.2.23: a Domain the second network's MSRP adopts is told as a change of AVB_INTERFACE 1's
// GET_AVB_INFO, not of interface 0's.
TEST(am824_aaf_bridge, a_domain_adopted_on_interface_1_is_told_as_its_avb_info)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto config = redundant_bridge_config();
    config.atdecc_profile = "milan13";
    BridgeUnderTest bridge{std::move(config), false, false};
    Notified notified{bridge};
    std::vector<std::vector<uint8_t>> out;
    nanoavb::MsrpHandler<> far_bridge{
        srp::msrp::MsrpConfig{}, nanoavb::MsrpCallbacks{.send_packet = [&out](std::span<uint8_t const> p) {
            out.emplace_back(p.begin(), p.end());
            return true;
        }}};
    far_bridge.set_domain(nanoavb::DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    sm::TimePoint now{std::chrono::seconds{1}};
    (void)far_bridge.declare_domain(now);
    auto& msrp = bridge->components().msrp(1);
    for (int round = 0; round < 6; ++round) {
        now += std::chrono::milliseconds{120};
        far_bridge.tick(now);
        msrp.tick(now);
        for (auto const& p : out) {
            msrp.receive_packet(p, now);
            EXPECT_EQ(msrp.malformed_pdu_count(), 0U);  // every PDU sent is read whole
        }
        out.clear();
    }
    EXPECT_EQ(bridge->kit().current_vlan_id(1), uint16_t{5});
    EXPECT_TRUE(notified.was_told(atdecc::AEM_COMMAND_GET_AVB_INFO, 1));
    EXPECT_FALSE(notified.was_told(atdecc::AEM_COMMAND_GET_AVB_INFO, 0));
}

// Milan v1.3 8.3.4, 5.4.2.23: each AVB interface reports its own link: the delay its own ptp4l tells, or
// the one its owner told of it, and a notification names the interface it is of.
TEST(am824_aaf_bridge, each_interface_reports_its_own_link_delay)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto config = redundant_bridge_config();
    config.atdecc_profile = "milan13";
    BridgeUnderTest bridge{std::move(config), false, false};
    Notified notified{bridge};
    auto& host = bridge->kit().host();
    auto const told = [&notified](uint16_t const index) {
        return std::ranges::count(notified.told, std::pair{atdecc::AEM_COMMAND_GET_AVB_INFO, index});
    };

    // Interface 1's ptp4l (its client never attached here: its state is told by hand).
    host.follow_ptp4l_grandmaster(
        ptpclient::PtpManagementConfig{.uds_address = "/no-such-directory/ptp4l-1", .port_interface = "no-such-interface-1"}, 1);
    ptpclient::PtpManagementState state{.status = ptpclient::PtpManagementStatus::locked};
    state.peer_mean_path_delay_ns = 5120;
    host.on_ptp4l_state(1, 2'000'000'000, state);
    EXPECT_EQ(host.avb_info(1).propagation_delay, uint32_t{5120});
    EXPECT_EQ(host.avb_info(0).propagation_delay, uint32_t{0});
    EXPECT_EQ(told(1), 1);
    EXPECT_EQ(told(0), 0);

    host.set_propagation_delay_ns(250);
    host.set_propagation_delay_ns(700, 1);
    host.set_propagation_delay_ns(9, 7);  // no such interface: nothing
    EXPECT_EQ(host.avb_info(0).propagation_delay, uint32_t{250});
    EXPECT_EQ(host.avb_info(1).propagation_delay, uint32_t{700});
    EXPECT_EQ(told(0), 1);
    EXPECT_EQ(told(1), 2);
}

// IEEE 1722.1-2021 6.2.2.8: entities with one entity_model_id have one model, and a controller keeps a
// model it has read by that ID. A derived ID is the OUI-36 70-B3-D5-ED-C and 28 bits of a hash of what
// decides the static model: the blob, the ATDECC version it is sent in, the profile. The values are
// pinned: a model must keep its ID from one build to the next.
TEST(entity_model_id, a_derived_id_follows_the_blob_the_version_and_the_profile)
{
    std::array<uint8_t, 3> const blob{1, 2, 3};
    std::array<uint8_t, 3> const other{1, 2, 4};
    EXPECT_EQ(derived_entity_model_id(blob, "2021", true).to_uint64(), uint64_t{0x70B3'D5ED'CCDE'C390});
    EXPECT_EQ(derived_entity_model_id(blob, "2021", false).to_uint64(), uint64_t{0x70B3'D5ED'C7F3'4F0F});
    EXPECT_EQ(derived_entity_model_id(blob, "2016", true).to_uint64(), uint64_t{0x70B3'D5ED'C810'6981});
    EXPECT_EQ(derived_entity_model_id(other, "2021", true).to_uint64(), uint64_t{0x70B3'D5ED'C293'E242});
    EXPECT_EQ(derived_entity_model_id({}, "", false).to_uint64(), uint64_t{0x70B3'D5ED'C9FB'9A17});
    EXPECT_EQ(derived_entity_model_id(blob, "2021", true), derived_entity_model_id(blob, "2021", true));
}

namespace {

/// @p blob with @p text, zero filled, as its ENTITY descriptor's firmware_version: what a package
/// of the release @p text names ships.
auto with_firmware_version(std::vector<uint8_t> blob, std::string_view const text) -> std::vector<uint8_t>
{
    auto const field = firmware_version_in(blob);
    auto const at = blob.begin() + (field.data() - blob.data());
    std::fill_n(at, field.size(), uint8_t{0});
    std::ranges::copy(text, at);
    return blob;
}

/// @p blob with the octet at @p offset from the start of its firmware_version changed.
auto changed_beside_the_version(std::vector<uint8_t> blob, std::ptrdiff_t const offset) -> std::vector<uint8_t>
{
    auto const field = firmware_version_in(blob);
    blob[static_cast<size_t>((field.data() - blob.data()) + offset)] ^= 0x01U;
    return blob;
}

}  // namespace

// A packaged blob carries its package's version in the ENTITY descriptor's firmware_version, so an ID
// that hashed it gave every model another ID in every release, and the state saved for the model was
// set aside at each update. The ID is of the model: entity_audio_aaf.bin, served as Milan, has one.
TEST(entity_model_id, a_derived_id_does_not_follow_the_firmware_version)
{
    auto const blob = config_with("entity_audio_aaf.bin").descriptor_storage_blob;
    EXPECT_EQ(firmware_version_in(blob).size(), size_t{64});
    auto const id = derived_entity_model_id(blob, "2021", true);
    EXPECT_EQ(id.to_uint64(), uint64_t{0x70B3'D5ED'C231'C6BA});
    for (std::string_view const release :
         {"", "4.1.1", "4.1.3", "5.0.0", "a version of sixty-four octets, the whole of the field it is in!"}) {
        EXPECT_EQ(derived_entity_model_id(with_firmware_version(blob, release), "2021", true), id);
    }

    // The octets on either side of the field are the model's.
    EXPECT_TRUE(!(derived_entity_model_id(changed_beside_the_version(blob, -1), "2021", true) == id));
    EXPECT_TRUE(!(derived_entity_model_id(changed_beside_the_version(blob, 64), "2021", true) == id));
    EXPECT_TRUE(!(derived_entity_model_id(changed_beside_the_version(blob, 0), "2021", true) != id));
    EXPECT_TRUE(!(derived_entity_model_id(changed_beside_the_version(blob, 63), "2021", true) != id));
}

// Releases 4.0.0 to 4.1.3 hashed the blob whole. The IDs they gave this model are known, so what an
// entity saved under one is found again: the two pinned here are the IDs one node reported on 4.1.1
// and on 4.1.3.
TEST(entity_model_id, the_ids_earlier_releases_gave_a_model_are_known)
{
    auto const blob = config_with("entity_audio_aaf.bin").descriptor_storage_blob;
    auto const earlier = earlier_derived_entity_model_ids(blob, "2021", true);
    EXPECT_EQ(earlier.size(), size_t{6});
    EXPECT_EQ(earlier[0].to_uint64(), uint64_t{0x70B3'D5ED'C2DA'9142});  // the blob as it is, "0.0.0-test"
    EXPECT_EQ(earlier[1].to_uint64(), uint64_t{0x70B3'D5ED'C486'D616});  // 4.0.0
    EXPECT_EQ(earlier[2].to_uint64(), uint64_t{0x70B3'D5ED'CDC1'CD52});  // 4.1.0
    EXPECT_EQ(earlier[3].to_uint64(), uint64_t{0x70B3'D5ED'CAFC'CF1F});  // 4.1.1
    EXPECT_EQ(earlier[4].to_uint64(), uint64_t{0x70B3'D5ED'C446'5487});  // 4.1.2
    EXPECT_EQ(earlier[5].to_uint64(), uint64_t{0x70B3'D5ED'C557'F177});  // 4.1.3

    // Whatever version the blob in hand carries, the releases' IDs are the same.
    auto const of_another = earlier_derived_entity_model_ids(with_firmware_version(blob, "9.9.9"), "2021", true);
    EXPECT_TRUE(std::equal(earlier.begin() + 1, earlier.end(), of_another.begin() + 1));
    EXPECT_TRUE(!(of_another[0] == earlier[0]));
    EXPECT_TRUE(!std::ranges::contains(earlier, derived_entity_model_id(blob, "2021", true)));
}

// What saved state records of a model: every descriptor but the ENTITY, each with a hash that follows
// its octets, the ATDECC version and the profile, and nothing else.
TEST(entity_model_id, the_descriptors_of_a_model_are_recorded_without_its_entity_descriptor)
{
    using namespace atdecc::aem;
    auto const blob = config_with("entity_audio_aaf.bin").descriptor_storage_blob;
    auto const recorded = model_descriptors_of(blob, "2021", true);
    size_t in_blob = 0;
    DescriptorStorage::create(blob)->for_every_descriptor(
        [&in_blob](uint16_t, uint16_t, uint16_t, std::span<uint8_t const>) { ++in_blob; });
    EXPECT_TRUE(in_blob > 20);
    EXPECT_EQ(recorded.size(), in_blob - 1);
    EXPECT_FALSE(std::ranges::contains(recorded, DESCRIPTOR_ENTITY, &ModelDescriptor::type));
    EXPECT_TRUE(std::ranges::contains(recorded, DESCRIPTOR_STREAM_INPUT, &ModelDescriptor::type));

    // A release's version string changes nothing of it; an octet of one descriptor changes that one.
    EXPECT_TRUE(model_descriptors_of(with_firmware_version(blob, "9.9.9"), "2021", true) == recorded);
    auto edited = blob;
    auto const input = *DescriptorStorage::create(blob)->get_descriptor(0, DESCRIPTOR_STREAM_INPUT, 0);
    edited[static_cast<size_t>(input.data() - blob.data()) + 4U] ^= 0x01U;  // in its object_name
    auto const of_edited = model_descriptors_of(edited, "2021", true);
    EXPECT_EQ(of_edited.size(), recorded.size());
    EXPECT_EQ(std::ranges::count_if(of_edited, [&recorded](ModelDescriptor const& d) { return !holds_unchanged(recorded, d); }), 1);
    EXPECT_FALSE(object_unchanged(recorded, of_edited, DESCRIPTOR_STREAM_INPUT, 0));
    EXPECT_TRUE(object_unchanged(recorded, of_edited, DESCRIPTOR_STREAM_OUTPUT, 0));

    // The version and the profile change what a controller reads of every descriptor.
    for (auto const& other : {model_descriptors_of(blob, "2016", true), model_descriptors_of(blob, "2021", false)}) {
        EXPECT_EQ(other.size(), recorded.size());
        EXPECT_TRUE(std::ranges::none_of(other, [&recorded](ModelDescriptor const& d) { return holds_unchanged(recorded, d); }));
    }
    EXPECT_TRUE(model_descriptors_of({}, "2021", true).empty());
}

// The bridge's models each report an ID of their own when the configuration gives none, in the ENTITY
// descriptor and so in ADP; one the configuration gives stands; and nothing a controller sets moves it.
TEST(entity_model_id, each_model_reports_its_own_unless_the_configuration_gives_one)
{
    auto const reported = [](AvbEntityAudioIOConfig config) {
        BridgeUnderTest bridge{std::move(config), false, false};
        return bridge->components().adp_advertiser.adpdu().entity_model_id;
    };
    auto plain = config_with("entity_am824_aaf_bridge_mac.bin");
    plain.entity_model_id = {};
    auto redundant = redundant_bridge_config();
    redundant.entity_model_id = {};
    auto const plain_id = reported(plain);
    auto const redundant_id = reported(redundant);
    EXPECT_EQ(plain_id, derived_entity_model_id(plain.descriptor_storage_blob, "2016", false));
    EXPECT_EQ(plain_id.to_uint64() >> 28U, DERIVED_MODEL_ID_PREFIX >> 28U);
    EXPECT_TRUE(!(plain_id == redundant_id));
    EXPECT_EQ(reported(plain), plain_id);  // the same on every start

    // The profile and the version change what a controller reads: another ID for each.
    auto milan = plain;
    milan.atdecc_profile = "milan13";
    EXPECT_EQ(reported(milan), derived_entity_model_id(plain.descriptor_storage_blob, "2021", true));
    auto versioned = plain;
    versioned.atdecc_version = "2021";
    EXPECT_EQ(reported(versioned), derived_entity_model_id(plain.descriptor_storage_blob, "2021", false));

    // What identifies the device, not the model, is not in it.
    auto renamed = plain;
    renamed.entity_name = "another name";
    renamed.entity_id = ieee::Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x99};
    EXPECT_EQ(reported(renamed), plain_id);

    auto given = plain;
    given.entity_model_id = ieee::Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    EXPECT_EQ(reported(given), given.entity_model_id);
}

// Milan v1.3 5.3.3.10, 5.3.12: the bridge's models carry an IDENTIFY control, so a controller can ask the
// box to show itself. ADP says which control it is, it takes 255 and 0 and no other value, and the owner is
// told each change.
TEST(am824_aaf_bridge, each_model_has_an_identify_control_a_controller_can_set)
{
    // The redundant model runs on two AVB interfaces: a build with room for one leaves it out.
    std::vector<char const*> models{"entity_am824_aaf_bridge_mac.bin"};
    if constexpr (nanoavb::MAX_AVB_INTERFACES >= 2) {
        models.push_back("entity_am824_aaf_bridge_redundant.bin");
    }
    for (char const* const model : models) {
        auto config = config_with(model);
        if (std::string_view{model}.find("redundant") != std::string_view::npos) {
            config = redundant_bridge_config();
        }
        config.atdecc_profile = "milan13";
        BridgeUnderTest bridge{std::move(config), false, false};
        auto& aem = bridge->components().aem_handler;
        auto const index = aem.identify_control_index();
        EXPECT_TRUE(index.has_value());
        auto const& adpdu = bridge->components().adp_advertiser.adpdu();
        EXPECT_TRUE(adpdu.has_entity_capability(atdecc::entity_capabilities::AEM_IDENTIFY_CONTROL_INDEX_VALID));
        EXPECT_EQ(adpdu.identify_control_index.get(), index.value_or(0xFFFF));
        std::vector<bool> shown;
        aem.set_identify_changed([&shown](bool const identifying) { shown.push_back(identifying); });
        auto const set_identify = [&aem, &index](uint8_t const value) {
            std::array<uint8_t, atdecc::aem::AemControlPayloadHeader::LENGTH + 1> body{};
            span_store(
                std::span<uint8_t>{body},
                atdecc::aem::AemControlPayloadHeader{
                    .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = index.value_or(0)});
            body.back() = value;
            atdecc::AemDu header{};
            header.init_command(
                atdecc::AEM_COMMAND_SET_CONTROL, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
            std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
            return aem.handle_command(header, body, out).status;
        };
        EXPECT_EQ(set_identify(255), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(set_identify(7), atdecc::AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_EQ(set_identify(0), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE((shown == std::vector<bool>{true, false}));
    }
}

namespace {

constexpr size_t FRAMES_48K = 6;  // a Class A packet at 48 kHz

/// An AM824 talker at 48 kHz connected to one input of a bridge over the 48 kHz model.
class Talker48k
{
  public:
    Talker48k(BridgeUnderTest& bridge, uint16_t const input)
        : bridge_{bridge}
        , id_{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x01, static_cast<uint8_t>(input)}
        , input_{input}
    {
        bridge_->kit().listener()->on_listener_connected(input, id_, GROUP, sm::TimePoint{});
    }

    /// Packet @p k, presented AHEAD after it is received: channel @p ch of each frame at own_level(ch).
    void send(int64_t const k)
    {
        avtp::Am824Pdu pdu{};
        pdu.init(tsn::StreamId{}, 8, avtp::Am824SampleRate::rate_48_khz);
        std::array<uint8_t, avtp::Am824Pdu::HEADER_LENGTH + (FRAMES_48K * 8 * 4)> frame{};
        auto const payload = std::span<uint8_t>{frame}.subspan(avtp::Am824Pdu::HEADER_LENGTH);
        avtp::Nanoseconds const at{NOW.count() + (k * PACKET_NS)};
        auto const fill = [this](uint8_t const ch, std::span<float> const samples) { std::ranges::fill(samples, own_level(ch)); };
        (void)avtp::am824_serialize_mbla(context_, pdu, payload, FRAMES_48K, at + AHEAD, fill);
        span_store(std::span<uint8_t>{frame}.first(avtp::Am824Pdu::HEADER_LENGTH), pdu);
        span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(id_));
        bridge_->kit().listener()->on_stream_rx_frame(frame, at);
    }

    /// The level of channel @p ch of this talker's eight: no other channel's of either talker.
    [[nodiscard]] auto own_level(size_t const ch) const -> float { return 0.5F * level(ch + (size_t{8} * input_)); }

    /// Whether every frame of @p out carries this talker's eight channels, each on its own.
    [[nodiscard]] auto is_on(std::span<float const> const out) const -> bool
    {
        constexpr size_t CHANNELS = AvbEntityAm824AafBridge::CHANNELS;
        bool same = out.size() == FRAMES_48K * CHANNELS;
        for (size_t i = 0; i < out.size(); ++i) {
            same = same && std::abs(out[i] - own_level(i % CHANNELS)) < 1e-5F;
        }
        return same;
    }

  private:
    BridgeUnderTest& bridge_;
    ieee::Eui64 id_;
    uint16_t input_;
    avtp::Am824StreamOutputContext context_{tsn::StreamId{}, avtp::Am824SampleRate::rate_48_khz, 8, 0};
};

/// The 48 kHz bridge from AM824 to AAF, its inputs left unconnected.
auto to_aaf_config() -> AvbEntityAudioIOConfig
{
    return config_with("entity_am824_to_aaf_48k.bin");
}

/// Whether every sample of @p out is silence, and there are some.
auto is_silent(std::span<float const> const out) -> bool
{
    return !out.empty() && std::ranges::all_of(out, [](float const s) { return s == 0.0F; });
}

/// Two thirds of a second of an AM824 talker at 48 kHz whose clock runs at @p ratio of nominal, a
/// timestamp every SYT_INTERVAL (8) samples, into input @p index; false when nothing takes them.
auto feed_48k_clock(BridgeUnderTest& bridge, uint16_t const index, double const ratio) -> bool
{
    auto* const slot = bridge->kit().listener()->slot_for(index);
    if (slot == nullptr || !slot->on_clock) {
        return false;
    }
    for (int k = 0; k < 4000; ++k) {
        double const nominal_ns = static_cast<double>(k * 8) * 1e9 / 48'000.0;
        auto const ts = static_cast<uint64_t>(NOW.count() + std::llround(nominal_ns * ratio));
        tell_clock(*slot, static_cast<int64_t>(ts), static_cast<uint32_t>(k * 8), static_cast<int64_t>(ts) - AHEAD.count());
    }
    return true;
}

}  // namespace

// The 48 kHz model has two AM824 inputs and two AAF outputs and nothing the other way: two routes, the
// first input to the first output, at the model's rate.
TEST(am824_to_aaf_48k, each_am824_input_has_the_aaf_output_of_its_place)
{
    auto bridge = AvbEntityAm824AafBridge::create(to_aaf_config());
    EXPECT_TRUE(bridge.has_value());
    if (!bridge) {
        return;
    }
    auto const& routes = (*bridge)->routes();
    EXPECT_EQ(routes.size(), size_t{2});
    for (uint16_t i = 0; i < routes.size(); ++i) {
        EXPECT_TRUE(routes[i].from == StreamKind::am824);
        EXPECT_EQ(routes[i].input, i);
        EXPECT_EQ(routes[i].output, i);
    }
    EXPECT_EQ((*bridge)->sample_rate(), 48'000U);
    EXPECT_TRUE((*bridge)->streams().crf_in == std::optional<uint16_t>{2});
    EXPECT_EQ((*bridge)->streams().aaf_in, AvbEntityAm824AafBridge::NO_STREAM);
    EXPECT_TRUE((*bridge)->lane(1) != nullptr && (*bridge)->lane(2) == nullptr);
    EXPECT_TRUE((*bridge)->am824_out_frames().empty());  // no such output
}

// Sixteen channels: each input's eight go out on its own output, in their order, and neither's on the
// other's.
TEST(am824_to_aaf_48k, each_inputs_audio_reaches_its_own_output)
{
    BridgeUnderTest bridge{to_aaf_config(), false, false};
    EXPECT_TRUE(bridge.started());
    Talker48k first{bridge, 0};
    Talker48k second{bridge, 1};
    for (int64_t k = 0; k < 2; ++k) {  // the second packet queues the first
        first.send(k);
        second.send(k);
    }
    bridge.tick_at((NOW + AHEAD).count());
    EXPECT_TRUE(first.is_on(bridge->out_frames(0)));
    EXPECT_TRUE(second.is_on(bridge->out_frames(1)));
    EXPECT_FALSE(first.is_on(bridge->out_frames(1)));
}

namespace {

/// The channels of the first frame of the AAF AVTPDU in @p frame (a tagged Ethernet frame), 32-bit samples
/// as full-scale fractions; none for another frame, or one not of the stream @p id.
auto first_aaf_frame(std::span<uint8_t const> const frame, ieee::Eui64 const& id) -> std::vector<float>
{
    constexpr size_t TAGGED_HEADER_LENGTH = 18;
    constexpr size_t STREAM_ID = 4;
    auto const pdu = frame.subspan(TAGGED_HEADER_LENGTH);
    std::vector<float> channels{};
    if (!avtp::aaf_parse_header(pdu).has_value() || !std::ranges::equal(pdu.subspan(STREAM_ID, 8), make_const_span(id))) {
        return channels;
    }
    auto const samples = pdu.subspan(avtp::AafPdu::HEADER_LENGTH);
    for (size_t ch = 0; ch < AvbEntityAm824AafBridge::CHANNELS; ++ch) {
        ieee::quadlet_t sample{};
        span_load(sample, samples.subspan(ch * sizeof(sample), sizeof(sample)));
        channels.push_back(static_cast<float>(static_cast<double>(static_cast<int32_t>(sample.get())) / 2147483648.0));
    }
    return channels;
}

}  // namespace

// On the wire each AAF stream, by its stream ID, carries the eight channels of its own AM824 input.
TEST(am824_to_aaf_48k, each_stream_sends_its_own_inputs_channels)
{
    auto config = to_aaf_config();
    config.interface_mac = BridgeUnderTest::port_mac(0);
    config.gate_talker_on_listener = false;
    BridgeUnderTest bridge{std::move(config), true, false};
    auto* const wire = bridge->kit().stream_port(0).test_port();
    EXPECT_TRUE(wire != nullptr);
    if (wire == nullptr) {
        return;
    }
    std::array<Talker48k, 2> talkers{Talker48k{bridge, 0}, Talker48k{bridge, 1}};
    for (int64_t k = 0; k < 2; ++k) {
        talkers[0].send(k);
        talkers[1].send(k);
    }
    bridge.tick_at((NOW + AHEAD).count());
    std::array<int, 2> matched{};
    for (auto sent = wire->pop_tx(); sent.has_value(); sent = wire->pop_tx()) {
        for (uint16_t i = 0; i < 2; ++i) {
            auto const channels = first_aaf_frame(sent->frame, bridge->components().talker_stream(i)->stream_id);
            bool same = !channels.empty();
            for (size_t ch = 0; ch < channels.size(); ++ch) {
                same = same && std::abs(channels[ch] - talkers.at(i).own_level(ch)) < 1e-5F;
            }
            matched.at(i) += same ? 1 : 0;
        }
    }
    EXPECT_TRUE((matched == std::array<int, 2>{1, 1}));
}

// One input streaming and the other not: the idle one's output is silent, and that is no slip.
TEST(am824_to_aaf_48k, an_input_with_no_stream_leaves_the_other_alone)
{
    BridgeUnderTest bridge{to_aaf_config(), false, false};
    Talker48k second{bridge, 1};
    for (int64_t k = 0; k < 40; ++k) {
        second.send(k);
        bridge.tick_at(NOW.count() + (k * PACKET_NS));
        // The media clock's first tick sends a packet ahead, so the second has none to send.
        EXPECT_TRUE(k == 1 ? bridge->out_frames(0).empty() : is_silent(bridge->out_frames(0)));
    }
    EXPECT_TRUE(second.is_on(bridge->out_frames(1)));
    for (size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(bridge->lane(i)->underruns() + bridge->lane(i)->overruns(), uint64_t{0});
    }
}

// On the talkers' own clock no sample is lost or made up over two seconds, and a lane holds two packets
// at the most.
TEST(am824_to_aaf_48k, streams_on_the_entitys_clock_do_not_slip)
{
    BridgeUnderTest bridge{to_aaf_config(), false, false};
    Talker48k first{bridge, 0};
    Talker48k second{bridge, 1};
    size_t most = 0;
    for (int64_t k = 0; k < 16'000; ++k) {
        first.send(k);
        second.send(k);
        bridge.tick_at(NOW.count() + (k * PACKET_NS) + 20'000);
        most = std::max(most, bridge->lane(0)->fill_frames());
    }
    EXPECT_TRUE(first.is_on(bridge->out_frames(0)) && second.is_on(bridge->out_frames(1)));
    EXPECT_TRUE(most <= 2 * FRAMES_48K);
    for (size_t i = 0; i < 2; ++i) {
        EXPECT_EQ(bridge->lane(i)->underruns() + bridge->lane(i)->overruns(), uint64_t{0});
        EXPECT_EQ(bridge->lane(i)->blocks_dropped(), uint64_t{0});
    }
}

// The media clock follows whichever AM824 input's clock source is in force, the first as the model is
// authored, the second once a controller picks it, and the local clock when that is picked.
TEST(am824_to_aaf_48k, the_media_clock_follows_the_input_whose_clock_source_is_picked)
{
    BridgeUnderTest bridge{to_aaf_config(), false, false};
    double const first = 1.0 - 60e-6;
    double const second = 1.0 + 60e-6;
    EXPECT_TRUE(feed_48k_clock(bridge, 0, first) && feed_48k_clock(bridge, 1, second));
    // The recovered rate, trimmed toward the talker's phase by at most CrfPhaseFollower::MAX_TRIM.
    auto const runs_at = [&bridge](double const ratio) {
        return std::abs(bridge->last_media_rate() - ratio) <= CrfPhaseFollower::MAX_TRIM + 1e-7;
    };
    bridge.tick_at(NOW.count());
    EXPECT_TRUE(runs_at(first));
    EXPECT_EQ(set_clock_source(bridge, 2), atdecc::AEM_STATUS_SUCCESS);
    bridge.tick_at(NOW.count() + PACKET_NS);
    EXPECT_TRUE(runs_at(second));
    EXPECT_EQ(set_clock_source(bridge, 0), atdecc::AEM_STATUS_SUCCESS);
    bridge.tick_at(NOW.count() + (2 * PACKET_NS));
    EXPECT_TRUE(bridge->last_media_rate() == 1.0);
}

// Both AM824 input ports are mapped statically, for a controller that sends only to such ports.
TEST(am824_to_aaf_48k, both_am824_input_ports_have_static_maps)
{
    BridgeUnderTest bridge{to_aaf_config(), false, false};
    auto const& aem = bridge->components().aem_handler;
    EXPECT_FALSE(aem.has_dynamic_map(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 0));
    EXPECT_FALSE(aem.has_dynamic_map(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 1));
}

// A model whose streams do not pair up is refused: an AM824 input left with no AAF output to go to.
TEST(am824_to_aaf_48k, an_input_with_no_output_is_refused)
{
    auto config = to_aaf_config();
    auto& blob = config.descriptor_storage_blob;
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{blob});
    auto const crf = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, 2);
    auto const aaf = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, 1);
    EXPECT_TRUE(crf.has_value() && aaf.has_value());
    if (!crf || !aaf) {
        return;
    }
    std::ranges::copy(
        crf->subspan(CURRENT_FORMAT, 8), blob.begin() + (aaf->data() - blob.data()) + static_cast<std::ptrdiff_t>(CURRENT_FORMAT));
    EXPECT_FALSE(AvbEntityAm824AafBridge::create(config).has_value());
}

namespace {

/// The 48 kHz model with the current format of its stream (@p type, 1), an audio stream, made @p format;
/// whether the bridge takes it.
auto takes_with_format(uint16_t const type, uint64_t const format) -> bool
{
    auto config = to_aaf_config();
    auto& blob = config.descriptor_storage_blob;
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{blob});
    auto const d = storage->get_descriptor(0, type, 1);
    auto const at = static_cast<size_t>(d->data() - blob.data()) + CURRENT_FORMAT;
    span_copy(std::span<uint8_t>{blob}.subspan(at, 8), make_const_span(ieee::Eui64{}.from_uint64(format)));
    return AvbEntityAm824AafBridge::create(config).has_value();
}

}  // namespace

// Every audio stream runs at one rate, and an output has the eight channels of a lane.
TEST(am824_to_aaf_48k, a_stream_at_another_rate_or_an_output_of_fewer_channels_is_refused)
{
    constexpr uint64_t AM824_48K_8CH = 0x00A0'0208'4000'0800;
    constexpr uint64_t AM824_96K_8CH = 0x00A0'0408'4000'0800;
    auto const storage_config = to_aaf_config();
    auto const bridge = AvbEntityAm824AafBridge::create(storage_config);
    EXPECT_TRUE(bridge.has_value());
    if (!bridge) {
        return;
    }
    uint64_t const aaf = (*bridge)->kit().talker_specs()[1].format_word;
    uint64_t const two_channels = (aaf & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) | (uint64_t{2} << 22);
    EXPECT_TRUE(takes_with_format(atdecc::aem::DESCRIPTOR_STREAM_INPUT, AM824_48K_8CH));
    EXPECT_FALSE(takes_with_format(atdecc::aem::DESCRIPTOR_STREAM_INPUT, AM824_96K_8CH));
    EXPECT_TRUE(takes_with_format(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, aaf));
    EXPECT_FALSE(takes_with_format(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, two_channels));
    EXPECT_FALSE(takes_with_format(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, *aaf_format_at_rate(aaf, 96'000U)));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_am824_aaf_bridge_test)
