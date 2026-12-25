// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// UdptunEgressPath over a loopback UDP socket: the drain asks for the time of each
// datagram while the timing recorder is open, writes that time, and asks for none
// when there is no recorder. And the fill of a packet slot: by the slot's time, or on
// from the last read while the entity's time reference does not vouch for one.

#include "statusbar/avb_entity/avb_entity_udptun_egress_path.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_transport.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/colbin/colbin_reader.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_temp_dir.hpp"

#include <poll.h>

#include <algorithm>
#include <cstddef>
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
        std::fill(
            datagram.begin() + static_cast<std::ptrdiff_t>(udptun::AafV1OverAnnexJCodec::header_size()),
            datagram.end(),
            sample_byte);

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
    /// Every byte of the audio in the packets sent.
    uint8_t sample_byte{0};
    size_t channels{8};
    std::pmr::vector<float> audio_buffer{};
    avb_entity::UdptunTelemetry telemetry{};
    avb_entity::UdptunTransport transport{config, telemetry};
    avb_entity::UdptunEgressPath path{config, channels, audio_buffer, transport, telemetry};
    net::FileDescriptor sender{::socket(AF_INET, SOCK_DGRAM, 0)};
    bool opened{false};
};

/// The egress's playout delay, as the configuration has it unless told otherwise.
constexpr int64_t WCL_NS = 20'000'000;
/// The frames one fill asks for: a packet slot of the media timer.
constexpr size_t SLOT = 12;

/// The time of the first frame of packet @p k of a stream whose first packet was sent at SENT_NS.
constexpr auto sent_at(int64_t const k) -> int64_t
{
    return SENT_NS + ((k * FRAMES * 1'000'000'000LL) / 96'000);
}

/// The playout time at which frame @p frame of that stream is due.
constexpr auto due(int64_t const frame) -> Tai::time_point
{
    return Tai::from_ns(SENT_NS + WCL_NS + ((frame * 1'000'000'000LL) / 96'000));
}

/// An egress with no recording that has taken in packets 0 to @p packets - 1, and has room to play into.
/// Every byte of the packets' audio is @p audio.
struct Stream : Loopback
{
    explicit Stream(uint32_t const packets, uint8_t const audio = 0)
        : Loopback{""}
    {
        sample_byte = audio;
        audio_buffer.assign((SLOT + 1) * channels, 0.0F);
        for (uint32_t k = 0; k < packets; ++k) {
            arrived = arrived && send(k, sent_at(k));
        }
        while ((telemetry.rx_packets().load() < packets) && readable()) {
            path.drain_rx(std::nullopt);
        }
        arrived = arrived && (telemetry.rx_packets().load() == packets);
    }

    /// One slot's fill by @p slot.
    void fill(avb_entity::TunnelTai const& slot) { path.fill(slot, SLOT); }
    [[nodiscard]] auto locks() const -> uint64_t { return telemetry.egress_locks().load(); }
    [[nodiscard]] auto silent_frames() const -> uint64_t { return telemetry.egress_silent_frames().load(); }

    bool arrived{true};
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

// A slot with no time is silence, counted as a gap in audio that was playing, and the egress
// keeps its place: the next slot with a time near it goes on from where the last read ended.
TEST(udptun_egress_fill, a_slot_with_no_time_is_silence_and_the_egress_keeps_its_place)
{
    Stream stream{3};  // 132 frames
    EXPECT_TRUE(stream.arrived);
    stream.fill(avb_entity::TunnelTai::vouched(due(0)));
    EXPECT_EQ(stream.locks(), uint64_t{1});
    stream.fill(avb_entity::TunnelTai{});
    EXPECT_EQ(stream.silent_frames(), uint64_t{SLOT});
    for (int slot = 2; slot < 12; ++slot) {
        stream.fill(
            avb_entity::TunnelTai::vouched(due(static_cast<int64_t>(slot) * static_cast<int64_t>(SLOT))));  // frames 12 to 131
    }
    EXPECT_EQ(stream.silent_frames(), uint64_t{SLOT});
    EXPECT_EQ(stream.locks(), uint64_t{1});
}

// A slot with no time is silence in the entity's buffer, whatever the slot before it played.
TEST(udptun_egress_fill, a_slot_with_no_time_leaves_silence_in_the_buffer)
{
    Stream stream{3, 0x11};
    EXPECT_TRUE(stream.arrived);
    stream.fill(avb_entity::TunnelTai::vouched(due(0)));
    EXPECT_TRUE(std::ranges::any_of(stream.audio_buffer, [](float const sample) { return sample != 0.0F; }));
    stream.fill(avb_entity::TunnelTai{});
    EXPECT_TRUE(std::ranges::all_of(stream.audio_buffer, [](float const sample) { return sample == 0.0F; }));
}

// The egress plays by the slot's time whether the reference vouches for it, the tunnel holds it,
// or it is the reference's own and doubted: a held time is how the audio keeps to a clock while
// the reference does not vouch.
TEST(udptun_egress_fill, a_time_is_played_by_whether_or_not_it_is_vouched_for)
{
    Stream stream{3};
    EXPECT_TRUE(stream.arrived);
    stream.fill(avb_entity::TunnelTai::vouched(due(0)));
    stream.fill(avb_entity::TunnelTai::held_at(due(static_cast<int64_t>(SLOT))));
    stream.fill(avb_entity::TunnelTai::doubted(due(2 * static_cast<int64_t>(SLOT))));
    EXPECT_EQ(stream.silent_frames(), uint64_t{0});
    EXPECT_EQ(stream.locks(), uint64_t{1});
    // A held time far from the place the egress has moves it: the read goes where the time says,
    // and finds nothing there.
    stream.fill(avb_entity::TunnelTai::held_at(due(0) + realtime::Nanoseconds{10'000'000'000}));
    EXPECT_EQ(stream.silent_frames(), uint64_t{SLOT});
}

// An egress with no place to read on from takes one from a time that is not vouched for.
TEST(udptun_egress_fill, a_time_that_is_not_vouched_for_gives_an_egress_its_place)
{
    Stream stream{3};
    EXPECT_TRUE(stream.arrived);
    stream.fill(avb_entity::TunnelTai::doubted(due(0)));
    EXPECT_EQ(stream.locks(), uint64_t{1});
    stream.fill(avb_entity::TunnelTai::held_at(due(static_cast<int64_t>(SLOT))));
    EXPECT_EQ(stream.silent_frames(), uint64_t{0});
}

// Wakes that were missed are made up by the time: after a gap of more than half the egress's
// ring the read goes where the slot's time says, and the audio there plays with no silence.
TEST(udptun_egress_fill, after_missed_wakes_the_read_goes_where_the_time_says)
{
    Stream stream{40};  // 1760 frames
    EXPECT_TRUE(stream.arrived);
    stream.fill(avb_entity::TunnelTai::held_at(due(0)));
    stream.fill(avb_entity::TunnelTai::held_at(due(1'632)));
    EXPECT_EQ(stream.silent_frames(), uint64_t{0});
    // The read was at frame 1632 and not on from frame 12: nine slots on it has read up to frame
    // 1751, and the slot after that runs past frame 1759, the last that arrived.
    for (int slot = 1; slot < 10; ++slot) {
        stream.fill(avb_entity::TunnelTai::held_at(due(1'632 + (static_cast<int64_t>(slot) * static_cast<int64_t>(SLOT)))));
    }
    EXPECT_EQ(stream.silent_frames(), uint64_t{0});
    stream.fill(avb_entity::TunnelTai::held_at(due(1'632 + (10 * static_cast<int64_t>(SLOT)))));
    EXPECT_EQ(stream.silent_frames(), uint64_t{4});
}

// With no time and no place there is silence, which is not counted as a gap in audio that was
// playing. The first slot with a time finds the audio where its time puts it.
TEST(udptun_egress_fill, with_no_time_and_no_place_there_is_silence)
{
    Stream stream{3};
    EXPECT_TRUE(stream.arrived);
    stream.fill(avb_entity::TunnelTai{});
    stream.fill(avb_entity::TunnelTai{});
    EXPECT_EQ(stream.locks(), uint64_t{0});
    EXPECT_EQ(stream.silent_frames(), uint64_t{0});
    stream.fill(avb_entity::TunnelTai::vouched(due(0)));
    EXPECT_EQ(stream.locks(), uint64_t{1});
    EXPECT_EQ(stream.silent_frames(), uint64_t{0});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_egress_functional_test)
