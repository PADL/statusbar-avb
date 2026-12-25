// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// UdptunTransport::service() on a direct shared socket over loopback: it is told
// each wake's instant, and sends its keepalives by those instants alone.

#include "statusbar/avb_entity/avb_entity_udptun_transport.hpp"
#include "statusbar/test/test.hpp"

#include <poll.h>

#include <array>
#include <cstdint>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

using namespace statusbar;
using avb_entity::TunnelInstant;
using realtime::Nanoseconds;

namespace {

using Raw = realtime::MonotonicRawClock;

constexpr TunnelInstant UP = Raw::from_ns(86'400'000'000'000LL);
constexpr Nanoseconds WAKE{125'000};
constexpr Nanoseconds MS{1'000'000};
constexpr Nanoseconds SECOND{1'000'000'000};
constexpr auto SESSION = realtime::TaiClock::from_ns(1'780'000'000'000'000'000LL);

/// A transport whose peer is a loopback socket of the test's, on ports the system picked.
struct DirectPair
{
    DirectPair()
    {
        sockaddr_in any{};
        any.sin_family = AF_INET;
        any.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        bound = ::bind(peer.get(), reinterpret_cast<sockaddr*>(&any), sizeof(any)) == 0;
        socklen_t length = sizeof(any);
        bound = bound && (::getsockname(peer.get(), reinterpret_cast<sockaddr*>(&any), &length) == 0);
        config.udptun_peer_host = "127.0.0.1";
        config.udptun_peer_port = ntohs(any.sin_port);
        config.udptun_listen_port = 0;
        config.udptun_silence_source = false;  // the keepalive is this node's only traffic when idle
        opened = bound && transport.open_shared_socket();
    }

    /// One wake of the media thread at @p now.
    void wake(TunnelInstant const now) { transport.service(now); }

    /// Takes every datagram that has reached the peer, waiting up to @p wait_ms for the first.
    [[nodiscard]] auto take_arrived(int const wait_ms) const -> int
    {
        int taken = 0;
        pollfd waiting{.fd = peer.get(), .events = POLLIN, .revents = 0};
        std::array<uint8_t, 64> scratch{};
        while (::poll(&waiting, 1, (taken == 0) ? wait_ms : 0) == 1) {
            if (::recv(peer.get(), scratch.data(), scratch.size(), 0) < 0) {
                break;
            }
            taken += 1;
        }
        return taken;
    }
    /// Waits until @p wanted datagrams have reached the peer, but not for ever.
    [[nodiscard]] auto arrived(int const wanted) const -> int
    {
        int total = 0;
        for (int round = 0; (round < 50) && (total < wanted); ++round) {
            total += take_arrived(100);
        }
        return total + take_arrived(0);
    }

    avb_entity::AvbEntityAudioIOConfig config{};
    avb_entity::UdptunTelemetry telemetry{};
    avb_entity::UdptunTransport transport{config, telemetry};
    net::FileDescriptor peer{::socket(AF_INET, SOCK_DGRAM, 0)};
    bool bound{false};
    bool opened{false};
};

}  // namespace

// An idle direct shared tunnel sends one keepalive every ninth wake, from its first
// wake on: 90 wakes are ten keepalives. No clock is read for it.
TEST(udptun_transport_service, an_idle_direct_tunnel_sends_keepalives_by_the_wakes_instants)
{
    DirectPair pair{};
    EXPECT_TRUE(pair.opened);
    EXPECT_TRUE(pair.transport.punch_service_active());
    EXPECT_EQ(pair.take_arrived(0), 0);  // nothing goes before the first wake
    for (int64_t wake = 0; wake < 90; ++wake) {
        pair.wake(UP + (wake * WAKE));
    }
    EXPECT_EQ(pair.arrived(10), 10);
}

// Wakes that come at one instant, as a timer catching up makes them, send one keepalive.
TEST(udptun_transport_service, wakes_at_one_instant_send_one_keepalive)
{
    DirectPair pair{};
    EXPECT_TRUE(pair.opened);
    for (int n = 0; n < 50; ++n) {
        pair.wake(UP);
    }
    EXPECT_EQ(pair.arrived(1), 1);
}

// While the source streams there is no keepalive, and one window after its last audio
// they start.
TEST(udptun_transport_service, a_streaming_source_holds_the_keepalive_for_one_window)
{
    DirectPair pair{};
    EXPECT_TRUE(pair.opened);
    pair.telemetry.note_real_ingest(UP, SESSION);
    for (int64_t ms = 0; ms < 100; ++ms) {
        pair.wake(UP + (ms * MS));
    }
    EXPECT_EQ(pair.take_arrived(0), 0);
    pair.wake(UP + (100 * MS));
    EXPECT_EQ(pair.arrived(1), 1);
}

// A direct shared socket has no worker to punch again: a peer that never answers does
// not take it down, and its keepalive goes on.
TEST(udptun_transport_service, a_silent_peer_does_not_take_a_direct_tunnel_down)
{
    DirectPair pair{};
    EXPECT_TRUE(pair.opened);
    pair.wake(UP);
    pair.wake(UP + (1000 * SECOND));
    EXPECT_TRUE(pair.transport.tx_ready());
    EXPECT_EQ(pair.arrived(2), 2);
    EXPECT_EQ(pair.telemetry.egress_repunch_count().load(), uint64_t{0});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_transport_functional_test)
