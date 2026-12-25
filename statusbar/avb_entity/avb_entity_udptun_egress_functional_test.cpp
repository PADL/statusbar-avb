// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// UdptunEgressPath over a loopback UDP socket: the drain asks for the time of each
// datagram while the timing recorder is open, writes that time, and asks for none
// when there is no recorder.

#include "statusbar/avb_entity/avb_entity_udptun_egress_path.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_transport.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/colbin/colbin_reader.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_temp_dir.hpp"

#include <poll.h>

#include <cstdint>
#include <limits>
#include <memory_resource>
#include <string>
#include <utility>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

using namespace statusbar;
using Tai = realtime::TaiClock;

namespace {

constexpr int64_t SENT_NS = 1'780'000'000'000'000'000LL;
constexpr uint16_t FRAMES = 44;

/// An egress on a loopback port the system picked, and a socket that sends to it.
struct Loopback
{
    explicit Loopback(std::string recording)
    {
        config.udptun_egress = true;
        config.udptun_listen_port = 0;
        config.udptun_egress_colbin_path = std::move(recording);
        config.udptun_egress_colbin_max_bytes = 65536;
        opened = transport.open_rx_socket();
        path.build_state();
    }

    /// Send one packet whose first frame's time is @p sent_ns.
    [[nodiscard]] auto send(uint32_t const sequence, int64_t const sent_ns) -> bool
    {
        udptun::AafV1OverAnnexJCodec::Config cc{};
        cc.channels = static_cast<uint16_t>(channels);
        cc.samples_per_packet = FRAMES;
        udptun::AafV1OverAnnexJCodec const codec{cc};
        std::vector<uint8_t> datagram(udptun::AafV1OverAnnexJCodec::header_size() + codec.payload_bytes(), 0);
        (void)codec.encode(datagram, ieee::Eui64{}, sequence, sent_ns, 458);

        sockaddr_in to{};
        socklen_t length = sizeof(to);
        if (::getsockname(transport.rx_fd(), reinterpret_cast<sockaddr*>(&to), &length) != 0) {
            return false;
        }
        to.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        auto const n = ::sendto(sender.get(), datagram.data(), datagram.size(), 0, reinterpret_cast<sockaddr*>(&to), sizeof(to));
        return n == static_cast<ssize_t>(datagram.size());
    }

    /// A datagram is there to be taken; waits for one, but not for ever.
    [[nodiscard]] auto readable() const -> bool
    {
        pollfd waiting{.fd = transport.rx_fd(), .events = POLLIN, .revents = 0};
        return ::poll(&waiting, 1, 5000) == 1;
    }

    avb_entity::AvbEntityAudioIOConfig config{};
    size_t channels{8};
    std::pmr::vector<float> audio_buffer{};
    avb_entity::UdptunTelemetry telemetry{};
    avb_entity::UdptunTransport transport{config, telemetry};
    avb_entity::UdptunEgressPath path{config, channels, audio_buffer, transport, telemetry};
    net::FileDescriptor sender{::socket(AF_INET, SOCK_DGRAM, 0)};
    bool opened{false};
};

/// Row @p index of a recording.
auto row_of(colbin::Reader const& reader, uint64_t const index) -> udptun::UdpTunCsvRecord
{
    udptun::UdpTunCsvRecord row{};
    span_load(row, reader.row(index));
    return row;
}

}  // namespace

// Each datagram of a drain is recorded at the time of the wake that drained it. One whose
// own time is too far away for a latency to fit has no row, and is counted as received all
// the same.
TEST(udptun_egress_drain, a_recording_has_the_wakes_time_for_each_datagram)
{
    test::TempDir const scratch{"udptun-egress-drain"};
    auto const file = scratch.path() / "timing.colbin";
    Loopback loop{file.string()};
    EXPECT_TRUE(loop.opened);
    EXPECT_TRUE(loop.send(7, SENT_NS));
    EXPECT_TRUE(loop.send(8, std::numeric_limits<int64_t>::min()));
    EXPECT_TRUE(loop.send(9, SENT_NS + 458'333));

    auto const wake = Tai::from_ns(SENT_NS + 1'000'000);
    while ((loop.telemetry.rx_packets().load() < 3) && loop.readable()) {
        loop.path.drain_rx(wake);
    }
    EXPECT_EQ(loop.telemetry.rx_packets().load(), uint64_t{3});
    loop.path.commit_colbin();

    auto const reader = colbin::Reader::open(file);
    EXPECT_TRUE(reader.has_value());
    EXPECT_EQ(reader->row_count(), uint64_t{2});
    EXPECT_EQ(row_of(*reader, 0).sequence & 0xFFU, uint32_t{7});
    EXPECT_EQ(row_of(*reader, 0).latency_ns, int64_t{1'000'000});
    EXPECT_EQ(row_of(*reader, 1).rx_gptp_ns, SENT_NS + 1'000'000);
    EXPECT_EQ(row_of(*reader, 1).latency_ns, int64_t{1'000'000 - 458'333});
}

// A wake with no time takes what arrived all the same, and records none of it.
TEST(udptun_egress_drain, a_wake_with_no_time_takes_the_datagrams_and_records_none)
{
    test::TempDir const scratch{"udptun-egress-drain"};
    auto const file = scratch.path() / "timing.colbin";
    Loopback loop{file.string()};
    EXPECT_TRUE(loop.opened);
    EXPECT_TRUE(loop.send(1, SENT_NS));
    EXPECT_TRUE(loop.send(2, SENT_NS + 458'333));
    while ((loop.telemetry.rx_packets().load() < 2) && loop.readable()) {
        loop.path.drain_rx(std::nullopt);
    }
    EXPECT_EQ(loop.telemetry.rx_packets().load(), uint64_t{2});
    loop.path.commit_colbin();

    auto const reader = colbin::Reader::open(file);
    EXPECT_TRUE(reader.has_value());
    EXPECT_EQ(reader->row_count(), uint64_t{0});
}

// With no recording a drain takes what arrived.
TEST(udptun_egress_drain, with_no_recording_a_drain_takes_what_arrived)
{
    Loopback loop{""};
    EXPECT_TRUE(loop.opened);
    EXPECT_TRUE(loop.send(1, SENT_NS));
    while ((loop.telemetry.rx_packets().load() < 1) && loop.readable()) {
        loop.path.drain_rx(Tai::from_ns(SENT_NS));
    }
    EXPECT_EQ(loop.telemetry.rx_packets().load(), uint64_t{1});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_egress_functional_test)
