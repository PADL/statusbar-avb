// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The tunnel's test sweep from a whole audio entity: a node that sends into the tunnel and
// receives nothing from it, driven a media wake at a time, sends the sweep to its peer.

#include "statusbar/avb_entity/avb_entity_audio_io.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_socket.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_data.hpp"
#include "statusbar/udptun/udptun_aaf_v1_codec.hpp"
#include "statusbar/udptun/udptun_time_reference_test_support.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

using namespace statusbar;
using namespace statusbar::avb_entity;
using TimePoint = sm::TimePoint;

namespace {

constexpr ieee::Eui48 MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x52};
constexpr TimePoint START{std::chrono::seconds{1000}};
/// How far the made-up time reference's TAI is ahead of the wakes' instants.
constexpr realtime::Nanoseconds TAI_AHEAD{1'780'000'000'000'000'000LL};
/// The wakes a run is given. The sweep needs far fewer.
constexpr int64_t WAKES{4000};

/// The peer: a socket on a loopback port the system picked.
struct Peer
{
    Peer()
    {
        sockaddr_in at{};
        at.sin_family = AF_INET;
        at.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        socklen_t length = sizeof(at);
        bool const bound = ::bind(socket.get(), reinterpret_cast<sockaddr*>(&at), sizeof(at)) == 0;
        if (bound && (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&at), &length) == 0)) {
            port = ntohs(at.sin_port);
        }
    }
    /// The bytes of one datagram; nothing when none waits.
    [[nodiscard]] auto take() -> std::optional<std::vector<uint8_t>>
    {
        std::vector<uint8_t> datagram(2048, 0);
        auto const n = ::recv(socket.get(), datagram.data(), datagram.size(), MSG_DONTWAIT);
        if (n <= 0) {
            return std::nullopt;
        }
        datagram.resize(static_cast<size_t>(n));
        return datagram;
    }

    net::FileDescriptor socket{::socket(AF_INET, SOCK_DGRAM, 0)};
    uint16_t port{0};
};

auto sending_node(uint16_t const peer_port) -> AvbEntityAudioIOConfig
{
    std::ifstream in(statusbar::test::functional_test_data(__FILE__, "testdata/entity_audio.bin"), std::ios::binary);
    AvbEntityAudioIOConfig c;
    c.entity_id = ieee::Eui64{0x02, 0x00, 0x00, 0xFF, 0xFE, 0x00, 0x00, 0x52};
    c.interface_name = "no-such-interface";
    c.interface_mac = MAC;
    c.descriptor_storage_blob = std::vector<uint8_t>{std::istreambuf_iterator<char>(in), {}};
    c.stream_address_mode = "static";
    c.stream_shaping = "none";
    c.vlan_id = 2;
    c.media_lock_to_gptp = true;
    c.sensors_hwmon.clear();
    c.sensors_cpu_times.clear();
    c.udptun_enable = true;
    c.udptun_egress = false;  // it sends, and receives nothing
    c.udptun_peer_host = "127.0.0.1";
    c.udptun_peer_port = peer_port;
    c.udptun_silence_source = false;
    c.sweep_enable = true;
    return c;
}

}  // namespace

/// A node that sends the sweep to @p peer, its stream port open on a test address, with the
/// made-up time reference @p reference in place of the system clock.
auto started_node(Peer const& peer, net::MessageReactor& reactor, std::unique_ptr<udptun::MadeUpReference> reference)
    -> std::unique_ptr<AvbEntityAudioIO>
{
    auto entity = AvbEntityAudioIO::create(sending_node(peer.port));
    if (!entity.has_value()) {
        return nullptr;
    }
    (*entity)->set_tunnel_time_reference(std::move(reference));
    bool const opened = (*entity)->kit().stream_port(0).open_test({.hardware_address = MAC}).has_value();
    return (opened && (*entity)->start(reactor, START).has_value()) ? std::move(*entity) : nullptr;
}

/// @p wakes wakes of @p entity, 125 us apart: what the peer heard.
auto run_wakes(AvbEntityAudioIO& entity, Peer& peer, int64_t const wakes) -> std::vector<std::vector<uint8_t>>
{
    std::vector<std::vector<uint8_t>> heard;
    for (int64_t wake = 0; wake < wakes; ++wake) {
        auto const since = std::chrono::nanoseconds{wake * 125'000};
        entity.process_audio(START + since, realtime::MonotonicRawClock::from_ns(since.count()));
        while (auto datagram = peer.take()) {
            heard.push_back(std::move(*datagram));
        }
    }
    return heard;
}

// The sweep is paced by the tunnel's time reference here: the media clock is locked to gPTP, so no
// TAI mapping has a pair. The reference is a made-up one that the entity is handed, so the run is
// the same on every machine, and the packets carry that reference's time.
TEST(udptun_sweep, a_node_that_only_sends_sends_the_sweep_by_its_time_reference)
{
    Peer peer{};
    EXPECT_TRUE(peer.port != 0);
    itc::StopToken stop{};
    std::atomic<int64_t> reactor_ns{1};
    net::MessageReactor reactor{stop, [&reactor_ns]() noexcept -> int64_t { return reactor_ns.fetch_add(1'000'000); }, 5};
    auto reference = std::make_unique<udptun::MadeUpReference>();
    auto* const made_up = reference.get();
    made_up->ahead_of_raw = TAI_AHEAD;
    auto const entity = started_node(peer, reactor, std::move(reference));
    EXPECT_TRUE(entity != nullptr);

    auto const heard = run_wakes(*entity, peer, WAKES);
    EXPECT_TRUE(entity->stop(START + std::chrono::seconds{1}).has_value());

    // Every wake served the reference it was handed, once.
    EXPECT_EQ(made_up->services, static_cast<int>(WAKES));
    EXPECT_TRUE(heard.size() >= 4);
    udptun::AafV1OverAnnexJCodec const codec{};
    std::vector<int64_t> times;
    bool sounded = false;
    for (auto const& datagram : heard) {
        auto const packet = codec.decode(datagram);
        EXPECT_TRUE(packet.has_value());
        times.push_back(codec.tx_gptp_ns(*packet));
        sounded = sounded || std::ranges::any_of(packet->audio, [](uint8_t const b) { return b != 0; });
    }
    EXPECT_TRUE(sounded);
    // The times are the reference's: within the run, on its timeline.
    EXPECT_TRUE((times.front() >= TAI_AHEAD.count()) && (times.back() < TAI_AHEAD.count() + (WAKES * 125'000)));
    // One packet follows the last with no frame missing: 44 frames at 96 kHz. A packet that starts
    // inside a batch is stamped by whole nanoseconds a frame, so the times are a few nanoseconds off
    // it; one frame is 10'416.
    for (size_t i = 1; i < times.size(); ++i) {
        int64_t const off = (times[i] - times[i - 1]) - 458'333;
        EXPECT_TRUE((off > -100) && (off < 100));
    }
}

// While the reference has no time to give, and no TAI mapping has a pair, the slots have no
// times: the sweep waits. It starts when the reference has a time.
TEST(udptun_sweep, the_sweep_waits_while_the_time_reference_has_no_time)
{
    Peer peer{};
    itc::StopToken stop{};
    std::atomic<int64_t> reactor_ns{1};
    net::MessageReactor reactor{stop, [&reactor_ns]() noexcept -> int64_t { return reactor_ns.fetch_add(1'000'000); }, 5};
    auto reference = std::make_unique<udptun::MadeUpReference>();
    auto* const made_up = reference.get();
    made_up->ahead_of_raw = TAI_AHEAD;
    made_up->answers.mapping_settled = false;
    auto const entity = started_node(peer, reactor, std::move(reference));
    EXPECT_TRUE(entity != nullptr);

    EXPECT_TRUE(run_wakes(*entity, peer, WAKES).empty());
    EXPECT_EQ(made_up->services, static_cast<int>(WAKES));
    EXPECT_EQ(entity->tunnel_wakes_with_no_time(), static_cast<uint64_t>(WAKES));
    made_up->answers.mapping_settled = true;
    EXPECT_FALSE(run_wakes(*entity, peer, WAKES).empty());
    EXPECT_EQ(entity->tunnel_wakes_with_no_time(), static_cast<uint64_t>(WAKES));
    EXPECT_TRUE(entity->stop(START + std::chrono::seconds{1}).has_value());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_sweep_functional_test)
