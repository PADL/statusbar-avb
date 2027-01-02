// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// ListenerStreams RX-slot tests (kit phases 1+2): spec-shaped slot creation,
// the per-stream consume registration mechanics (pending-before-open, direct
// rebind after open), and the menu/selection principle — a registration for a
// stream index the model never declares stays pending and inert, never an
// error. A CRF slot hands each timestamp, its PDU's mr bit and its source generation to its consumer.
//
// Positive frame->consume delivery requires a connected ACMP listener + live
// frames and is exercised on hardware; the decode paths themselves are
// covered by the avtp deserializer unit tests.

#include "statusbar/avb_entity/avb_entity_listener_streams.hpp"

#include "statusbar/avb_entity/avb_entity_audio_io.hpp"
#include "statusbar/avb_entity/avb_entity_crf_clock_recovery.hpp"
#include "statusbar/avb_entity/avb_entity_stream_counters.hpp"
#include "statusbar/avb_entity/avb_entity_stream_rx_sink.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/avb_entity/avb_entity_tone_generator.hpp"
#include "statusbar/avtp/avtp_aaf_stream_input.hpp"
#include "statusbar/avtp/avtp_aaf_stream_output.hpp"
#include "statusbar/avtp/avtp_am824_stream_output.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/buffer/stream_utils.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nanoavb/nanoavb_acmp.hpp"
#include "statusbar/nanoavb/nanoavb_interfaces_test_support.hpp"
#include "statusbar/nanoavb/nanoavb_test_support.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <numeric>
#include <optional>
#include <span>
#include <thread>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

constexpr uint64_t AAF_96K_INT32_8CH = 0x020702200200C000ULL;
constexpr uint64_t AM824_48K_8CH = 0x00A0020840000800ULL;
constexpr uint64_t CRF_MILAN_48K = 0x041060010000BB80ULL;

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

// Components donor: ListenerStreams binds a NanoAvbComponents&; the cheapest
// real one comes from a created (not started) tone entity, as the gate tests do.
auto make_donor() -> std::unique_ptr<AvbEntityToneGenerator>
{
    auto blob = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_tone.bin");
    AvbEntityAudioIOConfig config{};
    config.entity_id = ieee::Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    config.descriptor_storage_blob = std::move(blob);
    // The interface's address is told, so creating the entity asks the system for nothing.
    config.interface_mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    auto result = AvbEntityToneGenerator::create(std::move(config));
    EXPECT_TRUE(result.has_value());
    return std::move(*result);
}

auto make_aaf_spec(uint16_t index) -> StreamSpec
{
    StreamSpec spec{};
    spec.index = index;
    spec.format_word = AAF_96K_INT32_8CH;
    spec.format = decode_stream_format(AAF_96K_INT32_8CH);
    return spec;
}

/// What MSRP holds for a stream this listener declared, nothing when it never did.
auto srp_state_of(nanoavb::NanoAvbComponents& components, ieee::Eui64 const& id) -> std::optional<nanoavb::ListenerReservationState>
{
    tsn::StreamId sid{};
    (void)tsn::load_unchecked(id.span(), &sid);
    for (auto const& stream : components.msrp_handler.listener_streams()) {
        if (stream.stream_id == sid) {
            return stream.state;
        }
    }
    return std::nullopt;
}

constexpr ieee::Eui64 STREAM_1{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x01};
constexpr ieee::Eui64 STREAM_2{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x02};
constexpr ieee::Eui48 GROUP{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x34};

}  // namespace

// IEEE 1722.1-2021 8.2.1.13: the group joined for a talker is its destination
// when that is a multicast address; a unicast or zero destination has none.
TEST(listener_connection, only_a_multicast_destination_is_a_group_to_join)
{
    EXPECT_FALSE(ListenerStreams::group_to_join(ieee::Eui48{}).has_value());
    EXPECT_FALSE(ListenerStreams::group_to_join(ieee::Eui48{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x01}).has_value());
    auto const group = ListenerStreams::group_to_join(GROUP);
    EXPECT_TRUE(group.has_value());
    EXPECT_EQ(group->to_uint64(), 0x91E0F0001234ULL);
}

// A listener has room for the inputs its model declares and refuses a further one; closed, its room is
// there again for the same number.
TEST(listener_streams, a_listener_has_room_for_the_inputs_it_was_made_for)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr, 2};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(1)).has_value());
    auto const third = ls.open_stream(make_aaf_spec(2));
    EXPECT_TRUE((!third.has_value()) && (third.error() == std::errc::result_out_of_range));
    ls.close_rx();
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(1)).has_value());
}

// The line of a connect says where the input's MSRP declaration stood then. When MSRP moves it later, because
// the talker's registration arrived or went, the listener is told the stream and says which input that is.
TEST(listener_connection, a_change_of_the_msrp_declaration_is_spoken_of_for_the_input_on_that_stream)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    auto const sid = [](ieee::Eui64 const& stream) {
        nanoavb::StreamId id{};
        id.from_uint64(stream.to_uint64());
        return id;
    };
    using nanoavb::ListenerReservationState;
    EXPECT_FALSE(ls.input_connected_to(sid(STREAM_1)).has_value());  // nothing connected yet
    EXPECT_FALSE(ls.on_listener_reservation_changed(sid(STREAM_1), ListenerReservationState::Ready).has_value());

    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    EXPECT_TRUE(ls.input_connected_to(sid(STREAM_1)) == std::optional<uint16_t>{0});
    EXPECT_TRUE(ls.on_listener_reservation_changed(sid(STREAM_1), ListenerReservationState::Ready) == std::optional<uint16_t>{0});
    EXPECT_FALSE(ls.on_listener_reservation_changed(sid(STREAM_2), ListenerReservationState::Ready).has_value());

    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_FALSE(ls.input_connected_to(sid(STREAM_1)).has_value());
}

// Each state has its own words, so a line never says Ready of an input that is waiting.
TEST(listener_connection, the_words_for_an_msrp_declaration_tell_the_states_apart)
{
    using nanoavb::ListenerReservationState;
    auto const words = [](ListenerReservationState const state) {
        return std::string_view{listener_reservation_words(state).c_str()};
    };
    EXPECT_TRUE(words(ListenerReservationState::Ready).starts_with("Ready (Talker Advertise"));
    EXPECT_TRUE(words(ListenerReservationState::AskingFailed).starts_with("Asking Failed"));
    EXPECT_TRUE(words(ListenerReservationState::Waiting).starts_with("waiting"));
    EXPECT_TRUE(words(ListenerReservationState::Idle) == "withdrawn");
}

// A Milan sink's connection names the Talker attribute it probed, and the
// MSRP handler is told to follow that one; an IEEE 1722.1 connection names
// none. The slot remembers which it was for the disconnect's log line.
TEST(listener_connection, a_settled_sink_hands_what_it_probed_to_msrp_and_a_connection_hands_nothing)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    auto const followed = [&donor](ieee::Eui64 const& stream) {
        nanoavb::StreamId sid{};
        sid.from_uint64(stream.to_uint64());
        return donor->components().msrp_handler.get_listener_stream(sid)->follows;
    };

    nanoavb::TalkerMatch const probed{.dest_address = GROUP, .vlan_id = 2};
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{}, probed);
    EXPECT_TRUE(ls.slot_for(0)->connection.settled);
    EXPECT_TRUE(followed(STREAM_1).has_value());
    EXPECT_TRUE(
        followed(STREAM_1).has_value() && (followed(STREAM_1)->vlan_id == 2) && (followed(STREAM_1)->dest_address == GROUP));
    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_FALSE(ls.slot_for(0)->connection.settled);

    ls.on_listener_connected(0, STREAM_2, GROUP, sm::TimePoint{});
    EXPECT_FALSE(ls.slot_for(0)->connection.settled);
    EXPECT_FALSE(followed(STREAM_2).has_value());
    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
}

// A slot already on a stream is connected to it again with another Talker
// attribute, as a sink that settled again on another destination address
// would be. The stream's one declaration follows the new attribute and the
// slot is still attached once: one disconnect withdraws it.
TEST(listener_connection, a_slot_connected_again_to_its_stream_follows_the_talker_attribute_of_the_last_connection)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    auto const record = [&donor](ieee::Eui64 const& stream) {
        nanoavb::StreamId sid{};
        sid.from_uint64(stream.to_uint64());
        return *donor->components().msrp_handler.get_listener_stream(sid);
    };
    constexpr ieee::Eui48 OTHER_GROUP{0x91, 0xE0, 0xF0, 0x00, 0x56, 0x78};

    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{}, nanoavb::TalkerMatch{.dest_address = GROUP, .vlan_id = 2});
    EXPECT_TRUE(record(STREAM_1).follows.has_value() && (record(STREAM_1).follows->dest_address == GROUP));

    ls.on_listener_connected(
        0, STREAM_1, OTHER_GROUP, sm::TimePoint{}, nanoavb::TalkerMatch{.dest_address = OTHER_GROUP, .vlan_id = 3});
    auto const moved = record(STREAM_1);
    EXPECT_TRUE(moved.follows.has_value() && (moved.follows->dest_address == OTHER_GROUP) && (moved.follows->vlan_id == 3));
    EXPECT_EQ(moved.attached, 1);
    EXPECT_TRUE(ls.slot_for(0)->connection.settled);

    // A CONNECT repeated with no attribute named follows any, and attaches nothing more.
    ls.on_listener_connected(0, STREAM_1, OTHER_GROUP, sm::TimePoint{});
    EXPECT_FALSE(record(STREAM_1).follows.has_value());
    EXPECT_EQ(record(STREAM_1).attached, 1);

    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_EQ(record(STREAM_1).attached, 0);
    EXPECT_EQ(record(STREAM_1).state, nanoavb::ListenerReservationState::Idle);
}

// The disconnect works from what the slot recorded at connect time, not from
// the ACMP state machine's copy of the stream, which it has cleared by the
// time the hook runs: the declaration withdrawn is the one that was made.
TEST(listener_connection, a_disconnect_withdraws_what_the_connect_declared)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());

    // A SUCCESS whose destination is still zero: declared, nothing to join.
    ls.on_listener_connected(0, STREAM_1, ieee::Eui48{}, sm::TimePoint{});
    EXPECT_EQ(ls.slot_for(0)->connection.stream_id, STREAM_1);
    EXPECT_FALSE(ls.slot_for(0)->connection.group.has_value());
    auto const declared = srp_state_of(donor->components(), STREAM_1);
    EXPECT_TRUE(declared.has_value());
    EXPECT_TRUE(declared.has_value() && (*declared != nanoavb::ListenerReservationState::Idle));

    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_FALSE(ls.slot_for(0)->connection.stream_id.is_set());
    auto const withdrawn = srp_state_of(donor->components(), STREAM_1);
    EXPECT_TRUE(withdrawn.has_value() && (*withdrawn == nanoavb::ListenerReservationState::Idle));
}

// One slot holds one connection: connecting it to another stream withdraws
// the first declaration rather than leaving two standing.
TEST(listener_connection, a_second_connect_replaces_the_first_declaration)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());

    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    ls.on_listener_connected(0, STREAM_2, GROUP, sm::TimePoint{});
    EXPECT_EQ(ls.slot_for(0)->connection.stream_id, STREAM_2);
    auto const first = srp_state_of(donor->components(), STREAM_1);
    auto const second = srp_state_of(donor->components(), STREAM_2);
    EXPECT_TRUE(first.has_value() && (*first == nanoavb::ListenerReservationState::Idle));
    EXPECT_TRUE(second.has_value() && (*second != nanoavb::ListenerReservationState::Idle));
    // No port in this test, so no group was joined -- the record says so
    // rather than claiming a membership nothing holds.
    EXPECT_FALSE(ls.slot_for(0)->connection.group.has_value());
}

// A slot contributes one attachment per stream it holds: the same CONNECT
// repeated declares nothing more, so the one disconnect withdraws it all.
TEST(listener_connection, the_same_stream_connected_twice_is_withdrawn_by_one_disconnect)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());

    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    EXPECT_EQ(ls.slot_for(0)->connection.stream_id, STREAM_1);
    auto const held = srp_state_of(donor->components(), STREAM_1);
    EXPECT_TRUE(held.has_value() && (*held != nanoavb::ListenerReservationState::Idle));

    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    auto const gone = srp_state_of(donor->components(), STREAM_1);
    EXPECT_TRUE(gone.has_value() && (*gone == nanoavb::ListenerReservationState::Idle));
    EXPECT_FALSE(ls.slot_for(0)->connection.stream_id.is_set());
}

namespace {

constexpr ieee::Eui64 SINK_ENTITY{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0A};
constexpr ieee::Eui64 TALKER_ENTITY{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x0B};
constexpr ieee::Eui64 CONTROLLER_ENTITY{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};

/// An IEEE 1722.1 listener sink wired to the stream inputs as the kit wires it
/// (on_connect attaches the input, on_disconnect releases it), connected to
/// STREAM_1 on GROUP, with what it sends and each release recorded.
struct WiredSink
{
    std::unique_ptr<AvbEntityToneGenerator> donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    nanoavb::NanoAvbAcmpListener listener{SINK_ENTITY, nanoavb::AcmpListenerCallbacks{}, 1};
    std::vector<atdecc::AcmpCommandResponse> commands;
    size_t releases = 0;
    sm::TimePoint now{std::chrono::seconds{10}};

    WiredSink()
    {
        EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
        listener.set_senders(
            [this](atdecc::AcmpCommandResponse const& cmd) {
                commands.push_back(cmd);
                return true;
            },
            [](atdecc::AcmpCommandResponse const&) { return true; });
        listener.set_connection_callbacks(
            [this](uint16_t const index, ieee::Eui64 const& stream_id, ieee::Eui48 const dest, sm::TimePoint const at) {
                ls.on_listener_connected(index, stream_id, dest, at);
            },
            [this](uint16_t const index, sm::TimePoint const at) {
                ++releases;
                ls.on_listener_disconnected(index, at, StreamInputLoss::released);
            });
        listener.start();
        controller_sends(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND);
        talker_answers(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE, atdecc::ACMP_STATUS_SUCCESS);
    }
    WiredSink(WiredSink const&) = delete;
    auto operator=(WiredSink const&) -> WiredSink& = delete;

    void controller_sends(uint8_t const type)
    {
        atdecc::AcmpCommandResponse cmd{};
        cmd.init_command(type);
        cmd.controller_entity_id = CONTROLLER_ENTITY;
        cmd.talker_entity_id = TALKER_ENTITY;
        cmd.listener_entity_id = SINK_ENTITY;
        cmd.sequence_id = static_cast<uint16_t>(commands.size() + 1);
        (void)listener.receive_controller_command(cmd, now);
    }

    /// The talker's @p type response with @p status to the last command the sink sent it.
    void talker_answers(uint8_t const type, uint8_t const status)
    {
        if (commands.empty()) {
            return;
        }
        auto resp = commands.back();
        resp.set_message_type(type);
        resp.set_status(status);
        resp.stream_id = STREAM_1;
        resp.stream_dest_mac = GROUP;
        resp.stream_vlan_id = 2;
        (void)listener.receive_talker_response(resp, now);
    }

    /// Whether the input still declares STREAM_1 to MSRP.
    [[nodiscard]] auto declared() -> bool
    {
        auto const state = srp_state_of(donor->components(), STREAM_1);
        return state.has_value() && (*state != nanoavb::ListenerReservationState::Idle);
    }
    /// Whether the input still holds a connection: a stream, or a group joined for it.
    [[nodiscard]] auto held() -> bool
    {
        auto const& connection = ls.slot_for(0)->connection;
        return connection.stream_id.is_set() || connection.group.has_value();
    }
};

}  // namespace

// IEEE 1722.1-2021 Figure 8-3, DISCONNECT RX COMMAND: disconnectListener
// (8.2.4.2.7) frees the sink before the DISCONNECT_TX_COMMAND goes out, so
// the input is released then, once, however the talker answers. Here it
// refuses.
TEST(listener_connection, a_disconnect_the_talker_refuses_releases_the_input_once)
{
    WiredSink sink;
    EXPECT_TRUE(sink.declared());
    EXPECT_TRUE(sink.held());
    sink.controller_sends(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND);
    EXPECT_EQ(sink.releases, size_t{1});  // at the command, before the talker answers
    EXPECT_FALSE(sink.declared());
    EXPECT_FALSE(sink.held());
    sink.talker_answers(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_TX_RESPONSE, atdecc::ACMP_STATUS_TALKER_MISBEHAVING);
    EXPECT_EQ(sink.releases, size_t{1});
    EXPECT_FALSE(sink.listener.is_connected(0));
}

// The same when the talker never answers: the DISCONNECT_TX_COMMAND and its
// retry time out, 200 ms each (Table 8-1, Figure 8-3 DISCONNECT TX TIMEOUT).
TEST(listener_connection, a_disconnect_the_talker_never_answers_releases_the_input_once)
{
    WiredSink sink;
    sink.controller_sends(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND);
    sink.listener.tick(sink.now + std::chrono::milliseconds{300});
    sink.listener.tick(sink.now + std::chrono::milliseconds{600});
    EXPECT_EQ(sink.commands.size(), size_t{3});  // the connect, the disconnect and its retry
    EXPECT_FALSE(sink.listener.has_pending());
    EXPECT_EQ(sink.releases, size_t{1});
    EXPECT_FALSE(sink.declared());
    EXPECT_FALSE(sink.held());
}

// And when it accepts: one release, not one at the command and another at
// the answer.
TEST(listener_connection, a_disconnect_the_talker_accepts_releases_the_input_once)
{
    WiredSink sink;
    sink.controller_sends(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND);
    sink.talker_answers(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_TX_RESPONSE, atdecc::ACMP_STATUS_SUCCESS);
    EXPECT_EQ(sink.releases, size_t{1});
    EXPECT_FALSE(sink.declared());
    EXPECT_FALSE(sink.held());
}

// A stream index with no RX slot is not one of our inputs: nothing is
// declared for it and nothing joined, and no slot is invented.
// The RX thread matches a frame to its input by the connection the reactor
// published at CONNECT_RX and cleared at DISCONNECT_RX, not by reading the
// ACMP listener's record under the reactor: here that record never connects
// and the match follows the published connection alone.
TEST(listener_connection, the_drain_matches_frames_by_the_published_connection)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());

    std::array<uint8_t, 24> frame{};
    frame[0] = avtp::AvtpSubtype::aaf;
    frame[1] = 0x80;  // sv: the eight octets at 4 are a stream_id
    span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_1));
    auto other = frame;
    span_copy(std::span<uint8_t>{other}.subspan(4, 8), make_const_span(STREAM_2));

    EXPECT_FALSE(ls.frame_is_for_listener(0, frame));  // nothing connected yet
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    EXPECT_FALSE(donor->components().acmp_listener.is_connected(0));
    EXPECT_TRUE(ls.frame_is_for_listener(0, frame));
    EXPECT_FALSE(ls.frame_is_for_listener(0, other));
    EXPECT_FALSE(ls.frame_is_for_listener(1, frame));  // no such input
    EXPECT_FALSE(ls.frame_is_for_listener(0, std::span<uint8_t const>{frame}.first(11)));
    // With sv clear the same octets are no stream_id: the frame is no AVTPDU of the stream (IEEE 1722-2025 4.7.4.2).
    auto unmarked = frame;
    unmarked[1] = 0x00;
    EXPECT_FALSE(ls.frame_is_for_listener(0, unmarked));

    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_FALSE(ls.frame_is_for_listener(0, frame));
}

// The RX thread matches a frame to its slot by testing each slot in hand, not
// by looking the slot up again by its index inside the walk: with several
// inputs the second lookup made every frame cost a walk per slot, and a
// frame for no slot - our own transmit, another stream on the segment - paid
// for all of it. Same frames, same slots: the frame for the last of three
// inputs reaches that input alone, a stranger's frame reaches none, and a
// frame too short to carry a stream id is refused on this path too.
TEST(listener_connection, a_frame_is_matched_against_the_slot_in_hand)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    for (uint16_t index = 0; index < 3; ++index) {
        EXPECT_TRUE(ls.open_stream(make_aaf_spec(index)).has_value());
    }
    constexpr ieee::Eui64 STREAM_3{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x03};
    ls.on_listener_connected(2, STREAM_3, GROUP, sm::TimePoint{});

    auto const seen = [&](uint16_t const index) {
        auto const* slot = ls.slot_for(index);
        return slot == nullptr ? uint64_t{0} : slot->rx_packets.load() + slot->rx_bad.load();
    };

    std::array<uint8_t, 24> frame{};
    frame[0] = avtp::AvtpSubtype::aaf;
    frame[1] = 0x80;  // sv
    span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_3));
    ls.on_stream_rx_frame(frame, 0);
    EXPECT_EQ(seen(2), uint64_t{1});
    EXPECT_EQ(seen(0), uint64_t{0});
    EXPECT_EQ(seen(1), uint64_t{0});

    auto stranger = frame;
    span_copy(std::span<uint8_t>{stranger}.subspan(4, 8), make_const_span(STREAM_1));
    ls.on_stream_rx_frame(stranger, 0);
    ls.on_stream_rx_frame(std::span<uint8_t const>{frame}.first(11), 0);  // the id cut short
    EXPECT_EQ(seen(2), uint64_t{1});
    EXPECT_EQ(seen(0) + seen(1), uint64_t{0});
    EXPECT_TRUE(ls.frame_is_for_listener(2, frame));
    EXPECT_FALSE(ls.frame_is_for_listener(2, std::span<uint8_t const>{frame}.first(11)));
}

TEST(listener_connection, a_connect_for_an_index_without_a_slot_declares_nothing)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    ls.on_listener_connected(7, STREAM_1, GROUP, sm::TimePoint{});
    EXPECT_FALSE(srp_state_of(donor->components(), STREAM_1).has_value());
    EXPECT_EQ(ls.slot_for(7), nullptr);
    ls.on_listener_disconnected(7, sm::TimePoint{}, StreamInputLoss::released);  // and nothing to undo
}

TEST(listener_consume, pending_binds_on_open_unknown_stays_inert)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};

    // Register BEFORE the slot exists (the normal pre-start pattern) plus one
    // for an index no model will ever declare (the menu is bigger than the
    // selection): both are accepted, neither errors.
    ls.set_consume(0, [](uint8_t, std::span<float const>, uint64_t, uint64_t) {});
    ls.set_consume(9, [](uint8_t, std::span<float const>, uint64_t, uint64_t) {});

    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    auto* slot = ls.slot_for(0);
    EXPECT_NE(slot, nullptr);
    EXPECT_TRUE(static_cast<bool>(slot->consume));  // pending registration bound at open
    EXPECT_EQ(ls.slot_for(9), nullptr);             // unknown index: no slot, no error

    // Re-registration after open binds directly (replaces the callback).
    ls.set_consume(0, [](uint8_t, std::span<float const>, uint64_t, uint64_t) {});
    EXPECT_TRUE(static_cast<bool>(ls.slot_for(0)->consume));
}

TEST(listener_consume, slot_shapes_follow_specs)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};

    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_NE(ls.slot_of(StreamKind::aaf), nullptr);
    EXPECT_TRUE(ls.slot_of(StreamKind::aaf)->aaf.has_value());
    EXPECT_FALSE(ls.slot_of(StreamKind::aaf)->am824.has_value());

    // Unknown format words never build a slot.
    StreamSpec other{};
    other.index = 2;
    EXPECT_FALSE(ls.open_stream(other).has_value());
}

TEST(listener_crf, crf_input_slot_delivers_timestamps)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};

    // Register the CRF consumer BEFORE the slot exists (pending), plus one
    // for an index the model never declares (menu/selection: inert).
    static uint64_t last_ts = 0;
    static int calls = 0;
    last_ts = 0;
    calls = 0;
    ls.set_crf(1, [](uint64_t ts, uint16_t /*idx*/, int64_t /*rx*/, bool /*mr*/) {
        last_ts = ts;
        ++calls;
    });
    ls.set_crf(9, [](uint64_t, uint16_t, int64_t, bool) { ++calls; });

    StreamSpec crf{};
    crf.index = 1;
    crf.format = decode_stream_format(CRF_MILAN_48K);
    EXPECT_TRUE(ls.open_stream(crf).has_value());  // CRF input supported (phase 3a)
    auto* slot = ls.slot_for(1);
    EXPECT_NE(slot, nullptr);
    EXPECT_TRUE(slot->crf.has_value());
    EXPECT_TRUE(static_cast<bool>(slot->on_crf));  // pending registration bound
    EXPECT_EQ(ls.slot_for(9), nullptr);            // inert registration: no slot, no error

    // The bound consumer is the slot's delivery path (frame->consume delivery
    // itself requires a connected ACMP listener; covered on hardware).
    slot->on_crf(123456789ULL, 0, 1000, false, 1);
    EXPECT_EQ(calls, 1);
    EXPECT_EQ(last_ts, 123456789ULL);
}

TEST(listener_drain, both_drain_forms_are_a_no_op_without_a_port)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{4'000'000'000LL};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    static_assert(std::is_same_v<net::RxTimePoint, statusbar::realtime::MonotonicRawClock::time_point>);

    // The drain takes the wake on both clocks and touches nothing when no
    // port is attached.
    EXPECT_EQ(ls.drain_rx(statusbar::realtime::GptpClock0::from_ns(4'000'000'000LL), net::RxTimePoint{}), 0U);
    EXPECT_EQ(ls.current_gptp_ns(), 4'000'000'000LL);
}

// The end of a drain's port cycle is where a ring backend refills its receive ring. One the port
// refuses is counted and the drain goes on: here the port is closed under the listener, so every
// drain after that ends in a refusal. A port that ends its cycles counts nothing.
TEST(listener_drain, an_end_of_cycle_the_port_refuses_is_counted)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{4'000'000'000LL};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, []() noexcept -> int64_t { return 0; }, 5};
    EXPECT_TRUE(ls.attach_rx(port, {}, reactor, true, 0).has_value());
    auto const drain = [&] { return ls.drain_rx(statusbar::realtime::GptpClock0::from_ns(4'000'000'000LL), net::RxTimePoint{}); };

    EXPECT_EQ(drain(), 0U);
    EXPECT_EQ(port.test_port()->cycles_ended(), size_t{1});
    EXPECT_EQ(ls.cycle_ends_refused(), uint64_t{0});

    port.close();
    EXPECT_EQ(drain(), 0U);
    EXPECT_EQ(drain(), 0U);
    EXPECT_EQ(ls.cycle_ends_refused(), uint64_t{2});

    // An entity's status shows the listener's count beside its talker's; an entity with no stream
    // input shows the talker's alone.
    struct
    {
        [[nodiscard]] auto port_refusals() const noexcept -> PortRefusals { return PortRefusals{.tx_commit = 3}; }
    } const talker;
    EXPECT_TRUE(port_refusals_of(talker, &ls) == (PortRefusals{.tx_commit = 3, .rx_end_cycle = 2}));
    EXPECT_TRUE(port_refusals_of(talker, static_cast<ListenerStreams const*>(nullptr)) == PortRefusals{.tx_commit = 3});
}

namespace {

/// A donor on two AVB interfaces: its components run MSRP on each.
auto make_two_interface_donor() -> std::unique_ptr<AvbEntityToneGenerator>
{
    auto blob = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_tone.bin");
    AvbEntityAudioIOConfig config{};
    config.entity_id = ieee::Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    config.descriptor_storage_blob = std::move(blob);
    config.interface_mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    config.further_interfaces.push_back({.name = "no-such-interface-1", .mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x02}});
    auto result = AvbEntityToneGenerator::create(std::move(config));
    EXPECT_TRUE(result.has_value());
    return std::move(*result);
}

/// Whether @p port has joined @p group.
auto joined(StreamPort& port, ieee::Eui48 const& group) -> bool
{
    auto const groups = port.test_port()->joined_multicast_groups();
    return std::ranges::find(groups, group) != groups.end();
}

/// What MSRP of AVB interface @p i holds for stream @p id.
auto srp_state_on(nanoavb::NanoAvbComponents& components, uint16_t const i, ieee::Eui64 const& id)
    -> std::optional<nanoavb::ListenerReservationState>
{
    tsn::StreamId sid{};
    (void)tsn::load_unchecked(id.span(), &sid);
    for (auto const& stream : components.msrp(i).listener_streams()) {
        if (stream.stream_id == sid) {
            return stream.state;
        }
    }
    return std::nullopt;
}

}  // namespace

namespace {

/// A consumer in avtp::Nanoseconds as a StreamConsumeFn, its times converted.
template <typename F>
auto timed(F f)
{
    return [f](uint8_t const ch, std::span<float const> const samples, uint64_t const pts, uint64_t const period) mutable {
        f(ch, samples, avtp::Nanoseconds{static_cast<int64_t>(pts)}, avtp::Nanoseconds{static_cast<int64_t>(period)});
    };
}

}  // namespace

// Milan v1.3 8.3.5.1: an input on AVB interface 1 is declared by that interface's MSRP and joins its
// talker's group on that interface's port; each port is drained.
TEST(listener_two_interfaces, an_input_on_interface_1_declares_joins_and_receives_there)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    auto& components = donor->components();
    std::atomic<int64_t> gptp{4'000'000'000LL};
    ListenerStreams ls{1'000'000, components, gptp, nullptr};
    StreamPort port0;
    StreamPort port1;
    EXPECT_TRUE(port0.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(port1.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 2}, .interface_index = 2}).has_value());
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, []() noexcept -> int64_t { return 0; }, 5};
    EXPECT_TRUE(ls.attach_rx(port0, {}, reactor, true, 0).has_value());
    EXPECT_TRUE(ls.attach_rx(port1, {}, reactor, true, 1).has_value());
    EXPECT_FALSE(ls.attach_rx(port1, {}, reactor, true, 2).has_value());  // no such interface
    auto secondary = make_aaf_spec(1);
    secondary.avb_interface_index = 1;
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(ls.open_stream(secondary).has_value());
    EXPECT_EQ(ls.slot_for(1)->connection.avb_interface, uint16_t{1});

    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    EXPECT_TRUE(joined(port1, GROUP));
    EXPECT_FALSE(joined(port0, GROUP));
    EXPECT_TRUE(srp_state_on(components, 1, STREAM_2).has_value());
    EXPECT_FALSE(srp_state_on(components, 0, STREAM_2).has_value());

    std::array<uint8_t, 64> frame{};
    EXPECT_TRUE(port1.test_port()->inject_rx(frame).has_value());
    EXPECT_EQ(ls.drain_rx(statusbar::realtime::GptpClock0::from_ns(4'000'000'000LL), net::RxTimePoint{}), 1U);

    ls.on_listener_disconnected(1, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_FALSE(joined(port1, GROUP));
    auto const withdrawn = srp_state_on(components, 1, STREAM_2);
    EXPECT_TRUE(withdrawn.has_value() && (*withdrawn == nanoavb::ListenerReservationState::Idle));
    EXPECT_EQ(ls.slot_for(1)->connection.avb_interface, uint16_t{1});  // the input stays on its interface
}

namespace {

/// A talker of AAF_96K_INT32_8CH packets of stream @p stream_id, its sequence carried from one to the next.
struct AafTalker
{
    ieee::Eui64 stream_id{};
    avtp::AafStreamOutputContext context{
        tsn::StreamId{}, avtp::AafFormat::int_32bit, *avtp::aaf_sample_rate_from_hz(96'000), 8, 32, 0};

    /// Its next packet, twelve samples presented at @p presentation.
    auto packet(avtp::Nanoseconds const presentation) -> std::vector<uint8_t>
    {
        avtp::AafPdu pdu{};
        std::vector<uint8_t> frame(avtp::AafPdu::HEADER_LENGTH + (12 * 8 * 4), 0);
        auto const payload = std::span<uint8_t>{frame}.subspan(avtp::AafPdu::HEADER_LENGTH);
        EXPECT_EQ(
            avtp::aaf_stream_serialize(context, pdu, payload, 12, presentation, [](uint8_t, std::span<float>) {}), payload.size());
        span_store(std::span<uint8_t>{frame}.first(avtp::AafPdu::HEADER_LENGTH), pdu);
        span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(stream_id));
        return frame;
    }
};

}  // namespace

// Milan v1.3 Annex D: the inputs of a redundant pair are filled in parallel and the primary renders
// either, each AVTPDU once; when one network fails the other's AVTPDUs are rendered. The secondary's
// presentation times are on interface 1's gPTP time and are moved onto interface 0's.
TEST(listener_two_interfaces, a_redundant_pair_renders_each_avtpdu_once_from_whichever_network_has_it)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    auto primary = make_aaf_spec(0);
    primary.redundant_peer = 1;
    auto secondary = make_aaf_spec(1);
    secondary.avb_interface_index = 1;
    secondary.redundant_peer = 0;
    EXPECT_TRUE(ls.open_stream(primary).has_value());
    EXPECT_TRUE(ls.open_stream(secondary).has_value());
    EXPECT_TRUE(ls.slot_for(0)->pair_primary == ls.slot_for(0));
    EXPECT_TRUE(ls.slot_for(1)->pair_primary == ls.slot_for(0));
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    std::vector<avtp::Nanoseconds> rendered{};
    int channels = 0;
    ls.set_consume(
        0, timed([&rendered, &channels](uint8_t const ch, std::span<float const>, avtp::Nanoseconds const pts, avtp::Nanoseconds) {
            ++channels;
            if (ch == 0) {
                rendered.push_back(pts);
            }
        }));
    int secondary_own = 0;
    ls.set_consume(1, timed([&secondary_own](uint8_t const ch, std::span<float const>, avtp::Nanoseconds, avtp::Nanoseconds) {
                       secondary_own += ch == 0 ? 1 : 0;
                   }));

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr avtp::Nanoseconds PACKET{125'000};
    AafTalker primary_talker{.stream_id = STREAM_1};
    AafTalker secondary_talker{.stream_id = STREAM_2};
    auto const at = [NOW, PACKET](int64_t const k) { return NOW + avtp::Nanoseconds{2'000'000} + (PACKET * k); };
    ls.on_stream_rx_frame(primary_talker.packet(at(0)), NOW);
    ls.on_stream_rx_frame(secondary_talker.packet(at(0) + avtp::Nanoseconds{40}), NOW);  // the same AVTPDU, a little apart
    ls.on_stream_rx_frame(secondary_talker.packet(at(1)), NOW + PACKET);                 // the secondary first this time
    ls.on_stream_rx_frame(primary_talker.packet(at(1)), NOW + PACKET);
    ls.on_stream_rx_frame(secondary_talker.packet(at(2)), NOW + (PACKET * 2));  // the primary network has failed
    EXPECT_TRUE((rendered == std::vector<avtp::Nanoseconds>{at(0), at(1), at(2)}));
    EXPECT_EQ(channels, 3 * 8);  // every channel of each AVTPDU rendered, once
    EXPECT_EQ(secondary_own, 3);

    EXPECT_EQ(ls.interface_time_offset(0), 0);  // interface 0's gPTP time is the timeline until told otherwise
    ls.set_interface_time_offset(nanoavb::MAX_AVB_INTERFACES, 5'000);  // no such interface: nothing
    ls.set_interface_time_offset(1, 3'000);                            // interface 1's gPTP time is 3 us ahead of interface 0's
    ls.on_stream_rx_frame(secondary_talker.packet(at(3) + avtp::Nanoseconds{3'000}), NOW + (PACKET * 3));
    EXPECT_TRUE((rendered.size() == 4) && (rendered.back() == at(3)));

    // Two networks' grandmasters share no epoch. The secondary's 32-bit avtp_timestamp is widened around
    // its own interface's time, so an offset past the 2^31 ns a timestamp can tell apart moves nothing by
    // a multiple of 2^32 ns, ahead or behind, and its frames read neither late nor early.
    auto const& secondary_counters = ls.slot_for(1)->counters;
    uint32_t const late = secondary_counters.late_timestamp.load();
    uint32_t const early = secondary_counters.early_timestamp.load();
    constexpr avtp::Nanoseconds AHEAD{10'000'000'000};
    ls.set_interface_time_offset(1, AHEAD.count());
    ls.on_stream_rx_frame(secondary_talker.packet(at(4) + AHEAD), NOW + (PACKET * 4));
    EXPECT_TRUE((rendered.size() == 5) && (rendered.back() == at(4)));
    constexpr avtp::Nanoseconds BEHIND{-777'000'000'000'000};
    ls.set_interface_time_offset(1, BEHIND.count());
    ls.on_stream_rx_frame(secondary_talker.packet(at(5) + BEHIND), NOW + (PACKET * 5));
    EXPECT_TRUE((rendered.size() == 6) && (rendered.back() == at(5)));
    EXPECT_EQ(secondary_counters.late_timestamp.load(), late);
    EXPECT_EQ(secondary_counters.early_timestamp.load(), early);

    // The primary network's grandmaster steps 5 s ahead. An owner that keeps the timeline tells interface
    // 0's offset the step and leaves interface 1's: the pair carries on from either leg with nothing moved,
    // the primary's stepped timestamps taken back onto the timeline and read neither late nor early.
    auto const& primary_counters = ls.slot_for(0)->counters;
    uint32_t const primary_late = primary_counters.late_timestamp.load();
    uint32_t const primary_early = primary_counters.early_timestamp.load();
    constexpr avtp::Nanoseconds STEP{5'000'000'000};
    ls.set_interface_time_offset(0, STEP.count());
    EXPECT_EQ(ls.interface_time_offset(0), STEP.count());
    ls.on_stream_rx_frame(secondary_talker.packet(at(6) + BEHIND), NOW + (PACKET * 6));
    ls.on_stream_rx_frame(primary_talker.packet(at(6) + STEP), NOW + (PACKET * 6));  // the same AVTPDU: not rendered twice
    ls.on_stream_rx_frame(primary_talker.packet(at(7) + STEP), NOW + (PACKET * 7));
    EXPECT_TRUE((rendered.size() == 8) && (rendered.at(6) == at(6)) && (rendered.back() == at(7)));
    EXPECT_EQ(primary_counters.late_timestamp.load(), primary_late);
    EXPECT_EQ(primary_counters.early_timestamp.load(), primary_early);

    // Interface 1's grandmaster changes and its time jumps 3 ms ahead, and for a while the offset still
    // says what it did. Read by it, the secondary's AVTPDUs look 3 ms newer than the pair: taken, they
    // would move the pair's last presentation time ahead and every AVTPDU of the primary, which is right,
    // would be dropped as old. An interface told not usable is kept from the pair: its AVTPDUs reach its own
    // consumer and count, none is rendered, and the primary's carry on.
    constexpr avtp::Nanoseconds JUMP{3'000'000};
    int const own_before = secondary_own;
    EXPECT_TRUE(ls.interface_usable(1));
    ls.set_interface_usable(1, false);
    ls.set_interface_usable(nanoavb::MAX_AVB_INTERFACES, false);  // no such interface: nothing
    EXPECT_FALSE(ls.interface_usable(1));
    EXPECT_TRUE(ls.interface_usable(0));
    ls.on_stream_rx_frame(secondary_talker.packet(at(8) + BEHIND + JUMP), NOW + (PACKET * 8));
    ls.on_stream_rx_frame(primary_talker.packet(at(8) + STEP), NOW + (PACKET * 8));
    ls.on_stream_rx_frame(secondary_talker.packet(at(9) + BEHIND + JUMP), NOW + (PACKET * 9));
    ls.on_stream_rx_frame(primary_talker.packet(at(9) + STEP), NOW + (PACKET * 9));
    EXPECT_TRUE((rendered.size() == 10) && (rendered.at(8) == at(8)) && (rendered.back() == at(9)));
    EXPECT_EQ(secondary_own, own_before + 2);

    // The offset has caught up and the interface is usable again: the pair takes from either network.
    ls.set_interface_time_offset(1, (BEHIND + JUMP).count());
    ls.set_interface_usable(1, true);
    ls.on_stream_rx_frame(secondary_talker.packet(at(10) + BEHIND + JUMP), NOW + (PACKET * 10));
    EXPECT_TRUE((rendered.size() == 11) && (rendered.back() == at(10)));
}

// A drain is told interface 0's gPTP time (GptpClock0). With interface 0 ahead of the stream timeline by an
// offset of its own, a frame from interface 1 is still read on interface 1's time: the timeline's plus
// interface 1's offset, whatever interface 0's is.
TEST(listener_two_interfaces, a_drain_reads_each_port_on_its_own_time_whatever_interface_0s_offset)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    StreamPort port0;
    StreamPort port1;
    EXPECT_TRUE(port0.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(port1.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 2}, .interface_index = 2}).has_value());
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, []() noexcept -> int64_t { return 0; }, 5};
    EXPECT_TRUE(ls.attach_rx(port0, {}, reactor, true, 0).has_value());
    EXPECT_TRUE(ls.attach_rx(port1, {}, reactor, true, 1).has_value());
    auto secondary = make_aaf_spec(1);
    secondary.avb_interface_index = 1;
    EXPECT_TRUE(ls.open_stream(secondary).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    std::vector<avtp::Nanoseconds> heard{};
    ls.set_consume(1, timed([&heard](uint8_t const ch, std::span<float const>, avtp::Nanoseconds const pts, avtp::Nanoseconds) {
                       if (ch == 0) {
                           heard.push_back(pts);
                       }
                   }));

    constexpr avtp::Nanoseconds TIMELINE{1'795'000'000'000'000'000};
    constexpr avtp::Nanoseconds PRIMARY_AHEAD{20'000'000'000};
    constexpr avtp::Nanoseconds SECONDARY_BEHIND{-30'000'000'000};
    ls.set_interface_time_offset(0, PRIMARY_AHEAD.count());
    ls.set_interface_time_offset(1, SECONDARY_BEHIND.count());
    AafTalker talker{.stream_id = STREAM_2};
    auto const presented = TIMELINE + SECONDARY_BEHIND + avtp::Nanoseconds{2'000'000};
    auto const avtpdu = talker.packet(presented);
    std::vector<uint8_t> wire(14, 0);  // destination, source, EtherType
    span_store(std::span<uint8_t>{wire}.subspan(12, 2), ieee::doublet_t{0x22F0});
    wire.insert(wire.end(), avtpdu.begin(), avtpdu.end());
    EXPECT_TRUE(port1.test_port()->inject_rx(wire).has_value());
    auto const interface_0_now = statusbar::realtime::GptpClock0::from_ns((TIMELINE + PRIMARY_AHEAD).count());
    EXPECT_EQ(ls.drain_rx(interface_0_now, net::RxTimePoint{}), 1U);
    EXPECT_TRUE((heard.size() == 1) && (heard.back() == presented));
    EXPECT_EQ(ls.slot_for(1)->counters.late_timestamp.load(), 0U);
    EXPECT_EQ(ls.slot_for(1)->counters.early_timestamp.load(), 0U);
}

namespace {

/// A CRF AVTPDU of stream @p stream, CRF_MILAN_48K's clock, its one timestamp @p ts and mr @p mr.
auto crf_frame_at(ieee::Eui64 const& stream, uint64_t const ts, bool const mr = false, bool const tu = false)
    -> std::vector<uint8_t>
{
    std::vector<uint8_t> frame(avtp::CrfPdu::HEADER_LENGTH + avtp::CrfPdu::TIMESTAMP_SIZE);
    avtp::CrfStreamOutputContext talker{tsn::StreamId{}, avtp::CrfType::audio_sample, 48000, avtp::CrfPull::multiply_1_0, 96, 1};
    avtp::CrfPdu pdu{};
    auto const data = std::span<uint8_t>{frame}.subspan(avtp::CrfPdu::HEADER_LENGTH);
    EXPECT_EQ(talker.build_packet(pdu, data, avtp::Nanoseconds{static_cast<int64_t>(ts)}), data.size());
    pdu.set_mr(mr);
    pdu.set_tu(tu);
    span_store(std::span<uint8_t>{frame}.first(avtp::CrfPdu::HEADER_LENGTH), pdu);
    span_store(data, ieee::octlet_t{ts});
    span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(stream));
    return frame;
}

/// CRF input @p index on AVB interface @p avb_interface, redundant peer @p peer.
auto crf_pair_spec(uint16_t const index, uint16_t const avb_interface, uint16_t const peer) -> StreamSpec
{
    StreamSpec spec{};
    spec.index = index;
    spec.format_word = CRF_MILAN_48K;
    spec.format = decode_stream_format(CRF_MILAN_48K);
    spec.avb_interface_index = avb_interface;
    spec.redundant_peer = peer;
    return spec;
}

}  // namespace

// Milan v1.3 8.3.2.1.3: a CRF pair's clock is recovered from whichever stream is active. The primary's
// consumer is handed each AVTPDU's timestamps once, from either network, the secondary's moved onto interface
// 0's timeline, all under one source; one network's loss is no disruption of the pair's clock, a gap neither
// network fills and a toggle of mr are.
TEST(listener_two_interfaces, a_crf_pair_feeds_the_recovery_from_whichever_network_has_it)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    std::vector<uint64_t> fed{};
    std::vector<uint32_t> sources{};
    int64_t fed_rx = 0;
    ls.set_crf(
        1, StreamCrfFn{[&fed, &sources, &fed_rx](uint64_t const ts, uint16_t, int64_t const rx_ns, bool, uint32_t const source) {
            fed.push_back(ts);
            sources.push_back(source);
            fed_rx = rx_ns;
        }});
    int secondary_own = 0;
    int64_t secondary_rx = 0;
    ls.set_crf(2, [&secondary_own, &secondary_rx](uint64_t, uint16_t, int64_t const rx_ns, bool) {
        ++secondary_own;
        secondary_rx = rx_ns;
    });
    auto const events = [&ls] { return ls.crf_media_clock_events(1).value_or(0xFFFF'FFFFU); };
    uint32_t const connected = events();

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;  // 96 events at 48 kHz
    auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
    auto const rx = [NOW](int64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(0) + 40), rx(0));  // the same AVTPDU, a little apart
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(1)), rx(1));       // the secondary first this time
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(1)), rx(1));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(2)), rx(2));  // the primary network has failed
    EXPECT_TRUE((fed == std::vector<uint64_t>{at(0), at(1), at(2)}));
    EXPECT_EQ(events(), connected);  // nothing missed

    ls.set_interface_time_offset(1, 3'000);  // interface 1's gPTP time is 3 us ahead of interface 0's
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(3) + 3'000), rx(3));
    EXPECT_TRUE((fed.size() == 4) && (fed.back() == at(3)));
    // Each consumer's receive time is on the timeline of its timestamps: the pair's on interface 0's,
    // the secondary's own on interface 1's.
    EXPECT_EQ(fed_rx, rx(3).count());
    EXPECT_EQ(secondary_rx, rx(3).count() + 3'000);
    EXPECT_TRUE(std::ranges::all_of(sources, [&sources](uint32_t const s) { return s == sources.front(); }));

    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(5)), rx(5));  // AVTPDU 4 on neither network
    EXPECT_EQ(events(), connected + 1);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(6), true), rx(6));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(6) + 3'000, true), rx(6));
    EXPECT_EQ(events(), connected + 2);  // mr toggled, once
    EXPECT_EQ(fed.size(), size_t{6});
    EXPECT_EQ(secondary_own, 5);  // the secondary's own consumer has each of its own

    // Two gPTP domains may stand far apart: a copy is known for one by the time moved onto interface 0's.
    ls.set_interface_time_offset(1, 1'200'000);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(7)), rx(7));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(7) + 1'200'000), rx(7));
    EXPECT_EQ(fed.size(), size_t{7});

    // An interface told not usable feeds the pair's recovery nothing: its AVTPDU, which a stale offset
    // puts 4 ms ahead, is not taken, counts no disruption, and still reaches its own consumer.
    uint32_t const before_hold = events();
    ls.set_interface_usable(1, false);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(10) + 1'200'000), rx(8));
    EXPECT_EQ(fed.size(), size_t{7});
    EXPECT_EQ(events(), before_hold);
    EXPECT_EQ(secondary_own, 7);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(8)), rx(8));  // the primary's, the next in order
    EXPECT_TRUE((fed.size() == 8) && (fed.back() == at(8)));
    EXPECT_EQ(events(), before_hold);
    ls.set_interface_usable(1, true);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(9) + 1'200'000), rx(9));
    EXPECT_TRUE((fed.size() == 9) && (fed.back() == at(9)));
}

// One AVTPDU with a wrong timestamp does not take a CRF pair with it: the pair takes nothing by it, counts
// no disruption, and goes on with the next from either network. A network whose time is wrong for good does
// not either, while the other goes on. Alone, it is followed from its third AVTPDU there.
TEST(listener_two_interfaces, a_crf_pair_goes_on_after_a_stray_timestamp_and_follows_a_time_that_stays)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;
    for (uint64_t const offset :
         {uint64_t{10'000'000'000}, 0 - uint64_t{10'000'000'000}, uint64_t{31'536'000'000'000'000}, uint64_t{1} << 63U}) {
        auto donor = make_two_interface_donor();
        std::atomic<int64_t> gptp{0};
        ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
        EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
        EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
        ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
        ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
        std::vector<uint64_t> fed{};
        ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});
        auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
        auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
        auto const events = [&ls] { return ls.crf_media_clock_events(1).value_or(0xFFFF'FFFFU); };

        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));
        ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(0)), rx(0));
        uint32_t const before = events();
        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(1) + offset), rx(1));  // the stray
        ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(1)), rx(1));           // the other network has the right one
        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(2)), rx(2));
        EXPECT_TRUE((fed == std::vector<uint64_t>{at(0), at(1), at(2)}));
        EXPECT_EQ(events(), before);

        for (uint64_t k = 3; k < 40; ++k) {  // one network wrong for good, first each time
            ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(k) + offset), rx(k));
            ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(k)), rx(k));
        }
        EXPECT_TRUE((fed.size() == 40) && (fed.back() == at(39)));
        EXPECT_EQ(events(), before);

        for (uint64_t k = 40; k < 50; ++k) {  // and then alone
            ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(k) + offset), rx(k));
        }
        bool const no_time = offset == (uint64_t{1} << 63U);
        EXPECT_EQ(fed.size(), size_t{no_time ? 40U : 48U});
        EXPECT_EQ(events(), before + (no_time ? 0U : 1U));  // one disruption, ahead or back
    }
}

// Milan v1.3 8.3.2.1.3: what disrupts a CRF pair's clock is AVTPDUs lost on both networks, which skip
// sequence_num, or a time that moved for good. A wrong timestamp in the sequence, near or far, on one network
// or on both, is neither: only that AVTPDU goes unused, and only while no other network has it right.
TEST(listener_two_interfaces, a_crf_pair_tells_a_wrong_timestamp_from_lost_avtpdus)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    enum class Fault : uint8_t
    {
        none,
        lost,
        wrong,
    };
    struct Case
    {
        int64_t off{0};  ///< by how much a wrong timestamp is wrong
        Fault first{Fault::none};
        Fault second{Fault::none};
        Fault before{Fault::none};  ///< of the AVTPDU before the faulty one, on both networks
        size_t fed{40};
        uint32_t disruptions{0};
    };
    constexpr int64_t MS = 1'000'000;
    constexpr int64_t FAULTY = 20;
    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr avtp::Nanoseconds PERIOD{2 * MS};
    for (Case const& c :
         {Case{},
          Case{.first = Fault::lost},
          Case{.first = Fault::lost, .second = Fault::lost, .fed = 39, .disruptions = 1},
          Case{.off = 10 * MS, .first = Fault::wrong},
          Case{.off = -10 * MS, .first = Fault::wrong},
          Case{.off = 10 * MS, .first = Fault::wrong, .second = Fault::wrong, .fed = 39},
          Case{.off = -10 * MS, .first = Fault::wrong, .second = Fault::wrong, .fed = 39},
          Case{.off = 10'000 * MS, .first = Fault::wrong, .second = Fault::wrong, .fed = 39},
          Case{.off = -10'000 * MS, .first = Fault::wrong, .second = Fault::wrong, .fed = 39},
          Case{.off = 10 * MS, .first = Fault::wrong, .second = Fault::lost, .fed = 39},
          Case{
              .off = 10 * MS, .first = Fault::wrong, .second = Fault::wrong, .before = Fault::lost, .fed = 38, .disruptions = 1}}) {
        auto donor = make_two_interface_donor();
        std::atomic<int64_t> gptp{0};
        ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
        EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
        EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
        ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
        ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
        std::vector<uint64_t> fed{};
        ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});
        auto const offer = [&ls, &c, NOW, PERIOD](ieee::Eui64 const& stream, int64_t const k, Fault const fault) {
            if (fault == Fault::lost) {
                return;
            }
            auto const at = NOW + (PERIOD * k) + avtp::Nanoseconds{fault == Fault::wrong ? c.off : 0};
            auto frame = crf_frame_at(stream, static_cast<uint64_t>(at.count()));
            frame.at(2) = static_cast<uint8_t>(k + 240);  // sequence_num, over its wrap
            ls.on_stream_rx_frame(frame, NOW + (PERIOD * k));
        };
        uint32_t before = 0;
        for (int64_t k = 0; k < 40; ++k) {
            Fault const other = (k == (FAULTY - 1)) ? c.before : Fault::none;
            offer(STREAM_2, k, k == FAULTY ? c.first : other);
            offer(STREAM_1, k, k == FAULTY ? c.second : other);
            before = k == 0 ? ls.crf_media_clock_events(1).value_or(0) : before;
        }
        EXPECT_EQ(fed.size(), c.fed);
        EXPECT_EQ(ls.crf_media_clock_events(1).value_or(0) - before, c.disruptions);
        EXPECT_TRUE(std::ranges::all_of(
            fed, [NOW, PERIOD](uint64_t const ts) { return ((static_cast<int64_t>(ts) - NOW.count()) % PERIOD.count()) == 0; }));
        EXPECT_TRUE(std::ranges::is_sorted(fed) && (fed.back() == static_cast<uint64_t>((NOW + (PERIOD * 39)).count())));
    }
}

// Both networks silent for longer than a stray is told by, and one of them back: the pair takes its first
// AVTPDU, for the time that went by is what its timestamp moved on by. It is one disruption.
TEST(listener_two_interfaces, a_pair_goes_on_at_once_after_both_networks_were_silent)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    constexpr int64_t OFFSET = 700'000'000'000;  // the second network's gPTP time ahead of the first's
    ls.set_interface_time_offset(1, OFFSET);
    std::vector<uint64_t> fed{};
    ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});
    auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
    auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));
    uint32_t const before = ls.crf_media_clock_events(1).value_or(0xFFFF'FFFFU);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(500) + OFFSET), rx(500));  // 1 s later, the other network
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(900'000)), rx(900'000));   // half an hour later, the first
    EXPECT_TRUE((fed == std::vector<uint64_t>{at(0), at(500), at(900'000)}));
    EXPECT_EQ(ls.crf_media_clock_events(1).value_or(0), before + 2);
}

// The same of an audio pair: a stray presentation time, here 1 s ahead or back, leaves the pair's audio
// running from the other network and then from both, and a time that stays is followed.
TEST(listener_two_interfaces, an_audio_pair_goes_on_after_a_stray_presentation_time)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr avtp::Nanoseconds PACKET{125'000};
    for (avtp::Nanoseconds const stray : {avtp::Nanoseconds{1'000'000'000}, avtp::Nanoseconds{-1'000'000'000}}) {
        auto donor = make_two_interface_donor();
        std::atomic<int64_t> gptp{0};
        ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
        auto primary = make_aaf_spec(0);
        primary.redundant_peer = 1;
        auto secondary = make_aaf_spec(1);
        secondary.avb_interface_index = 1;
        secondary.redundant_peer = 0;
        EXPECT_TRUE(ls.open_stream(primary).has_value());
        EXPECT_TRUE(ls.open_stream(secondary).has_value());
        ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
        ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
        std::vector<avtp::Nanoseconds> rendered{};
        ls.set_consume(0, [&rendered](uint8_t const ch, std::span<float const>, uint64_t const pts, uint64_t) {
            if (ch == 0) {
                rendered.push_back(avtp::Nanoseconds{static_cast<int64_t>(pts)});
            }
        });
        AafTalker one{.stream_id = STREAM_1};
        AafTalker two{.stream_id = STREAM_2};
        auto const at = [NOW, PACKET](int64_t const k) { return NOW + avtp::Nanoseconds{2'000'000} + (PACKET * k); };
        ls.on_stream_rx_frame(one.packet(at(0)), NOW);
        ls.on_stream_rx_frame(one.packet(at(1) + stray), NOW + PACKET);
        ls.on_stream_rx_frame(two.packet(at(1)), NOW + PACKET);
        ls.on_stream_rx_frame(one.packet(at(2)), NOW + (PACKET * 2));
        EXPECT_TRUE((rendered == std::vector<avtp::Nanoseconds>{at(0), at(1), at(2)}));
        for (int64_t k = 3; k < 10; ++k) {
            ls.on_stream_rx_frame(one.packet(at(k) + stray), NOW + (PACKET * k));
        }
        EXPECT_TRUE((rendered.size() == 8) && (rendered.at(3) == (at(5) + stray)) && (rendered.back() == (at(9) + stray)));
    }
}

// A presentation time 10 ms wrong is near enough to go on from, and the audio after it is good: the pair
// leaves out that one AVTPDU of the 80 that would have looked old after it.
TEST(listener_two_interfaces, an_audio_pair_leaves_out_one_avtpdu_with_a_near_wrong_time)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr avtp::Nanoseconds PACKET{125'000};
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    auto primary = make_aaf_spec(0);
    primary.redundant_peer = 1;
    auto secondary = make_aaf_spec(1);
    secondary.avb_interface_index = 1;
    secondary.redundant_peer = 0;
    EXPECT_TRUE(ls.open_stream(primary).has_value());
    EXPECT_TRUE(ls.open_stream(secondary).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    std::vector<avtp::Nanoseconds> rendered{};
    ls.set_consume(0, [&rendered](uint8_t const ch, std::span<float const>, uint64_t const pts, uint64_t) {
        if (ch == 0) {
            rendered.push_back(avtp::Nanoseconds{static_cast<int64_t>(pts)});
        }
    });
    AafTalker one{.stream_id = STREAM_1};
    AafTalker two{.stream_id = STREAM_2};
    auto const at = [NOW, PACKET](int64_t const k) { return NOW + avtp::Nanoseconds{2'000'000} + (PACKET * k); };
    for (int64_t k = 0; k < 100; ++k) {
        avtp::Nanoseconds const wrong{k == 10 ? 10'000'000 : 0};
        ls.on_stream_rx_frame(one.packet(at(k) + wrong), NOW + (PACKET * k));
        ls.on_stream_rx_frame(two.packet(at(k) + wrong), NOW + (PACKET * k));
    }
    EXPECT_EQ(rendered.size(), size_t{99});
    EXPECT_TRUE(std::ranges::is_sorted(rendered) && (rendered.back() == at(99)));
}

// Milan v1.3 4.4.2.3 with 8.3.2.1.3: a CRF pair's clock is recovered from whichever stream is active. One
// network's stream with tu set feeds the pair nothing while the other's goes on feeding it, and the pair's
// recovery is told to hold only when neither feeds it: the other network silent, or uncertain too.
TEST(listener_two_interfaces, a_crf_pair_holds_only_when_neither_network_gives_it_a_certain_timestamp)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    std::vector<uint64_t> fed{};
    ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});
    int secondary_own = 0;
    ls.set_crf(2, [&secondary_own](uint64_t, uint16_t, int64_t, bool) { ++secondary_own; });
    int pair_holds = 0;
    int secondary_holds = 0;
    EXPECT_TRUE(ls.set_timestamp_hold(1, [&pair_holds] { ++pair_holds; }));
    EXPECT_TRUE(ls.set_timestamp_hold(2, [&secondary_holds] { ++secondary_holds; }));

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;
    auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
    auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(0)), rx(0));
    EXPECT_EQ(fed.size(), size_t{1});

    // The secondary's network goes uncertain; the primary's feeds on. The secondary's own consumer is
    // told to hold and the pair's is not.
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(1)), rx(1));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(1), false, true), rx(1));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(2), false, true), rx(2));  // first this time: still not the pair's
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(2)), rx(2));
    EXPECT_TRUE((fed == std::vector<uint64_t>{at(0), at(1), at(2)}));
    EXPECT_EQ(secondary_own, 1);
    EXPECT_EQ(secondary_holds, 2);
    EXPECT_EQ(pair_holds, 0);

    // The primary's network fails outright while the secondary's is still uncertain. For as long as the
    // primary fed the pair within PAIR_LEG_SILENT the pair is left alone; past that, with neither
    // network feeding it, each of the secondary's uncertain AVTPDUs holds the pair.
    uint64_t const silent = static_cast<uint64_t>(ListenerStreams::PAIR_LEG_SILENT.count()) / PERIOD;
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(3), false, true), rx(3));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(2 + silent), false, true), rx(2 + silent));
    EXPECT_EQ(pair_holds, 0);  // the primary fed it PAIR_LEG_SILENT ago, and no longer
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(3 + silent), false, true), rx(3 + silent));
    EXPECT_EQ(pair_holds, 1);

    // The primary's network comes back, uncertain itself: it feeds nothing and holds the pair too.
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(4 + silent), false, true), rx(4 + silent));
    EXPECT_EQ(pair_holds, 2);
    EXPECT_EQ(fed.size(), size_t{3});
    EXPECT_EQ(secondary_own, 1);
}

// The gPTP time steps back and the primary's network fails with it: what the primary fed before the step is not
// counted as a later feed, so the secondary's uncertain AVTPDUs hold the pair.
TEST(listener_two_interfaces, a_crf_pair_holds_after_a_backward_step_that_silences_its_primary)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    ls.set_crf(1, StreamCrfFn{[](uint64_t, uint16_t, int64_t, bool, uint32_t) {}});
    int pair_holds = 0;
    EXPECT_TRUE(ls.set_timestamp_hold(1, [&pair_holds] { ++pair_holds; }));

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr avtp::Nanoseconds STEPPED{NOW - avtp::Nanoseconds{37'000'000'000}};
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, static_cast<uint64_t>(NOW.count())), NOW);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, static_cast<uint64_t>(NOW.count())), NOW);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, static_cast<uint64_t>(STEPPED.count()), false, true), STEPPED);
    EXPECT_EQ(pair_holds, 1);
}

// Both networks' streams go uncertain within a moment of each other, as at a grandmaster change both follow:
// the pair holds at once, though each fed it a few milliseconds ago.
TEST(listener_two_interfaces, a_crf_pair_holds_at_once_when_both_networks_go_uncertain)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    int fed = 0;
    ls.set_crf(1, StreamCrfFn{[&fed](uint64_t, uint16_t, int64_t, bool, uint32_t) { ++fed; }});
    int pair_holds = 0;
    EXPECT_TRUE(ls.set_timestamp_hold(1, [&pair_holds] { ++pair_holds; }));

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;
    auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
    auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(0)), rx(0));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(1), false, true), rx(1));  // the secondary's: the primary still feeds
    EXPECT_EQ(pair_holds, 0);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(1), false, true), rx(1));  // the primary's too
    EXPECT_EQ(pair_holds, 1);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(2), false, true), rx(2));
    EXPECT_EQ(pair_holds, 2);
    EXPECT_EQ(fed, 1);
}

// Milan v1.3 8.3.2.1.3 with a followed CRF pair: a leg with tu set never feeds the pair while the other leg feeds
// it with certain timestamps, whichever arrives first; only with the other leg silent past PAIR_LEG_SILENT do the
// uncertain timestamps feed it, and no hold is told. The secondary's own consumer, not followed, still holds.
TEST(listener_two_interfaces, a_followed_crf_pair_accepts_uncertain_timestamps_only_from_a_leg_alone)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    std::vector<uint64_t> fed{};
    ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});
    int pair_holds = 0;
    int secondary_holds = 0;
    EXPECT_TRUE(ls.set_timestamp_hold(1, [&pair_holds] { ++pair_holds; }));
    EXPECT_TRUE(ls.set_timestamp_hold(2, [&secondary_holds] { ++secondary_holds; }));
    EXPECT_TRUE(ls.follow_crf_through_uncertainty(1, true));

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;
    constexpr uint64_t SHIFTED = 7'000;  // the uncertain leg's stamps, a little off the trusted leg's
    auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
    auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(0)), rx(0));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(1) + SHIFTED, false, true), rx(1));  // first, uncertain
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(1)), rx(1));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(2)), rx(2));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(2) + SHIFTED, false, true), rx(2));
    EXPECT_TRUE((fed == std::vector<uint64_t>{at(0), at(1), at(2)}));
    EXPECT_EQ(pair_holds, 0);
    EXPECT_EQ(secondary_holds, 2);

    // The primary's network fails: past PAIR_LEG_SILENT the secondary's uncertain timestamps feed the pair.
    uint64_t const silent = static_cast<uint64_t>(ListenerStreams::PAIR_LEG_SILENT.count()) / PERIOD;
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(2 + silent) + SHIFTED, false, true), rx(2 + silent));
    EXPECT_EQ(fed.size(), size_t{3});
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(3 + silent) + SHIFTED, false, true), rx(3 + silent));
    EXPECT_TRUE(fed.size() == 4 && fed.back() == at(3 + silent) + SHIFTED);
    EXPECT_EQ(pair_holds, 0);
}

// With both legs of a followed CRF pair uncertain (one grandmaster change seen on both networks), only the primary's
// timestamps feed the pair, whichever arrives first, so the two legs' stamps never interleave; the secondary's feed it
// once the primary is silent past PAIR_LEG_SILENT.
TEST(listener_two_interfaces, a_followed_crf_pair_prefers_its_primary_when_both_legs_are_uncertain)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    std::vector<uint64_t> fed{};
    ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});
    EXPECT_TRUE(ls.follow_crf_through_uncertainty(1, true));

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;
    constexpr uint64_t SHIFTED = 7'000;  // the secondary's stamps, a little off the primary's
    auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
    auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));
    for (uint64_t k = 1; k <= 3; ++k) {
        ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(k) + SHIFTED, false, true), rx(k));  // the secondary first
        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(k), false, true), rx(k));
    }
    EXPECT_TRUE((fed == std::vector<uint64_t>{at(0), at(1), at(2), at(3)}));

    uint64_t const silent = static_cast<uint64_t>(ListenerStreams::PAIR_LEG_SILENT.count()) / PERIOD;
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(4 + silent) + SHIFTED, false, true), rx(4 + silent));
    EXPECT_TRUE(fed.size() == 5 && fed.back() == at(4 + silent) + SHIFTED);
}

// With both legs of a followed CRF pair uncertain and the primary's interface held out of the pairs
// (set_interface_usable), the primary feeds the pair nothing, so it does not keep the secondary's uncertain timestamps
// from it either.
TEST(listener_two_interfaces, a_held_primary_leaves_a_followed_crf_pair_to_its_uncertain_secondary)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    std::vector<uint64_t> fed{};
    ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});
    EXPECT_TRUE(ls.follow_crf_through_uncertainty(1, true));
    ls.set_interface_usable(0, false);

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;
    constexpr uint64_t SHIFTED = 7'000;  // the secondary's stamps, a little off the primary's
    auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
    auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
    for (uint64_t k = 1; k <= 3; ++k) {
        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(k), false, true), rx(k));  // the held primary first
        ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(k) + SHIFTED, false, true), rx(k));
    }
    EXPECT_TRUE((fed == std::vector<uint64_t>{at(1) + SHIFTED, at(2) + SHIFTED, at(3) + SHIFTED}));
}

// Milan v1.3 8.3.2.1.3 with set_interface_last_resort: a held interface's CRF AVTPDUs feed the pair's recovery only
// while the other network feeds it none. Off, the default, a held interface feeds the pair nothing, whatever the
// other does; on, the held leg stays out while the primary feeds the pair, and keeps the clock once the primary is
// lost, its stamps moved onto interface 0's timeline; the primary back, it is first again.
TEST(listener_two_interfaces, a_held_leg_feeds_a_crf_pair_as_the_last_resort_when_told_it_may)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    std::vector<uint64_t> fed{};
    ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});
    int secondary_own = 0;
    ls.set_crf(2, [&secondary_own](uint64_t, uint16_t, int64_t, bool) { ++secondary_own; });
    constexpr int64_t OFFSET = 3'000;  // interface 1's gPTP time ahead of interface 0's
    ls.set_interface_time_offset(1, OFFSET);
    ls.set_interface_usable(1, false);
    EXPECT_FALSE(ls.interface_last_resort(1));
    ls.set_interface_last_resort(nanoavb::MAX_AVB_INTERFACES, true);  // no such interface: nothing
    EXPECT_FALSE(ls.interface_last_resort(nanoavb::MAX_AVB_INTERFACES));

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;
    uint64_t const silent = (static_cast<uint64_t>(ListenerStreams::PAIR_LEG_SILENT.count()) / PERIOD) + 1;
    auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
    auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
    auto const secondary = [&](uint64_t const k) {
        ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(k) + OFFSET), rx(k) + avtp::Nanoseconds{OFFSET});
    };
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));
    secondary(1 + silent);  // the primary lost, the held leg not allowed: nothing
    EXPECT_TRUE((fed == std::vector<uint64_t>{at(0)}));

    ls.set_interface_last_resort(1, true);
    EXPECT_TRUE(ls.interface_last_resort(1));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(2 + silent)), rx(2 + silent));  // the primary back
    secondary(3 + silent);                                                          // first, and still kept out
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(3 + silent)), rx(3 + silent));
    EXPECT_TRUE((fed == std::vector<uint64_t>{at(0), at(2 + silent), at(3 + silent)}));

    secondary((2 * silent) + 4);  // the primary lost for PAIR_LEG_SILENT: the held leg keeps the clock
    secondary((2 * silent) + 5);
    EXPECT_TRUE(fed.size() == 5 && fed.back() == at((2 * silent) + 5));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at((2 * silent) + 6)), rx((2 * silent) + 6));
    secondary((2 * silent) + 7);  // the primary back: first again
    EXPECT_TRUE(fed.size() == 6 && fed.back() == at((2 * silent) + 6));
    EXPECT_EQ(secondary_own, 5);  // its own consumer has each of its own throughout
}

// Milan v1.3 8.3.2.1.3 with both legs held and both last resorts: the primary's CRF AVTPDUs feed the pair and the
// secondary's stay out, though they arrive first, so the two timelines are never interleaved; the primary lost for
// PAIR_LEG_SILENT, the secondary keeps the clock.
TEST(listener_two_interfaces, with_both_legs_held_as_last_resorts_the_primary_alone_feeds_a_crf_pair)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    std::vector<uint64_t> fed{};
    ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});
    constexpr int64_t OFFSET = 3'000;  // interface 1's gPTP time ahead of interface 0's
    ls.set_interface_time_offset(1, OFFSET);
    for (uint16_t avb_interface = 0; avb_interface < 2; ++avb_interface) {
        ls.set_interface_usable(avb_interface, false);
        ls.set_interface_last_resort(avb_interface, true);
    }

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;
    uint64_t const silent = (static_cast<uint64_t>(ListenerStreams::PAIR_LEG_SILENT.count()) / PERIOD) + 1;
    auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
    auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
    auto const both = [&](uint64_t const k) {
        ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(k) + OFFSET + 1), rx(k) + avtp::Nanoseconds{OFFSET});  // first
        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(k)), rx(k));
    };
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));  // the primary receiving
    for (uint64_t k = 1; k < 4; ++k) {
        both(k);
    }
    EXPECT_TRUE((fed == std::vector<uint64_t>{at(0), at(1), at(2), at(3)}));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(4 + silent) + OFFSET), rx(4 + silent) + avtp::Nanoseconds{OFFSET});
    EXPECT_TRUE(fed.size() == 5 && fed.back() == at(4 + silent));  // the primary silent: the secondary keeps the clock
}

// Milan v1.3 8.3.2.1.3 with only the primary held, as a last resort: a usable secondary receiving feeds the CRF pair
// though the held primary's AVTPDUs arrive first, its certain timestamps and, when the pair follows through
// uncertainty, its uncertain ones. With both legs held the primary is first again.
TEST(listener_two_interfaces, a_held_last_resort_primary_leaves_a_crf_pair_to_a_usable_secondary)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    for (bool const uncertain : {false, true}) {
        auto donor = make_two_interface_donor();
        std::atomic<int64_t> gptp{0};
        ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
        EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
        EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
        ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
        ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
        std::vector<uint64_t> fed{};
        ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});
        EXPECT_TRUE(ls.follow_crf_through_uncertainty(1, uncertain));
        ls.set_interface_usable(0, false);
        ls.set_interface_last_resort(0, true);
        ls.set_interface_last_resort(1, true);

        constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
        constexpr uint64_t PERIOD = 2'000'000;
        constexpr uint64_t SHIFTED = 7'000;  // the secondary's stamps, a little off the primary's
        auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
        auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
        ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(0) + SHIFTED, false, uncertain), rx(0));  // the secondary receiving
        for (uint64_t k = 1; k <= 3; ++k) {
            ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(k), false, uncertain), rx(k));  // the held primary first
            ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(k) + SHIFTED, false, uncertain), rx(k));
        }
        EXPECT_TRUE((fed == std::vector<uint64_t>{at(0) + SHIFTED, at(1) + SHIFTED, at(2) + SHIFTED, at(3) + SHIFTED}));

        ls.set_interface_usable(1, false);  // both held now: the primary first
        for (uint64_t k = 4; k <= 5; ++k) {
            ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(k) + SHIFTED, false, uncertain), rx(k));
            ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(k), false, uncertain), rx(k));
        }
        EXPECT_TRUE(fed.size() == 6 && fed[4] == at(4) && fed.back() == at(5));
    }
}

// A step of the stream timeline either way, told after AVTPDUs on the stepped timeline arrived (notify_timeline_step):
// a backward step left them older than the last the pair accepted, so neither leg fed it until told; a forward step's
// went on. Told, the pair forgets its last presentation time and goes on from the next AVTPDU of either leg, the
// other leg's copy refused, so neither step starves it. Untold, nothing is forgotten.
TEST(listener_two_interfaces, a_crf_pair_told_a_timeline_step_late_accepts_the_stepped_timestamps)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    for (int64_t const step : {int64_t{-1'000'000'000}, int64_t{1'000'000'000}}) {
        auto donor = make_two_interface_donor();
        std::atomic<int64_t> gptp{0};
        ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
        EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
        EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
        ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
        ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
        std::vector<uint64_t> fed{};
        ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});

        constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
        constexpr uint64_t PERIOD = 2'000'000;
        auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
        auto const stepped = [&at, step](uint64_t const k) { return static_cast<uint64_t>(static_cast<int64_t>(at(k)) + step); };
        auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));
        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(1)), rx(1));
        for (uint64_t k = 2; k <= 3; ++k) {
            ls.on_stream_rx_frame(crf_frame_at(STREAM_2, stepped(k)), rx(k));
            ls.on_stream_rx_frame(crf_frame_at(STREAM_1, stepped(k)), rx(k));
        }
        auto expected = std::vector<uint64_t>{at(0), at(1)};  // two on the stepped timeline may be strays, either way
        EXPECT_TRUE(fed == expected);
        ls.notify_timeline_step(step);
        ls.on_stream_rx_frame(crf_frame_at(STREAM_1, stepped(4)), rx(4));
        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, stepped(4)), rx(4));  // the other leg's copy
        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, stepped(5)), rx(5));
        ls.on_stream_rx_frame(crf_frame_at(STREAM_1, stepped(5)), rx(5));
        expected.push_back(stepped(4));
        expected.push_back(stepped(5));
        EXPECT_TRUE(fed == expected);
    }
}

// After a backward timeline step is told, AVTPDUs still on the old timeline reach the pair first: the next one in
// flight is rendered and the other leg's copy refused, and neither uses up the step, so the stepped AVTPDUs that follow,
// older than both, are accepted from either leg with no starvation.
TEST(listener_two_interfaces, old_timeline_avtpdus_after_a_backward_step_do_not_use_it_up)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    std::vector<uint64_t> fed{};
    ls.set_crf(1, StreamCrfFn{[&fed](uint64_t const ts, uint16_t, int64_t, bool, uint32_t) { fed.push_back(ts); }});

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr uint64_t PERIOD = 2'000'000;
    constexpr int64_t STEP = -500'000'000;
    auto const at = [NOW](uint64_t const k) { return static_cast<uint64_t>(NOW.count()) + (k * PERIOD); };
    auto const stepped = [&at](uint64_t const k) { return static_cast<uint64_t>(static_cast<int64_t>(at(k)) + STEP); };
    auto const rx = [NOW](uint64_t const k) { return NOW + avtp::Nanoseconds{static_cast<int64_t>(k * PERIOD)}; };
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), rx(0));
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(1)), rx(1));
    ls.notify_timeline_step(STEP);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(1)), rx(1));  // the other leg's copy, on the old timeline
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(2)), rx(2));  // the next, in flight on the old timeline
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(2)), rx(2));
    for (uint64_t k = 3; k <= 5; ++k) {
        ls.on_stream_rx_frame(crf_frame_at(STREAM_1, stepped(k)), rx(k));
        ls.on_stream_rx_frame(crf_frame_at(STREAM_2, stepped(k)), rx(k));  // the other leg's copy
    }
    EXPECT_TRUE((fed == std::vector<uint64_t>{at(0), at(1), at(2), stepped(3), stepped(4), stepped(5)}));
}

TEST(listener_consume, close_rx_keeps_the_consumers_for_the_next_open)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    // Registered once, before the first start, as an entity does.
    int delivered = 0;
    ls.set_consume(0, [&delivered](uint8_t, std::span<float const>, uint64_t, uint64_t) { ++delivered; });

    // A run, then its end: no slots left.
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(static_cast<bool>(ls.slot_for(0)->consume));
    ls.close_rx();
    EXPECT_EQ(ls.slot_for(0), nullptr);
    EXPECT_EQ(ls.slot_of(StreamKind::aaf), nullptr);

    // The next run opens the same stream: one slot, and the consumer it was
    // given before the first run is bound to it again.
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    auto* slot = ls.slot_for(0);
    EXPECT_NE(slot, nullptr);
    EXPECT_TRUE(static_cast<bool>(slot->consume));
    slot->consume(0, {}, 0, 0);
    EXPECT_EQ(delivered, 1);
    EXPECT_EQ(ls.slot_of(StreamKind::aaf), slot);
}

// --- The timed raw RX seam (StreamRxTimedAudioSink) ---

namespace {

using avtp::AafFormat;
using avtp::AafSampleRate;

/// One AAF frame from `tx`, its payload `frames` frames of a byte pattern plus
/// `extra` trailing bytes, presented at `pts`.
auto aaf_frame(
    avtp::AafStreamOutputContext& tx, uint16_t const frames, uint64_t const pts, size_t const extra = 0, bool const tv = true)
    -> std::vector<uint8_t>
{
    std::vector<uint8_t> frame(512);
    StreamRawRenderFn const render = [](std::span<uint8_t> payload, uint32_t, uint64_t first_index, uint64_t) {
        for (size_t i = 0; i < payload.size(); ++i) {
            payload[i] = static_cast<uint8_t>(first_index + i);
        }
        return true;
    };
    size_t const len = serialize_aaf_raw(tx, frame, frames, pts / 1000, pts, render);
    EXPECT_NE(len, size_t{0});
    if (!tv) {
        auto pdu = avtp::aaf_parse_header(std::span<uint8_t const>{frame.data(), len});
        pdu->set_tv(false);
        span_store(std::span<uint8_t>{frame}.first(avtp::AafPdu::HEADER_LENGTH), *pdu);
    }
    frame.resize(len + extra);
    return frame;
}

/// Records what a timed sink is handed (payload copied: it is not valid after the call).
struct RecordingSink final : StreamRxTimedAudioSink
{
    struct Seen
    {
        StreamRxPacket packet;
        std::vector<uint8_t> bytes;
    };
    std::vector<Seen> seen;
    void on_listener_packet(StreamRxPacket const& packet) override
    {
        seen.push_back(Seen{.packet = packet, .bytes = {packet.payload.begin(), packet.payload.end()}});
    }
};

auto audio_blob() -> std::vector<uint8_t>
{
    return load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_audio.bin");
}

/// The kit's ACMP hooks for STREAM_INPUTs 0 and 1 as @p donor's listener now stands: the RX thread
/// matches frames by the connection on_listener_connected publishes (on_listener_disconnected clears).
void publish_connections(ListenerStreams& ls, AvbEntityAudioIO& donor)
{
    for (uint16_t sink = 0; sink < 2; ++sink) {
        auto const* stream = donor.components().acmp_listener.get_stream(sink);
        if (stream != nullptr && stream->connected) {
            ls.on_listener_connected(sink, stream->stream_id, stream->stream_dest_mac, sm::TimePoint{});
        } else {
            ls.on_listener_disconnected(sink, sm::TimePoint{}, StreamInputLoss::released);
        }
    }
}

/// An audio entity (it has listener streams) whose ACMP listener reports
/// STREAM_INPUTs 0 (AM824) and 1 (AAF) connected to the given stream ids, by
/// the real CONNECT_RX / CONNECT_TX handshake.
auto make_connected_donor(tsn::StreamId const am824_id, tsn::StreamId const aaf_id) -> std::unique_ptr<AvbEntityAudioIO>
{
    AvbEntityAudioIOConfig config{};
    config.entity_id = ieee::Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    config.descriptor_storage_blob = nanoavb::with_classic_profile(audio_blob());  // classic CONNECT_RX / CONNECT_TX
    auto const listener_id = config.entity_id;
    auto created = AvbEntityAudioIO::create(std::move(config));
    EXPECT_TRUE(created.has_value());
    auto& listener = (*created)->components().acmp_listener;
    nanoavb::AcmpListenerCallbacks cb;
    cb.tx_command = [](atdecc::AcmpCommandResponse const&) { return true; };
    cb.tx_response = [](atdecc::AcmpCommandResponse const&) { return true; };
    listener.set_callbacks(cb);
    listener.start();
    ieee::Eui64 const talker_id{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0x11, 0x22, 0x33};
    uint16_t seq = 1;
    for (auto const& [sink, id] : {std::pair{uint16_t{0}, am824_id}, std::pair{uint16_t{1}, aaf_id}}) {
        atdecc::AcmpCommandResponse cmd{};
        cmd.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND);
        cmd.talker_entity_id = talker_id;
        cmd.listener_entity_id = listener_id;
        cmd.listener_unique_id = sink;
        cmd.sequence_id = seq++;
        EXPECT_TRUE(listener.receive_controller_command(cmd, sm::TimePoint{}));
        atdecc::AcmpCommandResponse resp = cmd;
        resp.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
        resp.set_status(atdecc::ACMP_STATUS_SUCCESS);
        auto const mac = id.get_system_address().value;
        resp.stream_id = ieee::Eui64{
            mac[0],
            mac[1],
            mac[2],
            mac[3],
            mac[4],
            mac[5],
            static_cast<uint8_t>(id.get_unique_id() >> 8U),
            static_cast<uint8_t>(id.get_unique_id())};
        resp.stream_dest_mac = ieee::Eui48{0x91, 0xE0, 0xF0, 0x00, 0x00, static_cast<uint8_t>(sink)};
        EXPECT_TRUE(listener.receive_talker_response(resp, sm::TimePoint{}));
        EXPECT_TRUE(listener.is_connected(sink));
    }
    return std::move(*created);
}

auto audio_specs() -> StreamSpecs
{
    auto const blob = audio_blob();
    auto storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>(blob));
    EXPECT_TRUE(storage.has_value());
    auto specs = listener_stream_specs(*storage, 0);
    EXPECT_TRUE(specs.has_value());
    return *specs;
}

tsn::StreamId const kAm824Id{ieee::Eui48{0x00, 0x1B, 0x21, 0x01, 0x02, 0x03}, 0};
tsn::StreamId const kAafId{ieee::Eui48{0x00, 0x1B, 0x21, 0x01, 0x02, 0x03}, 1};

}  // namespace

// aaf_rx_packet() reads a packet's timing from its header alone and agrees with
// the float deserializer on the reconstructed 64-bit presentation time, packet
// after packet, across a 2^32 ns wrap of the wire timestamp.
TEST(listener_timed, aaf_rx_packet_matches_the_deserializer)
{
    avtp::AafStreamOutputContext tx{avtp::StreamId{}, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 0};
    avtp::AafStreamInputContext raw{AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24};
    avtp::AafStreamInputContext decoded{AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24};
    uint64_t const base_pts = (uint64_t{7} << 32U) - 250'000;
    for (uint64_t k = 0; k < 4; ++k) {
        uint64_t const pts = base_pts + (k * 125'000);
        auto const frame = aaf_frame(tx, 6, pts);
        auto const pdu = avtp::aaf_parse_header(frame);
        EXPECT_TRUE(pdu.has_value());
        auto const audio = avtp::aaf_get_audio_payload(frame);
        uint64_t const rx_now = pts - 1'500'000;
        auto const packet = aaf_rx_packet(3, raw, *pdu, audio, rx_now);
        uint64_t decoded_pts = 0;
        avtp::aaf_stream_deserialize(
            decoded, *pdu, audio, rx_now, [&](uint8_t, std::span<float>, uint64_t p, uint64_t) { decoded_pts = p; });
        EXPECT_EQ(packet.stream_index, uint16_t{3});
        EXPECT_TRUE(packet.pts_valid);
        EXPECT_FALSE(packet.tu);
        EXPECT_EQ(packet.pts_ns, pts);
        EXPECT_EQ(packet.pts_ns, decoded_pts);
        EXPECT_EQ(packet.frames, uint32_t{6});
        EXPECT_EQ(packet.channels, uint16_t{2});
        EXPECT_TRUE(packet.aaf_format == AafFormat::int_24bit);
        EXPECT_EQ(packet.bytes_per_sample, uint8_t{3});
        EXPECT_EQ(packet.payload.size(), size_t{36});
        EXPECT_EQ(packet.payload.data(), audio.data());
        EXPECT_EQ(raw.packets_received, decoded.packets_received);
        EXPECT_EQ(raw.samples_since_ts, decoded.samples_since_ts);
    }
}

// tv=0 packets: the presentation time is extrapolated from the last valid one
// by samples x period, and pts_valid carries over; a stream that has never
// carried a timestamp reports pts_valid false.
TEST(listener_timed, tv_clear_packets_extrapolate)
{
    avtp::AafStreamOutputContext tx{avtp::StreamId{}, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 0};
    avtp::AafStreamInputContext rx{AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24};
    uint64_t const pts = 5'000'000'000ULL;

    auto const untimed = aaf_frame(tx, 6, pts - 125'000, 0, /*tv=*/false);
    auto const first =
        aaf_rx_packet(1, rx, *avtp::aaf_parse_header(untimed), avtp::aaf_get_audio_payload(untimed), pts - 1'000'000);
    EXPECT_FALSE(first.pts_valid);
    EXPECT_EQ(first.frames, uint32_t{6});

    auto const timed = aaf_frame(tx, 6, pts);
    auto const anchor = aaf_rx_packet(1, rx, *avtp::aaf_parse_header(timed), avtp::aaf_get_audio_payload(timed), pts - 1'000'000);
    EXPECT_TRUE(anchor.pts_valid);
    EXPECT_EQ(anchor.pts_ns, pts);
    for (uint64_t k = 1; k <= 2; ++k) {
        auto const next = aaf_frame(tx, 6, pts + (k * 125'000), 0, /*tv=*/false);
        auto const packet = aaf_rx_packet(1, rx, *avtp::aaf_parse_header(next), avtp::aaf_get_audio_payload(next), pts - 1'000'000);
        EXPECT_TRUE(packet.pts_valid);
        EXPECT_EQ(packet.pts_ns, pts + (k * 6 * rx.sample_period_ns));
    }
}

// The acceptance rule is the deserializer's (avtp::aaf_samples_in_packet): no
// whole frame, or more than 64 channels, is refused with the context
// untouched; a trailing partial frame is trimmed from the payload.
TEST(listener_timed, refusals_and_trailing_bytes)
{
    avtp::AafStreamOutputContext tx{avtp::StreamId{}, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24, 0};
    avtp::AafStreamInputContext rx{AafFormat::int_24bit, AafSampleRate::rate_48_khz, 2, 24};
    auto const frame = aaf_frame(tx, 6, 1'000'000'000ULL, /*extra=*/4);
    auto const pdu = *avtp::aaf_parse_header(frame);
    auto const audio = avtp::aaf_get_audio_payload(frame);

    // less than one frame: refused, nothing advanced
    auto const none = aaf_rx_packet(0, rx, pdu, audio.first(5), 0);
    EXPECT_EQ(none.frames, uint32_t{0});
    EXPECT_EQ(rx.packets_received, uint32_t{0});
    EXPECT_EQ(rx.samples_since_ts, uint32_t{0});
    EXPECT_FALSE(rx.has_valid_timestamp);
    EXPECT_EQ((avtp::aaf_samples_in_packet<64, 256>(rx, 5)), size_t{0});

    // the payload as received carries 4 bytes past the last whole frame
    // (aaf_get_audio_payload follows stream_data_length, so pass the frame's tail)
    std::span<uint8_t const> const padded{frame.data() + avtp::AafPdu::HEADER_LENGTH, frame.size() - avtp::AafPdu::HEADER_LENGTH};
    EXPECT_EQ(padded.size(), size_t{40});
    auto const trimmed = aaf_rx_packet(0, rx, pdu, padded, 999'000'000ULL);
    EXPECT_EQ(trimmed.frames, uint32_t{6});
    EXPECT_EQ(trimmed.payload.size(), size_t{36});

    // more than 64 channels: the deserializer refuses it, so does the raw path
    avtp::AafStreamInputContext wide{AafFormat::int_16bit, AafSampleRate::rate_48_khz, 65, 16};
    std::vector<uint8_t> const big(size_t{65} * 2 * 2);
    EXPECT_EQ((avtp::aaf_samples_in_packet<64, 256>(wide, big.size())), size_t{0});
    auto const refused = aaf_rx_packet(0, wide, pdu, big, 0);
    EXPECT_EQ(refused.frames, uint32_t{0});
    EXPECT_EQ(wide.packets_received, uint32_t{0});
    bool called = false;
    avtp::aaf_stream_deserialize(wide, pdu, big, 0, [&](uint8_t, std::span<float>, uint64_t, uint64_t) { called = true; });
    EXPECT_FALSE(called);
    EXPECT_EQ(wide.packets_received, uint32_t{0});
}

// Two inputs connected to one talker stream each receive its frames
TEST(listener_timed, a_stream_shared_by_two_inputs_reaches_both)
{
    auto donor = make_connected_donor(kAafId, kAafId);
    auto aaf_spec = audio_specs()[1];
    auto other_spec = aaf_spec;
    other_spec.index = 0;
    std::atomic<int64_t> const gptp{0};
    RecordingSink sink;
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(other_spec).has_value());
    EXPECT_TRUE(ls.open_stream(aaf_spec).has_value());
    publish_connections(ls, *donor);
    ls.set_timed_audio_sink(&sink);
    auto const rate = avtp::aaf_sample_rate_from_hz(aaf_spec.format.sample_rate_hz);
    EXPECT_TRUE(rate.has_value());
    uint16_t const spp = static_cast<uint16_t>(class_a_samples_per_packet(aaf_spec.format.sample_rate_hz));
    avtp::AafStreamOutputContext tx{
        kAafId, aaf_spec.format.aaf_format, *rate, aaf_spec.format.channels, aaf_spec.format.bit_depth, 0};
    uint64_t const pts0 = 9'000'000'000ULL;
    ls.on_stream_rx_frame(aaf_frame(tx, spp, pts0, 0), static_cast<int64_t>(pts0 - 1'000'000));
    EXPECT_EQ(sink.seen.size(), size_t{2});
    EXPECT_EQ(std::ranges::count(sink.seen, uint16_t{0}, [](auto const& r) { return r.packet.stream_index; }), 1);
    EXPECT_EQ(std::ranges::count(sink.seen, uint16_t{1}, [](auto const& r) { return r.packet.stream_index; }), 1);
}

// The timed sink gets each AAF packet through on_stream_rx_frame, with or without a consume fn
// (same packet, same counters); detaching stops delivery.
TEST(listener_timed, delivery_through_on_stream_rx_frame)
{
    auto donor = make_connected_donor(kAm824Id, kAafId);
    auto const specs = audio_specs();
    auto const& aaf_spec = specs[1];
    EXPECT_TRUE(aaf_spec.format.kind == StreamKind::aaf);
    std::atomic<int64_t> gptp{0};
    RecordingSink raw_sink;
    RecordingSink decoded_sink;
    ListenerStreams raw{1'000'000, donor->components(), gptp, nullptr};
    ListenerStreams decoded{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(raw.open_stream(aaf_spec).has_value());
    publish_connections(raw, *donor);
    EXPECT_TRUE(decoded.open_stream(aaf_spec).has_value());
    publish_connections(decoded, *donor);
    raw.set_timed_audio_sink(&raw_sink);
    decoded.set_timed_audio_sink(&decoded_sink);
    int decoded_channels = 0;
    decoded.set_consume(1, [&](uint8_t, std::span<float const>, uint64_t, uint64_t) { ++decoded_channels; });

    auto const rate = avtp::aaf_sample_rate_from_hz(aaf_spec.format.sample_rate_hz);
    EXPECT_TRUE(rate.has_value());
    uint16_t const channels = aaf_spec.format.channels;
    uint16_t const spp = static_cast<uint16_t>(class_a_samples_per_packet(aaf_spec.format.sample_rate_hz));
    avtp::AafStreamOutputContext tx{kAafId, aaf_spec.format.aaf_format, *rate, channels, aaf_spec.format.bit_depth, 0};
    uint64_t const pts0 = 9'000'000'000ULL;
    std::vector<std::vector<uint8_t>> frames;
    for (uint64_t k = 0; k < 4; ++k) {
        frames.push_back(aaf_frame(tx, spp, pts0 + (k * 125'000), /*extra=*/k == 2 ? 3 : 0));
    }
    for (auto const& f : frames) {
        raw.on_stream_rx_frame(f, static_cast<int64_t>(pts0 - 1'000'000));
        decoded.on_stream_rx_frame(f, static_cast<int64_t>(pts0 - 1'000'000));
    }
    EXPECT_EQ(raw_sink.seen.size(), size_t{4});
    EXPECT_EQ(decoded_sink.seen.size(), size_t{4});
    EXPECT_EQ(decoded_channels, 4 * channels);  // the decode ran only where a consumer asked
    size_t const bps = avtp::aaf_bytes_per_sample(aaf_spec.format.aaf_format);
    for (size_t i = 0; i < 4; ++i) {
        auto const& a = raw_sink.seen[i];
        auto const& b = decoded_sink.seen[i];
        EXPECT_EQ(a.packet.stream_index, uint16_t{1});
        EXPECT_EQ(a.packet.pts_ns, pts0 + (i * 125'000));
        EXPECT_EQ(a.packet.pts_ns, b.packet.pts_ns);
        EXPECT_EQ(a.packet.frames, uint32_t{spp});
        EXPECT_EQ(a.packet.frames, b.packet.frames);
        EXPECT_EQ(a.bytes.size(), size_t{spp} * channels * bps);
        EXPECT_TRUE(a.bytes == b.bytes);
        EXPECT_EQ(a.packet.pts_valid, b.packet.pts_valid);
        EXPECT_TRUE(a.packet.aaf_format == b.packet.aaf_format);
    }
    auto const* rs = raw.slot_for(1);
    auto const* ds = decoded.slot_for(1);
    EXPECT_EQ(rs->rx_packets.load(), ds->rx_packets.load());
    EXPECT_EQ(rs->rx_samples.load(), ds->rx_samples.load());
    EXPECT_EQ(rs->aaf->packets_received, ds->aaf->packets_received);
    EXPECT_EQ(rs->aaf->samples_since_ts, ds->aaf->samples_since_ts);

    // an empty payload: no sink call on either path, counters still equal
    auto empty = aaf_frame(tx, spp, pts0 + 500'000);
    empty.resize(avtp::AafPdu::HEADER_LENGTH);
    raw.on_stream_rx_frame(empty, static_cast<int64_t>(pts0));
    decoded.on_stream_rx_frame(empty, static_cast<int64_t>(pts0));
    EXPECT_EQ(raw_sink.seen.size(), size_t{4});
    EXPECT_EQ(decoded_sink.seen.size(), size_t{4});
    EXPECT_EQ(rs->rx_packets.load(), ds->rx_packets.load());
    EXPECT_EQ(rs->aaf->packets_received, ds->aaf->packets_received);

    // a frame for another stream id is not ours
    avtp::AafStreamOutputContext other{kAm824Id, aaf_spec.format.aaf_format, *rate, channels, aaf_spec.format.bit_depth, 0};
    raw.on_stream_rx_frame(aaf_frame(other, spp, pts0), static_cast<int64_t>(pts0));
    EXPECT_EQ(raw_sink.seen.size(), size_t{4});

    // detached: nothing more delivered
    raw.set_timed_audio_sink(nullptr);
    raw.on_stream_rx_frame(aaf_frame(tx, spp, pts0 + 625'000), static_cast<int64_t>(pts0));
    EXPECT_EQ(raw_sink.seen.size(), size_t{4});
}

// Milan v1.2 Section 4.4.2.2: AVTPDUs that don't respect the STREAM_INPUT's
// configured format are discarded and counted in UNSUPPORTED_FORMAT.
TEST(listener_format, aaf_header_matches_format)
{
    StreamFormatFields f{};
    f.kind = StreamKind::aaf;
    f.sample_rate_hz = 48000;
    f.channels = 8;
    f.bit_depth = 32;
    f.aaf_format = AafFormat::int_32bit;
    f.aaf_samples_per_frame = 6;
    avtp::AafStreamOutputContext tx{kAafId, AafFormat::int_32bit, AafSampleRate::rate_48_khz, 8, 32, 0};
    auto header = [&](avtp::AafStreamOutputContext& ctx, uint16_t frames) {
        auto const bytes = aaf_frame(ctx, frames, 1'000'000);
        return *avtp::aaf_parse_header(std::span<uint8_t const>{bytes.data(), bytes.size()});
    };
    EXPECT_TRUE(aaf_header_matches_format(f, header(tx, 6)));
    EXPECT_FALSE(aaf_header_matches_format(f, header(tx, 7)));  // not the format's 6 samples
    auto pdu = header(tx, 6);
    pdu.set_bit_depth(24);  // 24 bits in an INT_32 container: same layout, accepted
    EXPECT_TRUE(aaf_header_matches_format(f, pdu));
    pdu.set_bit_depth(0);
    EXPECT_FALSE(aaf_header_matches_format(f, pdu));
    pdu.set_bit_depth(33);
    EXPECT_FALSE(aaf_header_matches_format(f, pdu));
    avtp::AafStreamOutputContext two{kAafId, AafFormat::int_32bit, AafSampleRate::rate_48_khz, 2, 32, 0};
    EXPECT_FALSE(aaf_header_matches_format(f, header(two, 6)));  // channels
    avtp::AafStreamOutputContext fast{kAafId, AafFormat::int_32bit, AafSampleRate::rate_96_khz, 8, 32, 0};
    EXPECT_FALSE(aaf_header_matches_format(f, header(fast, 6)));  // rate
    avtp::AafStreamOutputContext narrow{kAafId, AafFormat::int_24bit, AafSampleRate::rate_48_khz, 8, 24, 0};
    EXPECT_FALSE(aaf_header_matches_format(f, header(narrow, 6)));  // sample format
    f.aaf_samples_per_frame = 0;                                    // a format word naming no count
    EXPECT_TRUE(aaf_header_matches_format(f, header(tx, 7)));
}

TEST(listener_format, mismatched_aaf_is_discarded_and_counted)
{
    auto donor = make_connected_donor(kAm824Id, kAafId);
    auto const specs = audio_specs();
    auto const& aaf_spec = specs[1];
    std::atomic<int64_t> gptp{0};
    RecordingSink sink;
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(aaf_spec).has_value());
    publish_connections(ls, *donor);
    ls.set_timed_audio_sink(&sink);
    auto const rate = *avtp::aaf_sample_rate_from_hz(aaf_spec.format.sample_rate_hz);
    uint16_t const spp = static_cast<uint16_t>(class_a_samples_per_packet(aaf_spec.format.sample_rate_hz));
    avtp::AafStreamOutputContext good{
        kAafId, aaf_spec.format.aaf_format, rate, aaf_spec.format.channels, aaf_spec.format.bit_depth, 0};
    avtp::AafStreamOutputContext wrong{
        kAafId,
        aaf_spec.format.aaf_format,
        rate,
        static_cast<uint16_t>(aaf_spec.format.channels + 1),
        aaf_spec.format.bit_depth,
        0};
    uint64_t const pts0 = 9'000'000'000ULL;
    ls.on_stream_rx_frame(aaf_frame(good, spp, pts0), static_cast<int64_t>(pts0 - 1'000'000));
    ls.on_stream_rx_frame(aaf_frame(wrong, spp, pts0 + 125'000), static_cast<int64_t>(pts0 - 1'000'000));
    EXPECT_EQ(sink.seen.size(), size_t{1});
    auto const* slot = ls.slot_for(1);
    EXPECT_EQ(slot->counters.unsupported_format.load(), uint32_t{1});
    EXPECT_EQ(slot->counters.frames_rx.load(), uint32_t{2});
    EXPECT_EQ(slot->rx_packets.load(), uint64_t{1});
}

// MEDIA_LOCKED follows each stream's own rate: a 192 kHz input's 24 frames a
// packet lock on their 125 us step (at 48 kHz that step would be implausible)
TEST(listener_format, media_lock_is_at_the_streams_rate)
{
    auto donor = make_connected_donor(kAm824Id, kAafId);
    StreamSpec spec{};
    spec.index = 1;
    spec.format_word = 0x0209031800000000ULL | (uint64_t{2} << 22U) | (uint64_t{24} << 12U);  // INT_24, 2 ch, 192 kHz
    spec.format = decode_stream_format(spec.format_word);
    EXPECT_EQ(spec.format.sample_rate_hz, 192000U);
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(spec).has_value());
    publish_connections(ls, *donor);
    avtp::AafStreamOutputContext tx{kAafId, spec.format.aaf_format, AafSampleRate::rate_192_khz, 2, 24, 0};
    uint64_t const pts0 = 9'000'000'000ULL;
    for (uint64_t k = 0; k < 12; ++k) {
        ls.on_stream_rx_frame(aaf_frame(tx, 24, pts0 + (k * 125'000)), static_cast<int64_t>(pts0 - 1'000'000));
    }
    auto const& counters = ls.slot_for(1)->counters;
    EXPECT_EQ(counters.unsupported_format.load(), uint32_t{0});
    EXPECT_EQ(counters.media_locked.load(), uint32_t{1});
    EXPECT_EQ(counters.media_unlocked.load(), uint32_t{0});
}

// The AM824 timed path: pts_valid follows the deserializer's anchor (false
// until a SYT-bearing packet), and the payload is exactly frames x channels
// quadlets even when the frame carries padding.
TEST(listener_timed, am824_timed_path)
{
    auto donor = make_connected_donor(kAm824Id, kAafId);
    auto const specs = audio_specs();
    auto const& spec = specs[0];
    EXPECT_TRUE(spec.format.kind == StreamKind::am824);
    std::atomic<int64_t> gptp{0};
    RecordingSink sink;
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(spec).has_value());
    publish_connections(ls, *donor);
    ls.set_timed_audio_sink(&sink);

    auto const rate = avtp::am824_sample_rate_from_hz(spec.format.sample_rate_hz);
    EXPECT_TRUE(rate.has_value());
    auto const channels = static_cast<uint8_t>(spec.format.channels);
    auto const spp = static_cast<uint8_t>(class_a_samples_per_packet(spec.format.sample_rate_hz));
    avtp::Am824StreamOutputContext tx{kAm824Id, *rate, channels, 0};
    uint64_t const t0 = 7'000'000'000ULL;
    bool saw_invalid_before_anchor = false;
    for (uint64_t k = 0; k < 8; ++k) {
        std::array<uint8_t, 1024> frame{};
        avtp::Am824Pdu pdu{};
        pdu.init(kAm824Id, channels, *rate);
        auto const payload = std::span<uint8_t>{frame}.subspan(avtp::Am824Pdu::HEADER_LENGTH);
        size_t const bytes = avtp::am824_serialize_mbla(
            tx, pdu, payload, spp, t0 + (k * 125'000), [](uint8_t, std::span<float> d) { std::fill(d.begin(), d.end(), 0.25F); });
        EXPECT_NE(bytes, size_t{0});
        span_store(std::span<uint8_t>{frame}.first(avtp::Am824Pdu::HEADER_LENGTH), pdu);
        size_t const len = avtp::Am824Pdu::HEADER_LENGTH + bytes + 4;  // 4 bytes of padding
        size_t const before = sink.seen.size();
        ls.on_stream_rx_frame(std::span<uint8_t const>{frame.data(), len}, static_cast<int64_t>(t0 - 1'000'000));
        EXPECT_EQ(sink.seen.size(), before + 1);
        auto const& seen = sink.seen.back();
        EXPECT_TRUE(seen.packet.fmt == StreamAudioFormat::am824_mbla);
        EXPECT_EQ(seen.packet.bytes_per_sample, uint8_t{4});
        EXPECT_EQ(seen.packet.frames, uint32_t{spp});
        EXPECT_EQ(seen.bytes.size(), size_t{spp} * channels * 4);
        EXPECT_EQ(seen.packet.pts_valid, ls.slot_for(0)->am824->has_valid_anchor);
        saw_invalid_before_anchor = saw_invalid_before_anchor || (!seen.packet.pts_valid && k == 0);
    }
    EXPECT_TRUE(sink.seen.back().packet.pts_valid);  // anchored within 8 packets
    (void)saw_invalid_before_anchor;
}

//
// Receive through a StreamPort
//

namespace {

ieee::Eui48 const kRxPortMac{0x00, 0x1B, 0x21, 0x0D, 0x0E, 0x0F};
ieee::Eui48 const kTalkerMac{0x00, 0x1B, 0x21, 0x01, 0x02, 0x03};
ieee::Eui48 const kAafGroup{0x91, 0xE0, 0xF0, 0x00, 0x00, 0x01};  // the donor's STREAM_INPUT 1 destination

/// @p avtpdu as an Ethernet frame from the talker to @p dest: untagged, or
/// under one 802.1Q tag (a NIC with receive VLAN offload off), or with
/// another @p ethertype.
auto l2_frame(std::span<uint8_t const> const avtpdu, bool const tagged, uint16_t const ethertype = 0x22F0) -> std::vector<uint8_t>
{
    std::vector<uint8_t> frame{kAafGroup.value.begin(), kAafGroup.value.end()};
    frame.insert(frame.end(), kTalkerMac.value.begin(), kTalkerMac.value.end());
    if (tagged) {
        for (uint8_t const b : {uint8_t{0x81}, uint8_t{0x00}, uint8_t{0x60}, uint8_t{0x02}}) {
            frame.push_back(b);
        }
    }
    frame.push_back(static_cast<uint8_t>(ethertype >> 8U));
    frame.push_back(static_cast<uint8_t>(ethertype));
    frame.insert(frame.end(), avtpdu.begin(), avtpdu.end());
    return frame;
}

}  // namespace

namespace {

using AafFrame = std::array<uint8_t, avtp::AafPdu::HEADER_LENGTH + (12 * 8 * 4)>;

/// One AAF packet of @p format for STREAM_1, twelve samples presented at @p presentation.
auto aaf_frame_of(StreamFormatFields const& format, avtp::Nanoseconds const presentation) -> AafFrame
{
    avtp::AafStreamOutputContext talker{
        tsn::StreamId{},
        format.aaf_format,
        *avtp::aaf_sample_rate_from_hz(format.sample_rate_hz),
        format.channels,
        format.bit_depth,
        0};
    avtp::AafPdu pdu{};
    AafFrame frame{};
    auto const payload = std::span<uint8_t>{frame}.subspan(avtp::AafPdu::HEADER_LENGTH);
    EXPECT_EQ(avtp::aaf_stream_serialize(talker, pdu, payload, 12, presentation, [](uint8_t, std::span<float>) {}), payload.size());
    span_store(std::span<uint8_t>{frame}.first(avtp::AafPdu::HEADER_LENGTH), pdu);
    span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_1));
    return frame;
}

}  // namespace

TEST(listener_stopped, a_stopped_input_discards_its_frames_and_a_started_one_takes_them_again)
{
    // Milan v1.3 5.3.8.7: "A PAAD-AE having a stopped Stream Input shall
    // discard the Stream AVTPDUs it receives."
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    auto const frame = aaf_frame_of(ls.slot_for(0)->spec.format, NOW + avtp::Nanoseconds{2'000'000});
    int calls = 0;
    ls.set_consume(0, [&](uint8_t, std::span<float const>, uint64_t, uint64_t) { ++calls; });
    auto const& slot = *ls.slot_for(0);

    EXPECT_FALSE(ls.stream_stopped(0));
    ls.on_stream_rx_frame(frame, NOW.count());
    EXPECT_EQ(calls, 8);
    EXPECT_EQ(slot.rx_packets.load(), uint64_t{1});
    EXPECT_EQ(slot.counters.frames_rx.load(), 1U);
    EXPECT_EQ(slot.counters.timestamp_valid.load(), 1U);

    // Stopped: nothing is decoded and no consumer is called. The frame is
    // counted as received and as nothing else.
    ls.set_stream_stopped(0, true);
    EXPECT_TRUE(ls.stream_stopped(0));
    for (int i = 0; i < 3; ++i) {
        ls.on_stream_rx_frame(frame, NOW.count());
    }
    EXPECT_EQ(calls, 8);
    EXPECT_EQ(slot.rx_packets.load(), uint64_t{1});
    EXPECT_EQ(slot.rx_samples.load(), uint64_t{12});
    EXPECT_EQ(slot.counters.frames_rx.load(), 4U);
    EXPECT_EQ(slot.counters.timestamp_valid.load(), 1U);
    // It is still connected: stopping is not unbinding.
    EXPECT_TRUE(ls.frame_is_for_listener(0, frame));

    ls.set_stream_stopped(0, false);
    ls.on_stream_rx_frame(frame, NOW.count());
    EXPECT_EQ(calls, 16);
    EXPECT_EQ(slot.rx_packets.load(), uint64_t{2});
    EXPECT_EQ(slot.counters.frames_rx.load(), 5U);
    EXPECT_EQ(slot.counters.seq_num_mismatch.load(), 0U);  // the same frame again, and no error: the run began afresh
}

TEST(listener_stopped, the_stopped_state_is_kept_by_stream_index_and_outlives_the_slots)
{
    // The entity's stop and start close and open the slots; an input that
    // was stopped is stopped still. One input's state is not another's.
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.set_stream_stopped(0, true);
    EXPECT_TRUE(ls.stream_stopped(0));
    EXPECT_FALSE(ls.stream_stopped(1));
    ls.close_rx();
    EXPECT_TRUE(ls.stream_stopped(0));
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(ls.stream_stopped(0));
    // An index past the entity's streams is never stopped, and setting it does nothing.
    ls.set_stream_stopped(60000, true);
    EXPECT_FALSE(ls.stream_stopped(60000));
}

// drain_rx reads frames from the port: an untagged and a tagged AAF frame both
// reach the connected slot with the AVTPDU at its offset (14, 18), and a
// frame of another ethertype between them reaches nothing and stops nothing.
TEST(listener_port, tagged_and_untagged_frames_reach_their_slot)
{
    auto donor = make_connected_donor(kAm824Id, kAafId);
    auto const specs = audio_specs();
    auto const& aaf_spec = specs[1];
    std::atomic<int64_t> gptp{0};
    RecordingSink sink;
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(aaf_spec).has_value());
    publish_connections(ls, *donor);
    ls.set_timed_audio_sink(&sink);
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = kRxPortMac}).has_value());
    auto& wire = *port.test_port();
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, net::monotonic_ns, 0};
    auto handler = ls.attach_rx(port, {}, reactor, /*keep_handler=*/true);
    EXPECT_TRUE(handler.has_value() && *handler != nullptr);
    EXPECT_EQ((*handler)->fd(), -1);  // nothing for the reactor to poll

    auto const rate = *avtp::aaf_sample_rate_from_hz(aaf_spec.format.sample_rate_hz);
    uint16_t const spp = static_cast<uint16_t>(class_a_samples_per_packet(aaf_spec.format.sample_rate_hz));
    avtp::AafStreamOutputContext tx{
        kAafId, aaf_spec.format.aaf_format, rate, aaf_spec.format.channels, aaf_spec.format.bit_depth, 0};
    uint64_t const pts0 = 9'000'000'000ULL;
    auto const untagged = aaf_frame(tx, spp, pts0);
    auto const tagged = aaf_frame(tx, spp, pts0 + 125'000);
    EXPECT_TRUE(wire.inject_rx(l2_frame(untagged, false)).has_value());
    EXPECT_TRUE(wire.inject_rx(l2_frame(untagged, false, 0x88F7)).has_value());
    EXPECT_TRUE(wire.inject_rx(l2_frame(tagged, true)).has_value());

    EXPECT_EQ(
        ls.drain_rx(statusbar::realtime::GptpClock0::from_ns(static_cast<int64_t>(pts0 - 1'000'000)), net::RxTimePoint{}),
        size_t{3});  // the gPTP frame drained and dropped
    EXPECT_EQ(
        ls.drain_rx(statusbar::realtime::GptpClock0::from_ns(static_cast<int64_t>(pts0 - 1'000'000)), net::RxTimePoint{}),
        size_t{0});
    EXPECT_EQ(sink.seen.size(), size_t{2});
    EXPECT_EQ(ls.slot_for(1)->rx_packets.load(), uint64_t{2});
    if (sink.seen.size() == 2) {
        auto const first = avtp::aaf_get_audio_payload(untagged);
        auto const second = avtp::aaf_get_audio_payload(tagged);
        EXPECT_EQ(sink.seen[0].packet.pts_ns, pts0);
        EXPECT_EQ(sink.seen[1].packet.pts_ns, pts0 + 125'000);
        EXPECT_TRUE(std::ranges::equal(sink.seen[0].bytes, first));
        EXPECT_TRUE(std::ranges::equal(sink.seen[1].bytes, second));
    }
}

namespace {

/// Whether each packet's audio was read where the port holds the frame.
struct InPlaceSink final : StreamRxTimedAudioSink
{
    net::TestPortContext const* wire{nullptr};
    size_t packets{0};
    size_t in_place{0};
    void on_listener_packet(StreamRxPacket const& packet) override
    {
        ++packets;
        in_place += wire->holds(packet.payload) ? 1U : 0U;
    }
};

/// Frames drained from @p port (single threaded or not) into @p sink: one AAF frame each time.
void drain_one_frame(StreamPort& port, bool const single_threaded, InPlaceSink& sink)
{
    auto donor = make_connected_donor(kAm824Id, kAafId);
    auto const aaf_spec = audio_specs()[1];
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(aaf_spec).has_value());
    publish_connections(ls, *donor);
    ls.set_timed_audio_sink(&sink);
    EXPECT_TRUE(port.set_single_threaded(single_threaded).has_value());
    EXPECT_TRUE(port.open_test({.hardware_address = kRxPortMac}).has_value());
    sink.wire = port.test_port();
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, net::monotonic_ns, 0};
    EXPECT_TRUE(ls.attach_rx(port, {}, reactor, /*keep_handler=*/true).has_value());
    avtp::AafStreamOutputContext tx{
        kAafId,
        aaf_spec.format.aaf_format,
        *avtp::aaf_sample_rate_from_hz(aaf_spec.format.sample_rate_hz),
        aaf_spec.format.channels,
        aaf_spec.format.bit_depth,
        0};
    uint16_t const spp = static_cast<uint16_t>(class_a_samples_per_packet(aaf_spec.format.sample_rate_hz));
    EXPECT_TRUE(port.test_port()->inject_rx(l2_frame(aaf_frame(tx, spp, 9'000'000'000ULL), true)).has_value());
    EXPECT_EQ(ls.drain_rx(statusbar::realtime::GptpClock0::from_ns(8'999'000'000), net::RxTimePoint{}), size_t{1});
}

}  // namespace

// A port one thread drives uses no lock, and its frames are decoded where the port
// holds them; a serialized port's are copied out first, so the decode holds no lock.
TEST(listener_port, a_single_threaded_port_is_decoded_in_place)
{
    StreamPort single;
    InPlaceSink in_place;
    drain_one_frame(single, true, in_place);
    EXPECT_FALSE(single.serialized());
    EXPECT_TRUE(in_place.packets == 1 && in_place.in_place == 1);
    StreamPort shared;
    InPlaceSink copied;
    drain_one_frame(shared, false, copied);
    EXPECT_TRUE(shared.serialized());
    EXPECT_TRUE(copied.packets == 1 && copied.in_place == 0);
}

// attach_rx joins the static groups on the port; an ACMP connect joins the
// talker's group and the disconnect leaves it.
TEST(listener_port, groups_are_joined_and_left_on_the_port)
{
    auto donor = make_connected_donor(kAm824Id, kAafId);
    auto const specs = audio_specs();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(specs[1]).has_value());
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = kRxPortMac}).has_value());
    auto& wire = *port.test_port();
    itc::StopToken stop{};
    net::MessageReactor reactor{stop, net::monotonic_ns, 0};
    ieee::Eui48 const static_group{0x91, 0xE0, 0xF0, 0x00, 0x00, 0x42};
    std::array<ieee::Eui48, 1> const groups{static_group};
    auto handler = ls.attach_rx(port, groups, reactor);
    EXPECT_TRUE(handler.has_value() && *handler == nullptr);  // added to the reactor
    EXPECT_EQ(wire.joined_multicast_groups().size(), size_t{1});

    ls.on_listener_connected(1, ieee::Eui64{}, kAafGroup, sm::TimePoint{});
    EXPECT_EQ(wire.joined_multicast_groups().size(), size_t{2});
    EXPECT_TRUE(std::ranges::find(wire.joined_multicast_groups(), kAafGroup) != wire.joined_multicast_groups().end());
    ls.on_listener_disconnected(1, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_EQ(wire.joined_multicast_groups().size(), size_t{1});
    EXPECT_TRUE(wire.joined_multicast_groups()[0] == static_group);
}

//
// Raw AM824 receive (IEC 61883-6, IEEE 1722-2016 Clause 5)
//

namespace {

/// The presentation time of sample @p index on a 48/96/192 kHz grid anchored at @p t0 for @p i0.
auto grid_pts(uint64_t const t0, uint64_t const i0, uint64_t const index, uint32_t const rate_hz) -> uint64_t
{
    return t0 + ((((index - i0) * 1'000'000'000ULL) + (rate_hz / 2U)) / rate_hz);
}

/// The sample index whose presentation time @p pts is nearest on that grid.
auto grid_index(uint64_t const t0, uint64_t const i0, uint64_t const pts, uint32_t const rate_hz) -> uint64_t
{
    return i0 + ((((pts - t0) * rate_hz) + 500'000'000ULL) / 1'000'000'000ULL);
}

/// An AM824 frame built by the raw talker: block b, channel c carries 0x40 | (index * channels + c).
auto am824_frame(avtp::Am824StreamOutputContext& tx, uint16_t const frames, uint64_t const first_index, uint64_t const pts)
    -> std::vector<uint8_t>
{
    uint8_t const channels = tx.config.channel_count;
    std::vector<uint8_t> frame(avtp::Am824Pdu::HEADER_LENGTH + (size_t{frames} * channels * 4U));
    StreamRawRenderFn const render = [channels](std::span<uint8_t> payload, uint32_t n, uint64_t first, uint64_t) {
        for (uint32_t i = 0; i < n * channels; ++i) {
            uint32_t const v = static_cast<uint32_t>((first * channels) + i) & 0x00FF'FFFFU;
            payload[(i * 4U) + 0] = avtp::AM824_LABEL_MBLA;
            payload[(i * 4U) + 1] = static_cast<uint8_t>(v >> 16U);
            payload[(i * 4U) + 2] = static_cast<uint8_t>(v >> 8U);
            payload[(i * 4U) + 3] = static_cast<uint8_t>(v);
        }
        return true;
    };
    EXPECT_EQ(serialize_am824_raw(tx, frame, frames, first_index, pts, render), frame.size());
    return frame;
}

}  // namespace

// am824_rx_packet places each packet by its first block: tv 3 packets in 4, the rest extrapolated by
// DBC, map to the sample index the talker sent; the quadlets pass as received. A lost packet is one
// DBC discontinuity and one sequence gap, and the next packet still lands at its index.
TEST(listener_timed, am824_rx_packet_frames_land_by_sample_index)
{
    for (auto const& [rate, frames] :
         {std::pair{avtp::Am824SampleRate::rate_48_khz, uint16_t{6}},
          std::pair{avtp::Am824SampleRate::rate_96_khz, uint16_t{12}},
          std::pair{avtp::Am824SampleRate::rate_192_khz, uint16_t{24}}}) {
        uint32_t const rate_hz = avtp::am824_sample_rate_hz(rate);
        avtp::Am824StreamOutputContext tx{kAm824Id, rate, 2, 0};
        avtp::Am824StreamInputContext rx{rate, 2};
        uint64_t const i0 = 480'000;
        uint64_t const t0 = (uint64_t{9} << 32U) - 1'000'000;  // crosses a 2^32 ns wrap
        size_t delivered = 0;
        for (uint64_t k = 0; k < 16; ++k) {
            uint64_t const first = i0 + (k * frames);
            uint64_t const pts = grid_pts(t0, i0, first, rate_hz);
            auto const frame = am824_frame(tx, frames, first, pts);
            if (k == 9) {
                continue;  // lost on the wire
            }
            auto const pdu = avtp::am824_parse_header(frame);
            EXPECT_TRUE(pdu.has_value());
            auto const audio = avtp::am824_get_audio_payload(frame);
            auto const packet = am824_rx_packet(2, rx, *pdu, audio, pts - 2'000'000);
            ++delivered;
            EXPECT_EQ(packet.stream_index, uint16_t{2});
            EXPECT_TRUE(packet.fmt == StreamAudioFormat::am824_mbla);
            EXPECT_EQ(packet.frames, uint32_t{frames});
            EXPECT_EQ(packet.channels, uint16_t{2});
            EXPECT_EQ(packet.bytes_per_sample, uint8_t{4});
            EXPECT_EQ(packet.payload.size(), size_t{frames} * 2U * 4U);
            EXPECT_EQ(packet.payload.data(), audio.data());
            EXPECT_EQ(packet.payload[0], avtp::AM824_LABEL_MBLA);
            EXPECT_TRUE(packet.pts_valid);
            EXPECT_EQ(grid_index(t0, i0, packet.pts_ns, rate_hz), first);
            uint64_t const err = packet.pts_ns > pts ? packet.pts_ns - pts : pts - packet.pts_ns;
            EXPECT_TRUE(err < 50);
        }
        EXPECT_EQ(rx.packets_received, static_cast<uint32_t>(delivered));
        EXPECT_EQ(rx.dbc_discontinuities, uint32_t{1});
        EXPECT_EQ(rx.sequence_gaps, uint32_t{1});
    }
}

// Before the first tv packet there is no anchor: pts_valid is false; an empty payload is refused
// with the context untouched.
TEST(listener_timed, am824_rx_packet_before_an_anchor_and_refusals)
{
    avtp::Am824StreamOutputContext tx{kAm824Id, avtp::Am824SampleRate::rate_48_khz, 2, 0};
    avtp::Am824StreamInputContext rx{avtp::Am824SampleRate::rate_48_khz, 2};
    auto const untimed = am824_frame(tx, 6, 18, 1'000'000'000ULL);  // blocks 18..23: no multiple of 8
    auto const pdu = *avtp::am824_parse_header(untimed);
    EXPECT_FALSE(pdu.tv());
    auto const none = am824_rx_packet(0, rx, pdu, avtp::am824_get_audio_payload(untimed).first(7), 0);
    EXPECT_EQ(none.frames, uint32_t{0});
    EXPECT_EQ(rx.packets_received, uint32_t{0});
    auto const first = am824_rx_packet(0, rx, pdu, avtp::am824_get_audio_payload(untimed), 999'000'000ULL);
    EXPECT_EQ(first.frames, uint32_t{6});
    EXPECT_FALSE(first.pts_valid);
    auto const timed = am824_frame(tx, 6, 24, 1'000'125'000ULL);
    auto const anchored =
        am824_rx_packet(0, rx, *avtp::am824_parse_header(timed), avtp::am824_get_audio_payload(timed), 999'000'000ULL);
    EXPECT_TRUE(anchored.pts_valid);
    EXPECT_EQ(anchored.pts_ns, uint64_t{1'000'125'000ULL});
    EXPECT_EQ(rx.dbc_discontinuities, uint32_t{0});
}

// Through on_stream_rx_frame: with no consumer the timed sink gets the quadlets without the float
// decode, the same packets as the decoding path; a packet whose DBS or SFC is not the input's format
// is discarded and counted in UNSUPPORTED_FORMAT.
TEST(listener_timed, am824_raw_delivery_through_on_stream_rx_frame)
{
    auto donor = make_connected_donor(kAm824Id, kAafId);
    auto const specs = audio_specs();
    auto const& spec = specs[0];
    EXPECT_TRUE(spec.format.kind == StreamKind::am824);
    std::atomic<int64_t> gptp{0};
    RecordingSink raw_sink;
    RecordingSink decoded_sink;
    ListenerStreams raw{1'000'000, donor->components(), gptp, nullptr};
    ListenerStreams decoded{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(raw.open_stream(spec).has_value());
    publish_connections(raw, *donor);
    EXPECT_TRUE(decoded.open_stream(spec).has_value());
    publish_connections(decoded, *donor);
    raw.set_timed_audio_sink(&raw_sink);
    decoded.set_timed_audio_sink(&decoded_sink);
    int decoded_channels = 0;
    decoded.set_consume(0, [&](uint8_t, std::span<float const>, uint64_t, uint64_t) { ++decoded_channels; });

    auto const rate = *avtp::am824_sample_rate_from_hz(spec.format.sample_rate_hz);
    auto const channels = static_cast<uint8_t>(spec.format.channels);
    auto const spp = static_cast<uint16_t>(class_a_samples_per_packet(spec.format.sample_rate_hz));
    avtp::Am824StreamOutputContext tx{kAm824Id, rate, channels, 0};
    uint64_t const t0 = 9'000'000'000ULL;
    for (uint64_t k = 0; k < 4; ++k) {
        auto frame = am824_frame(tx, spp, k * spp, t0 + (k * 125'000));
        frame.resize(frame.size() + 4);  // padding past stream_data_length
        raw.on_stream_rx_frame(frame, static_cast<int64_t>(t0 - 1'000'000));
        decoded.on_stream_rx_frame(frame, static_cast<int64_t>(t0 - 1'000'000));
    }
    EXPECT_EQ(raw_sink.seen.size(), size_t{4});
    EXPECT_EQ(decoded_sink.seen.size(), size_t{4});
    EXPECT_EQ(decoded_channels, 4 * channels);
    for (size_t i = 0; i < raw_sink.seen.size() && i < decoded_sink.seen.size(); ++i) {
        auto const& a = raw_sink.seen[i];
        auto const& b = decoded_sink.seen[i];
        EXPECT_EQ(a.packet.pts_ns, b.packet.pts_ns);
        EXPECT_EQ(a.packet.pts_valid, b.packet.pts_valid);
        EXPECT_EQ(a.packet.frames, uint32_t{spp});
        EXPECT_EQ(a.bytes.size(), size_t{spp} * channels * 4U);
        EXPECT_TRUE(a.bytes == b.bytes);
    }
    auto const* slot = raw.slot_for(0);
    EXPECT_EQ(slot->rx_packets.load(), decoded.slot_for(0)->rx_packets.load());
    EXPECT_EQ(slot->am824->packets_received, decoded.slot_for(0)->am824->packets_received);

    avtp::Am824StreamOutputContext narrow{kAm824Id, rate, 2, 0};
    raw.on_stream_rx_frame(am824_frame(narrow, spp, 4U * spp, t0 + 500'000), static_cast<int64_t>(t0));
    avtp::Am824StreamOutputContext slow{kAm824Id, avtp::Am824SampleRate::rate_48_khz, channels, 0};
    raw.on_stream_rx_frame(am824_frame(slow, 6, 4U * spp, t0 + 500'000), static_cast<int64_t>(t0));
    EXPECT_EQ(raw_sink.seen.size(), size_t{4});
    EXPECT_EQ(slot->counters.unsupported_format.load(), uint32_t{2});
    EXPECT_EQ(slot->rx_packets.load(), uint64_t{4});
}

// An AAF input re-shaped to AM824 and back (reformat_stream): each kind's frames land while it is the
// slot's, the other kind's count in UNSUPPORTED_FORMAT (none parsed as the wrong kind), and a frame
// arriving while the reactor holds the slot is dropped.
TEST(listener_kind, frames_follow_a_change_between_aaf_and_am824)
{
    auto donor = make_connected_donor(kAm824Id, kAafId);
    auto const aaf_spec = audio_specs()[1];
    uint32_t const rate_hz = aaf_spec.format.sample_rate_hz;
    StreamSpec am824_spec = aaf_spec;
    am824_spec.format_word = rate_hz == 96000 ? 0x00a0040240000200ULL : 0x00a0020240000200ULL;  // 2 channels
    am824_spec.format = decode_stream_format(am824_spec.format_word);
    EXPECT_TRUE(am824_spec.format.kind == StreamKind::am824 && am824_spec.format.sample_rate_hz == rate_hz);
    std::atomic<int64_t> gptp{0};
    RecordingSink sink;
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(aaf_spec).has_value());
    publish_connections(ls, *donor);
    ls.set_timed_audio_sink(&sink);
    auto* const slot = ls.slot_for(1);

    auto const spp = static_cast<uint16_t>(class_a_samples_per_packet(rate_hz));
    avtp::AafStreamOutputContext aaf_tx{
        kAafId,
        aaf_spec.format.aaf_format,
        *avtp::aaf_sample_rate_from_hz(rate_hz),
        aaf_spec.format.channels,
        aaf_spec.format.bit_depth,
        0};
    avtp::Am824StreamOutputContext am824_tx{kAafId, *avtp::am824_sample_rate_from_hz(rate_hz), 2, 0};
    uint64_t const t0 = 9'000'000'000ULL;
    auto const now = static_cast<int64_t>(t0 - 1'000'000);
    uint64_t k = 0;
    auto const aaf = [&] { return aaf_frame(aaf_tx, spp, t0 + (k++ * 125'000)); };
    auto const am824 = [&] {
        auto frame = am824_frame(am824_tx, spp, k * spp, t0 + (k * 125'000));
        ++k;
        return frame;
    };

    ls.on_stream_rx_frame(aaf(), now);
    ls.on_stream_rx_frame(am824(), now);  // not this slot's kind yet
    EXPECT_EQ(sink.seen.size(), size_t{1});

    EXPECT_TRUE(ls.reformat_stream(am824_spec).has_value());
    EXPECT_TRUE(slot->kind.load() == StreamKind::am824 && slot->am824.has_value() && !slot->aaf.has_value());
    ls.on_stream_rx_frame(am824(), now);
    ls.on_stream_rx_frame(aaf(), now);  // no longer this slot's kind
    slot->guard.lock();
    ls.on_stream_rx_frame(am824(), now);  // the reactor holds the slot: dropped
    slot->guard.unlock();
    ls.on_stream_rx_frame(am824(), now);
    EXPECT_EQ(sink.seen.size(), size_t{3});

    EXPECT_TRUE(ls.reformat_stream(aaf_spec).has_value());
    EXPECT_TRUE(slot->kind.load() == StreamKind::aaf && slot->aaf.has_value() && !slot->am824.has_value());
    ls.on_stream_rx_frame(am824(), now);
    ls.on_stream_rx_frame(aaf(), now);
    EXPECT_EQ(sink.seen.size(), size_t{4});

    if (sink.seen.size() == 4) {
        EXPECT_TRUE(sink.seen[0].packet.fmt == StreamAudioFormat::aaf_int32);
        EXPECT_TRUE(sink.seen[1].packet.fmt == StreamAudioFormat::am824_mbla);
        EXPECT_TRUE(sink.seen[2].packet.fmt == StreamAudioFormat::am824_mbla);
        EXPECT_TRUE(sink.seen[3].packet.fmt == StreamAudioFormat::aaf_int32);
        EXPECT_EQ(sink.seen[1].packet.channels, uint16_t{2});
        EXPECT_EQ(sink.seen[1].packet.frames, uint32_t{spp});
        EXPECT_EQ(sink.seen[3].packet.channels, aaf_spec.format.channels);
    }
    EXPECT_EQ(slot->rx_packets.load(), uint64_t{4});
    EXPECT_EQ(slot->rx_bad.load(), uint64_t{3});
    EXPECT_EQ(slot->counters.unsupported_format.load(), uint32_t{3});
}

// An AM824 input's media clock timestamps: each AVTPDU whose avtp_timestamp is valid hands it to
// the input's consumer with the sample it is of (the SYT sample, IEEE 1722-2016 Equation (7)), the
// receive time, mr and one source generation; an AVTPDU without one hands nothing.
TEST(listener_media_timestamps, an_am824_inputs_timestamps_reach_its_consumer_with_the_samples_they_are_of)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    StreamSpec spec{};
    spec.index = 0;
    spec.format_word = AM824_48K_8CH;
    spec.format = decode_stream_format(AM824_48K_8CH);
    EXPECT_TRUE(ls.open_stream(spec).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});

    struct Seen
    {
        uint64_t ts;
        uint32_t index;
        int64_t rx;
        bool mr;
        uint32_t source;
    };
    std::vector<Seen> seen;
    EXPECT_TRUE(ls.set_media_timestamps(0, [&seen](uint64_t ts, uint32_t index, int64_t rx, bool mr, uint32_t source) {
        seen.push_back(Seen{.ts = ts, .index = index, .rx = rx, .mr = mr, .source = source});
    }));

    // Five AVTPDUs of six data blocks at 48 kHz (125 us each); SYT_INTERVAL is 8, so a timestamp
    // rides on each AVTPDU that holds a sample whose data block count is a multiple of 8.
    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr avtp::Nanoseconds AHEAD{2'000'000};
    constexpr int64_t PACKET_NS = 125'000;
    avtp::Am824StreamOutputContext talker{tsn::StreamId{}, avtp::Am824SampleRate::rate_48_khz, 8, 0};
    int with_timestamp = 0;
    for (int64_t k = 0; k < 5; ++k) {
        avtp::Am824Pdu pdu{};
        pdu.init(tsn::StreamId{}, 8, avtp::Am824SampleRate::rate_48_khz);
        std::array<uint8_t, avtp::Am824Pdu::HEADER_LENGTH + (6 * 8 * 4)> frame{};
        auto const payload = std::span<uint8_t>{frame}.subspan(avtp::Am824Pdu::HEADER_LENGTH);
        avtp::Nanoseconds const at{NOW.count() + (k * PACKET_NS)};
        EXPECT_EQ(
            avtp::am824_serialize_mbla(talker, pdu, payload, 6, at + AHEAD, [](uint8_t, std::span<float>) {}), payload.size());
        with_timestamp += pdu.tv() ? 1 : 0;
        span_store(std::span<uint8_t>{frame}.first(avtp::Am824Pdu::HEADER_LENGTH), pdu);
        span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_1));
        ls.on_stream_rx_frame(frame, at);
    }

    EXPECT_EQ(seen.size(), static_cast<size_t>(with_timestamp));
    EXPECT_TRUE(seen.size() >= 3U);
    EXPECT_TRUE(seen[0].ts == static_cast<uint64_t>((NOW + AHEAD).count()));
    EXPECT_EQ(seen[0].index, 0U);
    for (size_t i = 1; i < seen.size(); ++i) {
        // Eight samples on from the last, 8 x 20833.3 ns later, and from the same source.
        EXPECT_EQ(seen[i].index - seen[i - 1].index, 8U);
        auto const apart = static_cast<int64_t>(seen[i].ts - seen[i - 1].ts);
        EXPECT_TRUE(std::llabs(apart - 166'667) <= 1);
        EXPECT_EQ(seen[i].source, seen[0].source);
        EXPECT_FALSE(seen[i].mr);
        EXPECT_TRUE(seen[i].rx > seen[i - 1].rx);
    }
    EXPECT_NE(seen[0].source, 0U);

    // Milan v1.3 4.4.2.3: AVTPDUs with tu set, and those of the free-wheel time after, hand recovery no
    // timestamp, and its hold is told for each.
    int holds = 0;
    EXPECT_TRUE(ls.set_timestamp_hold(0, [&holds] { ++holds; }));
    size_t const before_tu = seen.size();
    auto const receive = [&](int64_t const k, bool const tu) {
        avtp::Am824Pdu pdu{};
        pdu.init(tsn::StreamId{}, 8, avtp::Am824SampleRate::rate_48_khz);
        std::array<uint8_t, avtp::Am824Pdu::HEADER_LENGTH + (6 * 8 * 4)> frame{};
        auto const payload = std::span<uint8_t>{frame}.subspan(avtp::Am824Pdu::HEADER_LENGTH);
        avtp::Nanoseconds const at{NOW.count() + (k * PACKET_NS)};
        (void)avtp::am824_serialize_mbla(talker, pdu, payload, 6, at + AHEAD, [](uint8_t, std::span<float>) {});
        pdu.stream_header.set_tu(tu);
        span_store(std::span<uint8_t>{frame}.first(avtp::Am824Pdu::HEADER_LENGTH), pdu);
        span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_1));
        ls.on_stream_rx_frame(frame, at);
    };
    for (int64_t k = 5; k < 13; ++k) {
        receive(k, true);
    }
    EXPECT_EQ(seen.size(), before_tu);
    EXPECT_EQ(holds, 8);
    receive(13, false);  // tu reset, inside the free-wheel time
    EXPECT_EQ(seen.size(), before_tu);
    EXPECT_EQ(holds, 9);
    int64_t const past = 12 + (ListenerStreams::FREEWHEEL_AFTER_TU.count() / PACKET_NS);
    for (int64_t k = past; k < (past + 8); ++k) {  // at and past its end: timestamps flow again
        receive(k, false);
    }
    EXPECT_TRUE(seen.size() > before_tu);
    EXPECT_EQ(holds, 9);
}

namespace {

/// A listener over the tone donor's components, and the calls its media timestamp consumers made.
struct MediaTimestampListener
{
    std::unique_ptr<AvbEntityToneGenerator> donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    int calls = 0;
};

/// STREAM_INPUT 0 as AM824 at 48 kHz, eight channels.
auto am824_input_spec() -> StreamSpec
{
    StreamSpec spec{};
    spec.index = 0;
    spec.format_word = AM824_48K_8CH;
    spec.format = decode_stream_format(AM824_48K_8CH);
    return spec;
}

/// A media timestamp consumer that counts its calls in @p calls.
auto counting_consumer(int& calls) -> StreamMediaTimestampFn
{
    return [&calls](uint64_t, uint32_t, int64_t, bool, uint32_t) { ++calls; };
}

/// Whether STREAM_INPUT 0 of @p ls holds a media timestamp consumer, which it then calls once.
auto calls_its_consumer(ListenerStreams& ls) -> bool
{
    auto* const slot = ls.slot_for(0);
    if ((slot == nullptr) || (!slot->on_media_timestamp)) {
        return false;
    }
    slot->on_media_timestamp(0, 0, 0, false, 1);
    return true;
}

}  // namespace

// A consumer set before its input exists is kept, as set_crf()'s is, and open_stream() binds it to
// the AM824 input: a host can claim the input before the kit's start() binds its recovery there.
TEST(listener_media_timestamps, a_consumer_set_before_the_am824_input_opens_is_bound_to_it)
{
    MediaTimestampListener t;
    EXPECT_TRUE(t.ls.set_media_timestamps(0, counting_consumer(t.calls)));
    EXPECT_TRUE(t.ls.open_stream(am824_input_spec()).has_value());
    EXPECT_TRUE(calls_its_consumer(t.ls));
    EXPECT_EQ(t.calls, 1);
}

// Kept for an index that opens as another kind, it binds nowhere (the model is the selection);
// an open input of another kind refuses one outright.
TEST(listener_media_timestamps, a_consumer_kept_for_an_input_that_opens_as_aaf_binds_nowhere)
{
    MediaTimestampListener t;
    EXPECT_TRUE(t.ls.set_media_timestamps(0, counting_consumer(t.calls)));
    EXPECT_TRUE(t.ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_FALSE(calls_its_consumer(t.ls));
    EXPECT_FALSE(t.ls.set_media_timestamps(0, counting_consumer(t.calls)));
}

// close_rx() keeps the consumer, as it keeps set_crf()'s, and the next open_stream() binds it again.
TEST(listener_media_timestamps, a_consumer_is_kept_across_close_rx_for_the_next_open)
{
    MediaTimestampListener t;
    EXPECT_TRUE(t.ls.open_stream(am824_input_spec()).has_value());
    EXPECT_TRUE(t.ls.set_media_timestamps(0, counting_consumer(t.calls)));
    t.ls.close_rx();
    EXPECT_TRUE(t.ls.open_stream(am824_input_spec()).has_value());
    EXPECT_TRUE(calls_its_consumer(t.ls));
}

namespace {

/// STREAM_INPUT 0 as Milan's CRF at 48 kHz, in no pair.
auto crf_input_spec() -> StreamSpec
{
    StreamSpec spec{};
    spec.index = 0;
    spec.format_word = CRF_MILAN_48K;
    spec.format = decode_stream_format(CRF_MILAN_48K);
    return spec;
}

/// A typed consumer that counts its calls in @p calls.
auto counting_clock_consumer(int& calls) -> StreamClockFn
{
    return [&calls](StreamClockTimestamp const&) { ++calls; };
}

/// Which consumer STREAM_INPUT @p index of @p ls holds: 'c' set_crf()'s, 'm' set_media_timestamps()'s, 't' the typed one.
auto consumers_of(ListenerStreams const& ls, uint16_t const index) -> std::string
{
    auto const* const slot = ls.slot_for(index);
    if (slot == nullptr) {
        return "no input";
    }
    return std::string{slot->on_crf ? "c" : ""} + (slot->on_media_timestamp ? "m" : "") + (slot->on_clock ? "t" : "");
}

}  // namespace

// One typed consumer serves either kind of input: kept for an index before its input exists, it is bound to the
// CRF or AM824 input that opens there, and kept across close_rx().
TEST(listener_clock_timestamps, a_consumer_is_kept_for_a_crf_or_am824_input_and_across_close_rx)
{
    for (StreamSpec const& spec : {am824_input_spec(), crf_input_spec()}) {
        MediaTimestampListener t;
        EXPECT_TRUE(t.ls.set_clock_timestamps(0, counting_clock_consumer(t.calls)).has_value());
        EXPECT_TRUE(t.ls.open_stream(spec).has_value());
        EXPECT_TRUE(consumers_of(t.ls, 0) == "t");
        t.ls.close_rx();
        EXPECT_TRUE(t.ls.open_stream(spec).has_value());
        EXPECT_TRUE(consumers_of(t.ls, 0) == "t");
    }
}

TEST(listener_clock_timestamps, an_input_of_another_kind_refuses_one_and_leaves_a_kept_one_kept)
{
    MediaTimestampListener t;
    EXPECT_TRUE(t.ls.set_clock_timestamps(0, counting_clock_consumer(t.calls)).has_value());
    EXPECT_TRUE(t.ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(consumers_of(t.ls, 0).empty());
    auto const refused = t.ls.set_clock_timestamps(0, counting_clock_consumer(t.calls));
    EXPECT_TRUE((!refused.has_value()) && (refused.error() == std::errc::not_supported));
    t.ls.close_rx();
    EXPECT_TRUE(t.ls.open_stream(am824_input_spec()).has_value());
    EXPECT_TRUE(consumers_of(t.ls, 0) == "t");
}

// Room is kept for one consumer an input, and setting it again needs no more.
TEST(listener_clock_timestamps, no_room_to_keep_another_is_an_error)
{
    MediaTimestampListener t;
    for (uint16_t index = 0; index < MAX_ENTITY_STREAMS; ++index) {
        EXPECT_TRUE(t.ls.set_clock_timestamps(index, counting_clock_consumer(t.calls)).has_value());
    }
    auto const refused = t.ls.set_clock_timestamps(MAX_ENTITY_STREAMS, counting_clock_consumer(t.calls));
    EXPECT_TRUE((!refused.has_value()) && (refused.error() == std::errc::no_buffer_space));
    EXPECT_TRUE(t.ls.set_clock_timestamps(0, counting_clock_consumer(t.calls)).has_value());
}

// An input has one consumer, the last set in any form, whether it is open or not yet.
TEST(listener_clock_timestamps, the_last_consumer_set_is_the_input_s_only_one)
{
    auto const crf = [](ListenerStreams& ls) { ls.set_crf(0, StreamCrfFn{[](uint64_t, uint16_t, int64_t, bool, uint32_t) {}}); };
    auto const media = [](ListenerStreams& ls) {
        EXPECT_TRUE(ls.set_media_timestamps(0, [](uint64_t, uint32_t, int64_t, bool, uint32_t) {}));
    };
    auto const typed = [](ListenerStreams& ls) {
        EXPECT_TRUE(ls.set_clock_timestamps(0, [](StreamClockTimestamp const&) {}).has_value());
    };
    for (bool const open_first : {false, true}) {
        for (bool const is_crf : {false, true}) {
            auto const spec = is_crf ? crf_input_spec() : am824_input_spec();
            auto const old_form = [&](ListenerStreams& ls) { is_crf ? crf(ls) : media(ls); };
            for (bool const typed_last : {false, true}) {
                MediaTimestampListener t;
                EXPECT_TRUE((!open_first) || t.ls.open_stream(spec).has_value());
                typed_last ? old_form(t.ls) : typed(t.ls);
                typed_last ? typed(t.ls) : old_form(t.ls);
                EXPECT_TRUE(open_first || t.ls.open_stream(spec).has_value());
                EXPECT_TRUE(consumers_of(t.ls, 0) == (typed_last ? "t" : (is_crf ? "c" : "m")));
            }
        }
    }
}

// The typed consumer is told what the two older ones are: the event, the receive time, the index, mr and a source.
TEST(listener_clock_timestamps, a_crf_timestamp_is_told_as_set_crf_tells_it)
{
    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    struct Told
    {
        uint64_t ts{0};
        int64_t rx{0};
        uint32_t index{99};
        bool mr{false};
        uint32_t source{0};
        auto operator==(Told const&) const -> bool = default;
    };
    std::array<std::vector<Told>, 2> seen{};
    for (bool const typed : {false, true}) {
        MediaTimestampListener t;
        auto& to = seen.at(typed ? 1 : 0);
        EXPECT_TRUE(t.ls.open_stream(crf_input_spec()).has_value());
        if (typed) {
            EXPECT_TRUE(t.ls.set_clock_timestamps(
                                0,
                                [&to](StreamClockTimestamp const& c) {
                                    to.push_back(
                                        {.ts = static_cast<uint64_t>(realtime::GptpClock0::to_ns(c.event)),
                                         .rx = realtime::GptpClock0::to_ns(c.received),
                                         .index = c.index,
                                         .mr = c.mr,
                                         .source = c.source});
                                })
                            .has_value());
        } else {
            t.ls.set_crf(0, StreamCrfFn{[&to](uint64_t ts, uint16_t index, int64_t rx, bool mr, uint32_t source) {
                             to.push_back({.ts = ts, .rx = rx, .index = index, .mr = mr, .source = source});
                         }});
        }
        t.ls.set_interface_time_offset(0, 5'000);
        t.ls.on_listener_connected(0, STREAM_2, GROUP, sm::TimePoint{});
        for (int64_t k = 0; k < 4; ++k) {
            auto const at = static_cast<uint64_t>(NOW.count() + 1'000'000 + (k * 2'000'000));
            t.ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at, k >= 2), NOW + avtp::Nanoseconds{k * 2'000'000});
        }
    }
    EXPECT_EQ(seen.at(0).size(), size_t{4});
    EXPECT_TRUE(seen.at(0) == seen.at(1));
    EXPECT_TRUE(seen.at(1).back().mr && (seen.at(1).back().source != 0) && (seen.at(1).back().index == 0));
    EXPECT_EQ(seen.at(1).front().rx, NOW.count() + 5'000);
}

// The same of an AM824 input: the time its samples' count is of, when it came, and that count, which moves on.
TEST(listener_clock_timestamps, an_am824_timestamp_is_told_as_set_media_timestamps_tells_it)
{
    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    constexpr avtp::Nanoseconds AHEAD{2'000'000};
    constexpr int64_t PACKET_NS = 125'000;
    std::vector<StreamClockTimestamp> typed{};
    std::vector<StreamClockTimestamp> old{};
    for (bool const is_typed : {false, true}) {
        MediaTimestampListener t;
        EXPECT_TRUE(t.ls.open_stream(am824_input_spec()).has_value());
        if (is_typed) {
            EXPECT_TRUE(t.ls.set_clock_timestamps(0, [&typed](StreamClockTimestamp const& c) { typed.push_back(c); }).has_value());
        } else {
            EXPECT_TRUE(t.ls.set_media_timestamps(0, [&old](uint64_t ts, uint32_t index, int64_t rx, bool mr, uint32_t source) {
                old.push_back(
                    {.event = realtime::GptpClock0::from_ns(static_cast<int64_t>(ts)),
                     .received = realtime::GptpClock0::from_ns(rx),
                     .index = index,
                     .mr = mr,
                     .source = source});
            }));
        }
        t.ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
        avtp::Am824StreamOutputContext talker{tsn::StreamId{}, avtp::Am824SampleRate::rate_48_khz, 8, 0};
        avtp::Am824Pdu pdu{};
        pdu.init(tsn::StreamId{}, 8, avtp::Am824SampleRate::rate_48_khz);
        for (int64_t k = 0; k < 16; ++k) {
            std::array<uint8_t, avtp::Am824Pdu::HEADER_LENGTH + (6 * 8 * 4)> frame{};
            auto const payload = std::span<uint8_t>{frame}.subspan(avtp::Am824Pdu::HEADER_LENGTH);
            avtp::Nanoseconds const at{NOW.count() + (k * PACKET_NS)};
            (void)avtp::am824_serialize_mbla(talker, pdu, payload, 6, at + AHEAD, [](uint8_t, std::span<float>) {});
            pdu.stream_header.set_mr(k >= 8);
            span_store(std::span<uint8_t>{frame}.first(avtp::Am824Pdu::HEADER_LENGTH), pdu);
            span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_1));
            t.ls.on_stream_rx_frame(frame, at);
        }
    }
    auto const same = [](StreamClockTimestamp const& a, StreamClockTimestamp const& b) {
        bool const times = (a.event == b.event) && (a.received == b.received);
        return times && (a.index == b.index) && (a.mr == b.mr) && (a.source == b.source);
    };
    EXPECT_TRUE((typed.size() > 8) && std::ranges::equal(typed, old, same));
    if (typed.size() > 8) {
        auto const lead = typed.back().event - typed.back().received;
        EXPECT_TRUE((lead > realtime::Nanoseconds{1'000'000}) && (lead < realtime::Nanoseconds{3'000'000}));
        EXPECT_TRUE((typed.back().index > typed.front().index) && typed.back().mr && (!typed.front().mr));
    }
}

// A redundant pair's typed consumer is told each AVTPDU once, from either network, on interface 0's timeline.
TEST(listener_clock_timestamps, a_crf_pair_s_consumer_is_told_on_interface_0_s_timeline)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    auto donor = make_two_interface_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(1, 0, 2)).has_value());
    EXPECT_TRUE(ls.open_stream(crf_pair_spec(2, 1, 1)).has_value());
    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_1, GROUP, sm::TimePoint{});
    constexpr int64_t OFFSET = 700'000'000'000;
    ls.set_interface_time_offset(1, OFFSET);
    std::vector<StreamClockTimestamp> pair{};
    std::vector<StreamClockTimestamp> own{};
    EXPECT_TRUE(ls.set_clock_timestamps(1, [&pair](StreamClockTimestamp const& c) { pair.push_back(c); }).has_value());
    EXPECT_TRUE(ls.set_clock_timestamps(2, [&own](StreamClockTimestamp const& c) { own.push_back(c); }).has_value());
    auto const at = [NOW](int64_t const k) { return static_cast<uint64_t>(NOW.count() + (k * 2'000'000)); };
    ls.on_stream_rx_frame(crf_frame_at(STREAM_2, at(0)), NOW);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(0) + OFFSET), NOW);
    ls.on_stream_rx_frame(crf_frame_at(STREAM_1, at(1) + OFFSET), NOW + avtp::Nanoseconds{2'000'000});  // the second network alone
    EXPECT_TRUE((pair.size() == 2) && (own.size() == 2));
    EXPECT_TRUE((!pair.empty()) && (realtime::GptpClock0::to_ns(pair.back().event) == static_cast<int64_t>(at(1))));
    EXPECT_TRUE((!pair.empty()) && (realtime::GptpClock0::to_ns(pair.back().received) == (NOW.count() + 2'000'000)));
    EXPECT_TRUE((!own.empty()) && (realtime::GptpClock0::to_ns(own.back().event) == (static_cast<int64_t>(at(1)) + OFFSET)));
    EXPECT_TRUE((!own.empty()) && (realtime::GptpClock0::to_ns(own.back().received) == (NOW.count() + 2'000'000 + OFFSET)));
}

// Milan v1.3 Table 5.6: the AM824 AVTPDU whose header the input refuses was the next of its stream all the same.
// Its sequence_num and mr are followed, so the AVTPDU after it is in sequence and a toggle of mr in it is counted.
TEST(listener_consume, a_refused_am824_avtpdu_keeps_its_place_in_the_sequence)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    StreamSpec spec{};
    spec.index = 0;
    spec.format_word = AM824_48K_8CH;
    spec.format = decode_stream_format(AM824_48K_8CH);
    EXPECT_TRUE(ls.open_stream(spec).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});

    constexpr avtp::Nanoseconds NOW{1'795'000'000'000'000'000};
    avtp::Am824StreamOutputContext talker{tsn::StreamId{}, avtp::Am824SampleRate::rate_48_khz, 8, 0};
    avtp::Am824Pdu pdu{};
    pdu.init(tsn::StreamId{}, 8, avtp::Am824SampleRate::rate_48_khz);
    std::array<uint8_t, avtp::Am824Pdu::HEADER_LENGTH + (6 * 8 * 4)> frame{};
    auto const payload = std::span<uint8_t>{frame}.subspan(avtp::Am824Pdu::HEADER_LENGTH);
    auto const ahead = NOW + avtp::Nanoseconds{2'000'000};
    EXPECT_EQ(avtp::am824_serialize_mbla(talker, pdu, payload, 6, ahead, [](uint8_t, std::span<float>) {}), payload.size());
    span_store(std::span<uint8_t>{frame}.first(avtp::Am824Pdu::HEADER_LENGTH), pdu);
    span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_1));
    /// The frame with @p seq and @p mr, its CIP header's FMT (octet 28, under QI_2) AM824's or not: an input
    /// refuses a header whose FMT is another's.
    auto receive = [&ls, &frame, NOW](uint8_t const seq, bool const taken, bool const mr) {
        auto copy = frame;
        copy[2] = seq;
        copy[1] = static_cast<uint8_t>((copy[1] & 0xF7U) | (mr ? 0x08U : 0U));
        copy[28] = taken ? copy[28] : uint8_t{0x81};
        ls.on_stream_rx_frame(copy, NOW);
    };
    auto const& c = ls.slot_for(0)->counters;
    receive(20, true, false);
    receive(21, false, false);  // refused, in sequence
    receive(22, true, false);
    EXPECT_EQ(c.unsupported_format.load(), 1U);
    EXPECT_EQ(c.frames_rx.load(), 3U);
    EXPECT_EQ(c.seq_num_mismatch.load(), 0U);
    EXPECT_EQ(c.media_reset.load(), 0U);
    receive(23, false, true);  // refused, and mr toggled in it
    receive(24, true, true);
    EXPECT_EQ(c.seq_num_mismatch.load(), 0U);
    EXPECT_EQ(c.media_reset.load(), 1U);
}

// A CRF slot never changes kind, nor an audio slot to CRF.
TEST(listener_kind, crf_kind_changes_are_refused)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    StreamSpec crf{};
    crf.index = 1;
    crf.format_word = CRF_MILAN_48K;
    crf.format = decode_stream_format(CRF_MILAN_48K);
    EXPECT_TRUE(ls.open_stream(crf).has_value());
    StreamSpec to_crf = crf;
    to_crf.index = 0;
    EXPECT_FALSE(ls.reformat_stream(to_crf).has_value());
    EXPECT_TRUE(ls.slot_for(0)->kind.load() == StreamKind::aaf && ls.slot_for(0)->aaf.has_value());
    StreamSpec to_aaf = make_aaf_spec(1);
    EXPECT_FALSE(ls.reformat_stream(to_aaf).has_value());
    EXPECT_TRUE(ls.slot_for(1)->kind.load() == StreamKind::crf && ls.slot_for(1)->crf.has_value());
}

namespace {

/// What a CRF talker sends: the clock a CrfInputUnderTest is fed.
struct CrfClock
{
    avtp::CrfType type{avtp::CrfType::audio_sample};
    uint32_t base_frequency{48000};
    avtp::CrfPull pull{avtp::CrfPull::multiply_1_0};
    uint16_t timestamp_interval{96};
    uint16_t timestamps_per_pdu{1};
};

/// A listener with one CRF input, STREAM_INPUT 1 in the Milan Clock Reference
/// Format (48 kHz, one timestamp every 96 samples), connected to STREAM_2,
/// and a CRF talker whose AVTPDUs it is handed.
struct CrfInputUnderTest
{
    static constexpr avtp::Nanoseconds START{1'795'000'000'000'000'000};
    static constexpr avtp::Nanoseconds PDU_PERIOD{2'000'000};

    std::unique_ptr<AvbEntityToneGenerator> donor{make_donor()};
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls;
    avtp::CrfStreamOutputContext talker;
    avtp::Nanoseconds now{START};
    int fed{0};                    ///< timestamps the CRF consumer was handed
    bool tu{false};                ///< the tu bit of the AVTPDUs from here on
    bool mr{false};                ///< their mr bit
    bool sv{true};                 ///< their sv bit
    size_t cut{0};                 ///< octets cut off the end of each frame
    ieee::Eui64 stream{STREAM_2};  ///< the stream_id the AVTPDUs carry
    uint64_t stamp_shift_ns{0};    ///< subtracted from every stamp, modulo 2^64: a talker on another time

    /// The listener has no entity sampling rate: each input is checked at its own (@p entity_sample_rate unused).
    explicit CrfInputUnderTest(CrfClock const clock = {}, uint32_t const /*entity_sample_rate*/ = 48'000)
        : ls{1'000'000, donor->components(), gptp, nullptr}
        , talker{tsn::StreamId{}, clock.type, clock.base_frequency, clock.pull, clock.timestamp_interval, clock.timestamps_per_pdu}
    {
        StreamSpec spec{};
        spec.index = 1;
        spec.format_word = CRF_MILAN_48K;
        spec.format = decode_stream_format(CRF_MILAN_48K);
        EXPECT_TRUE(ls.open_stream(spec).has_value());
        ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
        ls.set_crf(1, [this](uint64_t, uint16_t, int64_t, bool) { ++fed; });
    }
    CrfInputUnderTest(CrfInputUnderTest const&) = delete;
    auto operator=(CrfInputUnderTest const&) -> CrfInputUnderTest& = delete;

    /// The talker's next AVTPDU as the frame the listener receives.
    [[nodiscard]] auto next_frame() -> std::vector<uint8_t>
    {
        std::vector<uint8_t> frame(avtp::CrfPdu::HEADER_LENGTH + (talker.timestamps_per_packet * avtp::CrfPdu::TIMESTAMP_SIZE));
        avtp::CrfPdu pdu{};
        auto const data = std::span<uint8_t>{frame}.subspan(avtp::CrfPdu::HEADER_LENGTH);
        EXPECT_EQ(talker.build_packet(pdu, data, START + PDU_PERIOD), data.size());  // 2 ms ahead of its arrival
        ieee::octlet_t first{};
        span_load(first, data.first(avtp::CrfPdu::TIMESTAMP_SIZE));
        span_store(data.first(avtp::CrfPdu::TIMESTAMP_SIZE), ieee::octlet_t{first.get() - stamp_shift_ns});
        pdu.set_tu(tu);
        pdu.set_mr(mr);
        pdu.set_sv(sv);
        span_store(std::span<uint8_t>{frame}.first(avtp::CrfPdu::HEADER_LENGTH), pdu);
        span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(stream));
        frame.resize(frame.size() - cut);
        return frame;
    }

    /// @p count AVTPDUs arrive, each 2 ms after the one before.
    void receive(int const count = 1)
    {
        for (int i = 0; i < count; ++i) {
            ls.on_stream_rx_frame(next_frame(), now);
            now += PDU_PERIOD;
        }
    }

    [[nodiscard]] auto counters() -> StreamInputCounters const& { return ls.slot_for(1)->counters; }
    [[nodiscard]] auto bad() -> uint64_t { return ls.slot_for(1)->rx_bad.load(); }
};

}  // namespace

// Milan v1.3 5.3.8.10 asks the counters of Table 5.6 "for each Stream Input": a CRF input counts
// its AVTPDUs as an AAF input does.
TEST(listener_crf, a_crf_input_counts_its_avtpdus_and_locks_on_their_steady_step)
{
    CrfInputUnderTest crf;
    crf.receive(20);
    auto const& c = crf.counters();
    EXPECT_EQ(crf.fed, 20);
    EXPECT_EQ(c.frames_rx.load(), 20U);
    EXPECT_EQ(c.timestamp_valid.load(), 20U);  // a CRF AVTPDU always carries its timestamps
    EXPECT_EQ(c.timestamp_not_valid.load(), 0U);
    EXPECT_EQ(c.media_locked.load(), 1U);
    EXPECT_TRUE(c.is_locked.load());
    EXPECT_EQ(c.media_unlocked.load(), 0U);
    EXPECT_EQ(c.seq_num_mismatch.load(), 0U);
    EXPECT_EQ(c.media_reset.load(), 0U);
    EXPECT_EQ(c.timestamp_uncertain.load(), 0U);
    EXPECT_EQ(c.unsupported_format.load(), 0U);
    EXPECT_EQ(c.late_timestamp.load(), 0U);
    EXPECT_EQ(c.early_timestamp.load(), 0U);
    EXPECT_EQ(crf.bad(), 0U);
}

TEST(listener_crf, the_tu_and_mr_bits_and_the_sequence_number_of_a_crf_avtpdu_are_counted)
{
    CrfInputUnderTest crf;
    crf.receive(12);
    crf.tu = true;
    crf.receive(3);
    crf.tu = false;
    EXPECT_EQ(crf.counters().timestamp_uncertain.load(), 3U);

    // mr toggles once and stays: one MEDIA_RESET.
    crf.mr = true;
    crf.receive(4);
    EXPECT_EQ(crf.counters().media_reset.load(), 1U);

    // An AVTPDU that never arrives: the next one's sequence number is not the one expected.
    (void)crf.next_frame();
    crf.now += CrfInputUnderTest::PDU_PERIOD;
    crf.receive(2);
    EXPECT_EQ(crf.counters().seq_num_mismatch.load(), 1U);
    EXPECT_EQ(crf.counters().frames_rx.load(), 21U);
    EXPECT_EQ(crf.fed, 12);  // the three with tu and the six in the free-wheel time after them feed nothing
}

// Milan v1.3 4.4.2.3, IEEE 1722-2016 4.4.4.7: a timestamp whose AVTPDU has tu set is not one to recover a
// media clock from, and after tu is reset the listener goes on free-wheeling for a time. Those AVTPDUs are
// received and counted; their timestamps reach no consumer, and the recovery is told to hold each time.
TEST(listener_crf, uncertain_timestamps_and_the_free_wheel_time_after_them_feed_nothing)
{
    CrfInputUnderTest crf;
    int holds = 0;
    EXPECT_FALSE(crf.ls.set_timestamp_hold(7, [] {}));  // no such input
    EXPECT_TRUE(crf.ls.set_timestamp_hold(1, [&holds] { ++holds; }));
    crf.receive(10);
    EXPECT_EQ(crf.fed, 10);
    EXPECT_EQ(holds, 0);

    crf.tu = true;
    crf.receive(3);
    EXPECT_EQ(crf.fed, 10);
    EXPECT_EQ(holds, 3);

    // tu is reset. The free-wheel time runs from the last AVTPDU that had it: the AVTPDUs 2 ms apart
    // up to just short of it are still kept back, and the one at it is fed.
    crf.tu = false;
    int const within = static_cast<int>(ListenerStreams::FREEWHEEL_AFTER_TU / CrfInputUnderTest::PDU_PERIOD) - 1;
    crf.receive(within);
    EXPECT_EQ(crf.fed, 10);
    EXPECT_EQ(holds, 3 + within);
    crf.receive(4);
    EXPECT_EQ(crf.fed, 14);
    EXPECT_EQ(holds, 3 + within);

    // One more with tu starts the time again.
    crf.tu = true;
    crf.receive(1);
    crf.tu = false;
    crf.receive(2);
    EXPECT_EQ(crf.fed, 14);
    EXPECT_EQ(holds, 3 + within + 3);
    EXPECT_EQ(crf.counters().timestamp_uncertain.load(), 4U);
    EXPECT_EQ(crf.counters().frames_rx.load(), static_cast<uint32_t>(10 + 3 + within + 4 + 3));
}

// A consumer that keeps its media clock continuous across a grandmaster change itself follows a CRF input's
// uncertain timestamps: with the input followed, those with tu and those in the free-wheel time after feed it and
// no hold is told; they are still counted as uncertain. Unfollowed again, they are kept back as before.
// The interface's gPTP time steps back just after an AVTPDU with tu: the free-wheel time is no longer for it.
TEST(listener_crf, a_backward_step_does_not_lengthen_the_free_wheel_time)
{
    constexpr avtp::Nanoseconds STEP{37'000'000'000};
    CrfInputUnderTest crf;
    crf.receive(10);
    crf.tu = true;
    crf.receive(1);
    crf.tu = false;
    crf.now -= STEP;
    crf.stamp_shift_ns = static_cast<uint64_t>(STEP.count());
    int const within = static_cast<int>(ListenerStreams::FREEWHEEL_AFTER_TU / CrfInputUnderTest::PDU_PERIOD);
    crf.receive(within);
    EXPECT_EQ(crf.fed, 10);
    crf.receive(4);
    EXPECT_EQ(crf.fed, 14);
}

TEST(listener_crf, a_followed_crf_input_feeds_its_uncertain_timestamps)
{
    CrfInputUnderTest crf;
    int holds = 0;
    EXPECT_TRUE(crf.ls.set_timestamp_hold(1, [&holds] { ++holds; }));
    EXPECT_FALSE(crf.ls.crf_uncertainty_followed(1));
    EXPECT_FALSE(crf.ls.follow_crf_through_uncertainty(7, true));  // no such input
    EXPECT_TRUE(crf.ls.follow_crf_through_uncertainty(1, true));
    EXPECT_TRUE(crf.ls.crf_uncertainty_followed(1));
    crf.receive(10);
    crf.tu = true;
    crf.receive(3);
    crf.tu = false;
    crf.receive(4);  // within the free-wheel time
    EXPECT_EQ(crf.fed, 17);
    EXPECT_EQ(holds, 0);
    EXPECT_EQ(crf.counters().timestamp_uncertain.load(), 3U);
    EXPECT_TRUE(crf.ls.follow_crf_through_uncertainty(1, false));
    crf.tu = true;
    crf.receive(2);
    EXPECT_EQ(crf.fed, 17);
    EXPECT_EQ(holds, 2);
}

TEST(listener_crf, the_lock_step_of_a_crf_input_is_judged_at_the_streams_rate_and_not_the_entitys)
{
    // An entity at 192 kHz with Milan's 48 kHz CRF input: a PDU of 96 samples is 2 ms of the
    // stream's clock and would be 0.5 ms of the entity's, where 2 ms is no plausible step.
    CrfInputUnderTest crf{CrfClock{}, 192'000};
    crf.receive(20);
    EXPECT_EQ(crf.counters().media_locked.load(), 1U);
    EXPECT_TRUE(crf.counters().is_locked.load());
}

TEST(listener_crf, a_late_crf_avtpdu_is_counted_and_still_feeds_the_recovery)
{
    // IEEE 1722-2016 10.6: a timestamp already past is late; it is a clock sample all the same.
    CrfInputUnderTest crf;
    crf.receive(10);
    crf.now += std::chrono::milliseconds{5};  // the next one arrives 3 ms after its timestamp
    crf.receive(1);
    EXPECT_EQ(crf.counters().late_timestamp.load(), 1U);
    EXPECT_EQ(crf.fed, 11);
    EXPECT_EQ(crf.counters().unsupported_format.load(), 0U);
}

TEST(listener_crf, a_crf_avtpdu_that_is_not_of_the_inputs_format_is_unsupported_and_feeds_nothing)
{
    using avtp::CrfPull;
    using avtp::CrfType;
    // Milan v1.3 Table 7.1: each field of the format, wrong in turn.
    for (CrfClock const clock :
         {CrfClock{.base_frequency = 96000},
          CrfClock{.timestamp_interval = 160},
          CrfClock{.timestamps_per_pdu = 2},
          CrfClock{.pull = CrfPull::multiply_1_div_1001},
          CrfClock{.type = CrfType::video_frame}}) {
        CrfInputUnderTest crf{clock};
        crf.receive(12);
        EXPECT_EQ(crf.fed, 0);
        EXPECT_EQ(crf.counters().frames_rx.load(), 12U);
        EXPECT_EQ(crf.counters().unsupported_format.load(), 12U);
        EXPECT_EQ(crf.counters().timestamp_valid.load(), 0U);
        EXPECT_EQ(crf.counters().media_locked.load(), 0U);
        EXPECT_EQ(crf.bad(), 12U);
    }
}

// IEEE 1722-2016 Clause 10.4.3: each timestamp of a CRF AVTPDU reaches the consumer with the
// AVTPDU's mr bit, so the consumer sees a media clock restart as the bit toggles.
TEST(listener_crf, each_crf_timestamp_reaches_the_consumer_with_its_avtpdus_mr_bit)
{
    CrfInputUnderTest crf;
    std::vector<bool> seen;
    crf.ls.set_crf(1, [&seen](uint64_t, uint16_t, int64_t, bool const mr) { seen.push_back(mr); });
    crf.receive(2);
    crf.mr = true;
    crf.receive(2);
    crf.mr = false;
    crf.receive(1);
    EXPECT_TRUE(seen == (std::vector<bool>{false, false, true, true, false}));
    EXPECT_EQ(crf.counters().media_reset.load(), 2U);
}

// The source generation is the same from the first AVTPDU on and new when the input is given a
// stream: another talker stream, or its own again after losing it. A toggle of mr leaves it, and
// so does a CONNECT repeated for the stream the input is on: the same talker, the same media clock.
TEST(listener_crf, the_crf_source_is_new_when_the_input_is_given_a_stream_and_not_with_a_repeated_connect_or_an_mr_toggle)
{
    CrfInputUnderTest crf;
    std::vector<uint32_t> sources;
    crf.ls.set_crf(1, [&sources](uint64_t, uint16_t, int64_t, bool, uint32_t const source) { sources.push_back(source); });
    crf.receive(2);
    crf.mr = true;
    crf.receive(1);

    crf.ls.on_listener_disconnected(1, sm::TimePoint{}, StreamInputLoss::released);
    crf.ls.on_listener_connected(1, STREAM_1, GROUP, sm::TimePoint{});
    crf.receive(1);  // still STREAM_2's: not this input's any more
    crf.stream = STREAM_1;
    crf.receive(2);
    crf.ls.on_listener_connected(1, STREAM_1, GROUP, sm::TimePoint{});  // the CONNECT again: nothing moved
    crf.receive(1);
    crf.ls.on_listener_disconnected(1, sm::TimePoint{}, StreamInputLoss::released);
    crf.ls.on_listener_connected(1, STREAM_1, GROUP, sm::TimePoint{});  // lost and given again
    crf.receive(1);
    EXPECT_TRUE(sources == (std::vector<uint32_t>{1, 1, 1, 2, 2, 2, 3}));
}

// IEEE 1722-2025 4.7.4.4: the streams that take their timestamps from a CRF stream toggle mr "if a
// disruption of the CRF stream occurs or if the mr bit in the CRF stream has been toggled". The
// input counts both for whoever times streams by it: a toggle of mr, the input losing its stream
// or being given one, an interruption. A CONNECT repeated for its stream is none of them.
TEST(listener_crf, a_crf_input_counts_the_restarts_and_disruptions_of_the_media_clock_it_carries)
{
    CrfInputUnderTest crf;
    auto const events = [&crf] { return crf.ls.crf_media_clock_events(1).value_or(0xFFFF'FFFFU); };
    uint32_t const connected = events();
    crf.receive(10);
    EXPECT_EQ(events(), connected);  // a steady stream: nothing
    crf.mr = true;
    crf.receive(2);
    EXPECT_EQ(events(), connected + 1);  // mr toggled once and stays
    crf.ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    EXPECT_EQ(events(), connected + 1);  // the CONNECT again: the same stream
    crf.ls.on_listener_disconnected(1, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_EQ(events(), connected + 2);  // lost
    crf.ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    EXPECT_EQ(events(), connected + 3);  // given again
    crf.receive(20);                     // locked again
    EXPECT_TRUE(crf.counters().is_locked.load());
    crf.ls.on_listener_disconnected(1, sm::TimePoint{}, StreamInputLoss::talker_lost);
    EXPECT_EQ(events(), connected + 5);  // interrupted, and lost

    EXPECT_FALSE(crf.ls.crf_media_clock_events(7).has_value());  // no such input
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams audio{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(audio.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_FALSE(audio.crf_media_clock_events(0).has_value());  // an audio input carries no media clock reference
}

// IEEE 1722.1-2021 Clause 7.4.42.2.4: with a lead window, a CRF input locks only on AVTPDUs stamped near their
// receipt, checked at each. Stamps far behind (seconds sign-extended, 2^32 s) or far ahead never lock it; a locked input
// whose stamps leave the window loses its lock without an interruption, so the clock it carries does not restart.
TEST(listener_crf, a_crf_input_locks_only_on_stamps_within_its_lead_window)
{
    constexpr uint64_t SECONDS_2_32_NS = (uint64_t{1} << 32U) * 1'000'000'000U;
    CrfInputUnderTest crf;
    crf.ls.set_crf_lead_window(CrfLeadWindow{.behind_ns = 100'000'000, .ahead_ns = 100'000'000});
    auto const events = [&crf] { return crf.ls.crf_media_clock_events(1).value_or(0xFFFF'FFFFU); };
    auto const& c = crf.counters();
    crf.stamp_shift_ns = SECONDS_2_32_NS;
    for (int i = 0; i < 30; ++i) {
        crf.receive();
        EXPECT_EQ(c.media_locked.load(), 0U);
    }
    crf.stamp_shift_ns = uint64_t{0} - 37'000'000'000U;  // 37 s ahead
    crf.receive(30);
    EXPECT_EQ(c.media_locked.load(), 0U);
    crf.stamp_shift_ns = 0;
    crf.receive(20);
    EXPECT_EQ(c.media_locked.load(), 1U);
    uint32_t const locked = events();
    crf.stamp_shift_ns = SECONDS_2_32_NS;  // their low 32 bits as steady as before
    crf.receive();
    EXPECT_EQ(c.media_unlocked.load(), 1U);
    EXPECT_EQ(c.stream_interrupted.load(), 0U);
    EXPECT_EQ(events(), locked);  // no restart of the media clock: no mr toggle downstream
    crf.receive(20);
    EXPECT_EQ(c.media_locked.load(), 1U);
    EXPECT_EQ(crf.fed, 101);  // every stamp still reaches the consumer

    // Read from their low 32 bits, widened to receipt, the same stamps lie 2 ms ahead: they lock it.
    crf.ls.set_crf_lead_window(CrfLeadWindow{.behind_ns = 100'000'000, .ahead_ns = 100'000'000, .timestamps_32_bit = true});
    crf.receive(7);
    EXPECT_EQ(c.media_locked.load(), 1U);  // LOCK_RUN_THRESHOLD steady steps again
    crf.receive();
    EXPECT_EQ(c.media_locked.load(), 2U);
}

// A 32-bit window hands the consumer each stamp widened to its receipt, as the lock reads it, so no recovery follows
// stamps 2^32 s off while the input reads locked, and says whether the widening changed the newest stamp's high bits.
TEST(listener_crf, a_32_bit_window_hands_the_consumer_widened_stamps_and_says_when_they_differed)
{
    constexpr uint64_t SECONDS_2_32_NS = (uint64_t{1} << 32U) * 1'000'000'000U;
    CrfInputUnderTest crf;
    std::vector<uint64_t> handed;
    crf.ls.set_crf(1, [&handed](uint64_t const ts, uint16_t, int64_t, bool) { handed.push_back(ts); });
    EXPECT_TRUE(crf.ls.crf_high_bits_differ(1) == std::optional<bool>{false});
    EXPECT_FALSE(crf.ls.crf_high_bits_differ(9).has_value());  // no such input
    crf.ls.set_crf_lead_window(CrfLeadWindow{.behind_ns = 100'000'000, .ahead_ns = 100'000'000, .timestamps_32_bit = true});
    crf.stamp_shift_ns = SECONDS_2_32_NS;
    crf.receive();
    EXPECT_TRUE(crf.ls.crf_high_bits_differ(1) == std::optional<bool>{true});
    crf.stamp_shift_ns = 0;
    crf.receive();
    EXPECT_TRUE(crf.ls.crf_high_bits_differ(1) == std::optional<bool>{false});
    auto const first = static_cast<uint64_t>((CrfInputUnderTest::START + CrfInputUnderTest::PDU_PERIOD).count());
    EXPECT_EQ(handed.size(), size_t{2});
    EXPECT_TRUE(handed.size() == 2 && handed[0] == first && handed[1] == first + 2'000'000);

    crf.ls.set_crf_lead_window(std::nullopt);  // no window: as they came, and nothing widened
    crf.stamp_shift_ns = SECONDS_2_32_NS;
    crf.receive();
    EXPECT_TRUE(handed.size() == 3 && handed[2] == first + 4'000'000 - SECONDS_2_32_NS);
    EXPECT_TRUE(crf.ls.crf_high_bits_differ(1) == std::optional<bool>{false});
}

// The window is set on one thread while the RX thread reads it at each AVTPDU: a consistent window each time, and no
// data race (the ThreadSanitizer build runs this).
TEST(listener_crf, the_lead_window_may_be_set_while_avtpdus_arrive)
{
    CrfInputUnderTest crf;
    std::atomic<bool> done{false};
    std::thread setter{[&crf, &done] {
        for (uint64_t k = 0; !done.load(); ++k) {
            crf.ls.set_crf_lead_window(
                CrfLeadWindow{.behind_ns = 100'000'000 + k, .ahead_ns = 100'000'000, .timestamps_32_bit = (k & 1U) != 0});
        }
    }};
    crf.receive(200);
    done.store(true);
    setter.join();
    EXPECT_EQ(crf.counters().media_locked.load(), 1U);
    EXPECT_EQ(crf.counters().media_unlocked.load(), 0U);
}

// A gPTP time not known (0) reads no stamp: the input neither locks on it nor loses a lock.
TEST(listener_crf, a_crf_input_with_no_gptp_time_neither_locks_nor_unlocks_under_a_window)
{
    CrfInputUnderTest crf;
    crf.ls.set_crf_lead_window(CrfLeadWindow{.behind_ns = 100'000'000, .ahead_ns = 100'000'000});
    auto const unknown_time = [&crf](int const count) {
        for (int i = 0; i < count; ++i) {
            crf.ls.on_stream_rx_frame(crf.next_frame(), avtp::Nanoseconds{0});
            crf.now += CrfInputUnderTest::PDU_PERIOD;
        }
    };
    unknown_time(20);
    EXPECT_EQ(crf.counters().media_locked.load(), 0U);
    crf.receive(20);
    EXPECT_EQ(crf.counters().media_locked.load(), 1U);
    unknown_time(20);
    EXPECT_TRUE(crf.counters().is_locked.load());
    EXPECT_EQ(crf.counters().media_unlocked.load(), 0U);
}

// The owner's verdict on the clock (a clock domain that selects the input and has locked from it, or lost it):
// pending keeps a lock held and gains none, refused loses it without an interruption, accepted again requalifies.
TEST(listener_crf, the_owners_verdict_on_a_crf_inputs_clock_moves_its_media_lock)
{
    CrfInputUnderTest crf;
    auto const events = [&crf] { return crf.ls.crf_media_clock_events(1).value_or(0xFFFF'FFFFU); };
    auto const& c = crf.counters();
    crf.receive(20);
    uint32_t const locked = events();
    EXPECT_TRUE(crf.ls.notify_media_lock_verdict(1, MediaLockVerdict::pending));
    crf.receive(20);
    EXPECT_TRUE(c.media_locked.load() == 1U && c.media_unlocked.load() == 0U);
    EXPECT_TRUE(crf.ls.notify_media_lock_verdict(1, MediaLockVerdict::refused));
    EXPECT_EQ(c.media_unlocked.load(), 1U);
    EXPECT_EQ(c.stream_interrupted.load(), 0U);
    EXPECT_EQ(events(), locked);
    crf.receive(20);
    EXPECT_EQ(c.media_locked.load(), 1U);
    EXPECT_TRUE(crf.ls.notify_media_lock_verdict(1, MediaLockVerdict::accepted));
    crf.receive(7);
    EXPECT_EQ(c.media_locked.load(), 1U);
    crf.receive();
    EXPECT_EQ(c.media_locked.load(), 2U);
    EXPECT_FALSE(crf.ls.notify_media_lock_verdict(9, MediaLockVerdict::refused));  // no such input
}

// Milan v1.3 Section 5.3.8.7: a stopped input is not synchronized, and losing its lock is no interruption.
TEST(listener_crf, a_refused_stopped_crf_input_unlocks_without_an_interruption)
{
    CrfInputUnderTest crf;
    crf.receive(20);
    crf.ls.set_stream_stopped(1, true);
    EXPECT_TRUE(crf.ls.notify_media_lock_verdict(1, MediaLockVerdict::refused));
    EXPECT_EQ(crf.counters().media_unlocked.load(), 1U);
    EXPECT_EQ(crf.counters().stream_interrupted.load(), 0U);
    crf.receive(5);  // discarded
    EXPECT_EQ(crf.counters().media_unlocked.load(), 1U);
}

// An AVTPDU of the old stream matched before the new connection was published, and delivered after
// the connection was counted, opens a new source; the new stream's AVTPDUs then open another.
TEST(listener_crf, an_avtpdu_of_another_stream_id_than_the_last_is_a_new_source)
{
    CrfInputUnderTest crf;
    std::vector<uint32_t> sources;
    crf.ls.set_crf(1, [&sources](uint64_t, uint16_t, int64_t, bool, uint32_t const source) { sources.push_back(source); });
    auto& slot = *crf.ls.slot_for(1);
    std::array<uint8_t, avtp::CrfPdu::TIMESTAMP_SIZE> const data{};
    for (uint16_t const unique_id : {uint16_t{2}, uint16_t{2}, uint16_t{7}}) {
        avtp::CrfPdu pdu{};
        pdu.init_audio_sample(
            tsn::StreamId{ieee::Eui48{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00}, unique_id}, 48000, avtp::CrfPull::multiply_1_0, 96, 1);
        crf.ls.deliver_crf_timestamps(slot, pdu, data, crf.now.count());
    }
    EXPECT_TRUE(sources == (std::vector<uint32_t>{1, 1, 2}));
}

// A consumer kept across close_rx() and open_stream() is handed a source it has not seen, so it
// can tell the reopened input's talker from the one before.
TEST(listener_crf, a_reopened_input_hands_its_kept_consumer_a_new_source)
{
    CrfInputUnderTest crf;
    std::vector<uint32_t> sources;
    crf.ls.set_crf(1, [&sources](uint64_t, uint16_t, int64_t, bool, uint32_t const source) { sources.push_back(source); });
    crf.receive(2);
    crf.ls.close_rx();
    StreamSpec spec{};
    spec.index = 1;
    spec.format_word = CRF_MILAN_48K;
    spec.format = decode_stream_format(CRF_MILAN_48K);
    EXPECT_TRUE(crf.ls.open_stream(spec).has_value());
    crf.ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    crf.receive(1);
    EXPECT_TRUE(sources == (std::vector<uint32_t>{1, 1, 2}));
}

// The kit's recovery kept across close_rx() and open_stream() starts its estimate again with the
// reopened input's first timestamp, not on top of the run before.
TEST(listener_crf, a_recovery_kept_across_a_reopen_of_its_input_restarts)
{
    CrfInputUnderTest crf;
    CrfClockRecovery rec{};
    crf.ls.set_crf(1, rec.make_consumer());
    crf.receive(20);
    EXPECT_TRUE(rec.estimate().samples == 20U);
    crf.ls.close_rx();
    StreamSpec spec{};
    spec.index = 1;
    spec.format_word = CRF_MILAN_48K;
    spec.format = decode_stream_format(CRF_MILAN_48K);
    EXPECT_TRUE(crf.ls.open_stream(spec).has_value());
    crf.ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    crf.receive(1);
    auto const est = rec.estimate();
    EXPECT_TRUE(est.samples == 1U);
    EXPECT_FALSE(est.locked);
}

TEST(listener_crf, a_crf_frame_cut_short_of_its_timestamp_or_of_its_header_is_unsupported_too)
{
    for (size_t const cut : {size_t{1}, avtp::CrfPdu::TIMESTAMP_SIZE, avtp::CrfPdu::TIMESTAMP_SIZE + 3}) {
        CrfInputUnderTest crf;
        crf.cut = cut;
        crf.receive(3);
        EXPECT_EQ(crf.fed, 0);
        EXPECT_EQ(crf.counters().frames_rx.load(), 3U);
        EXPECT_EQ(crf.counters().unsupported_format.load(), 3U);
        EXPECT_EQ(crf.bad(), 3U);
    }
}

// Milan v1.3 Table 5.6 counts SEQ_NUM_MISMATCH and MEDIA_RESET over the Stream Data AVTPDUs received. A CRF
// AVTPDU the input refuses was still the next of its stream: the one after it is in sequence.
TEST(listener_crf, a_refused_crf_avtpdu_keeps_its_place_in_the_sequence)
{
    CrfInputUnderTest crf;
    crf.receive(4);
    auto const events = crf.ls.crf_media_clock_events(1);
    crf.cut = 1;  // one AVTPDU cut short: refused
    crf.receive(1);
    crf.cut = 0;
    crf.receive(4);
    EXPECT_EQ(crf.counters().unsupported_format.load(), 1U);
    EXPECT_EQ(crf.counters().frames_rx.load(), 9U);
    EXPECT_EQ(crf.counters().seq_num_mismatch.load(), 0U);
    EXPECT_EQ(crf.counters().media_reset.load(), 0U);
    EXPECT_TRUE(crf.ls.crf_media_clock_events(1) == events);  // and the domain's outputs are not restarted for it
}

// Milan v1.3 Table 5.6 counts UNSUPPORTED_FORMAT for "a Stream Data AVTPDU ... received with a format that did not
// match the current format of the Stream Input". One AVTPDU of a CRF input's stream in the AAF subtype is that:
// received, refused, and its sequence_num followed, so the CRF AVTPDU after it is in sequence.
TEST(listener_crf, an_avtpdu_of_a_crf_inputs_stream_in_the_aaf_subtype_is_unsupported_and_keeps_its_place_in_the_sequence)
{
    CrfInputUnderTest crf;
    crf.receive(4);
    auto const events = crf.ls.crf_media_clock_events(1);
    auto frame = crf.next_frame();  // the fifth AVTPDU, with its sequence number, as another subtype
    frame[0] = avtp::AvtpSubtype::aaf;
    crf.ls.on_stream_rx_frame(frame, crf.now);
    crf.now += CrfInputUnderTest::PDU_PERIOD;
    crf.receive(4);
    EXPECT_EQ(crf.fed, 8);
    EXPECT_EQ(crf.counters().frames_rx.load(), 9U);
    EXPECT_EQ(crf.counters().unsupported_format.load(), 1U);
    EXPECT_EQ(crf.counters().seq_num_mismatch.load(), 0U);
    EXPECT_EQ(crf.counters().media_reset.load(), 0U);
    EXPECT_EQ(crf.bad(), 1U);
    EXPECT_TRUE(crf.ls.crf_media_clock_events(1) == events);
}

// IEEE 1722-2025 10.4.2: "CRF AVTPDUs with sv set to zero (0) are ignored by a Listener." Such a frame has no
// stream_id, whatever octets stand where one would be: it is not counted, its sequence_num is not followed, and a
// toggle of mr in it is no restart of the media clock.
TEST(listener_crf, a_crf_frame_with_sv_clear_is_ignored_and_not_refused)
{
    CrfInputUnderTest crf;
    crf.receive(4);
    auto const events = crf.ls.crf_media_clock_events(1);
    crf.sv = false;
    crf.mr = true;
    crf.receive(3);  // three sequence numbers the input never sees, mr toggled in them
    EXPECT_EQ(crf.fed, 4);
    EXPECT_EQ(crf.counters().frames_rx.load(), 4U);
    EXPECT_EQ(crf.counters().unsupported_format.load(), 0U);
    EXPECT_EQ(crf.counters().media_reset.load(), 0U);
    EXPECT_EQ(crf.bad(), 0U);
    EXPECT_TRUE(crf.ls.crf_media_clock_events(1) == events);
    // The talker's next good one comes three sequence numbers on: that is what the input sees of them.
    crf.sv = true;
    crf.mr = false;
    crf.receive(1);
    EXPECT_EQ(crf.counters().frames_rx.load(), 5U);
    EXPECT_EQ(crf.counters().seq_num_mismatch.load(), 1U);
}

// IEEE 1722-2025 4.7.4.4: mr toggled in the CRF stream is a restart of the media clock, in an AVTPDU the input
// could not take as in any other: it is counted where it happened, and once.
TEST(listener_crf, a_toggle_of_mr_in_a_refused_crf_avtpdu_is_a_media_reset)
{
    CrfInputUnderTest crf;
    crf.receive(4);
    crf.mr = true;
    crf.cut = 1;
    crf.receive(1);
    EXPECT_EQ(crf.counters().media_reset.load(), 1U);
    crf.cut = 0;
    crf.receive(4);  // mr held at 1: nothing more
    EXPECT_EQ(crf.counters().media_reset.load(), 1U);
    EXPECT_EQ(crf.counters().seq_num_mismatch.load(), 0U);
    EXPECT_EQ(crf.counters().unsupported_format.load(), 1U);
}

namespace {

/// The Milan Base format at 96 kHz (AAF, 32 bit integer, 12 samples per
/// AVTPDU) with @p channels channels: AAF_96K_INT32_8CH with another count.
constexpr auto aaf_96k_of(uint64_t const channels) noexcept -> uint64_t
{
    return (AAF_96K_INT32_8CH & ~avtp::AAF_STREAM_FORMAT_CHANNELS_MASK) | (channels << 22);
}

constexpr avtp::Nanoseconds FORMAT_NOW{1'795'000'000'000'000'000};

/// One AAF AVTPDU of the format @p word for STREAM_1 with @p samples samples
/// of each channel, channel ch holding (ch + 1) / 16 throughout.
auto aaf_frame_of_word(uint64_t const word, uint16_t const samples = 12) -> std::vector<uint8_t>
{
    auto const format = decode_stream_format(word);
    avtp::AafStreamOutputContext talker{
        tsn::StreamId{},
        format.aaf_format,
        *avtp::aaf_sample_rate_from_hz(format.sample_rate_hz),
        format.channels,
        format.bit_depth,
        0};
    avtp::AafPdu pdu{};
    std::vector<uint8_t> frame(avtp::AafPdu::HEADER_LENGTH + (size_t{samples} * format.channels * 4), 0);
    auto const payload = std::span<uint8_t>{frame}.subspan(avtp::AafPdu::HEADER_LENGTH);
    auto const fill = [](uint8_t ch, std::span<float> lane) { std::ranges::fill(lane, static_cast<float>(ch + 1) / 16.0F); };
    EXPECT_EQ(
        avtp::aaf_stream_serialize(talker, pdu, payload, samples, FORMAT_NOW + avtp::Nanoseconds{2'000'000}, fill), payload.size());
    span_store(std::span<uint8_t>{frame}.first(avtp::AafPdu::HEADER_LENGTH), pdu);
    span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_1));
    return frame;
}

/// What the consumers of one input were handed: per channel, the calls and the last lane.
struct HeardChannels
{
    std::array<int, 8> calls{};
    std::array<std::vector<float>, 8> lanes{};

    auto consumer()
    {
        return [this](uint8_t ch, std::span<float const> samples, uint64_t, uint64_t) {
            ++calls.at(ch);
            lanes.at(ch).assign(samples.begin(), samples.end());
        };
    }
    [[nodiscard]] auto total() const -> int { return std::accumulate(calls.begin(), calls.end(), 0); }
};

/// A raw audio sink that keeps the last payload it was handed.
struct KeepingSink : StreamRxAudioSink
{
    int calls{0};
    std::vector<uint8_t> last{};
    void on_listener_audio(uint16_t, StreamAudioFormat, std::span<uint8_t const> payload) override
    {
        ++calls;
        last.assign(payload.begin(), payload.end());
    }
};

}  // namespace

// The same of a whole AAF AVTPDU alone, of an AAF header's size and fields, on a CRF input's stream: received,
// refused, and no SEQ_NUM_MISMATCH.
TEST(listener_crf, a_lone_aaf_avtpdu_on_a_crf_inputs_stream_is_an_unsupported_format)
{
    CrfInputUnderTest crf;
    auto frame = aaf_frame_of_word(AAF_96K_INT32_8CH);
    span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_2));
    crf.ls.on_stream_rx_frame(frame, crf.now);
    EXPECT_EQ(crf.fed, 0);
    EXPECT_EQ(crf.counters().frames_rx.load(), 1U);
    EXPECT_EQ(crf.counters().unsupported_format.load(), 1U);
    EXPECT_EQ(crf.counters().seq_num_mismatch.load(), 0U);
    EXPECT_EQ(crf.bad(), 1U);
}

TEST(listener_format, an_input_reports_the_format_it_was_opened_with_until_another_is_set)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_EQ(ls.stream_format(0), uint64_t{0});  // not open
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_EQ(ls.stream_format(0), AAF_96K_INT32_8CH);

    EXPECT_TRUE(ls.set_stream_format(0, aaf_96k_of(2)));
    EXPECT_EQ(ls.stream_format(0), aaf_96k_of(2));
    EXPECT_TRUE(ls.set_stream_format(0, AAF_96K_INT32_8CH));
    EXPECT_EQ(ls.stream_format(0), AAF_96K_INT32_8CH);
}

TEST(listener_format, an_input_takes_every_base_channel_count_at_its_rate)
{
    // Milan v1.3 6.5: a Stream Input that supports one Base format at a rate
    // supports all of them, 1, 2, 4, 6 and 8 channels.
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    HeardChannels heard{};
    ls.set_consume(0, heard.consumer());

    int frames = 0;
    for (uint64_t const channels : {1U, 2U, 4U, 6U, 8U}) {
        EXPECT_TRUE(ls.set_stream_format(0, aaf_96k_of(channels)));
        ls.on_stream_rx_frame(aaf_frame_of_word(aaf_96k_of(channels)), FORMAT_NOW.count());
        ++frames;
        // Every channel of the opened input is handed on once per AVTPDU:
        // what the stream carries decoded, the rest silent.
        EXPECT_EQ(heard.total(), frames * 8);
        for (size_t ch = 0; ch < 8; ++ch) {
            float const expected = ch < channels ? static_cast<float>(ch + 1) / 16.0F : 0.0F;
            EXPECT_EQ(heard.lanes.at(ch).size(), size_t{12});
            EXPECT_EQ(heard.lanes.at(ch).front(), expected);
            EXPECT_EQ(heard.lanes.at(ch).back(), expected);
        }
    }
    EXPECT_EQ(ls.slot_for(0)->rx_packets.load(), uint64_t{5});
    EXPECT_EQ(ls.slot_for(0)->counters.unsupported_format.load(), 0U);
}

// The audio entity opens its AAF input from fields alone: it has no format word, and so names no count of
// samples per AVTPDU. Its count is the table's for its rate, the one a Milan Base format names, and the
// input takes each Base channel count (Milan v1.3 6.5) as an input opened from a format word does.
TEST(listener_format, an_input_opened_from_fields_alone_takes_every_base_channel_count_at_its_rate)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    StreamSpec spec{};
    spec.index = 0;
    spec.format = StreamFormatFields{
        .kind = StreamKind::aaf,
        .sample_rate_hz = 96'000,
        .channels = 8,
        .bit_depth = 32,
        .aaf_format = avtp::AafFormat::int_32bit};
    EXPECT_TRUE(ls.open_stream(spec).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    HeardChannels heard{};
    ls.set_consume(0, heard.consumer());

    int frames = 0;
    for (uint64_t const channels : {1U, 2U, 4U, 6U, 8U}) {
        EXPECT_TRUE(ls.set_stream_format(0, aaf_96k_of(channels)));
        EXPECT_EQ(ls.stream_format(0), aaf_96k_of(channels));
        ls.on_stream_rx_frame(aaf_frame_of_word(aaf_96k_of(channels)), FORMAT_NOW.count());
        ++frames;
        EXPECT_EQ(heard.total(), frames * 8);
    }
    EXPECT_EQ(ls.slot_for(0)->rx_packets.load(), uint64_t{5});
    EXPECT_EQ(ls.slot_for(0)->counters.unsupported_format.load(), 0U);

    // A format of another count of samples per AVTPDU than the rate's is still not one it takes.
    uint64_t const of_6_samples = (aaf_96k_of(2) & ~(0x3FFULL << 12)) | (6ULL << 12);
    EXPECT_FALSE(ls.set_stream_format(0, of_6_samples));
    EXPECT_EQ(ls.stream_format(0), aaf_96k_of(8));
}

// Milan v1.3 Table 5.6, UNSUPPORTED_FORMAT: an AVTPDU of an AAF input's stream in the CRF subtype is not of
// the input's format. It is received and refused, and its sequence_num is followed.
TEST(listener_format, an_avtpdu_of_the_inputs_stream_in_another_subtype_is_unsupported_and_keeps_its_place_in_the_sequence)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto const& c = ls.slot_for(0)->counters;
    auto receive = [&ls](uint8_t const subtype, uint8_t const seq) {
        auto frame = aaf_frame_of_word(AAF_96K_INT32_8CH);
        frame[0] = subtype;
        frame[2] = seq;
        ls.on_stream_rx_frame(frame, FORMAT_NOW);
    };
    receive(avtp::AvtpSubtype::aaf, 40);
    receive(avtp::AvtpSubtype::crf, 41);
    receive(avtp::AvtpSubtype::aaf, 42);
    EXPECT_EQ(c.frames_rx.load(), 3U);
    EXPECT_EQ(c.unsupported_format.load(), 1U);
    EXPECT_EQ(c.seq_num_mismatch.load(), 0U);
    EXPECT_EQ(c.media_reset.load(), 0U);
    EXPECT_EQ(ls.slot_for(0)->rx_packets.load(), uint64_t{2});
    EXPECT_EQ(ls.slot_for(0)->rx_bad.load(), uint64_t{1});
}

// The same of an AM824 input, whose own header is longer than a whole CRF AVTPDU of one timestamp. The AVTPDU is
// refused for its subtype before it is read as one of the input's kind, so it is counted though it is that short.
TEST(listener_format, a_crf_avtpdu_shorter_than_an_am824_header_is_unsupported_on_an_am824_inputs_stream)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    StreamSpec spec{};
    spec.index = 0;
    spec.format_word = AM824_48K_8CH;
    spec.format = decode_stream_format(AM824_48K_8CH);
    EXPECT_TRUE(ls.open_stream(spec).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});

    std::vector<uint8_t> frame(avtp::CrfPdu::HEADER_LENGTH + avtp::CrfPdu::TIMESTAMP_SIZE, 0);
    EXPECT_TRUE(frame.size() < avtp::Am824Pdu::HEADER_LENGTH);
    frame[0] = avtp::AvtpSubtype::crf;
    frame[1] = 0x80;  // sv
    span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_1));
    ls.on_stream_rx_frame(frame, FORMAT_NOW);
    EXPECT_EQ(ls.slot_for(0)->counters.frames_rx.load(), 1U);
    EXPECT_EQ(ls.slot_for(0)->counters.unsupported_format.load(), 1U);
    EXPECT_EQ(ls.slot_for(0)->rx_bad.load(), uint64_t{1});
}

// Two inputs may be given one stream. Its AVTPDUs go to the input of their own kind, whichever was opened
// first, and the other input is handed none of them.
TEST(listener_format, an_avtpdu_goes_to_the_input_of_its_own_kind_when_two_inputs_have_its_stream)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    StreamSpec crf{};
    crf.index = 0;
    crf.format_word = CRF_MILAN_48K;
    crf.format = decode_stream_format(CRF_MILAN_48K);
    EXPECT_TRUE(ls.open_stream(crf).has_value());
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(1)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    ls.on_listener_connected(1, STREAM_1, GROUP, sm::TimePoint{});

    ls.on_stream_rx_frame(aaf_frame_of_word(AAF_96K_INT32_8CH), FORMAT_NOW);
    EXPECT_EQ(ls.slot_for(1)->counters.frames_rx.load(), 1U);
    EXPECT_EQ(ls.slot_for(1)->counters.unsupported_format.load(), 0U);
    EXPECT_EQ(ls.slot_for(0)->counters.frames_rx.load(), 0U);
    EXPECT_EQ(ls.slot_for(0)->counters.unsupported_format.load(), 0U);
}

// A controller may connect one stream to several inputs of one kind. Each of them is handed the stream's
// AVTPDUs and follows the sequence for itself; an input of another kind that has the stream is handed none.
TEST(listener_format, each_input_of_an_avtpdus_kind_that_has_its_stream_is_handed_it)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    StreamSpec crf{};
    crf.index = 1;
    crf.format_word = CRF_MILAN_48K;
    crf.format = decode_stream_format(CRF_MILAN_48K);
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(ls.open_stream(crf).has_value());
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(2)).has_value());
    std::array<HeardChannels, 3> heard{};
    for (uint16_t const input : {uint16_t{0}, uint16_t{1}, uint16_t{2}}) {
        ls.on_listener_connected(input, STREAM_1, GROUP, sm::TimePoint{});
        ls.set_consume(input, heard.at(input).consumer());
    }

    for (uint8_t const seq : {uint8_t{7}, uint8_t{8}, uint8_t{9}}) {
        auto frame = aaf_frame_of_word(AAF_96K_INT32_8CH);
        frame[2] = seq;
        ls.on_stream_rx_frame(frame, FORMAT_NOW);
    }
    for (uint16_t const input : {uint16_t{0}, uint16_t{2}}) {
        EXPECT_EQ(heard.at(input).total(), 3 * 8);
        EXPECT_EQ(ls.slot_for(input)->rx_packets.load(), uint64_t{3});
        EXPECT_EQ(ls.slot_for(input)->counters.frames_rx.load(), 3U);
        EXPECT_EQ(ls.slot_for(input)->counters.seq_num_mismatch.load(), 0U);
        EXPECT_EQ(ls.slot_for(input)->counters.unsupported_format.load(), 0U);
    }
    EXPECT_EQ(heard.at(1).total(), 0);
    EXPECT_EQ(ls.slot_for(1)->counters.frames_rx.load(), 0U);
    EXPECT_EQ(ls.slot_for(1)->rx_bad.load(), uint64_t{0});
}

// Each input that has the stream treats its AVTPDUs by its own state: one stopped, or set to another
// format, discards or refuses them while the other goes on taking them.
TEST(listener_format, two_inputs_of_one_stream_each_take_or_refuse_its_avtpdus_for_themselves)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(1)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    ls.on_listener_connected(1, STREAM_1, GROUP, sm::TimePoint{});
    auto const& taking = *ls.slot_for(0);
    auto const& other = *ls.slot_for(1);

    // Stopped (Milan v1.3 5.3.8.7): counted as received and left unread.
    ls.set_stream_stopped(1, true);
    ls.on_stream_rx_frame(aaf_frame_of_word(AAF_96K_INT32_8CH), FORMAT_NOW);
    EXPECT_EQ(taking.rx_packets.load(), uint64_t{1});
    EXPECT_EQ(other.rx_packets.load(), uint64_t{0});
    EXPECT_EQ(other.counters.frames_rx.load(), 1U);
    EXPECT_EQ(other.counters.unsupported_format.load(), 0U);

    // Started again and set to two channels: the eight channel AVTPDU is not of its format.
    ls.set_stream_stopped(1, false);
    EXPECT_TRUE(ls.set_stream_format(1, aaf_96k_of(2)));
    ls.on_stream_rx_frame(aaf_frame_of_word(AAF_96K_INT32_8CH), FORMAT_NOW);
    EXPECT_EQ(taking.rx_packets.load(), uint64_t{2});
    EXPECT_EQ(taking.counters.unsupported_format.load(), 0U);
    EXPECT_EQ(other.rx_packets.load(), uint64_t{0});
    EXPECT_EQ(other.counters.frames_rx.load(), 2U);
    EXPECT_EQ(other.counters.unsupported_format.load(), 1U);
}

// IEEE 1722.1-2021 Table 7-157, UNSUPPORTED_FORMAT: "a stream data AVTPDU ... that contains an unsupported
// media type", counted by each STREAM_INPUT for itself. When no input that has the stream takes the
// AVTPDU's subtype, each input that has it is handed the AVTPDU and refuses it, not the first alone.
TEST(listener_format, an_avtpdu_no_input_takes_is_refused_by_each_input_that_has_its_stream)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    StreamSpec am824{};
    am824.index = 0;
    am824.format_word = AM824_48K_8CH;
    am824.format = decode_stream_format(AM824_48K_8CH);
    StreamSpec crf{};
    crf.index = 1;
    crf.format_word = CRF_MILAN_48K;
    crf.format = decode_stream_format(CRF_MILAN_48K);
    StreamSpec of_another_stream{crf};
    of_another_stream.index = 2;
    EXPECT_TRUE(ls.open_stream(am824).has_value());
    EXPECT_TRUE(ls.open_stream(crf).has_value());
    EXPECT_TRUE(ls.open_stream(of_another_stream).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    ls.on_listener_connected(1, STREAM_1, GROUP, sm::TimePoint{});
    ls.on_listener_connected(2, STREAM_2, GROUP, sm::TimePoint{});

    // Two AAF AVTPDUs of the stream, in sequence: each of its two inputs refuses both, and follows them.
    for (uint8_t const seq : {uint8_t{40}, uint8_t{41}}) {
        auto frame = aaf_frame_of_word(AAF_96K_INT32_8CH);
        frame[2] = seq;
        ls.on_stream_rx_frame(frame, FORMAT_NOW);
    }
    for (uint16_t const input : {uint16_t{0}, uint16_t{1}}) {
        auto const& slot = *ls.slot_for(input);
        EXPECT_EQ(slot.counters.frames_rx.load(), 2U);
        EXPECT_EQ(slot.counters.unsupported_format.load(), 2U);
        EXPECT_EQ(slot.counters.seq_num_mismatch.load(), 0U);
        EXPECT_EQ(slot.rx_bad.load(), uint64_t{2});
        EXPECT_EQ(slot.rx_packets.load(), uint64_t{0});
    }
    EXPECT_EQ(ls.slot_for(2)->counters.frames_rx.load(), 0U);
    EXPECT_EQ(ls.slot_for(2)->rx_bad.load(), uint64_t{0});
}

// The same of a subtype no input here takes at all: a video or a control stream's AVTPDU that carries an
// input's stream_id is a stream data AVTPDU of that stream, and of no format the input has. Each input on
// the stream counts it and follows its sequence_num; the input goes on with its own AVTPDUs after it.
TEST(listener_format, an_avtpdu_of_a_stream_subtype_no_input_takes_is_unsupported_on_each_input_of_its_stream)
{
    for (uint8_t const subtype :
         {avtp::AvtpSubtype::mma_stream,
          avtp::AvtpSubtype::cvf,
          avtp::AvtpSubtype::tscf,
          avtp::AvtpSubtype::svf,
          avtp::AvtpSubtype::rvf,
          avtp::AvtpSubtype::vsf_stream,
          avtp::AvtpSubtype::ef_stream}) {
        auto donor = make_donor();
        std::atomic<int64_t> gptp{0};
        ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
        EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
        EXPECT_TRUE(ls.open_stream(make_aaf_spec(1)).has_value());
        EXPECT_TRUE(ls.open_stream(make_aaf_spec(2)).has_value());
        ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
        ls.on_listener_connected(1, STREAM_1, GROUP, sm::TimePoint{});
        ls.on_listener_connected(2, STREAM_2, GROUP, sm::TimePoint{});
        auto const receive = [&ls](uint8_t const of_subtype, uint8_t const seq) {
            auto frame = aaf_frame_of_word(AAF_96K_INT32_8CH);
            frame[0] = of_subtype;
            frame[2] = seq;
            ls.on_stream_rx_frame(frame, FORMAT_NOW);
        };
        receive(avtp::AvtpSubtype::aaf, 40);
        receive(subtype, 41);
        receive(avtp::AvtpSubtype::aaf, 42);
        for (uint16_t const input : {uint16_t{0}, uint16_t{1}}) {
            auto const& slot = *ls.slot_for(input);
            EXPECT_EQ(slot.counters.frames_rx.load(), 3U);
            EXPECT_EQ(slot.counters.unsupported_format.load(), 1U);
            EXPECT_EQ(slot.counters.seq_num_mismatch.load(), 0U);
            EXPECT_EQ(slot.rx_packets.load(), uint64_t{2});
            EXPECT_EQ(slot.rx_bad.load(), uint64_t{1});
        }
        EXPECT_EQ(ls.slot_for(2)->counters.frames_rx.load(), 0U);
    }
}

// What is not an AVTPDU of a stream is counted by no input, whatever its octets 4 to 11 hold: a control
// format (NTSCF names a stream and is one all the same), a subtype IEEE 1722-2025 Table 7 reserves, which
// may have no stream_id or have it elsewhere once it is defined, and AEF, which wraps an encrypted
// AVTPDU for a handler at packet ingress to unwrap: the inner AVTPDU is the one an input would count.
TEST(listener_format, an_avtpdu_of_a_subtype_that_is_of_no_stream_is_counted_by_no_input)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    for (uint8_t const subtype :
         {avtp::AvtpSubtype::ntscf,
          avtp::AvtpSubtype::aef_continuous,
          avtp::AvtpSubtype::aef_discrete,
          avtp::AvtpSubtype::adp,
          avtp::AvtpSubtype::maap,
          uint8_t{0x08},
          uint8_t{0x7E},
          uint8_t{0x80}}) {
        auto frame = aaf_frame_of_word(AAF_96K_INT32_8CH);
        frame[0] = subtype;
        ls.on_stream_rx_frame(frame, FORMAT_NOW);
    }
    EXPECT_EQ(ls.slot_for(0)->counters.frames_rx.load(), 0U);
    EXPECT_EQ(ls.slot_for(0)->counters.unsupported_format.load(), 0U);
    EXPECT_EQ(ls.slot_for(0)->rx_bad.load(), uint64_t{0});

    // The input is there, and takes its own.
    ls.on_stream_rx_frame(aaf_frame_of_word(AAF_96K_INT32_8CH), FORMAT_NOW);
    EXPECT_EQ(ls.slot_for(0)->counters.frames_rx.load(), 1U);
}

TEST(listener_format, an_avtpdu_that_is_not_of_the_inputs_format_is_discarded)
{
    // Milan v1.3 4.4.2.2: "A Listener PAAD shall discard the incoming AVTPDUs
    // that don't respect the format which is configured in the associated
    // STREAM_INPUT descriptor."
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    HeardChannels heard{};
    ls.set_consume(0, heard.consumer());
    auto const& slot = *ls.slot_for(0);

    // Opened for eight channels: two channels, and six samples, are refused.
    ls.on_stream_rx_frame(aaf_frame_of_word(aaf_96k_of(2)), FORMAT_NOW.count());
    ls.on_stream_rx_frame(aaf_frame_of_word(AAF_96K_INT32_8CH, 6), FORMAT_NOW.count());
    EXPECT_EQ(heard.total(), 0);
    EXPECT_EQ(slot.rx_packets.load(), uint64_t{0});
    EXPECT_EQ(slot.rx_bad.load(), uint64_t{2});
    EXPECT_EQ(slot.counters.frames_rx.load(), 2U);
    EXPECT_EQ(slot.counters.unsupported_format.load(), 2U);

    // Set to two channels: now the eight channel AVTPDU is the one refused.
    EXPECT_TRUE(ls.set_stream_format(0, aaf_96k_of(2)));
    ls.on_stream_rx_frame(aaf_frame_of_word(AAF_96K_INT32_8CH), FORMAT_NOW.count());
    EXPECT_EQ(heard.total(), 0);
    EXPECT_EQ(slot.counters.unsupported_format.load(), 3U);
    ls.on_stream_rx_frame(aaf_frame_of_word(aaf_96k_of(2)), FORMAT_NOW.count());
    EXPECT_EQ(heard.total(), 8);
    EXPECT_EQ(slot.rx_packets.load(), uint64_t{1});
    EXPECT_EQ(slot.counters.unsupported_format.load(), 3U);
}

// The AAF AVTPDU of another format was the next of its stream all the same (Milan v1.3 Table 5.6).
TEST(listener_format, an_avtpdu_that_is_not_of_the_inputs_format_keeps_its_place_in_the_sequence)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto const& c = ls.slot_for(0)->counters;
    auto receive = [&ls](uint64_t const word, uint8_t const seq, bool const mr) {
        auto frame = aaf_frame_of_word(word);
        frame[2] = seq;
        frame[1] = static_cast<uint8_t>(mr ? (frame[1] | 0x08U) : (frame[1] & ~0x08U));
        ls.on_stream_rx_frame(frame, FORMAT_NOW);
    };
    receive(AAF_96K_INT32_8CH, 40, false);
    receive(aaf_96k_of(2), 41, false);  // two channels on an input of eight: refused, in sequence
    receive(AAF_96K_INT32_8CH, 42, false);
    EXPECT_EQ(c.unsupported_format.load(), 1U);
    EXPECT_EQ(c.seq_num_mismatch.load(), 0U);
    EXPECT_EQ(c.media_reset.load(), 0U);
    receive(aaf_96k_of(2), 43, true);  // refused, and mr toggled in it
    receive(AAF_96K_INT32_8CH, 44, true);
    EXPECT_EQ(c.unsupported_format.load(), 2U);
    EXPECT_EQ(c.seq_num_mismatch.load(), 0U);
    EXPECT_EQ(c.media_reset.load(), 1U);
    receive(aaf_96k_of(2), 50, true);  // refused and out of sequence: one mismatch, none for the next
    receive(AAF_96K_INT32_8CH, 51, true);
    EXPECT_EQ(c.seq_num_mismatch.load(), 1U);
}

// A stream header of another version has no sequence_num or mr where version 0 has them: such an AVTPDU is
// received and unsupported, and the run is left as it was.
namespace {

/// An AAF input spec at index 0 whose format names no samples per frame: AAF_96K_INT32_8CH without its count.
auto make_aaf_spec_of_no_named_count() -> StreamSpec
{
    StreamSpec spec{};
    spec.index = 0;
    spec.format_word = AAF_96K_INT32_8CH & ~(uint64_t{avtp::AafStreamFormat::SAMPLES_MASK});
    spec.format = decode_stream_format(spec.format_word);
    return spec;
}

/// @p frame with @p octets octets of audio and a stream_data_length that says so.
auto aaf_frame_cut_to(std::vector<uint8_t> frame, size_t const octets) -> std::vector<uint8_t>
{
    auto pdu = avtp::aaf_parse_header(frame).value();
    pdu.set_stream_data_length(static_cast<uint16_t>(octets));
    span_store(std::span<uint8_t>{frame}.first(avtp::AafPdu::HEADER_LENGTH), pdu);
    frame.resize(avtp::AafPdu::HEADER_LENGTH + octets);
    return frame;
}

}  // namespace

// IEEE 1722-2025 7.1: "Each AAF AVTPDU consists of one or more audio sample
// frames." A format that names no samples per frame takes any whole count.
TEST(listener_format, an_input_whose_format_names_no_count_plays_any_whole_count_of_frames)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    auto const spec = make_aaf_spec_of_no_named_count();
    EXPECT_EQ(spec.format.aaf_samples_per_frame, 0);
    EXPECT_EQ(spec.format.channels, 8);
    EXPECT_TRUE(ls.open_stream(spec).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    HeardChannels heard{};
    ls.set_consume(0, heard.consumer());
    auto const& slot = *ls.slot_for(0);

    ls.on_stream_rx_frame(aaf_frame_of_word(spec.format_word, 12), FORMAT_NOW);
    ls.on_stream_rx_frame(aaf_frame_of_word(spec.format_word, 6), FORMAT_NOW);
    ls.on_stream_rx_frame(aaf_frame_of_word(spec.format_word, 1), FORMAT_NOW);
    EXPECT_EQ(heard.total(), 24);
    EXPECT_EQ(heard.lanes.at(0).size(), size_t{1});
    EXPECT_EQ(slot.rx_packets.load(), uint64_t{3});
    EXPECT_EQ(slot.rx_bad.load(), uint64_t{0});
    EXPECT_EQ(slot.counters.unsupported_format.load(), 0U);
}

// Milan v1.3 4.4.2.2 and Table 5.6: discarded, and counted in FRAMES_RX and UNSUPPORTED_FORMAT.
TEST(listener_format, a_length_that_is_not_whole_frames_is_discarded_when_the_format_names_no_count)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    auto const spec = make_aaf_spec_of_no_named_count();
    EXPECT_TRUE(ls.open_stream(spec).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    HeardChannels heard{};
    ls.set_consume(0, heard.consumer());
    auto const& slot = *ls.slot_for(0);
    size_t const frame = size_t{8} * 4;
    auto const whole = aaf_frame_of_word(spec.format_word, 12);

    // Eleven frames and all but one sample of the twelfth; less than one frame; no audio at all.
    ls.on_stream_rx_frame(aaf_frame_cut_to(whole, (12 * frame) - 4), FORMAT_NOW);
    ls.on_stream_rx_frame(aaf_frame_cut_to(whole, frame - 4), FORMAT_NOW);
    ls.on_stream_rx_frame(aaf_frame_cut_to(whole, 0), FORMAT_NOW);
    EXPECT_EQ(heard.total(), 0);
    EXPECT_EQ(slot.rx_packets.load(), uint64_t{0});
    EXPECT_EQ(slot.rx_bad.load(), uint64_t{3});
    EXPECT_EQ(slot.counters.frames_rx.load(), 3U);
    EXPECT_EQ(slot.counters.unsupported_format.load(), 3U);

    // The same AVTPDU cut at a frame boundary plays, and so does the whole one.
    ls.on_stream_rx_frame(aaf_frame_cut_to(whole, 11 * frame), FORMAT_NOW);
    EXPECT_EQ(heard.total(), 8);
    EXPECT_EQ(heard.lanes.at(7).size(), size_t{11});
    ls.on_stream_rx_frame(whole, FORMAT_NOW);
    EXPECT_EQ(heard.total(), 16);
    EXPECT_EQ(slot.rx_packets.load(), uint64_t{2});
    EXPECT_EQ(slot.counters.frames_rx.load(), 5U);
    EXPECT_EQ(slot.counters.unsupported_format.load(), 3U);
}

TEST(listener_format, an_avtpdu_of_another_header_version_is_unsupported_and_leaves_the_run_alone)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto const& c = ls.slot_for(0)->counters;
    auto frame = aaf_frame_of_word(AAF_96K_INT32_8CH);
    frame[2] = 10;
    ls.on_stream_rx_frame(frame, FORMAT_NOW);
    auto other = aaf_frame_of_word(AAF_96K_INT32_8CH);
    other[1] = static_cast<uint8_t>(other[1] | 0x18U);  // version 1, and what would be mr
    other[2] = 99;
    ls.on_stream_rx_frame(other, FORMAT_NOW);
    EXPECT_EQ(c.unsupported_format.load(), 1U);
    EXPECT_EQ(c.seq_num_mismatch.load(), 0U);
    EXPECT_EQ(c.media_reset.load(), 0U);
    frame[2] = 11;
    ls.on_stream_rx_frame(frame, FORMAT_NOW);  // compared with 10, the last of version 0
    EXPECT_EQ(c.seq_num_mismatch.load(), 0U);
    EXPECT_EQ(c.media_reset.load(), 0U);
}

TEST(listener_format, an_input_refuses_a_format_it_cannot_be_brought_to)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    StreamSpec crf{};
    crf.index = 1;
    crf.format_word = CRF_MILAN_48K;
    crf.format = decode_stream_format(CRF_MILAN_48K);
    EXPECT_TRUE(ls.open_stream(crf).has_value());

    uint64_t const at_48k = (aaf_96k_of(2) & ~0x000F000000000000ULL) | 0x0005000000000000ULL;
    uint64_t const of_24_bits = (aaf_96k_of(2) & ~0x000000FF00000000ULL) | 0x0000001800000000ULL;
    uint64_t const of_6_samples = (aaf_96k_of(2) & ~(0x3FFULL << 12)) | (6ULL << 12);
    for (uint64_t const refused :
         {at_48k,
          of_24_bits,
          of_6_samples,
          aaf_96k_of(0),
          aaf_96k_of(MAX_AAF_INPUT_CHANNELS + 1U),
          aaf_96k_of(2) | avtp::AAF_STREAM_FORMAT_UT_BIT,
          CRF_MILAN_48K,
          AM824_48K_8CH}) {
        EXPECT_FALSE(ls.can_take_stream_format(0, refused));
        EXPECT_FALSE(ls.set_stream_format(0, refused));
    }
    EXPECT_EQ(ls.stream_format(0), AAF_96K_INT32_8CH);
    EXPECT_TRUE(ls.can_take_stream_format(0, aaf_96k_of(MAX_AAF_INPUT_CHANNELS)));

    // An input of another kind takes the word it was opened with and no other.
    EXPECT_TRUE(ls.set_stream_format(1, CRF_MILAN_48K));
    EXPECT_FALSE(ls.set_stream_format(1, aaf_96k_of(2)));
    EXPECT_EQ(ls.stream_format(1), CRF_MILAN_48K);
    // An input that is not open takes nothing.
    EXPECT_FALSE(ls.set_stream_format(5, AAF_96K_INT32_8CH));
    EXPECT_FALSE(ls.set_stream_format(60000, AAF_96K_INT32_8CH));
}

TEST(listener_format, the_format_is_kept_by_stream_index_and_outlives_the_slots)
{
    // The entity's stop and start close and open the slots; an input set to
    // two channels receives two channels still.
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(ls.set_stream_format(0, aaf_96k_of(2)));
    ls.close_rx();
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_EQ(ls.stream_format(0), aaf_96k_of(2));

    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    ls.on_stream_rx_frame(aaf_frame_of_word(aaf_96k_of(2)), FORMAT_NOW.count());
    EXPECT_EQ(ls.slot_for(0)->rx_packets.load(), uint64_t{1});
    EXPECT_EQ(ls.slot_for(0)->counters.unsupported_format.load(), 0U);
}

// IEEE 1722-2025 4.7.4.2: "AVTPDUs with sv set to zero (0) are ignored by a Listener."
TEST(listener_format, an_aaf_frame_with_sv_clear_is_ignored_and_not_refused)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    KeepingSink sink{};
    ListenerStreams ls{1'000'000, donor->components(), gptp, &sink};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    HeardChannels heard{};
    ls.set_consume(0, heard.consumer());

    auto frame = aaf_frame_of_word(AAF_96K_INT32_8CH);
    frame[1] &= 0x7F;  // sv 0: the octets where the stream_id would be are this stream's all the same
    ls.on_stream_rx_frame(frame, FORMAT_NOW);
    EXPECT_EQ(heard.total(), 0);
    EXPECT_EQ(sink.calls, 0);
    EXPECT_EQ(ls.slot_for(0)->rx_packets.load(), uint64_t{0});
    EXPECT_EQ(ls.slot_for(0)->rx_bad.load(), uint64_t{0});
    EXPECT_EQ(ls.slot_for(0)->counters.frames_rx.load(), 0U);
    EXPECT_EQ(ls.slot_for(0)->counters.unsupported_format.load(), 0U);
    frame[1] |= 0x80;
    ls.on_stream_rx_frame(frame, FORMAT_NOW);
    EXPECT_EQ(heard.total(), 8);
    EXPECT_EQ(ls.slot_for(0)->counters.frames_rx.load(), 1U);
}

TEST(listener_format, the_raw_sink_is_handed_frames_of_the_opened_channel_count)
{
    // A sink reads the payload by the width the input was opened with. A
    // narrower stream reaches it widened, its missing channels zero.
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    KeepingSink sink{};
    ListenerStreams ls{1'000'000, donor->components(), gptp, &sink};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});

    auto const wide = aaf_frame_of_word(AAF_96K_INT32_8CH);
    ls.on_stream_rx_frame(wide, FORMAT_NOW.count());
    EXPECT_EQ(sink.calls, 1);
    EXPECT_TRUE(std::ranges::equal(sink.last, std::span{wide}.subspan(avtp::AafPdu::HEADER_LENGTH)));

    EXPECT_TRUE(ls.set_stream_format(0, aaf_96k_of(2)));
    auto const narrow = aaf_frame_of_word(aaf_96k_of(2));
    ls.on_stream_rx_frame(narrow, FORMAT_NOW.count());
    EXPECT_EQ(sink.calls, 2);
    EXPECT_EQ(sink.last.size(), size_t{12} * 8 * 4);
    auto const audio = std::span{narrow}.subspan(avtp::AafPdu::HEADER_LENGTH);
    for (size_t frame = 0; frame < 12; ++frame) {
        auto const handed = std::span{sink.last}.subspan(frame * 8 * 4, size_t{8} * 4);
        EXPECT_TRUE(std::ranges::equal(handed.first(8), audio.subspan(frame * 2 * 4, 8)));
        EXPECT_TRUE(std::ranges::all_of(handed.subspan(8), [](uint8_t octet) { return octet == 0; }));
    }
}

namespace {

/// @p count consecutive AAF AVTPDUs of the eight channel format for STREAM_1
/// from one talker: the sequence numbers run on, and the timestamps are a
/// packet (twelve samples at 96 kHz, 125 us) apart from @p first.
auto aaf_run(avtp::AafStreamOutputContext& talker, int const count, avtp::Nanoseconds const first)
    -> std::vector<std::vector<uint8_t>>
{
    std::vector<std::vector<uint8_t>> frames;
    for (int i = 0; i < count; ++i) {
        avtp::AafPdu pdu{};
        std::vector<uint8_t> frame(avtp::AafPdu::HEADER_LENGTH + (size_t{12} * 8 * 4), 0);
        auto const payload = std::span<uint8_t>{frame}.subspan(avtp::AafPdu::HEADER_LENGTH);
        auto const at = first + avtp::Nanoseconds{int64_t{125'000} * i};
        EXPECT_EQ(avtp::aaf_stream_serialize(talker, pdu, payload, 12, at, [](uint8_t, std::span<float>) {}), payload.size());
        span_store(std::span<uint8_t>{frame}.first(avtp::AafPdu::HEADER_LENGTH), pdu);
        span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_1));
        frames.push_back(std::move(frame));
    }
    return frames;
}

/// A talker of the eight channel format the test inputs are opened with.
auto aaf_talker() -> avtp::AafStreamOutputContext
{
    auto const format = decode_stream_format(AAF_96K_INT32_8CH);
    return avtp::AafStreamOutputContext{
        tsn::StreamId{},
        format.aaf_format,
        *avtp::aaf_sample_rate_from_hz(format.sample_rate_hz),
        format.channels,
        format.bit_depth,
        0};
}

}  // namespace

TEST(listener_lock, an_input_that_loses_its_stream_is_no_longer_locked)
{
    // Milan v1.3 5.3.8.10: MEDIA_LOCKED is MEDIA_UNLOCKED while "the input
    // stream is not synchronized on the media clock", and one more while it
    // is. An input with no stream is synchronized on nothing, and no AVTPDU
    // comes to show it, so the lock is dropped as the stream is.
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto const& counters = ls.slot_for(0)->counters;
    auto talker = aaf_talker();

    for (auto const& frame : aaf_run(talker, 14, FORMAT_NOW)) {
        ls.on_stream_rx_frame(frame, FORMAT_NOW);
    }
    EXPECT_EQ(counters.media_locked.load(), 1U);
    EXPECT_EQ(counters.media_unlocked.load(), 0U);

    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_EQ(counters.media_locked.load(), 1U);
    EXPECT_EQ(counters.media_unlocked.load(), 1U);
    EXPECT_FALSE(counters.is_locked.load());
    // A second disconnect, of an input that has none, counts nothing.
    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_EQ(counters.media_unlocked.load(), 1U);

    // Connected again, the stream locks it again: one apart, as before.
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    for (auto const& frame : aaf_run(talker, 14, FORMAT_NOW + avtp::Nanoseconds{14 * 125'000})) {
        ls.on_stream_rx_frame(frame, FORMAT_NOW);
    }
    EXPECT_EQ(counters.media_locked.load(), 2U);
    EXPECT_EQ(counters.media_unlocked.load(), 1U);
}

TEST(listener_lock, an_avtpdu_taken_up_as_the_stream_is_lost_leaves_no_lock)
{
    // The receive thread may be handling an AVTPDU while the reactor thread
    // disconnects the input: the stream id is cleared, then the lock dropped.
    // That AVTPDU continues a good run and would lock the input again, with
    // no stream. The receive thread sees the id gone and drops the lock.
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto& slot = *ls.slot_for(0);
    auto talker = aaf_talker();
    auto const frames = aaf_run(talker, 15, FORMAT_NOW);
    for (size_t i = 0; i < 14; ++i) {
        ls.on_stream_rx_frame(frames[i], FORMAT_NOW);
    }
    EXPECT_TRUE(slot.counters.is_locked.load());

    // What on_listener_disconnected does to the lock, the last AVTPDU read before it and counted after.
    slot.rx_stream_id.publish(0);
    unlock_stream_input(slot.counters);
    ls.receive_into(slot, StreamKind::aaf, frames[14], FORMAT_NOW.count());

    EXPECT_FALSE(slot.counters.is_locked.load());
    EXPECT_EQ(slot.counters.media_locked.load(), slot.counters.media_unlocked.load());
}

TEST(listener_lock, the_stream_after_a_disconnect_follows_nothing_of_the_last)
{
    // A disconnect ends the stream; the next one, from a talker that numbers
    // its AVTPDUs from zero, is no SEQ_NUM_MISMATCH of the first, and locks
    // the input on a run of its own.
    auto donor = make_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto const& counters = ls.slot_for(0)->counters;
    auto first = aaf_talker();
    for (auto const& frame : aaf_run(first, 14, FORMAT_NOW)) {
        ls.on_stream_rx_frame(frame, FORMAT_NOW);
    }
    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);

    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto second = aaf_talker();
    for (auto const& frame : aaf_run(second, 14, FORMAT_NOW + avtp::Nanoseconds{40'000'000})) {
        ls.on_stream_rx_frame(frame, FORMAT_NOW);
    }
    EXPECT_EQ(counters.seq_num_mismatch.load(), 0U);
    EXPECT_EQ(counters.media_locked.load(), 2U);
    EXPECT_EQ(counters.media_unlocked.load(), 1U);
    EXPECT_EQ(counters.frames_rx.load(), 28U);
}

TEST(listener_lock, an_avtpdu_in_flight_at_a_disconnect_is_not_compared_with_the_next_stream)
{
    // The receive thread counts an AVTPDU of the old stream after the reactor
    // thread disconnected the input: the next stream, numbered from zero,
    // still starts afresh, with no SEQ_NUM_MISMATCH against that AVTPDU.
    auto donor = make_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto& slot = *ls.slot_for(0);
    auto first = aaf_talker();
    auto const frames = aaf_run(first, 15, FORMAT_NOW);
    for (size_t i = 0; i < 14; ++i) {
        ls.on_stream_rx_frame(frames[i], FORMAT_NOW);
    }
    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    ls.receive_into(slot, StreamKind::aaf, frames[14], FORMAT_NOW.count());

    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto second = aaf_talker();
    for (auto const& frame : aaf_run(second, 14, FORMAT_NOW + avtp::Nanoseconds{40'000'000})) {
        ls.on_stream_rx_frame(frame, FORMAT_NOW);
    }
    EXPECT_EQ(slot.counters.seq_num_mismatch.load(), 0U);
    EXPECT_EQ(slot.counters.media_reset.load(), 0U);
    EXPECT_EQ(slot.counters.frames_rx.load(), 29U);
}

TEST(listener_counters, an_input_whose_talker_goes_is_interrupted_and_a_released_one_is_not)
{
    // Milan v1.3 Table 5.6: STREAM_INTERRUPTED for any reason other than a
    // controller's unbind, a Talker attribute withdrawn among them.
    auto donor = make_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    auto const& counters = ls.slot_for(0)->counters;
    auto talker = aaf_talker();
    avtp::Nanoseconds start = FORMAT_NOW;
    for (auto const why : {StreamInputLoss::released, StreamInputLoss::talker_lost}) {
        ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
        for (auto const& frame : aaf_run(talker, 14, start)) {
            ls.on_stream_rx_frame(frame, FORMAT_NOW);
        }
        EXPECT_TRUE(counters.is_locked.load());
        ls.on_listener_disconnected(0, sm::TimePoint{}, why);
        start += avtp::Nanoseconds{14 * 125'000};
    }
    EXPECT_EQ(counters.media_locked.load(), 2U);
    EXPECT_EQ(counters.media_unlocked.load(), 2U);
    EXPECT_EQ(counters.stream_interrupted.load(), 1U);
}

TEST(listener_counters, get_counters_reports_an_interrupted_stream)
{
    // An AVTPDU lost from a locked stream breaks the timestamp step: the lock
    // goes and STREAM_INTERRUPTED (bit 2, Milan v1.3 Table 5.13) counts it.
    auto donor = make_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{5'000, donor->components(), gptp, nullptr};  // a 5 us step tolerance
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto talker = aaf_talker();
    auto const frames = aaf_run(talker, 40, FORMAT_NOW);
    for (size_t i = 0; i < frames.size(); ++i) {
        if (i != 20) {
            ls.on_stream_rx_frame(frames[i], FORMAT_NOW);
        }
    }

    uint32_t valid = 0;
    std::array<uint32_t, 32> out{};
    EXPECT_TRUE(ls.fill_stream_input_counters(0, valid, out));
    EXPECT_EQ(valid & 0x0000'0FFFU, 0x0000'0FFFU);
    EXPECT_EQ(out[0], 2U);  // MEDIA_LOCKED: before the loss and again after
    EXPECT_EQ(out[1], 1U);  // MEDIA_UNLOCKED
    EXPECT_EQ(out[2], 1U);  // STREAM_INTERRUPTED
    EXPECT_EQ(out[3], 1U);  // SEQ_NUM_MISMATCH
    EXPECT_EQ(out[11], 39U);
}

TEST(listener_counters, get_counters_reports_each_running_counter_at_its_own_bit)
{
    // IEEE 1722.1-2021 Clause 7.4.42: twelve STREAM_INPUT counters, bits 0 to 11 of counters_valid.
    auto donor = make_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    auto& c = ls.slot_for(0)->counters;
    uint32_t value = 100;
    for (auto* counter :
         {&c.media_locked,
          &c.media_unlocked,
          &c.stream_interrupted,
          &c.seq_num_mismatch,
          &c.media_reset,
          &c.timestamp_uncertain,
          &c.timestamp_valid,
          &c.timestamp_not_valid,
          &c.unsupported_format,
          &c.late_timestamp,
          &c.early_timestamp,
          &c.frames_rx}) {
        counter->store(value++);
    }

    uint32_t valid = 0;
    std::array<uint32_t, 32> out{};
    EXPECT_TRUE(ls.fill_stream_input_counters(0, valid, out));
    EXPECT_EQ(valid, 0x0000'0FFFU);
    for (uint32_t bit = 0; bit < 12; ++bit) {
        EXPECT_EQ(out[bit], 100U + bit);
    }
    EXPECT_EQ(out[12], 0U);
}

// --- A listener stream received beside the stream port ---

namespace {

/// Each (input, state) the input hook is told.
struct InputRecorder
{
    std::vector<std::pair<uint16_t, ListenerStreams::InputState>> told{};
    bool agreed{true};  ///< input_state() in the hook said the stream told

    void install(ListenerStreams& ls)
    {
        ls.set_on_input_changed([this, &ls](uint16_t const index, ListenerStreams::InputState const& state) {
            told.emplace_back(index, state);
            auto const now = ls.input_state(index).value_or(ListenerStreams::InputState{.stream_id = 1});
            agreed = agreed && (now.stream_id == state.stream_id);
        });
    }
    [[nodiscard]] auto last_is(uint16_t const index, uint64_t const stream_id, bool const stopped, uint64_t const format) const
        -> bool
    {
        if (told.empty()) {
            return false;
        }
        auto const& [i, state] = told.back();
        return (i == index) && (state.stream_id == stream_id) && (state.stopped == stopped) && (state.format == format);
    }
};

}  // namespace

// What a data plane beside the port needs to receive an input: the stream it receives, whether it is
// stopped (Milan v1.3 5.3.8.7) and the format in force (5.3.8.1), at open, at each change and at close.
TEST(listener_offload, the_hook_is_told_what_each_input_receives)
{
    auto donor = make_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    InputRecorder recorder;
    recorder.install(ls);
    ls.set_stream_stopped(1, true);
    EXPECT_TRUE(recorder.told.empty());  // no slot: no notice
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(1)).has_value());
    EXPECT_TRUE(recorder.last_is(1, 0, true, AAF_96K_INT32_8CH));  // the state in force at open
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(recorder.last_is(0, 0, false, AAF_96K_INT32_8CH));

    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    EXPECT_TRUE(recorder.last_is(0, STREAM_1.to_uint64(), false, AAF_96K_INT32_8CH));
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});  // the same stream: no change
    EXPECT_EQ(recorder.told.size(), size_t{3});
    ls.set_stream_stopped(0, true);
    EXPECT_TRUE(recorder.last_is(0, STREAM_1.to_uint64(), true, AAF_96K_INT32_8CH));
    ls.set_stream_stopped(0, true);
    EXPECT_EQ(recorder.told.size(), size_t{4});
    EXPECT_TRUE(ls.set_stream_format(0, aaf_96k_of(2)));
    EXPECT_TRUE(recorder.last_is(0, STREAM_1.to_uint64(), true, aaf_96k_of(2)));
    EXPECT_TRUE(ls.set_stream_format(0, aaf_96k_of(2)));
    EXPECT_FALSE(ls.set_stream_format(0, CRF_MILAN_48K));  // refused: nothing changes
    EXPECT_EQ(recorder.told.size(), size_t{5});
    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    EXPECT_TRUE(recorder.last_is(0, 0, true, aaf_96k_of(2)));
    EXPECT_FALSE(ls.input_state(2).has_value());
    auto const state = ls.input_state(0);
    EXPECT_TRUE(state.has_value());
    EXPECT_EQ(state.value_or(ListenerStreams::InputState{}).format, aaf_96k_of(2));

    ls.on_listener_connected(1, STREAM_2, GROUP, sm::TimePoint{});
    recorder.told.clear();
    ls.close_rx();  // each input it releases, with stream ID 0
    EXPECT_EQ(recorder.told.size(), size_t{2});
    EXPECT_TRUE(recorder.last_is(0, 0, true, aaf_96k_of(2)));
    EXPECT_EQ(recorder.told.front().first, uint16_t{1});
    EXPECT_EQ(recorder.told.front().second.stream_id, uint64_t{0});
    EXPECT_TRUE(recorder.agreed);
    ls.set_stream_stopped(0, false);  // no slot any more
    EXPECT_EQ(recorder.told.size(), size_t{2});
    ls.set_on_input_changed({});
}

// What a data plane beside the port received reaches the input's counters, so GET_COUNTERS (IEEE 1722.1-2021
// Clause 7.4.42) goes on, and its telemetry.
TEST(listener_offload, a_report_reaches_the_counters_and_the_telemetry)
{
    auto donor = make_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    EXPECT_FALSE(ls.notify_offload_received(5, StreamInputCounts{.frames_rx = 1}, 12));  // no such input
    EXPECT_TRUE(ls.notify_offload_received(
        0, StreamInputCounts{.frames_rx = 10, .timestamp_valid = 8, .unsupported_format = 2, .media_locked = true}, 96));
    auto const* const slot = ls.slot_for(0);
    EXPECT_EQ(slot->rx_packets.load(), uint64_t{8});
    EXPECT_EQ(slot->rx_bad.load(), uint64_t{2});
    EXPECT_EQ(slot->rx_samples.load(), uint64_t{96});
    uint32_t valid = 0;
    std::array<uint32_t, 32> out{};
    EXPECT_TRUE(ls.fill_stream_input_counters(0, valid, out));
    EXPECT_EQ(out[11], 10U);  // FRAMES_RX
    EXPECT_EQ(out[8], 2U);    // UNSUPPORTED_FORMAT
    EXPECT_EQ(out[6], 8U);    // TIMESTAMP_VALID
    EXPECT_EQ(out[0], 1U);    // MEDIA_LOCKED
    EXPECT_TRUE(ls.notify_offload_received(0, StreamInputCounts{.frames_rx = 8, .media_locked = true}, 96));
    EXPECT_TRUE(ls.fill_stream_input_counters(0, valid, out));
    EXPECT_EQ(out[0], 1U);  // still locked: no second count
    EXPECT_EQ(out[11], 18U);
}

// Milan v1.3 5.3.8.7 and 5.3.8.10: a stopped input is not synchronized, so a lock reported lost then is no
// interruption, and nothing reaches the telemetry; a started bound one's loss is one; with no stream, the
// release decides.
TEST(listener_offload, a_lock_lost_while_stopped_or_without_a_stream_is_no_interruption)
{
    auto donor = make_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    auto const& c = ls.slot_for(0)->counters;
    auto lock = [&ls](bool const locked) {
        EXPECT_TRUE(ls.notify_offload_received(0, StreamInputCounts{.frames_rx = 8, .media_locked = locked}, 48));
    };
    lock(true);
    lock(true);
    EXPECT_TRUE(c.is_locked.load());

    ls.set_stream_stopped(0, true);
    lock(false);
    EXPECT_EQ(c.media_unlocked.load(), 1U);
    EXPECT_EQ(c.stream_interrupted.load(), 0U);
    lock(true);  // discarded: not synchronized
    EXPECT_FALSE(c.is_locked.load());
    EXPECT_EQ(ls.slot_for(0)->rx_packets.load(), uint64_t{16});  // the two reports before the stop
    ls.set_stream_stopped(0, false);
    lock(true);
    EXPECT_TRUE(c.is_locked.load());
    lock(false);
    EXPECT_EQ(c.stream_interrupted.load(), 1U);

    lock(true);
    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::released);
    lock(false);
    EXPECT_EQ(c.stream_interrupted.load(), 1U);
}

// Milan v1.3 Table 5.6: an input whose talker goes is interrupted, even when the data plane reports its
// last counts, the lock lost, from inside the hook that tells it the stream is gone.
TEST(listener_offload, a_talker_lost_is_an_interruption_with_a_report_from_the_hook)
{
    auto donor = make_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    EXPECT_TRUE(ls.notify_offload_received(0, StreamInputCounts{.frames_rx = 8, .media_locked = true}, 48));
    bool flushed = false;
    ls.set_on_input_changed([&ls, &flushed](uint16_t const index, ListenerStreams::InputState const& state) {
        if (state.stream_id == 0) {
            flushed = ls.notify_offload_received(index, StreamInputCounts{.frames_rx = 2, .media_locked = false}, 12);
        }
    });
    ls.on_listener_disconnected(0, sm::TimePoint{}, StreamInputLoss::talker_lost);
    EXPECT_TRUE(flushed);
    auto const& c = ls.slot_for(0)->counters;
    EXPECT_EQ(c.stream_interrupted.load(), 1U);
    EXPECT_EQ(c.media_unlocked.load(), 1U);
    EXPECT_EQ(c.frames_rx.load(), 10U);
    ls.set_on_input_changed({});
}

// Two parts of an entity follow the inputs, each in its own place: both are told of a change, and clearing one place
// leaves the other.
TEST(listener_input_state, each_place_of_the_input_hook_is_told_and_cleared_alone)
{
    auto donor = make_donor();
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    std::array<std::vector<uint64_t>, ListenerStreams::INPUT_CHANGED_CONSUMERS> told{};
    for (size_t place = 0; place < told.size(); ++place) {
        ls.set_on_input_changed(
            [&told, place](uint16_t, ListenerStreams::InputState const& state) { told.at(place).push_back(state.stream_id); },
            place);
    }
    ls.set_on_input_changed([](uint16_t, ListenerStreams::InputState const&) {}, told.size());  // no such place: ignored
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    EXPECT_TRUE(told[0] == std::vector<uint64_t>{STREAM_1.to_uint64()} && told[1] == told[0]);
    ls.set_on_input_changed({}, 0);
    ls.on_listener_connected(0, STREAM_2, GROUP, sm::TimePoint{});
    EXPECT_EQ(told[0].size(), size_t{1});
    EXPECT_TRUE(told[1].size() == 2 && told[1][1] == STREAM_2.to_uint64());
    ls.set_on_input_changed({}, 1);
}

// A BIND_RX that moves a bound input to another stream, without an unbind, starts its sequence
// again (Milan v1.3 Section 5.3.8.10); the same stream bound again continues it.
TEST(listener_counters, a_rebind_to_another_stream_counts_no_sequence_mismatch)
{
    auto donor = make_connected_donor(kAm824Id, kAafId);
    std::atomic<int64_t> const gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(audio_specs()[1]).has_value());
    auto* const slot = ls.slot_for(1);
    auto const frame = [slot](uint8_t const seq) {
        tally_stream_input_packet(slot->counters, seq, 0, false, false, false, true, 0, false, 0, 5'000, 48'000);
    };
    auto const first = ieee::Eui64{}.from_uint64(0x0200000000000101ULL);
    auto const second = ieee::Eui64{}.from_uint64(0x0200000000000102ULL);
    ls.on_listener_connected(1, first, kAafGroup, net::read_told_time());
    frame(36);
    frame(37);
    ls.on_listener_connected(1, second, kAafGroup, net::read_told_time());
    frame(200);
    EXPECT_EQ(slot->counters.seq_num_mismatch.load(), 0U);
    ls.on_listener_connected(1, second, kAafGroup, net::read_told_time());
    frame(202);
    EXPECT_EQ(slot->counters.seq_num_mismatch.load(), 1U);
}

//
// A stream input hands its channels on by a table (Milan v1.3 5.3.10.1)
//

namespace {

/// A table of eight channels: channel k from @p from[k].
auto sources_of(std::array<uint8_t, 8> const& from) -> InputChannelSources
{
    auto sources = no_channel_sources();
    std::ranges::copy(from, sources.begin());
    return sources;
}

constexpr uint8_t NONE = NO_SOURCE_CHANNEL;

/// The value aaf_frame_of_word() gives channel @p ch.
constexpr auto level_of(size_t const ch) noexcept -> float
{
    return static_cast<float>(ch + 1) / 16.0F;
}

}  // namespace

TEST(listener_routes, an_input_hands_its_channels_on_as_they_are_until_a_table_says_otherwise)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_FALSE(ls.channel_sources(0).has_value());
    // A table of each channel from itself is the same thing, and is not followed as a table.
    ls.set_channel_sources(0, sources_of({0, 1, 2, 3, 4, 5, 6, 7}));
    EXPECT_FALSE(ls.channel_sources(0).has_value());
    // Any other is kept and followed.
    auto const swapped = sources_of({1, 0, 2, 3, 4, 5, 6, 7});
    ls.set_channel_sources(0, swapped);
    EXPECT_TRUE(ls.channel_sources(0) == swapped);
    ls.set_channel_sources(0, sources_of({0, 1, 2, 3, 4, 5, 6, NONE}));
    EXPECT_TRUE(ls.channel_sources(0).has_value());
    // An input that is not open has no width to compare over: its table is followed as given.
    ls.set_channel_sources(3, sources_of({0, 1, 2, 3, 4, 5, 6, 7}));
    EXPECT_TRUE(ls.channel_sources(3).has_value());
    // An index past the inputs there can be changes nothing and reports nothing.
    ls.set_channel_sources(static_cast<uint16_t>(MAX_ENTITY_STREAMS), swapped);
    EXPECT_FALSE(ls.channel_sources(static_cast<uint16_t>(MAX_ENTITY_STREAMS)).has_value());
}

TEST(listener_routes, the_consumers_of_an_aaf_input_are_handed_each_channel_from_the_one_its_table_names)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    HeardChannels heard{};
    std::vector<uint8_t> order;
    ls.set_consume(0, [&heard, &order](uint8_t ch, std::span<float const> samples, uint64_t pts, uint64_t period) {
        heard.consumer()(ch, samples, pts, period);
        order.push_back(ch);
    });

    // Channel 0 from channel 7, channel 1 from none, channels 2 and 3 both from channel 0.
    std::array<uint8_t, 8> const from{7, NONE, 0, 0, 4, 5, 6, 1};
    ls.set_channel_sources(0, sources_of(from));
    ls.on_stream_rx_frame(aaf_frame_of_word(AAF_96K_INT32_8CH), FORMAT_NOW);
    EXPECT_EQ(heard.total(), 8);                                           // every channel of the input once, mapped or not
    EXPECT_TRUE((order == std::vector<uint8_t>{0, 1, 2, 3, 4, 5, 6, 7}));  // and in the input's order
    for (size_t ch = 0; ch < 8; ++ch) {
        float const expected = from.at(ch) == NONE ? 0.0F : level_of(from.at(ch));
        EXPECT_EQ(heard.lanes.at(ch).size(), size_t{12});
        EXPECT_EQ(heard.lanes.at(ch).front(), expected);
        EXPECT_EQ(heard.lanes.at(ch).back(), expected);
    }
    EXPECT_EQ(ls.slot_for(0)->rx_packets.load(), uint64_t{1});
    EXPECT_EQ(ls.slot_for(0)->rx_samples.load(), uint64_t{12});

    // A narrower stream: a table entry that names a channel it does not carry gives silence.
    EXPECT_TRUE(ls.set_stream_format(0, aaf_96k_of(2)));
    ls.set_channel_sources(0, sources_of({1, 0, 5, NONE, NONE, NONE, NONE, NONE}));
    ls.on_stream_rx_frame(aaf_frame_of_word(aaf_96k_of(2)), FORMAT_NOW);
    EXPECT_EQ(heard.total(), 16);
    EXPECT_EQ(heard.lanes.at(0).front(), level_of(1));
    EXPECT_EQ(heard.lanes.at(1).front(), level_of(0));
    for (size_t ch = 2; ch < 8; ++ch) {
        EXPECT_EQ(heard.lanes.at(ch).front(), 0.0F);
    }
    EXPECT_EQ(ls.slot_for(0)->rx_packets.load(), uint64_t{2});
}

TEST(listener_routes, the_raw_sink_of_an_aaf_input_is_handed_frames_by_the_table)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    KeepingSink sink{};
    ListenerStreams ls{1'000'000, donor->components(), gptp, &sink};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});

    std::array<uint8_t, 8> const from{7, NONE, 0, 0, 4, 5, 6, 1};
    ls.set_channel_sources(0, sources_of(from));
    auto const wire = aaf_frame_of_word(AAF_96K_INT32_8CH);
    ls.on_stream_rx_frame(wire, FORMAT_NOW);
    EXPECT_EQ(sink.calls, 1);
    EXPECT_EQ(sink.last.size(), size_t{12} * 8 * 4);
    auto const audio = std::span{wire}.subspan(avtp::AafPdu::HEADER_LENGTH);
    for (size_t frame = 0; frame < 12; ++frame) {
        for (size_t ch = 0; ch < 8; ++ch) {
            auto const handed = std::span{sink.last}.subspan(((frame * 8) + ch) * 4, 4);
            if (from.at(ch) == NONE) {
                EXPECT_TRUE(std::ranges::all_of(handed, [](uint8_t octet) { return octet == 0; }));
            } else {
                EXPECT_TRUE(std::ranges::equal(handed, audio.subspan(((frame * 8) + from.at(ch)) * 4, 4)));
            }
        }
    }

    // Back to each channel from itself: the payload goes on untouched.
    ls.set_channel_sources(0, sources_of({0, 1, 2, 3, 4, 5, 6, 7}));
    ls.on_stream_rx_frame(wire, FORMAT_NOW);
    EXPECT_EQ(sink.calls, 2);
    EXPECT_TRUE(std::ranges::equal(sink.last, audio));
}

namespace {

/// One AM824 AVTPDU for STREAM_1 of six data blocks of eight channels, channel ch at (ch + 1) / 16.
auto am824_frame() -> std::vector<uint8_t>
{
    avtp::Am824StreamOutputContext talker{tsn::StreamId{}, avtp::Am824SampleRate::rate_48_khz, 8, 0};
    avtp::Am824Pdu pdu{};
    pdu.init(tsn::StreamId{}, 8, avtp::Am824SampleRate::rate_48_khz);
    std::vector<uint8_t> frame(avtp::Am824Pdu::HEADER_LENGTH + (size_t{6} * 8 * 4), 0);
    auto const payload = std::span<uint8_t>{frame}.subspan(avtp::Am824Pdu::HEADER_LENGTH);
    auto const fill = [](uint8_t ch, std::span<float> lane) { std::ranges::fill(lane, level_of(ch)); };
    EXPECT_EQ(avtp::am824_serialize_mbla(talker, pdu, payload, 6, FORMAT_NOW + avtp::Nanoseconds{2'000'000}, fill), payload.size());
    span_store(std::span<uint8_t>{frame}.first(avtp::Am824Pdu::HEADER_LENGTH), pdu);
    span_copy(std::span<uint8_t>{frame}.subspan(4, 8), make_const_span(STREAM_1));
    return frame;
}

auto am824_spec() -> StreamSpec
{
    StreamSpec spec{};
    spec.index = 0;
    spec.format_word = AM824_48K_8CH;
    spec.format = decode_stream_format(AM824_48K_8CH);
    return spec;
}

}  // namespace

TEST(listener_routes, an_am824_input_follows_its_table_towards_its_consumers_and_its_raw_sink)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    KeepingSink sink{};
    ListenerStreams ls{1'000'000, donor->components(), gptp, &sink};
    EXPECT_TRUE(ls.open_stream(am824_spec()).has_value());
    ls.on_listener_connected(0, STREAM_1, GROUP, sm::TimePoint{});
    HeardChannels heard{};
    ls.set_consume(0, heard.consumer());

    // As they are first: the sink gets the wire's quadlets.
    auto const wire = am824_frame();
    auto const audio = std::span{wire}.subspan(avtp::Am824Pdu::HEADER_LENGTH);
    ls.on_stream_rx_frame(wire, FORMAT_NOW);
    EXPECT_TRUE(std::ranges::equal(sink.last, audio));
    EXPECT_EQ(heard.lanes.at(3).front(), level_of(3));

    std::array<uint8_t, 8> const from{2, 2, NONE, 0, 4, 5, 6, 7};
    ls.set_channel_sources(0, sources_of(from));
    ls.on_stream_rx_frame(wire, FORMAT_NOW);
    EXPECT_EQ(heard.total(), 16);
    EXPECT_EQ(sink.calls, 2);
    EXPECT_EQ(sink.last.size(), audio.size());
    std::array<uint8_t, 4> const silent_quadlet{0x40, 0x00, 0x00, 0x00};  // an MBLA label over a zero sample
    for (size_t ch = 0; ch < 8; ++ch) {
        EXPECT_EQ(heard.lanes.at(ch).size(), size_t{6});
        EXPECT_EQ(heard.lanes.at(ch).front(), from.at(ch) == NONE ? 0.0F : level_of(from.at(ch)));
        auto const handed = std::span{sink.last}.subspan(((size_t{5} * 8) + ch) * 4, 4);  // the last data block
        auto const expected =
            from.at(ch) == NONE ? std::span<uint8_t const>{silent_quadlet} : audio.subspan(((size_t{5} * 8) + from.at(ch)) * 4, 4);
        EXPECT_TRUE(std::ranges::equal(handed, expected));
    }
    EXPECT_EQ(ls.slot_for(0)->rx_packets.load(), uint64_t{2});
    EXPECT_EQ(ls.slot_for(0)->rx_samples.load(), uint64_t{12});
}

TEST(listener_routes, the_table_is_kept_by_stream_index_and_outlives_the_slots)
{
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    auto const table = sources_of({1, 0, 2, 3, 4, 5, 6, 7});
    ls.set_channel_sources(0, table);
    ls.close_rx();
    EXPECT_TRUE(ls.open_stream(make_aaf_spec(0)).has_value());
    EXPECT_TRUE(ls.channel_sources(0) == table);
}

// A listener given no count of the wake reads the wake it is told: none before the first, then the
// latest, in the bare form too.
TEST(listener_wake_time, a_listener_reads_the_wake_it_is_told)
{
    using statusbar::avb_entity::MediaGptpClock;
    auto donor = make_donor();
    ListenerStreams ls{1'000'000, donor->components(), nullptr};
    EXPECT_FALSE(ls.last_gptp_wake().has_value());
    EXPECT_EQ(ls.current_gptp_ns(), 0);
    ls.tell_gptp_wake(MediaGptpClock::from_ns(40'000'125'000));
    EXPECT_TRUE(ls.last_gptp_wake() == MediaGptpClock::from_ns(40'000'125'000));
    EXPECT_EQ(ls.current_gptp_ns(), 40'000'125'000);
}

// One made with the entity's count reads that count, as before, until it is first told a wake.
TEST(listener_wake_time, a_listener_made_with_a_count_reads_it_until_it_is_told)
{
    using statusbar::avb_entity::MediaGptpClock;
    auto donor = make_donor();
    std::atomic<int64_t> gptp{0};
    ListenerStreams ls{1'000'000, donor->components(), gptp, nullptr};
    EXPECT_FALSE(ls.last_gptp_wake().has_value());
    gptp.store(40'000'125'000);
    EXPECT_EQ(ls.current_gptp_ns(), 40'000'125'000);
    ls.tell_gptp_wake(MediaGptpClock::from_ns(50'000'000'000));
    gptp.store(40'000'250'000);
    EXPECT_EQ(ls.current_gptp_ns(), 50'000'000'000);
}

// The setter that takes the presentation offset as a length of time sizes every input's margin
// histogram as the one that takes a count does.
TEST(listener_presentation_offset, the_typed_setter_sizes_the_histograms_as_the_counted_one_does)
{
    WiredSink typed;
    WiredSink counted;
    EXPECT_TRUE(typed.ls.set_presentation_offset(std::chrono::milliseconds{2}).has_value());
    counted.ls.set_presentation_offset_ns(2'000'000);
    auto const& a = typed.ls.slot_for(0)->counters.margin_histogram.config();
    auto const& b = counted.ls.slot_for(0)->counters.margin_histogram.config();
    EXPECT_TRUE((a.low_ns == b.low_ns) && (a.high_ns == b.high_ns) && (a.bin_width_ns == b.bin_width_ns));
    // [-offset/2, +1.5 offset) in 128 bins.
    EXPECT_EQ(a.low_ns, int64_t{-1'000'000});
    EXPECT_EQ(a.high_ns, int64_t{3'000'000});
    EXPECT_EQ(a.bin_width_ns, int64_t{31'250});
}

// An offset below zero is no presentation offset: refused, and the histograms stay as they were.
TEST(listener_presentation_offset, an_offset_below_zero_is_refused_and_changes_nothing)
{
    WiredSink sink;
    EXPECT_TRUE(sink.ls.set_presentation_offset(std::chrono::milliseconds{4}).has_value());
    auto const refused = sink.ls.set_presentation_offset(realtime::Nanoseconds{-1});
    EXPECT_TRUE((!refused.has_value()) && (refused.error() == std::errc::result_out_of_range));
    EXPECT_EQ(sink.ls.slot_for(0)->counters.margin_histogram.config().low_ns, int64_t{-2'000'000});
    EXPECT_TRUE(sink.ls.set_presentation_offset(realtime::Nanoseconds::zero()).has_value());
    EXPECT_EQ(sink.ls.slot_for(0)->counters.margin_histogram.config().low_ns, int64_t{0});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_listener_streams_test)
