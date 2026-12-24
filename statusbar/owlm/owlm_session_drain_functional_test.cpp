// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file owlm_session_drain_functional_test.cpp
/// @brief The tunnel session's drain of a real socket, with the OWLM codec and made-up time: when
/// each datagram of one drain is received. The socket is one end of a local datagram pair, so
/// nothing leaves the process and nothing waits.

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_published.hpp"
#include "statusbar/owlm/owlm_codec.hpp"
#include "statusbar/owlm/owlm_eui64.hpp"
#include "statusbar/owlm/owlm_packet.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_clock_sample.hpp"
#include "statusbar/stats/stats.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/udptun/udptun_session.hpp"
#include "statusbar/udptun/udptun_wire_clock.hpp"

#include <unistd.h>

#include <array>
#include <cstdint>
#include <utility>
#include <vector>

#include <sys/socket.h>

using namespace statusbar;

namespace {

using realtime::MonotonicRawClock;
using realtime::Nanoseconds;
using realtime::UtcClock;

constexpr int64_t SECOND = 1'000'000'000;
constexpr int64_t MILLISECOND = 1'000'000;
constexpr int64_t RAW_AT_PAIR = 100 * SECOND;
constexpr int64_t UTC_AT_PAIR = 1'700'000'000 * SECOND;
constexpr int64_t WORST_CASE_LATENCY = 5 * MILLISECOND;
constexpr ieee::Eui48 OUR_MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x0a};
constexpr ieee::Eui48 THEIR_MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x0b};

/// The smallest and the largest latency a receiver recorded.
using LatencyRange = std::pair<int64_t, int64_t>;

constexpr auto raw_at(int64_t const ns) -> MonotonicRawClock::time_point
{
    return MonotonicRawClock::from_ns(ns);
}

/// A receiver on one end of a local datagram pair; the test writes packets into the other end.
/// Its wire clock is the system clock told one pair: RAW 100 s is UTC_AT_PAIR.
struct SocketReceiver
{
    std::array<int, 2> fds{-1, -1};
    udptun::SystemClockLine system{};
    udptun::WireClock clock{.line = udptun::make_system_clock_line(system)};
    udptun::PerSourceTracker tracker{
        stats::AtomicHistogramConfig{.low_ns = 0, .high_ns = 256 * MILLISECOND, .bin_width_ns = MILLISECOND}, 4};
    udptun::LatencyStats rtt{stats::AtomicHistogramConfig{.low_ns = 0, .high_ns = 256 * MILLISECOND, .bin_width_ns = MILLISECOND}};
    udptun::RedundantRxTracker redundancy{MILLISECOND};
    itc::Published<int64_t> last_stamp{};
    owlm::OwlmCodec codec{};

    SocketReceiver()
    {
        system.tell(
            {.raw = raw_at(RAW_AT_PAIR),
             .reading = {.time = UtcClock::from_ns(UTC_AT_PAIR), .accuracy = Nanoseconds{2'000}, .epoch = 0}});
        EXPECT_EQ(::socketpair(AF_UNIX, SOCK_DGRAM, 0, fds.data()), 0);
    }
    SocketReceiver(SocketReceiver const&) = delete;
    auto operator=(SocketReceiver const&) -> SocketReceiver& = delete;
    ~SocketReceiver()
    {
        (void)::close(fds[0]);  // nothing to do about a close that fails in a test's teardown
        (void)::close(fds[1]);
    }

    [[nodiscard]] auto context() -> udptun::RxContext
    {
        return {
            .udp_fd = fds[0],
            .my_pair_id = owlm::eui64_pair_id(owlm::make_owlm_eui64(OUR_MAC, owlm::PRIMARY_MID_BYTES)),
            .peer = {},
            .source_gate_enabled = false,
            .worst_case_latency_ns = WORST_CASE_LATENCY,
            .peer_tai_offset_ns = 0,
            .clock = clock,
            .tracker = tracker,
            .rtt_stats = rtt,
            .self_redundancy = redundancy,
            .csv_sink = {},
            .last_rx_pt_ns = last_stamp};
    }

    /// Puts a packet from the other end into the socket: sent @p sent_after_ms after the pair.
    void arrive(uint32_t const sequence, int64_t const sent_after_ms)
    {
        std::array<uint8_t, owlm::OwlmPacket::HEADER_SIZE> bytes{};
        int64_t const stamp = UTC_AT_PAIR + (sent_after_ms * MILLISECOND) + WORST_CASE_LATENCY;
        (void)codec.encode(bytes, owlm::make_owlm_eui64(THEIR_MAC, owlm::PRIMARY_MID_BYTES), sequence, stamp, 1'000);
        EXPECT_EQ(::send(fds[1], bytes.data(), bytes.size(), 0), static_cast<ssize_t>(bytes.size()));
    }

    /// The smallest and largest latency recorded for the one remote source seen.
    [[nodiscard]] auto latency_range() const -> LatencyRange
    {
        for (auto const& source : tracker.sources()) {
            if (source.in_use.load()) {
                auto const seen = source.stats->time_stats.snapshot();
                return {seen.min_ns, seen.max_ns};
            }
        }
        return {INT64_MIN, INT64_MIN};
    }
};

}  // namespace

// Given a reader, the drain asks it once for each datagram, after the datagram has left the
// socket: three packets sent a millisecond apart, each read 100 us after it was sent, all
// measure 100 us.
TEST(owlm_session_drain, each_datagram_is_received_at_its_own_reading)
{
    SocketReceiver receiver{};
    auto const ctx = receiver.context();
    for (uint32_t k = 0; k < 3; ++k) {
        receiver.arrive(k, k);
    }
    int reads = 0;
    udptun::drain_rx(receiver.codec, ctx, /*synced=*/true, [&reads]() noexcept {
        return raw_at(RAW_AT_PAIR + (reads++ * MILLISECOND) + 100'000);
    });
    EXPECT_EQ(reads, 3);
    EXPECT_TRUE(receiver.latency_range() == (LatencyRange{100'000, 100'000}));
}

// Told one instant, every datagram of the drain is received then: the same three packets, told
// 100 us after the last was sent, measure 2.1 ms, 1.1 ms and 0.1 ms.
TEST(owlm_session_drain, told_one_instant_every_datagram_is_received_then)
{
    SocketReceiver receiver{};
    auto const ctx = receiver.context();
    for (uint32_t k = 0; k < 3; ++k) {
        receiver.arrive(k, k);
    }
    udptun::drain_rx(receiver.codec, ctx, /*synced=*/true, raw_at(RAW_AT_PAIR + (2 * MILLISECOND) + 100'000));
    EXPECT_TRUE(receiver.latency_range() == (LatencyRange{100'000, 2'100'000}));
}

// An empty socket asks the reader for nothing.
TEST(owlm_session_drain, an_empty_socket_reads_no_time)
{
    SocketReceiver receiver{};
    auto const ctx = receiver.context();
    int reads = 0;
    udptun::drain_rx(receiver.codec, ctx, /*synced=*/true, [&reads]() noexcept {
        ++reads;
        return raw_at(RAW_AT_PAIR);
    });
    EXPECT_EQ(reads, 0);
}

// A datagram from anyone but the peer, on a tunnel that checks, is counted and goes no further:
// no time is read for it. A local pair's datagrams come from no address at all.
TEST(owlm_session_drain, a_datagram_from_another_sender_is_counted_and_reads_no_time)
{
    SocketReceiver receiver{};
    auto ctx = receiver.context();
    ctx.source_gate_enabled = true;
    receiver.arrive(0, 0);
    int reads = 0;
    udptun::drain_rx(receiver.codec, ctx, /*synced=*/true, [&reads]() noexcept {
        ++reads;
        return raw_at(RAW_AT_PAIR);
    });
    EXPECT_EQ(reads, 0);
    EXPECT_EQ(receiver.tracker.dropped_invalid(), uint64_t{1});
    EXPECT_TRUE(receiver.latency_range() == (LatencyRange{INT64_MIN, INT64_MIN}));
}

// A datagram longer than the drain's buffer is counted as cut short and goes no further, and the
// one behind it is still received.
TEST(owlm_session_drain, a_datagram_too_long_is_counted_and_the_next_is_received)
{
    SocketReceiver receiver{};
    auto const ctx = receiver.context();
    // Room in the pair for a datagram this long: the default on some systems is smaller.
    int const room = 65536;
    EXPECT_EQ(::setsockopt(receiver.fds[1], SOL_SOCKET, SO_SNDBUF, &room, sizeof(room)), 0);
    EXPECT_EQ(::setsockopt(receiver.fds[0], SOL_SOCKET, SO_RCVBUF, &room, sizeof(room)), 0);
    std::vector<uint8_t> const too_long(9217, uint8_t{0});
    EXPECT_EQ(::send(receiver.fds[1], too_long.data(), too_long.size(), 0), static_cast<ssize_t>(too_long.size()));
    receiver.arrive(0, 0);
    int reads = 0;
    udptun::drain_rx(receiver.codec, ctx, /*synced=*/true, [&reads]() noexcept {
        ++reads;
        return raw_at(RAW_AT_PAIR + 100'000);
    });
    EXPECT_EQ(reads, 1);
    EXPECT_EQ(receiver.tracker.truncated(), uint64_t{1});
    EXPECT_TRUE(receiver.latency_range() == (LatencyRange{100'000, 100'000}));
}

// The drain after a stop runs until the time it is told passes the end of its window, and
// empties the socket through what it is given each time the socket has something. Time here
// moves 30 ms at each read, and the window is 50 ms: one pass.
TEST(owlm_session_drain, the_drain_after_stop_ends_on_the_time_it_is_told)
{
    SocketReceiver receiver{};
    auto const ctx = receiver.context();
    receiver.arrive(0, 0);
    int reads = 0;
    int drains = 0;
    udptun::drain_inflight_after_stop(
        ctx.udp_fd,
        50 * MILLISECOND,
        [&reads]() noexcept { return raw_at(RAW_AT_PAIR + (reads++ * 30 * MILLISECOND)); },
        [&]() noexcept {
            ++drains;
            udptun::drain_rx(receiver.codec, ctx, /*synced=*/true, raw_at(RAW_AT_PAIR + 400'000));
        });
    EXPECT_EQ(reads, 3);
    EXPECT_EQ(drains, 1);
    EXPECT_TRUE(receiver.latency_range() == (LatencyRange{400'000, 400'000}));
}

// The same drain with its window as a length of time. Time moves 30 ms at each read and the
// window is 50 ms: one pass.
TEST(owlm_session_drain, the_drain_after_stop_takes_its_window_as_a_length_of_time)
{
    SocketReceiver receiver{};
    auto const ctx = receiver.context();
    receiver.arrive(0, 0);
    int reads = 0;
    int drains = 0;
    udptun::drain_inflight_after_stop(
        ctx.udp_fd,
        realtime::Nanoseconds{50 * MILLISECOND},
        [&reads]() noexcept { return raw_at(RAW_AT_PAIR + (reads++ * 30 * MILLISECOND)); },
        [&]() noexcept {
            ++drains;
            udptun::drain_rx(receiver.codec, ctx, /*synced=*/true, raw_at(RAW_AT_PAIR + 400'000));
        });
    EXPECT_EQ(reads, 3);
    EXPECT_EQ(drains, 1);
    EXPECT_TRUE(receiver.latency_range() == (LatencyRange{400'000, 400'000}));
}

// A window of no time at all: the first read is already at its end, and the socket is left.
TEST(owlm_session_drain, a_drain_window_of_no_time_reads_the_clock_and_stops)
{
    SocketReceiver receiver{};
    auto const ctx = receiver.context();
    receiver.arrive(0, 0);
    int reads = 0;
    int drains = 0;
    udptun::drain_inflight_after_stop(
        ctx.udp_fd,
        realtime::Nanoseconds{0},
        [&reads]() noexcept { return raw_at(RAW_AT_PAIR + (reads++ * MILLISECOND)); },
        [&drains]() noexcept { ++drains; });
    EXPECT_EQ(reads, 2);
    EXPECT_EQ(drains, 0);
}

TEST_MAIN(statusbar_owlm, owlm_session_drain_functional_test)
