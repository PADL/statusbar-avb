// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The talker addresses of the entities built on AvbEntityHost outside the
/// kit (AvbEntityAm824IO, AvbEntityStereoIO): MAAP by default, as Milan v1.3
/// 4.3.3.1 has a talker take them, "static" on request. Each entity starts on
/// an interface that does not exist, so a MAAP socket never opens: the test
/// takes the handler the set-up made in place of the reactor port and drives
/// it, and without that the start fails.

#include "statusbar/avb_entity/avb_entity_host_addresses.hpp"

#include "statusbar/atdecc/atdecc_acmp_pdu.hpp"
#include "statusbar/avb_entity/avb_entity_am824_io.hpp"
#include "statusbar/avb_entity/avb_entity_stereo_io.hpp"
#include "statusbar/avtp/avtp_maap_handler.hpp"
#include "statusbar/buffer/stream_utils.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <span>
#include <string>
#include <system_error>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;
using namespace statusbar::ieee;

namespace {

constexpr int64_t SEC = 1'000'000'000;
constexpr auto RAW_NOW = realtime::MonotonicRawClock::from_ns(SEC);
constexpr char const* NO_INTERFACE = "no-such-interface-0";
Eui48 const STATIC_MAC{0x71, 0xB3, 0xD5, 0xED, 0xCF, 0xF1};

struct FakeClock
{
    std::atomic<int64_t>* now_ns;
    auto operator()() noexcept -> int64_t { return now_ns->fetch_add(1'000'000LL); }
};

/// A reactor on a clock nobody reads, for an entity's start().
struct Reactor
{
    itc::StopToken stop{};
    std::atomic<int64_t> now_ns{1};
    net::MessageReactor reactor{stop, FakeClock{&now_ns}, 5};
};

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

/// An AM824 I/O entity in @p mode, its talker ungated so that only the address decides.
auto am824_io(std::string mode) -> std::unique_ptr<AvbEntityAm824IO>
{
    AvbEntityAm824IOConfig config{};
    config.entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    config.entity_model_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    config.descriptor_storage_blob = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "simple2.bin");
    config.interface_name = NO_INTERFACE;
    config.talker_dest_mac = STATIC_MAC;
    config.stream_address_mode = std::move(mode);
    config.gate_talker_on_listener = false;
    config.stream_rx_rt_timer = false;
    auto made = AvbEntityAm824IO::create(std::move(config));
    return made ? std::move(*made) : nullptr;
}

/// A stereo I/O entity in @p mode, its talker ungated so that only the address decides.
auto stereo_io(std::string mode) -> std::unique_ptr<AvbEntityStereoIO>
{
    AvbEntityStereoIOConfig config{};
    config.entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    config.entity_model_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    config.interface_name = NO_INTERFACE;
    config.talker_dest_mac = STATIC_MAC;
    config.stream_address_mode = std::move(mode);
    config.gate_talker_on_listener = false;
    config.stream_rx_rt_timer = false;
    return std::make_unique<AvbEntityStereoIO>(std::move(config));
}

/// A CONNECT_TX_COMMAND for the entity's talker stream 0.
template <typename Entity>
auto connect_tx(Entity& entity) -> atdecc::AcmpCommandResponse
{
    atdecc::AcmpCommandResponse cmd{};
    cmd.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    cmd.talker_entity_id = entity.components().acmp_talker.entity_id();
    cmd.talker_unique_id = 0;
    cmd.listener_entity_id = Eui64{0x00, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10};
    return cmd;
}

/// The address ACMP gives for talker stream 0.
template <typename Entity>
auto acmp_address(Entity& entity) -> uint64_t
{
    auto const* stream = entity.components().acmp_talker.get_stream(0);
    return stream != nullptr ? stream->stream_dest_mac.to_uint64() : 0;
}

/// Drive @p handler from @p from_ns until its block is defended (B.3: probes, then the announce).
void defend(avtp::MaapHandler& handler, int64_t const from_ns)
{
    handler.port_operational(from_ns);
    for (int k = 1; k <= 12 && !handler.is_acquired(); ++k) {
        handler.tick(from_ns + (k * SEC));
    }
}

/// IEEE 1722-2025 Annex B with IEEE 1722.1-2021 8.2.2: under MAAP the talker
/// sends nothing, holds its first ENTITY_AVAILABLE and holds a CONNECT_TX
/// while its block is not defended; once it is, ACMP and the frames take the
/// MAAP address, the ENTITY_AVAILABLE goes and the held command is answered
/// with that address.
template <typename Entity>
void expect_the_talker_waits_for_its_maap_block(Entity& entity)
{
    Reactor r;
    std::unique_ptr<avtp::MaapHandler> held;
    entity.addresses().maap().set_port_opener([&held](std::unique_ptr<avtp::MaapHandler> made) {
        held = std::move(made);
        held->set_send([](Eui48 const&, std::span<uint8_t const>) { return true; });
        return true;
    });
    EXPECT_TRUE(entity.start(r.reactor, sm::TimePoint{std::chrono::seconds{1}}).has_value());
    if (held == nullptr) {
        EXPECT_TRUE(held != nullptr);
        return;
    }
    auto& handler = *held;
    EXPECT_FALSE(entity.addresses().ready());  // nothing defended yet
    EXPECT_FALSE(entity.gate().should_transmit(0, RAW_NOW));
    defend(handler, SEC);
    EXPECT_TRUE(entity.addresses().ready());
    EXPECT_TRUE(entity.gate().should_transmit(0, RAW_NOW));
    EXPECT_EQ(acmp_address(entity) >> 16U, uint64_t{0x91E0F000});

    handler.release(20 * SEC);  // the block is gone: no address of its own
    EXPECT_FALSE(entity.addresses().ready());
    EXPECT_FALSE(entity.gate().should_transmit(0, RAW_NOW));
    entity.on_link_up(sm::TimePoint{std::chrono::seconds{21}});
    EXPECT_TRUE(entity.addresses().link_up());
    EXPECT_TRUE(entity.host().adp_owed());  // the first ENTITY_AVAILABLE waits for the block
    entity.on_gptp_announce(sm::TimePoint{std::chrono::seconds{21}}, true);
    EXPECT_TRUE(entity.host().streams_up());
    EXPECT_EQ(entity.components().msrp_handler.talker_streams().size(), size_t{0});  // no Talker Advertise yet
    std::array<Eui48, 1> const configured{STATIC_MAC};
    EXPECT_EQ(entity.addresses().groups_joined_at_start(configured).size(), size_t{0});

    auto& talker = entity.components().acmp_talker;
    sm::TimePoint const asked{std::chrono::seconds{22}};
    EXPECT_TRUE(talker.receive_command(connect_tx(entity), asked));
    EXPECT_EQ(talker.held_connects(), size_t{1});
    EXPECT_EQ(talker.connection_count(0), size_t{0});

    defend(handler, 30 * SEC);
    EXPECT_TRUE(entity.gate().should_transmit(0, RAW_NOW));
    EXPECT_FALSE(entity.host().adp_owed());
    auto const declared = entity.components().msrp_handler.talker_streams();
    EXPECT_EQ(declared.size(), size_t{1});
    EXPECT_TRUE(!declared.empty() && declared.front().dest_address.to_uint64() >> 16U == uint64_t{0x91E0F000});
    talker.tick(asked + std::chrono::milliseconds{100});
    EXPECT_EQ(talker.held_connects(), size_t{0});
    EXPECT_EQ(talker.connection_count(0), size_t{1});
    EXPECT_EQ(acmp_address(entity) >> 16U, uint64_t{0x91E0F000});
    EXPECT_TRUE(entity.stop(sm::TimePoint{std::chrono::seconds{40}}).has_value());
    EXPECT_FALSE(entity.addresses().link_up());  // Release!: the next start's Link Up probes again
}

/// "static": the configured address stands from the start, a CONNECT_TX is
/// answered at once with it, and nothing waits.
template <typename Entity>
void expect_static_addresses_stand(Entity& entity)
{
    Reactor r;
    EXPECT_TRUE(entity.start(r.reactor, sm::TimePoint{std::chrono::seconds{1}}).has_value());
    EXPECT_TRUE(entity.addresses().ready());
    EXPECT_TRUE(entity.gate().should_transmit(0, RAW_NOW));
    EXPECT_EQ(acmp_address(entity), STATIC_MAC.to_uint64());
    entity.on_link_up(sm::TimePoint{std::chrono::seconds{2}});
    EXPECT_FALSE(entity.host().adp_owed());
    std::array<Eui48, 1> const configured{STATIC_MAC};
    EXPECT_EQ(entity.addresses().groups_joined_at_start(configured).size(), size_t{1});

    auto& talker = entity.components().acmp_talker;
    EXPECT_TRUE(talker.receive_command(connect_tx(entity), sm::TimePoint{std::chrono::seconds{3}}));
    EXPECT_EQ(talker.held_connects(), size_t{0});
    EXPECT_EQ(talker.connection_count(0), size_t{1});
    EXPECT_TRUE(entity.stop(sm::TimePoint{std::chrono::seconds{4}}).has_value());
}

/// Under MAAP a socket that does not open fails start(): there is no address to send to.
template <typename Entity>
void expect_maap_without_a_socket_refused(Entity& entity)
{
    Reactor r;
    auto const started = entity.start(r.reactor, sm::TimePoint{std::chrono::seconds{1}});
    EXPECT_FALSE(started.has_value());
    EXPECT_TRUE(!started.has_value() && started.error() == std::make_error_code(std::errc::address_not_available));
}

/// A mode that is neither maap nor static is refused at start().
template <typename Entity>
void expect_an_unknown_mode_refused(Entity& entity)
{
    Reactor r;
    auto const started = entity.start(r.reactor, sm::TimePoint{std::chrono::seconds{1}});
    EXPECT_FALSE(started.has_value());
    EXPECT_TRUE(!started.has_value() && started.error() == std::make_error_code(std::errc::invalid_argument));
}

}  // namespace

TEST(host_talker_addresses, the_mode_is_maap_unless_a_config_names_one)
{
    EXPECT_EQ(effective_address_mode(""), std::string_view{"maap"});
    EXPECT_EQ(effective_address_mode("static"), std::string_view{"static"});
    EXPECT_TRUE(AvbEntityAm824IOConfig{}.stream_address_mode.empty());
    EXPECT_TRUE(AvbEntityStereoIOConfig{}.stream_address_mode.empty());
}

// Milan v1.3 4.3.3.1, IEEE 1722-2025 Annex B, IEEE 1722.1-2021 8.2.2.
TEST(host_talker_addresses, an_am824_io_talker_waits_for_its_maap_block)
{
    auto entity = am824_io("");
    EXPECT_TRUE(entity != nullptr);
    if (entity != nullptr) {
        expect_the_talker_waits_for_its_maap_block(*entity);
    }
}

TEST(host_talker_addresses, a_stereo_io_talker_waits_for_its_maap_block)
{
    auto entity = stereo_io("");
    expect_the_talker_waits_for_its_maap_block(*entity);
}

TEST(host_talker_addresses, an_am824_io_keeps_static_addresses_when_asked)
{
    auto entity = am824_io("static");
    EXPECT_TRUE(entity != nullptr);
    if (entity != nullptr) {
        expect_static_addresses_stand(*entity);
    }
}

TEST(host_talker_addresses, a_stereo_io_keeps_static_addresses_when_asked)
{
    auto entity = stereo_io("static");
    expect_static_addresses_stand(*entity);
}

TEST(host_talker_addresses, under_maap_a_socket_that_does_not_open_fails_start)
{
    auto am824 = am824_io("");
    EXPECT_TRUE(am824 != nullptr);
    if (am824 != nullptr) {
        expect_maap_without_a_socket_refused(*am824);
    }
    auto stereo = stereo_io("");
    expect_maap_without_a_socket_refused(*stereo);
}

TEST(host_talker_addresses, an_unknown_address_mode_is_refused)
{
    auto am824 = am824_io("dynamic");
    EXPECT_TRUE(am824 != nullptr);
    if (am824 != nullptr) {
        expect_an_unknown_mode_refused(*am824);
    }
    auto stereo = stereo_io("dynamic");
    expect_an_unknown_mode_refused(*stereo);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_host_addresses_test)
