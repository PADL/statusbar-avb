// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
//
// The reflector on real loopback sockets: run_reflect() sets up its socket
// and stops cleanly, and drain_reflect_rx() echoes each valid datagram to
// its sender byte for byte and drops an invalid one.

#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/net/net.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/udptun/udptun_aaf_v1_codec.hpp"
#include "statusbar/udptun/udptun_reflect.hpp"

#include <poll.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include <sys/socket.h>
#include <sys/types.h>

using namespace statusbar;

namespace {

/// Bound for one wait on a loopback socket. Loopback delivers at once; the
/// bound only keeps a broken test from hanging.
constexpr int WAIT_MS = 2000;

/// A UDP socket bound to an ephemeral loopback port.
auto loopback_socket() -> net::FileDescriptor
{
    auto made = net::create_udp_socket(net::SocketAddress::ipv4_loopback(0), /*do_bind=*/true);
    EXPECT_TRUE(made.has_value());
    return std::move(*made);
}

/// The address @p fd is bound to.
auto bound_address(net::FileDescriptor const& fd) -> net::SocketAddress
{
    net::SocketAddress addr{};
    addr.reset_length();
    EXPECT_EQ(::getsockname(fd.get(), addr.sockaddr(), addr.length_ptr()), 0);
    return addr;
}

/// A full AAF datagram the codec accepts, its payload a ramp.
auto valid_datagram(udptun::AafV1OverAnnexJCodec const& codec) -> std::vector<uint8_t>
{
    std::vector<uint8_t> buf(udptun::AafV1OverAnnexJCodec::header_size() + codec.payload_bytes(), 0);
    for (size_t i = udptun::AafV1OverAnnexJCodec::header_size(); i < buf.size(); ++i) {
        buf[i] = static_cast<uint8_t>(i & 0xFFU);
    }
    ieee::Eui64 sender{};
    sender.from_uint64(0x70B3D5EDCF000001ULL);
    (void)codec.encode(buf, sender, 7, 1'700'000'000'000'000'000LL, 125);
    return buf;
}

auto send_to(net::FileDescriptor const& fd, std::vector<uint8_t> const& bytes, net::SocketAddress const& to) -> bool
{
    auto const sent = ::sendto(fd.get(), bytes.data(), bytes.size(), 0, to.sockaddr(), to.length());
    return sent == static_cast<ssize_t>(bytes.size());
}

auto readable(net::FileDescriptor const& fd) -> bool
{
    pollfd pfd{.fd = fd.get(), .events = POLLIN, .revents = 0};
    return ::poll(&pfd, 1, WAIT_MS) == 1 && (pfd.revents & POLLIN) != 0;
}

/// Drain the reflector until it has handled @p datagrams, or a wait finds
/// nothing more to read.
void drain_until(
    udptun::AafV1OverAnnexJCodec const& codec,
    net::FileDescriptor const& reflector,
    udptun::ReflectStats& stats,
    uint64_t const datagrams)
{
    while (stats.reflected + stats.dropped_invalid < datagrams && readable(reflector)) {
        udptun::drain_reflect_rx(codec, reflector.get(), stats);
    }
}

}  // namespace

TEST(udptun_reflect_drain, a_valid_datagram_comes_back_to_its_sender_byte_for_byte_and_an_invalid_one_does_not)
{
    udptun::AafV1OverAnnexJCodec const codec{};
    auto const reflector = loopback_socket();
    auto const sender = loopback_socket();
    auto const to = bound_address(reflector);
    auto const datagram = valid_datagram(codec);

    EXPECT_TRUE(send_to(sender, std::vector<uint8_t>{0x00, 0x01, 0x02}, to));
    EXPECT_TRUE(send_to(sender, datagram, to));
    udptun::ReflectStats stats{};
    drain_until(codec, reflector, stats, 2);
    EXPECT_EQ(stats.reflected, uint64_t{1});
    EXPECT_EQ(stats.dropped_invalid, uint64_t{1});
    EXPECT_EQ(stats.rx_truncated, uint64_t{0});
    EXPECT_EQ(stats.tx_failed, uint64_t{0});

    EXPECT_TRUE(readable(sender));
    std::array<uint8_t, 9216> echo{};
    auto const n = ::recv(sender.get(), echo.data(), echo.size(), MSG_DONTWAIT);
    EXPECT_EQ(n, static_cast<ssize_t>(datagram.size()));
    EXPECT_TRUE(n > 0 && std::vector<uint8_t>(echo.begin(), echo.begin() + n) == datagram);
    // Only the valid datagram came back.
    EXPECT_EQ(::recv(sender.get(), echo.data(), echo.size(), MSG_DONTWAIT), ssize_t{-1});
}

TEST(udptun_reflect_run, a_reflector_stopped_before_it_starts_sets_up_its_socket_and_exits_cleanly)
{
    // The process's stop token, which run_reflect() watches, is already
    // stopped: the reflector binds, sets its socket up and leaves its loop
    // at once. Its socket setup failing would return 1.
    itc::install_stop_signal().request_stop();
    udptun::ReflectConfig const cfg{.local_port = 0, .label = "reflect-test"};
    EXPECT_EQ(udptun::run_reflect(udptun::AafV1OverAnnexJCodec{}, cfg), 0);
}

TEST_MAIN(statusbar_udptun, udptun_reflect_functional_test)
