// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The tones entity is the audio entity, as far as anything on the network can tell.
//
// A device with no codec runs AvbEntityTones where a Linux host runs AvbEntityAudioIO; given the
// same model, examples/audio-tones-aaf.json, they are to be one entity to a controller, a bridge
// and a listener. These tests make both from the same configuration, drive both through the same
// sequence on synthetic time and test ports, and compare, octet for octet, what each answers and
// sends: every descriptor, the controls, the entity and stream commands, ADP, ACMP, MSRP and MVRP,
// and the stream AVTPDUs. The audio entity runs with media_lock_to_gptp, the one setting of its own
// that changes what it sends: its media clock is then gPTP time, as the tones entity's always is.
//
// A difference the tests allow is named where it is allowed, with its reason; any other fails.

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_acmp_pdu.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io.hpp"
#include "statusbar/avb_entity/avb_entity_tones.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_data.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <span>
#include <string>
#include <string_view>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;
using statusbar::ieee::Eui48;
using statusbar::ieee::Eui64;
using TimePoint = sm::TimePoint;

namespace {

constexpr Eui64 ENTITY_ID{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x51};
constexpr Eui48 MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x51};
constexpr Eui64 CONTROLLER{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
constexpr Eui64 TALKER_ID{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x61};

using Bytes = std::vector<uint8_t>;

/// The reactor's clock for an entity started in a test: deterministic, 1 ms a read.
struct FakeClock
{
    std::atomic<int64_t>* now_ns;
    auto operator()() noexcept -> int64_t { return now_ns->fetch_add(1'000'000LL); }
};

auto load_file(std::filesystem::path const& path) -> Bytes
{
    std::ifstream in(path, std::ios::binary);
    return Bytes{std::istreambuf_iterator<char>(in), {}};
}

auto tones_blob() -> Bytes
{
    return load_file(statusbar::test::functional_test_data(__FILE__, "testdata/entity_audio_tones_aaf.bin"));
}

auto ns_of(TimePoint const t) -> int64_t
{
    return std::chrono::duration_cast<std::chrono::nanoseconds>(t.time_since_epoch()).count();
}

auto raw_of(TimePoint const t) -> realtime::MonotonicRawClock::time_point
{
    return realtime::MonotonicRawClock::time_point{t.time_since_epoch()};
}

/// The configuration both entities are made from: the packaged audio-tones-aaf kind's, on an
/// interface that does not exist (the net handlers send to taps, the stream port is a test port),
/// with static stream addresses (MAAP needs a socket), no host sensor files and no saved state.
/// @p gated: the talker sends only to a connected, registered listener (the kind's own setting).
auto entity_config(bool const gated = true) -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig c{};
    c.entity_id = ENTITY_ID;
    c.interface_name = "no-such-interface";
    c.interface_mac = MAC;
    c.descriptor_storage_blob = tones_blob();
    c.milan = true;
    c.atdecc_profile = "milan13-shared-acquire";
    c.gate_talker_on_listener = gated;
    c.stream_address_mode = "static";
    c.stream_shaping = "none";
    c.vlan_id = 2;
    c.media_lock_to_gptp = true;
    c.sensors_hwmon.clear();
    c.sensors_cpu_times.clear();
    return c;
}

/// What an entity sent, as the wire would carry it.
struct Wire
{
    std::vector<Bytes> atdecc;
    std::vector<Bytes> msrp;
    std::vector<Bytes> mvrp;
    std::vector<Bytes> stream;
    /// The calls the stream port was given after each wake: flushes, cycles begun and ended. On a
    /// network port a flush is when the frames leave, so these count as what goes on the wire.
    std::vector<Bytes> port_calls;
};

/// One entity under test, of type @p Entity, driven as a controller, a bridge and a media timer would.
template <typename Entity>
class Side
{
  public:
    explicit Side(AvbEntityAudioIOConfig c)
        : entity_{std::move(*Entity::create(std::move(c)))}
    {
        EXPECT_TRUE(entity_->kit().stream_port(0).open_test({.hardware_address = MAC}).has_value());
        entity_->components().adp_advertiser.set_random_delay(
            [](std::chrono::milliseconds) { return std::chrono::milliseconds{0}; });
    }

    /// Start, and take every frame the net handlers send from here on.
    void start(TimePoint const now)
    {
        EXPECT_TRUE(entity_->start(reactor_, now).has_value());
        auto* handlers = entity_->net_handlers();
        handlers->atdecc_handler().set_send_tap([this](Eui48 const&, std::span<uint8_t const> f) { return keep(wire.atdecc, f); });
        handlers->msrp_handler().set_send_tap([this](Eui48 const&, std::span<uint8_t const> f) { return keep(wire.msrp, f); });
        handlers->mvrp_handler().set_send_tap([this](Eui48 const&, std::span<uint8_t const> f) { return keep(wire.mvrp, f); });
    }

    /// Link up, then a grandmaster: the entity Ready.
    void up(TimePoint const now)
    {
        entity_->on_link_up(now);
        entity_->on_gptp_announce(now + std::chrono::milliseconds{10}, true);
    }

    /// One control-plane cycle at @p now: the entity told the time, the protocol timers run.
    void cycle(TimePoint const now)
    {
        entity_->tell_cycle_time(ns_of(now), raw_of(now));
        entity_->components().msrp_handler.tick(now);
        entity_->components().mvrp_handler.tick(now);
        entity_->net_handlers()->atdecc_handler().tick(ns_of(now));
        entity_->end_cycle(ns_of(now));
    }

    /// The AEM command @p command with @p body from CONTROLLER: the status and the response's data.
    auto aem(uint16_t const command, Bytes const& body) -> Bytes
    {
        atdecc::AemDu header{};
        header.init_command(command, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
        header.controller_entity_id = CONTROLLER;
        std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
        auto const result = entity_->components().aem_handler.handle_command(header, body, out);
        Bytes answer{result.status};
        answer.insert(answer.end(), out.begin(), out.begin() + static_cast<std::ptrdiff_t>(result.size));
        return answer;
    }

    /// ACMP PDU @p pdu off the wire at @p now.
    void acmp(atdecc::AcmpCommandResponse const& pdu, TimePoint const now)
    {
        std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
        auto const frame = atdecc::acmp_serialize_2016(pdu, buf);
        entity_->net_handlers()->atdecc_handler().dispatch_frame(ns_of(now), Eui48{0x02, 0, 0, 0, 0, 0x09}, frame);
    }

    /// ATDECC frame @p frame off the wire at @p now.
    void atdecc(std::span<uint8_t const> const frame, TimePoint const now)
    {
        entity_->net_handlers()->atdecc_handler().dispatch_frame(ns_of(now), Eui48{0x02, 0, 0, 0, 0, 0x0A}, frame);
    }

    /// MSRP packet @p packet from the bridge at @p now.
    void msrp(std::span<uint8_t const> const packet, TimePoint const now)
    {
        entity_->components().msrp_handler.receive_packet(packet, now);
    }

    /// One media timer wake at gPTP time @p now, and the stream frames it sent.
    void media(TimePoint const now)
    {
        entity_->process_audio(now, raw_of(now));
        auto* port = entity_->kit().stream_port(0).test_port();
        while (auto tx = port->pop_tx()) {
            wire.stream.emplace_back(tx->frame.begin(), tx->frame.end());
        }
        wire.port_calls.push_back(Bytes{
            static_cast<uint8_t>(port->tx_flushes()),
            static_cast<uint8_t>(port->cycles_begun()),
            static_cast<uint8_t>(port->cycles_ended())});
    }

    void stop(TimePoint const now) { EXPECT_TRUE(entity_->stop(now).has_value()); }

    auto operator->() -> Entity* { return entity_.get(); }

    Wire wire{};

  private:
    static auto keep(std::vector<Bytes>& into, std::span<uint8_t const> const frame) -> bool
    {
        into.emplace_back(frame.begin(), frame.end());
        return true;
    }

    itc::StopToken stop_{};
    std::atomic<int64_t> now_ns_{1};
    net::MessageReactor reactor_{stop_, FakeClock{&now_ns_}, 5};
    typename decltype(Entity::create(AvbEntityAudioIOConfig{}))::value_type entity_;
};

/// The Pi's entity and the tones entity, made from one configuration and driven alike.
struct Both
{
    explicit Both(bool const gated = true)
        : io{entity_config(gated)}
        , tones{entity_config(gated)}
    {}

    template <typename Fn>
    void each(Fn&& fn)
    {
        fn(io);
        fn(tones);
    }

    /// Both started and brought up at @p at.
    void bring_up(TimePoint const at)
    {
        io.start(at);
        tones.start(at);
        io.up(at + std::chrono::milliseconds{100});
        tones.up(at + std::chrono::milliseconds{100});
    }

    Side<AvbEntityAudioIO> io;
    Side<AvbEntityTones> tones;
};

/// The first place @p a and @p b differ, printed under @p what; true when they do not.
auto same(std::string_view const what, Bytes const& a, Bytes const& b) -> bool
{
    if (a == b) {
        return true;
    }
    auto const [at_a, at_b] = std::ranges::mismatch(a, b);
    auto const at = static_cast<size_t>(at_a - a.begin());
    std::fprintf(
        stderr,
        "  %.*s: %zu octets vs %zu, first difference at %zu (%02x vs %02x)\n",
        static_cast<int>(what.size()),
        what.data(),
        a.size(),
        b.size(),
        at,
        at_a != a.end() ? *at_a : 0U,
        at_b != b.end() ? *at_b : 0U);
    return false;
}

/// Whether two captures hold the same frames, the first difference printed.
auto same_frames(std::string_view const what, std::vector<Bytes> const& a, std::vector<Bytes> const& b) -> bool
{
    if (a.size() != b.size()) {
        std::fprintf(stderr, "  %.*s: %zu frames vs %zu\n", static_cast<int>(what.size()), what.data(), a.size(), b.size());
        return false;
    }
    for (size_t i = 0; i < a.size(); ++i) {
        if (!same(std::string{what} + " frame " + std::to_string(i), a[i], b[i])) {
            return false;
        }
    }
    return true;
}

/// Big-endian octets of @p values, the fields of an AEM command's body.
auto body(std::initializer_list<uint16_t> const values) -> Bytes
{
    Bytes out;
    for (uint16_t const v : values) {
        out.push_back(static_cast<uint8_t>(v >> 8U));
        out.push_back(static_cast<uint8_t>(v & 0xFFU));
    }
    return out;
}

/// Every (type, index) of configuration 0 of the tones model.
auto descriptors() -> std::vector<std::pair<uint16_t, uint16_t>>
{
    auto const blob = tones_blob();
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{blob});
    std::vector<std::pair<uint16_t, uint16_t>> all;
    for (uint16_t type = 0; type < 0x0040; ++type) {
        storage->for_each_descriptor(type, [&all, type](uint16_t const config_index, uint16_t const index, auto) {
            if (config_index == 0 || type == atdecc::aem::DESCRIPTOR_ENTITY) {
                all.emplace_back(type, index);
            }
        });
    }
    return all;
}

/// The descriptors of @p type of the tones model.
auto of_type(uint16_t const type) -> std::vector<uint16_t>
{
    std::vector<uint16_t> indexes;
    for (auto const& [t, index] : descriptors()) {
        if (t == type) {
            indexes.push_back(index);
        }
    }
    return indexes;
}

/// A controller's ACMP command.
auto acmp_command(uint8_t const type, Eui64 const& talker, uint16_t const source, Eui64 const& listener, uint16_t const sink)
    -> atdecc::AcmpCommandResponse
{
    atdecc::AcmpCommandResponse cmd{};
    cmd.init_command(type);
    cmd.controller_entity_id = CONTROLLER;
    cmd.talker_entity_id = talker;
    cmd.talker_unique_id = source;
    cmd.listener_entity_id = listener;
    cmd.listener_unique_id = sink;
    cmd.sequence_id = 7;
    return cmd;
}

/// The values a SET_CONTROL of @p octets of value tries: for a float (a tone's frequency in hertz or
/// its gain in dBFS) the edges of what a tone can play at 96 kHz and past them, for an octet (a
/// mute, IDENTIFY) both of the two it takes and two it does not, and for the readings' arrays a few
/// patterns.
auto edge_values(size_t const octets) -> std::vector<Bytes>
{
    auto const of_float = [](float const f) {
        auto const bits = std::bit_cast<uint32_t>(f);
        return Bytes{
            static_cast<uint8_t>(bits >> 24U),
            static_cast<uint8_t>(bits >> 16U),
            static_cast<uint8_t>(bits >> 8U),
            static_cast<uint8_t>(bits)};
    };
    if (octets == 4) {
        std::vector<Bytes> values;
        for (float const f : {0.0F, 1.0F, 1001.5F, 20000.0F, 30000.0F, 47999.0F, 48000.0F, -200.0F, -60.0F, -0.5F, 0.5F}) {
            values.push_back(of_float(f));
        }
        return values;
    }
    if (octets == 1) {
        return {Bytes{0}, Bytes{255}, Bytes{1}, Bytes{254}};
    }
    return {Bytes(octets, 0), Bytes(octets, 0xFF), Bytes(octets, 0x12)};
}

/// A controller's CONNECT_RX_COMMAND @p cmd to @p listener at @p now, and the ACMP between it and
/// @p talker carried both ways until neither has more to say.
template <typename Listener>
void bind(Side<Listener>& listener, Side<AvbEntityTones>& talker, atdecc::AcmpCommandResponse const& cmd, TimePoint const now)
{
    size_t heard_by_talker = listener.wire.atdecc.size();
    size_t heard_by_listener = talker.wire.atdecc.size();
    listener.acmp(cmd, now);
    for (int round = 0; round < 4; ++round) {
        for (; heard_by_talker < listener.wire.atdecc.size(); ++heard_by_talker) {
            talker.atdecc(listener.wire.atdecc[heard_by_talker], now);
        }
        for (; heard_by_listener < talker.wire.atdecc.size(); ++heard_by_listener) {
            listener.atdecc(talker.wire.atdecc[heard_by_listener], now);
        }
    }
}

constexpr TimePoint START{std::chrono::seconds{1}};

}  // namespace

// READ_DESCRIPTOR of every descriptor of the model answers the same octets: the blob as served, with
// the entity's own fields patched in (the ENTITY's identity, the AVB_INTERFACE's gPTP state, the
// current formats and names).
// What start() makes is in the entity's memory map once it is started: here each interface's control
// plane (a bridge's talker transit times too, which the tones entity has none of). A created entity's
// map has no control plane (the map tool's).
TEST(tones_equivalence, a_started_entitys_map_shows_what_start_made)
{
    Both both;
    auto const has = [](nanoavb::MemoryMap const& map, std::string_view const name) {
        return std::ranges::any_of(map.parts(), [name](nanoavb::MemoryPart const& part) {
            return part.path.ends_with(name) && part.heap && part.bytes > 0;
        });
    };
    nanoavb::MemoryMap created;
    both.tones->map_memory(created);
    EXPECT_FALSE(has(created, "control plane of interface 0"));
    both.bring_up(START);
    nanoavb::MemoryMap started;
    both.tones->map_memory(started);
    EXPECT_TRUE(has(started, "control plane of interface 0"));
}

TEST(tones_equivalence, every_descriptor_reads_the_same)
{
    Both both;
    both.bring_up(START);
    auto const all = descriptors();
    EXPECT_TRUE(all.size() > 40);
    for (auto const& [type, index] : all) {
        auto const command = body({0, 0, type, index});
        EXPECT_TRUE(same(
            "READ_DESCRIPTOR " + std::to_string(type) + "/" + std::to_string(index),
            both.io.aem(atdecc::AEM_COMMAND_READ_DESCRIPTOR, command),
            both.tones.aem(atdecc::AEM_COMMAND_READ_DESCRIPTOR, command)));
    }
}

// The entity's state as a controller reads it: the configuration, stream info and formats, counters,
// the AVB interface's gPTP information and AS path, clock sources, sampling rates, names and the
// dynamic audio map.
TEST(tones_equivalence, the_entity_and_stream_commands_answer_the_same)
{
    namespace aem = atdecc::aem;
    Both both;
    both.bring_up(START);
    std::vector<std::pair<uint16_t, Bytes>> commands{
        {atdecc::AEM_COMMAND_GET_CONFIGURATION, body({0, 0})},
        {atdecc::AEM_COMMAND_GET_AVB_INFO, body({aem::DESCRIPTOR_AVB_INTERFACE, 0})},
        {atdecc::AEM_COMMAND_GET_AS_PATH, body({0, 0})},
        {atdecc::AEM_COMMAND_GET_COUNTERS, body({aem::DESCRIPTOR_ENTITY, 0})},
        {atdecc::AEM_COMMAND_GET_COUNTERS, body({aem::DESCRIPTOR_AVB_INTERFACE, 0})},
        {atdecc::AEM_COMMAND_GET_COUNTERS, body({aem::DESCRIPTOR_CLOCK_DOMAIN, 0})},
        {atdecc::AEM_COMMAND_GET_CLOCK_SOURCE, body({aem::DESCRIPTOR_CLOCK_DOMAIN, 0})},
        {atdecc::AEM_COMMAND_GET_SAMPLING_RATE, body({aem::DESCRIPTOR_AUDIO_UNIT, 0})},
        {atdecc::AEM_COMMAND_GET_NAME, body({aem::DESCRIPTOR_ENTITY, 0, 0, 0})},
        {atdecc::AEM_COMMAND_GET_NAME, body({aem::DESCRIPTOR_ENTITY, 0, 1, 0})},
    };
    for (uint16_t const type : {aem::DESCRIPTOR_STREAM_INPUT, aem::DESCRIPTOR_STREAM_OUTPUT}) {
        for (uint16_t const index : of_type(type)) {
            commands.emplace_back(atdecc::AEM_COMMAND_GET_STREAM_INFO, body({type, index}));
            commands.emplace_back(atdecc::AEM_COMMAND_GET_STREAM_FORMAT, body({type, index}));
            commands.emplace_back(atdecc::AEM_COMMAND_GET_COUNTERS, body({type, index}));
        }
    }
    for (uint16_t const type : {aem::DESCRIPTOR_STREAM_PORT_INPUT, aem::DESCRIPTOR_STREAM_PORT_OUTPUT}) {
        for (uint16_t const index : of_type(type)) {
            commands.emplace_back(atdecc::AEM_COMMAND_GET_AUDIO_MAP, body({type, index, 0, 0}));
        }
    }
    size_t answered = 0;
    for (auto const& [command, request] : commands) {
        auto const io = both.io.aem(command, request);
        answered += io.front() == atdecc::AEM_STATUS_SUCCESS ? 1U : 0U;
        EXPECT_TRUE(same("AEM command " + std::to_string(command), io, both.tones.aem(command, request)));
    }
    EXPECT_TRUE(answered + 4 >= commands.size());
    // What decides the rate the media clock follows: the clock source in force and the one the CRF
    // input stands behind. A controller reads the first by GET_CLOCK_SOURCE from the descriptor the
    // entity keeps; the entity runs by its own copy, compared here.
    EXPECT_EQ(both.io->active_clock_source(), both.tones->active_clock_source());
    EXPECT_TRUE(
        both.io->crf_clock_source_index() ==
        both.tones->crf_clock_source_index());  // all but GET_AUDIO_MAP of the static ports and a few the entity does not keep
}

// Every control answers GET_CONTROL the same, takes a SET_CONTROL the same (a tone's frequency, gain
// and mute changed, the readings and IDENTIFY sent back as they are), refuses a value no tone can
// play the same, and reads the same after.
TEST(tones_equivalence, every_control_gets_and_sets_the_same)
{
    Both both;
    both.bring_up(START);
    auto const controls = of_type(atdecc::aem::DESCRIPTOR_CONTROL);
    EXPECT_TRUE(controls.size() >= 27);
    size_t taken = 0;
    size_t refused = 0;
    for (uint16_t const index : controls) {
        auto const get = body({atdecc::aem::DESCRIPTOR_CONTROL, index});
        auto const before = both.io.aem(atdecc::AEM_COMMAND_GET_CONTROL, get);
        EXPECT_TRUE(same("GET_CONTROL " + std::to_string(index), before, both.tones.aem(atdecc::AEM_COMMAND_GET_CONTROL, get)));
        // The values back as read, then each octet of them turned: a change, or a value refused.
        Bytes set = get;
        set.insert(set.end(), before.begin() + 1 + 4, before.end());
        EXPECT_TRUE(same(
            "SET_CONTROL as read " + std::to_string(index),
            both.io.aem(atdecc::AEM_COMMAND_SET_CONTROL, set),
            both.tones.aem(atdecc::AEM_COMMAND_SET_CONTROL, set)));
        for (auto const& value : edge_values(set.size() - 4)) {
            std::copy(value.begin(), value.end(), set.begin() + 4);
            auto const io = both.io.aem(atdecc::AEM_COMMAND_SET_CONTROL, set);
            taken += io.front() == atdecc::AEM_STATUS_SUCCESS ? 1U : 0U;
            refused += io.front() == atdecc::AEM_STATUS_BAD_ARGUMENTS ? 1U : 0U;
            EXPECT_TRUE(same("SET_CONTROL " + std::to_string(index), io, both.tones.aem(atdecc::AEM_COMMAND_SET_CONTROL, set)));
        }
        EXPECT_TRUE(same(
            "GET_CONTROL after " + std::to_string(index),
            both.io.aem(atdecc::AEM_COMMAND_GET_CONTROL, get),
            both.tones.aem(atdecc::AEM_COMMAND_GET_CONTROL, get)));
    }
    EXPECT_TRUE(taken > 0 && refused > 0);
    EXPECT_EQ(both.io->tone_control_counts().frequency, both.tones->tone_control_counts().frequency);
    EXPECT_EQ(both.io->tone_control_counts().gain, both.tones->tone_control_counts().gain);
    EXPECT_EQ(both.io->tone_control_counts().mute, both.tones->tone_control_counts().mute);
}

// ACQUIRE_ENTITY and LOCK_ENTITY under the profile that grants an acquisition, then released.
TEST(tones_equivalence, acquire_and_lock_answer_the_same)
{
    Both both;
    both.bring_up(START);
    Bytes const acquire = body({0, 0, 0, 0, 0, 0, atdecc::aem::DESCRIPTOR_ENTITY, 0});
    Bytes const release = body({0x8000, 0, 0, 0, 0, 0, atdecc::aem::DESCRIPTOR_ENTITY, 0});
    Bytes const lock = body({0, 0, 0, 0, 0, 0, atdecc::aem::DESCRIPTOR_ENTITY, 0});
    Bytes const unlock = body({0, 1, 0, 0, 0, 0, atdecc::aem::DESCRIPTOR_ENTITY, 0});
    for (auto const& [command, request] : std::vector<std::pair<uint16_t, Bytes>>{
             {atdecc::AEM_COMMAND_ACQUIRE_ENTITY, acquire},
             {atdecc::AEM_COMMAND_LOCK_ENTITY, lock},
             {atdecc::AEM_COMMAND_LOCK_ENTITY, unlock},
             {atdecc::AEM_COMMAND_ACQUIRE_ENTITY, release}}) {
        EXPECT_TRUE(
            same("AEM command " + std::to_string(command), both.io.aem(command, request), both.tones.aem(command, request)));
    }
}

// ADP: the advertisement as it stands, and every ADPDU, MVRPDU and MSRPDU sent over eight seconds of
// cycles. Allowed difference: none, by keeping inside the first LeaveAll period. Each MRP participant
// draws its leavealltimer at random, 10 to 15 s (IEEE 802.1Q 10.7.4.3 as the stack sets it), from its
// own random source, so past 10 s one entity's LeaveAll, and the declarations it brings, can fall in a
// cycle the other's does not. That is when, not what, each sends; the tests stay inside 10 s of a start.
TEST(tones_equivalence, adp_advertises_the_same)
{
    Both both;
    both.bring_up(START);
    TimePoint now = START + std::chrono::milliseconds{200};
    for (int i = 0; i < 64; ++i) {  // to 9.2 s after the start: before any leavealltimer can expire
        now += std::chrono::milliseconds{125};
        both.each([now](auto& side) { side.cycle(now); });
    }
    auto const adpdu_of = [](auto& side) {
        Bytes out(atdecc::AdpDu::LENGTH);
        span_store(std::span<uint8_t>{out}, side->components().adp_advertiser.adpdu());
        return out;
    };
    EXPECT_TRUE(!both.io.wire.atdecc.empty() && !both.io.wire.mvrp.empty() && !both.io.wire.msrp.empty());
    EXPECT_TRUE(same("ADPDU", adpdu_of(both.io), adpdu_of(both.tones)));
    EXPECT_TRUE(same_frames("ATDECC sent", both.io.wire.atdecc, both.tones.wire.atdecc));
    EXPECT_TRUE(same_frames("MVRP sent", both.io.wire.mvrp, both.tones.wire.mvrp));
    EXPECT_TRUE(same_frames("MSRP sent", both.io.wire.msrp, both.tones.wire.msrp));
}

// ACMP: each talker stream probed and connected by a controller, its state and connections read;
// each input bound to a talker; what each entity sends back and declares to the bridge.
TEST(tones_equivalence, acmp_and_srp_carry_the_same)
{
    Both both;
    both.bring_up(START);
    TimePoint now = START + std::chrono::seconds{1};
    for (uint16_t const source : of_type(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT)) {
        for (uint8_t const type :
             {atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND,
              atdecc::ACMP_MESSAGE_TYPE_GET_TX_STATE_COMMAND,
              atdecc::ACMP_MESSAGE_TYPE_GET_TX_CONNECTION_COMMAND}) {
            auto const cmd = acmp_command(type, ENTITY_ID, source, TALKER_ID, 0);
            both.each([&cmd, now](auto& side) { side.acmp(cmd, now); });
        }
    }
    for (uint16_t const sink : of_type(atdecc::aem::DESCRIPTOR_STREAM_INPUT)) {
        for (uint8_t const type : {atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, atdecc::ACMP_MESSAGE_TYPE_GET_RX_STATE_COMMAND}) {
            auto const cmd = acmp_command(type, TALKER_ID, sink, ENTITY_ID, sink);
            both.each([&cmd, now](auto& side) { side.acmp(cmd, now); });
        }
    }
    for (int i = 0; i < 40; ++i) {
        now += std::chrono::milliseconds{125};
        both.each([now](auto& side) { side.cycle(now); });
    }
    EXPECT_TRUE(both.io.wire.atdecc.size() > 10 && !both.io.wire.msrp.empty());
    EXPECT_TRUE(same_frames("ATDECC sent", both.io.wire.atdecc, both.tones.wire.atdecc));
    EXPECT_TRUE(same_frames("MSRP sent", both.io.wire.msrp, both.tones.wire.msrp));
    EXPECT_TRUE(same_frames("MVRP sent", both.io.wire.mvrp, both.tones.wire.mvrp));
}

// The stream AVTPDUs: with the gate open, 400 wakes of the media timer on both, every frame of the
// AAF and the CRF outputs the same, headers, sequence numbers, timestamps, tu and mr, and samples.
TEST(tones_equivalence, the_streams_carry_the_same_avtpdus)
{
    Both both{false};
    both.bring_up(START);
    TimePoint now = START + std::chrono::seconds{1};
    both.each([now](auto& side) { side.cycle(now); });
    for (int i = 0; i < 400; ++i) {
        now += std::chrono::microseconds{125};
        both.each([now](auto& side) { side.media(now); });
    }
    EXPECT_TRUE(both.io.wire.stream.size() > 400);
    EXPECT_TRUE(same_frames("stream AVTPDUs", both.io.wire.stream, both.tones.wire.stream));
    EXPECT_TRUE(same_frames("stream port calls", both.io.wire.port_calls, both.tones.wire.port_calls));
}

// The same frames off the wire, given to each input, count the same. Each input of kind AAF or CRF is
// bound by a controller to the matching output of a talker entity (each side has one, made alike),
// through ACMP as on a network: the listener's command to the talker and the talker's answer carried
// between them. Then the talker's frames reach the inputs of both.
TEST(tones_equivalence, the_inputs_count_the_same)
{
    Both both;
    both.bring_up(START);
    auto talker_config = entity_config(false);
    talker_config.entity_id = TALKER_ID;
    talker_config.interface_mac = Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x61};
    Side<AvbEntityTones> talker_io{talker_config};
    Side<AvbEntityTones> talker_tones{talker_config};
    for (auto* talker : {&talker_io, &talker_tones}) {
        talker->start(START);
        talker->up(START + std::chrono::milliseconds{100});
    }
    TimePoint now = START + std::chrono::seconds{1};
    for (auto const& sink : both.tones->listener_specs()) {
        auto const* const source =
            std::ranges::find(talker_io->talker_specs(), sink.format.kind, [](StreamSpec const& s) { return s.format.kind; });
        if (source == talker_io->talker_specs().end()) {
            continue;
        }
        auto const cmd =
            acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, TALKER_ID, source->index, ENTITY_ID, sink.index);
        bind(both.io, talker_io, cmd, now);
        bind(both.tones, talker_tones, cmd, now);
    }
    for (int i = 0; i < 16; ++i) {
        now += std::chrono::milliseconds{125};
        both.each([now](auto& side) { side.cycle(now); });
        talker_io.cycle(now);
        talker_tones.cycle(now);
    }
    for (int i = 0; i < 40; ++i) {
        now += std::chrono::microseconds{125};
        talker_io.media(now);
    }
    EXPECT_TRUE(talker_io.wire.stream.size() > 40);
    for (auto const& frame : talker_io.wire.stream) {
        both.each([&frame](auto& side) { (void)side->kit().stream_port(0).test_port()->inject_rx(frame); });
    }
    both.each(
        [now](auto& side) { (void)side->drain_stream_rx(realtime::GptpClock0::time_point{now.time_since_epoch()}, raw_of(now)); });
    size_t counted = 0;
    for (uint16_t const index : of_type(atdecc::aem::DESCRIPTOR_STREAM_INPUT)) {
        auto const get = body({atdecc::aem::DESCRIPTOR_STREAM_INPUT, index});
        auto const io = both.io.aem(atdecc::AEM_COMMAND_GET_COUNTERS, get);
        counted += static_cast<size_t>(std::ranges::count_if(std::span{io}.subspan(9), [](uint8_t const b) { return b != 0; }));
        EXPECT_TRUE(same("GET_COUNTERS input " + std::to_string(index), io, both.tones.aem(atdecc::AEM_COMMAND_GET_COUNTERS, get)));
        EXPECT_TRUE(same(
            "GET_STREAM_INFO input " + std::to_string(index),
            both.io.aem(atdecc::AEM_COMMAND_GET_STREAM_INFO, get),
            both.tones.aem(atdecc::AEM_COMMAND_GET_STREAM_INFO, get)));
    }
    EXPECT_TRUE(counted > 0);  // the frames were counted, not passed over
    EXPECT_TRUE(same_frames("ATDECC sent", both.io.wire.atdecc, both.tones.wire.atdecc));
    EXPECT_TRUE(same_frames("MSRP sent", both.io.wire.msrp, both.tones.wire.msrp));
}

// The streams of a talker as the gate lets them go: each talker stream connected by a controller and
// its Listener registered by the bridge, then 400 wakes of the media timer, every frame the same.
TEST(tones_equivalence, a_connected_registered_stream_carries_the_same_avtpdus)
{
    Both both;
    both.bring_up(START);
    TimePoint now = START + std::chrono::seconds{1};
    std::vector<std::vector<uint8_t>> declared;
    nanoavb::MsrpHandler<> bridge{
        statusbar::srp::msrp::MsrpConfig{}, nanoavb::MsrpCallbacks{.send_packet = [&declared](std::span<uint8_t const> p) {
            declared.emplace_back(p.begin(), p.end());
            return true;
        }}};
    for (auto const& spec : both.tones->talker_specs()) {
        auto const cmd = acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, ENTITY_ID, spec.index, TALKER_ID, 0);
        both.each([&cmd, now](auto& side) { side.acmp(cmd, now); });
        (void)bridge.listener_ready(both.tones->kit().make_talker_srp_info(spec).stream_id, now);
    }
    for (int round = 0; round < 8; ++round) {
        now += std::chrono::milliseconds{125};
        bridge.tick(now);
        for (auto const& packet : std::exchange(declared, {})) {
            both.each([&packet, now](auto& side) { side.msrp(packet, now); });
        }
        both.each([now](auto& side) { side.cycle(now); });
    }
    for (int i = 0; i < 400; ++i) {
        now += std::chrono::microseconds{125};
        both.each([now](auto& side) { side.media(now); });
    }
    EXPECT_TRUE(both.io.wire.stream.size() > 400);
    EXPECT_TRUE(same_frames("stream AVTPDUs", both.io.wire.stream, both.tones.wire.stream));
    EXPECT_TRUE(same_frames("stream port calls", both.io.wire.port_calls, both.tones.wire.port_calls));
}

// The media thread reads the output audio function, so a running entity keeps the one it has: it is
// set before the entity starts and again once it has stopped.
TEST(tones_equivalence, a_running_entity_keeps_its_output_audio_function)
{
    Both both;
    size_t told = 0;
    auto const count = [&told](std::span<float const>, size_t) { told += 1; };
    EXPECT_TRUE(both.tones->set_on_output_audio(count).has_value());
    both.bring_up(START);
    auto const refused = both.tones->set_on_output_audio({});
    EXPECT_TRUE((!refused.has_value()) && (refused.error() == std::make_error_code(std::errc::device_or_resource_busy)));
    both.tones->process_audio(START + std::chrono::seconds{1}, realtime::MonotonicRawClock::from_ns(1'000'000'000));
    EXPECT_EQ(told, size_t{1});
    EXPECT_TRUE(both.tones->stop(START + std::chrono::seconds{2}).has_value());
    EXPECT_TRUE(both.tones->set_on_output_audio({}).has_value());
}

// The media thread reads the local input as well: a running entity keeps the one it has.
TEST(tones_equivalence, a_running_entity_keeps_its_local_input)
{
    Both both;
    size_t told = 0;
    auto const count = [&told](std::span<float>, size_t) { told += 1; };
    EXPECT_TRUE(both.tones->set_local_input(count).has_value());
    both.bring_up(START);
    auto const refused = both.tones->set_local_input({});
    EXPECT_TRUE((!refused.has_value()) && (refused.error() == std::make_error_code(std::errc::device_or_resource_busy)));
    both.tones->process_audio(START + std::chrono::seconds{1}, realtime::MonotonicRawClock::from_ns(1'000'000'000));
    EXPECT_EQ(told, size_t{1});
    EXPECT_TRUE(both.tones->stop(START + std::chrono::seconds{2}).has_value());
    EXPECT_TRUE(both.tones->set_local_input({}).has_value());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_tones_equivalence_functional_test)
