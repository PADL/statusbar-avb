// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// StreamPort: the backend name is parsed and refused when it is not one,
// the guard is free on a closed port, a test port carries frames in process,
// and the frame builder writes the tagged header the stream entities have
// always put on the wire.

#include "statusbar/avb_entity/avb_entity_stream_port.hpp"

#include "statusbar/avb_entity/avb_entity_stream_rx_handler.hpp"
#include "statusbar/net/net_error.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>

using namespace statusbar;
using namespace statusbar::avb_entity;

TEST(stream_port, a_name_that_is_not_a_backend_is_refused_before_any_socket)
{
    StreamPort port;
    auto const status = port.open({.backend = "packet", .interface_name = "lo"});
    EXPECT_FALSE(status.has_value());
    EXPECT_EQ(status.error(), make_error_code(net::NetError::invalid_argument));
    EXPECT_FALSE(port.valid());
    EXPECT_FALSE(port.serialized());
    EXPECT_EQ(port.fd(), -1);
}

// auto through plain open(), as the AM824 and stereo entities call it: xdp, then rawnet, xdp's refusal kept.
// Neither opens on an interface that does not exist; auto is not refused as a name.
TEST(stream_port, the_auto_backend_tries_xdp_then_rawnet)
{
    StreamPort port;
    auto const status = port.open({.backend = STREAM_BACKEND_AUTO, .interface_name = "sb-no-such0"});
    EXPECT_FALSE(status.has_value());
    EXPECT_NE(status.error(), make_error_code(net::NetError::invalid_argument));
    EXPECT_TRUE(static_cast<bool>(port.xdp_error()));
    EXPECT_FALSE(port.valid());
}

// A named backend leaves no xdp refusal behind, even after an auto open refused one.
TEST(stream_port, a_named_backend_clears_the_xdp_refusal)
{
    StreamPort port;
    (void)port.open_resolved({.backend = STREAM_BACKEND_AUTO, .interface_name = "sb-no-such0"});
    EXPECT_TRUE(static_cast<bool>(port.xdp_error()));
    (void)port.open_resolved({.backend = "rawnet", .interface_name = "sb-no-such0"});
    EXPECT_FALSE(static_cast<bool>(port.xdp_error()));
}

// A test port opened with launch times reports them, as an xdp socket with TX metadata does; it is
// no xdp socket, and a close or an untimed open removes them.
TEST(stream_port, a_test_port_opened_with_launch_times_carries_them)
{
    StreamPort port;
    EXPECT_FALSE(port.tx_launch_time());
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 2}}, /*launch_time=*/true).has_value());
    EXPECT_TRUE(port.tx_launch_time());
    EXPECT_TRUE(port.xdp() == nullptr);
    port.close();
    EXPECT_FALSE(port.tx_launch_time());
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 2}}).has_value());
    EXPECT_FALSE(port.tx_launch_time());
}

// A launch time asked of a port that does not open is no launch-time refusal: the open's error is the answer.
TEST(stream_port, a_port_that_does_not_open_leaves_no_launch_time_refusal)
{
    StreamPort port;
    EXPECT_FALSE(port.open_resolved({.backend = "xdp", .interface_name = "sb-no-such0", .tx_launch_time = true}).has_value());
    EXPECT_FALSE(static_cast<bool>(port.launch_time_error()));
    EXPECT_FALSE(port.tx_launch_time());
}

namespace {

/// A PHC this far ahead of CLOCK_MONOTONIC_RAW in the launch-time tests.
constexpr int64_t PHC_AHEAD_NS = 1'000'000'000'000;
/// How far apart the port's clock reads and the test's may land.
constexpr int64_t READ_SLACK_NS = 50'000'000;

auto raw_in(int64_t const ns) -> StreamPort::RawTimePoint
{
    return realtime::read_monotonic_raw() + realtime::Nanoseconds{ns};
}

auto near(int64_t const got, int64_t const want) -> bool
{
    return got >= want - READ_SLACK_NS && got <= want + READ_SLACK_NS;
}

auto timed_test_port(StreamPort& port) -> bool
{
    port.set_phc_clock([] { return realtime::read_monotonic_raw_ns() + PHC_AHEAD_NS; });
    return port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 5}}, /*launch_time=*/true).has_value();
}

}  // namespace

TEST(stream_port, a_port_without_launch_times_gives_none)
{
    StreamPort port;
    port.set_phc_clock([] { return int64_t{5'000'000'000}; });
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 2}}).has_value());
    EXPECT_EQ(port.launch_time(raw_in(500'000)), int64_t{0});
    EXPECT_EQ(port.launch_time_on_phc(6'000'000'000), int64_t{0});
    EXPECT_EQ(port.launch_order().launched_late(), uint64_t{0});
}

TEST(stream_port, a_timed_port_without_a_phc_clock_gives_none)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 2}}, /*launch_time=*/true).has_value());
    EXPECT_EQ(port.launch_time(raw_in(500'000)), int64_t{0});
}

// A departure on CLOCK_MONOTONIC_RAW lands on the PHC by the PHC's offset; no departure is now.
TEST(stream_port, a_departure_is_turned_into_the_phc_time)
{
    StreamPort port;
    EXPECT_TRUE(timed_test_port(port));
    auto const departure = raw_in(2'000'000);
    int64_t const at = port.launch_time(departure);
    EXPECT_TRUE(near(at, StreamPort::RawTimePoint::clock::to_ns(departure) + PHC_AHEAD_NS));
    int64_t const now = port.launch_time(StreamPort::RawTimePoint{});
    EXPECT_TRUE(now >= at);  // now is before the departure: held at it, in order
    EXPECT_EQ(port.launch_order().launched_late(), uint64_t{0});
}

// A departure behind the last frame's is held at it and counted; one withdrawn holds back nothing.
TEST(stream_port, launch_times_never_go_back_unless_withdrawn)
{
    StreamPort port;
    EXPECT_TRUE(timed_test_port(port));
    int64_t const first = port.launch_time(raw_in(2'000'000));
    EXPECT_EQ(port.launch_time(raw_in(1'000'000)), first);
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{1});
    int64_t const later = port.launch_time(raw_in(3'000'000));
    port.withdraw_launch_time();
    int64_t const after = port.launch_time(raw_in(2'500'000));
    EXPECT_TRUE(after < later && after > first);
}

// A PHC that gives no reading (0): a frame keeps its place after the last, timed by the last offset
// read; nothing is counted; with a reading back, the order goes on.
TEST(stream_port, a_stalled_phc_holds_frames_in_order)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 2}}, /*launch_time=*/true).has_value());
    int64_t phc = 5'000'000'000;
    port.set_phc_clock([&phc] { return phc; });
    EXPECT_EQ(port.launch_time_on_phc(5'000'500'000), int64_t{5'000'500'000});
    phc = 0;
    EXPECT_EQ(port.launch_time_on_phc(5'000'400'000), int64_t{5'000'500'000});  // behind the last: held
    EXPECT_EQ(port.launch_time_on_phc(5'000'600'000), int64_t{5'000'600'000});
    EXPECT_TRUE(port.launch_time(raw_in(1'000'000)) >= int64_t{5'000'600'000});  // the last offset, in order
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{0});
    phc = 5'000'700'000;
    EXPECT_TRUE(port.launch_time_on_phc(5'000'100'000) > int64_t{5'000'600'000});  // held and counted
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{1});
}

namespace {

/// The sending PHC's time in the kick tests: well past zero.
constexpr uint64_t KICK_T = 5'000'000'000;

/// Start a frame on @p port timed for @p wanted_ns and commit it: whether the port accepted it, the
/// time withdrawn when not, as TalkerStreams does.
auto commit_timed(StreamPort& port, uint64_t const wanted_ns) -> bool
{
    auto const slot = port.port().tx_start(port.launch_time_on_phc(wanted_ns));
    if (!slot) {
        port.withdraw_launch_time();
        return false;
    }
    bool const committed = port.port().tx_commit(slot->handle, 60).has_value();
    if (!committed) {
        port.withdraw_launch_time();
    }
    return committed;
}

}  // namespace

// A frame committed before its launch time but kicked after it counts late at the kick, the PHC read
// once after it; the frame on the wire keeps the time it was given. Nothing held: no read.
TEST(stream_port, a_frame_kicked_after_its_launch_time_counts_late)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, /*launch_time=*/true).has_value());
    int64_t phc = KICK_T;
    int reads = 0;
    port.set_phc_clock([&phc, &reads] {
        ++reads;
        return phc;
    });
    EXPECT_TRUE(commit_timed(port, KICK_T + 50'000));
    EXPECT_TRUE(commit_timed(port, KICK_T + 200'000));
    phc = KICK_T + 60'000;
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(reads, 3);  // one a commit, one after the kick
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{1});
    EXPECT_EQ(port.kick_check().max_kicked_late_ns(), uint64_t{10'000});
    EXPECT_EQ(port.launch_order().launched_late(), uint64_t{0});
    auto const first = port.test_port()->pop_tx();
    EXPECT_TRUE(first.has_value() && first->launch_time_ns == int64_t{KICK_T + 50'000});
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(reads, 3);
}

// A frame the ring refused is withdrawn: the next frame is not held at its time, and only the
// committed frames are checked at the kick.
TEST(stream_port, a_refused_frame_is_withdrawn_from_the_order_and_the_kick_check)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, /*launch_time=*/true).has_value());
    int64_t phc = KICK_T;
    port.set_phc_clock([&phc] { return phc; });
    auto* const wire = port.test_port();
    EXPECT_TRUE(commit_timed(port, KICK_T + 50'000));
    wire->refuse_commits(true);
    EXPECT_FALSE(commit_timed(port, KICK_T + 500'000));
    wire->refuse_commits(false);
    EXPECT_TRUE(commit_timed(port, KICK_T + 100'000));
    (void)wire->pop_tx();
    auto const after = wire->pop_tx();
    EXPECT_TRUE(after.has_value() && after->launch_time_ns == int64_t{KICK_T + 100'000});
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{0});
    phc = KICK_T + 600'000;
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{2});
}

// Frames another thread kicks are forgotten unchecked; the next kick here checks its own.
TEST(stream_port, frames_kicked_elsewhere_are_forgotten)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, /*launch_time=*/true).has_value());
    int64_t phc = KICK_T;
    port.set_phc_clock([&phc] { return phc; });
    EXPECT_TRUE(commit_timed(port, KICK_T + 50'000));
    port.kicked_elsewhere();
    phc = KICK_T + 600'000;
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{0});
    phc = KICK_T + 700'000;
    EXPECT_TRUE(commit_timed(port, KICK_T + 750'000));
    phc = KICK_T + 800'000;
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{1});
}

TEST(stream_port, a_closed_port_is_not_serialised_and_its_guard_is_free)
{
    StreamPort port;
    {
        StreamPort::Guard const guard{port};
        StreamPort::Guard const another{port};  // would deadlock if the lock were taken
    }
    EXPECT_FALSE(port.serialized());
    EXPECT_FALSE(port.port().tx_start().has_value());
}

TEST(stream_port, a_test_port_opens_in_process_and_captures_the_frames_sent)
{
    StreamPort port;
    EXPECT_TRUE(port.test_port() == nullptr);
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    EXPECT_TRUE(port.valid());
    EXPECT_EQ(port.generation(), 1U);
    EXPECT_TRUE(port.describe().starts_with("test"));
    auto* const wire = port.test_port();
    EXPECT_TRUE(wire != nullptr);
    {
        StreamPort::Guard const guard{port};
        auto const slot = port.port().tx_start();
        EXPECT_TRUE(slot.has_value() && port.port().tx_commit(slot->handle, 60).has_value());
    }
    auto const sent = wire != nullptr ? wire->pop_tx() : std::nullopt;
    EXPECT_EQ(sent.has_value() ? sent->frame.size() : 0, size_t{60});

    port.close();
    EXPECT_FALSE(port.valid());
    EXPECT_TRUE(port.test_port() == nullptr);
}

TEST(stream_port, build_stream_frame_writes_a_tagged_avtp_header_then_the_payload)
{
    std::array<uint8_t, 64> buffer{};
    ieee::Eui48 const dest{0x91, 0xE0, 0xF0, 0x00, 0x0E, 0x80};
    ieee::Eui48 const src{0x02, 0x11, 0x22, 0x33, 0x44, 0x55};
    std::array<uint8_t const, 4> const payload{0x02, 0x81, 0x00, 0x00};

    auto const length = build_stream_frame(buffer, dest, src, 2, 3, payload);
    EXPECT_EQ(length, size_t{18 + 4});

    std::array<uint8_t const, 22> const expected{
        0x91, 0xE0, 0xF0, 0x00, 0x0E, 0x80,  // dest
        0x02, 0x11, 0x22, 0x33, 0x44, 0x55,  // src
        0x81, 0x00, 0x60, 0x02,              // 802.1Q: PCP 3, DEI 0, VID 2
        0x22, 0xF0,                          // AVTP
        0x02, 0x81, 0x00, 0x00,              // payload
    };
    for (size_t i = 0; i < expected.size(); ++i) {
        EXPECT_EQ(buffer[i], expected[i]);
    }
}

TEST(stream_port, build_stream_frame_refuses_a_buffer_too_small_for_the_frame)
{
    std::array<uint8_t, 20> buffer{};
    std::array<uint8_t const, 4> const payload{0x02, 0x81, 0x00, 0x00};
    EXPECT_EQ(build_stream_frame(buffer, ieee::Eui48{}, ieee::Eui48{}, 2, 3, payload), size_t{0});
    for (auto const byte : buffer) {
        EXPECT_EQ(byte, uint8_t{0});
    }
}

TEST(stream_port, a_handler_on_a_closed_port_is_finished)
{
    // A reactor retires a finished handler. One attached to a port that
    // has since closed is finished, so a restart's handler is the only one
    // left draining the port's next open.
    StreamPort port;
    EXPECT_EQ(port.generation(), 0U);
    StreamRxHandler const handler{port, {}, [] {}};
    EXPECT_TRUE(handler.finished());
    EXPECT_EQ(handler.fd(), -1);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_stream_port_test)
