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

/// One packet the peer heard.
struct Heard
{
    int64_t time{0};        ///< its first frame's time
    bool uncertain{false};  ///< it says its time is uncertain
    bool sounds{false};     ///< it carries audio that is not silence
};

/// The packets in the datagrams @p heard. One that does not decode is left out.
auto packets_of(std::vector<std::vector<uint8_t>> const& heard) -> std::vector<Heard>
{
    udptun::AafV1OverAnnexJCodec const codec{};
    std::vector<Heard> packets;
    for (auto const& datagram : heard) {
        if (auto const packet = codec.decode(datagram); packet.has_value()) {
            bool const sounds = std::ranges::any_of(packet->audio, [](uint8_t const b) { return b != 0; });
            packets.push_back({.time = codec.tx_gptp_ns(*packet), .uncertain = packet->pdu.tu(), .sounds = sounds});
        }
    }
    return packets;
}

/// 44 frames at 96 kHz: the time from one packet's first frame to the next one's.
constexpr int64_t PACKET_NS{458'333};

/// How far the time from each packet of @p packets to the next is from PACKET_NS: the least and the most.
auto spacing_off(std::vector<Heard> const& packets) -> std::pair<int64_t, int64_t>
{
    std::pair<int64_t, int64_t> off{0, 0};
    for (size_t i = 1; i < packets.size(); ++i) {
        int64_t const d = (packets[i].time - packets[i - 1].time) - PACKET_NS;
        off = {std::min(off.first, d), std::max(off.second, d)};
    }
    return off;
}

/// @p wakes wakes of @p entity, 125 us apart, the first of them wake number @p first: what the peer heard.
auto run_wakes(AvbEntityAudioIO& entity, Peer& peer, int64_t const wakes, int64_t const first = 0)
    -> std::vector<std::vector<uint8_t>>
{
    std::vector<std::vector<uint8_t>> heard;
    for (int64_t wake = first; wake < (first + wakes); ++wake) {
        auto const since = std::chrono::nanoseconds{wake * 125'000};
        entity.process_audio(START + since, realtime::MonotonicRawClock::from_ns(since.count()));
        while (auto datagram = peer.take()) {
            heard.push_back(std::move(*datagram));
        }
    }
    return heard;
}

// The sweep is paced by the tunnel's time reference, and its packets are stamped by it. The
// reference is a made-up one that the entity is handed, so the run is the same on every machine.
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
    auto const packets = packets_of(heard);
    EXPECT_EQ(packets.size(), heard.size());
    EXPECT_TRUE(std::ranges::any_of(packets, &Heard::sounds));
    // The reference vouches for its time, so no packet says its time is uncertain.
    EXPECT_TRUE(std::ranges::none_of(packets, &Heard::uncertain));
    // The times are the reference's: within the run, on its timeline.
    EXPECT_TRUE((packets.front().time >= TAI_AHEAD.count()) && (packets.back().time < TAI_AHEAD.count() + (WAKES * 125'000)));
    // One packet follows the last with no frame missing: 44 frames at 96 kHz. A packet that starts
    // inside a batch is stamped by whole nanoseconds a frame, so the times are a few nanoseconds off
    // it; one frame is 10'416. On top of that the stamps are steered toward the reference's time at
    // the wake. The frames of a wake's later slots are stamped ahead of that time, so the steering
    // first pulls the stamps back: a 64th of how far with each batch, under 8 us a packet, and less
    // with each batch until it has settled.
    auto const off = spacing_off(packets);
    EXPECT_TRUE((off.first > -8'000) && (off.second < 100));
    // By the end of the run the steering has settled and the spacing is the frames' own.
    auto const settled = spacing_off({packets.end() - 20, packets.end()});
    EXPECT_TRUE((settled.first > -100) && (settled.second < 100));
}

// While the reference has had no time to give, the slots have no times and there is nothing to
// anchor to: the sweep waits. It starts when the reference has a time.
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

/// A node that has sent the sweep for WAKES wakes by the made-up reference it holds on to, so its
/// steering has settled.
struct RunningNode
{
    RunningNode()
    {
        auto made = std::make_unique<udptun::MadeUpReference>();
        reference = made.get();
        reference->ahead_of_raw = TAI_AHEAD;
        entity = started_node(peer, reactor, std::move(made));
        if (entity != nullptr) {
            before = packets_of(run_wakes(*entity, peer, WAKES));
        }
    }

    /// The next WAKES wakes: the packets the peer heard.
    auto run() -> std::vector<Heard>
    {
        wakes_run += WAKES;
        return packets_of(run_wakes(*entity, peer, WAKES, wakes_run));
    }

    Peer peer{};
    itc::StopToken stop{};
    std::atomic<int64_t> reactor_ns{1};
    net::MessageReactor reactor{stop, [this]() noexcept -> int64_t { return reactor_ns.fetch_add(1'000'000); }, 5};
    udptun::MadeUpReference* reference{nullptr};
    std::unique_ptr<AvbEntityAudioIO> entity{};
    std::vector<Heard> before{};
    int64_t wakes_run{0};
};

/// Whether the first packet of @p next follows the last of @p last with no frame missing or made twice.
auto follows(std::vector<Heard> const& last, std::vector<Heard> const& next) -> bool
{
    int64_t const off = (next.front().time - last.back().time) - PACKET_NS;
    return (off > -100) && (off < 100);
}

// A reference that loses its time stops nothing: the tunnel goes on by the time it holds, the
// last one the reference vouched for carried on by RAW. The sweep keeps its pace and its stamps,
// and its packets say their time is uncertain. When the reference has a time again, 5 ms ahead
// of where it was, the sweep makes the 5 ms of frames up and the stamps follow the time there.
TEST(udptun_sweep, the_sweep_goes_on_by_the_held_time_while_the_reference_has_none)
{
    RunningNode node{};
    EXPECT_TRUE(node.entity != nullptr);
    EXPECT_TRUE(node.before.size() >= 4);

    node.reference->answers.mapping_settled = false;
    auto const held = node.run();
    EXPECT_TRUE(held.size() >= (node.before.size() - 2));
    EXPECT_TRUE(follows(node.before, held));
    EXPECT_TRUE(std::ranges::all_of(held, &Heard::uncertain));
    EXPECT_TRUE(std::ranges::any_of(held, &Heard::sounds));
    auto const steady = spacing_off(held);
    EXPECT_TRUE((steady.first > -100) && (steady.second < 100));
    EXPECT_EQ(node.entity->tunnel_wakes_with_no_time(), uint64_t{0});
    EXPECT_EQ(node.entity->tunnel_wakes_uncertain(), static_cast<uint64_t>(WAKES));
    EXPECT_EQ(node.entity->tunnel_wakes_held(), static_cast<uint64_t>(WAKES));

    node.reference->ahead_of_raw += realtime::Nanoseconds{5'000'000};
    node.reference->answers.mapping_settled = true;
    auto const stepped = node.run();
    EXPECT_TRUE(std::ranges::none_of(stepped, &Heard::uncertain));
    // 480 frames more than the run's own, in packets of 44.
    EXPECT_TRUE(stepped.size() >= (held.size() + 9));
    // The stamps moved on by the run's own time and the 5 ms, to within a packet.
    int64_t const moved = (stepped.back().time - held.back().time) - (WAKES * 125'000);
    EXPECT_TRUE((moved > (5'000'000 - PACKET_NS)) && (moved < (5'000'000 + PACKET_NS)));
    // By its end the run has settled on the new time: the spacing is the frames' own again.
    auto const settled = spacing_off({stepped.end() - 20, stepped.end()});
    EXPECT_TRUE((settled.first > -100) && (settled.second < 100));
    EXPECT_TRUE(node.entity->stop(START + std::chrono::seconds{2}).has_value());
}

// Wakes that the media thread misses while the reference does not vouch are made up as at any
// other time: the held time is a clock, so the sweep brings the missed frames at the next wakes
// and its stamps stay with the time. 640 wakes are 80 ms.
TEST(udptun_sweep, wakes_missed_while_the_tunnel_holds_its_time_are_made_up)
{
    RunningNode node{};
    EXPECT_TRUE(node.entity != nullptr);
    EXPECT_TRUE(node.before.size() >= 4);

    node.reference->answers.mapping_settled = false;
    constexpr int64_t MISSED{640};
    auto const first = packets_of(run_wakes(*node.entity, node.peer, 800, WAKES));
    auto const after = packets_of(run_wakes(*node.entity, node.peer, WAKES, WAKES + 800 + MISSED));
    EXPECT_TRUE(follows(node.before, first));
    EXPECT_TRUE(follows(first, after));
    EXPECT_TRUE(std::ranges::all_of(after, &Heard::uncertain));
    // While the sweep makes the frames up, a slot's worth of four packets a wake, the stamps are
    // also steered toward the time, which is 80 ms on: at the most the ingest's clamp, 50 us a
    // batch. The frames get there on their own, so what the steering added is taken back once
    // they have: 50 us a batch again, and a packet then spans up to four batches.
    auto const spacing = spacing_off(after);
    EXPECT_TRUE((spacing.first > -200'100) && (spacing.second < 50'100));
    // By the end of the run it has settled: the spacing is the frames' own.
    auto const settled = spacing_off({after.end() - 20, after.end()});
    EXPECT_TRUE((settled.first > -100) && (settled.second < 100));
    // The frames of the missed wakes came as well as the run's own: 7680 of them, 174 packets.
    EXPECT_TRUE(after.size() >= (node.before.size() + 172));
    // The last packet's stamp is the held time of the last wake, to within two packets: no part
    // of the 80 ms is left behind.
    int64_t const last_wake = TAI_AHEAD.count() + (((2 * WAKES) + 800 + MISSED - 1) * 125'000);
    int64_t const behind = last_wake - after.back().time;
    EXPECT_TRUE((behind > -PACKET_NS) && (behind < (2 * PACKET_NS)));
    EXPECT_TRUE(node.entity->stop(START + std::chrono::seconds{2}).has_value());
}

// A clock on the move does not reach the audio: the reference's time has moved 5 ms and its
// worst-case error is over the tunnel's limit, so the tunnel goes by the time it holds. The sweep
// keeps its pace, its stamps stay where they were, and its packets say uncertain.
TEST(udptun_sweep, a_clock_on_the_move_does_not_reach_the_audio_while_the_tunnel_holds_its_time)
{
    RunningNode node{};
    EXPECT_TRUE(node.entity != nullptr);
    EXPECT_TRUE(node.before.size() >= 4);

    node.reference->accuracy = realtime::Nanoseconds{4'000'000};
    node.reference->ahead_of_raw += realtime::Nanoseconds{5'000'000};
    auto const held = node.run();
    // No frames are made up for the 5 ms.
    EXPECT_TRUE(held.size() <= (node.before.size() + 2));
    EXPECT_TRUE(follows(node.before, held));
    EXPECT_TRUE(std::ranges::all_of(held, &Heard::uncertain));
    auto const steady = spacing_off(held);
    EXPECT_TRUE((steady.first > -100) && (steady.second < 100));
    EXPECT_EQ(node.entity->tunnel_wakes_uncertain(), static_cast<uint64_t>(WAKES));
    EXPECT_EQ(node.entity->tunnel_wakes_held(), static_cast<uint64_t>(WAKES));
    EXPECT_EQ(node.entity->tunnel_wakes_with_no_time(), uint64_t{0});

    // Within the limit again and back where it was: nothing was moved, so nothing is to be made up.
    node.reference->accuracy = realtime::Nanoseconds{100};
    node.reference->ahead_of_raw -= realtime::Nanoseconds{5'000'000};
    auto const vouched = node.run();
    EXPECT_TRUE(follows(held, vouched));
    EXPECT_TRUE(std::ranges::none_of(vouched, &Heard::uncertain));
    auto const back = spacing_off(vouched);
    EXPECT_TRUE((back.first > -100) && (back.second < 100));
    EXPECT_TRUE(node.entity->stop(START + std::chrono::seconds{2}).has_value());
}

// A clock that is set wrong is vouched for until the time daemon has looked again. The reference's
// time jumps 5 ms on a new timeline and stays within the limit for two seconds, is doubted for a
// second, and is back where it was on a third timeline. The tunnel follows none of it: the sweep
// keeps its pace and its stamps all the way, and its packets say uncertain.
TEST(udptun_sweep, a_clock_set_wrong_and_brought_back_does_not_reach_the_audio)
{
    RunningNode node{};
    EXPECT_TRUE(node.entity != nullptr);
    EXPECT_TRUE(node.before.size() >= 4);

    auto last = node.before;
    bool steady = true;
    for (int run = 0; run < 8; ++run) {
        bool const wrong = run < 4;
        bool const doubted = (run >= 4) && (run < 6);
        node.reference->ahead_of_raw = (run < 6) ? (TAI_AHEAD + realtime::Nanoseconds{5'000'000}) : TAI_AHEAD;
        node.reference->accuracy = doubted ? realtime::Nanoseconds{6'000'000} : realtime::Nanoseconds{100};
        node.reference->epoch = wrong ? 1 : (doubted ? 2 : 3);
        auto const heard = node.run();
        auto const spacing = spacing_off(heard);
        steady = steady && follows(last, heard) && (spacing.first > -100) && (spacing.second < 100);
        steady = steady && std::ranges::all_of(heard, &Heard::uncertain) && (heard.size() <= (node.before.size() + 2));
        last = heard;
    }
    EXPECT_TRUE(steady);
    EXPECT_EQ(node.entity->tunnel_wakes_held(), static_cast<uint64_t>(8 * WAKES));
    EXPECT_EQ(node.entity->tunnel_wakes_with_no_time(), uint64_t{0});
    // The last packet's stamp is where a clock that never moved puts it.
    int64_t const last_wake = TAI_AHEAD.count() + (((9 * WAKES) - 1) * 125'000);
    int64_t const behind = last_wake - last.back().time;
    EXPECT_TRUE((behind > -PACKET_NS) && (behind < (2 * PACKET_NS)));
    EXPECT_TRUE(node.entity->stop(START + std::chrono::seconds{2}).has_value());
}

// A reference that has never vouched for its time holds nothing. Its own time, over the limit,
// is then what the tunnel runs by: the sweep is sent, and every packet says uncertain.
TEST(udptun_sweep, a_reference_that_never_vouched_runs_the_sweep_by_its_own_time)
{
    Peer peer{};
    itc::StopToken stop{};
    std::atomic<int64_t> reactor_ns{1};
    net::MessageReactor reactor{stop, [&reactor_ns]() noexcept -> int64_t { return reactor_ns.fetch_add(1'000'000); }, 5};
    auto reference = std::make_unique<udptun::MadeUpReference>();
    reference->ahead_of_raw = TAI_AHEAD;
    reference->accuracy = realtime::Nanoseconds{4'000'000};
    auto const entity = started_node(peer, reactor, std::move(reference));
    EXPECT_TRUE(entity != nullptr);

    auto const packets = packets_of(run_wakes(*entity, peer, WAKES));
    EXPECT_TRUE(packets.size() >= 4);
    EXPECT_TRUE(std::ranges::all_of(packets, &Heard::uncertain));
    EXPECT_TRUE((packets.front().time >= TAI_AHEAD.count()) && (packets.back().time < TAI_AHEAD.count() + (WAKES * 125'000)));
    EXPECT_EQ(entity->tunnel_wakes_uncertain(), static_cast<uint64_t>(WAKES));
    EXPECT_EQ(entity->tunnel_wakes_held(), uint64_t{0});
    EXPECT_TRUE(entity->stop(START + std::chrono::seconds{1}).has_value());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_sweep_functional_test)
