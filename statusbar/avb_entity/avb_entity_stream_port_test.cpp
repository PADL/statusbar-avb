// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// StreamPort: the backend name is parsed and refused when it is not one,
// the guard is free on a closed port, a test port carries frames in process,
// and the frame builder writes the tagged header the stream entities have
// always put on the wire.

#include "statusbar/avb_entity/avb_entity_stream_port.hpp"

#include "statusbar/avb_entity/avb_entity_stream_rx_handler.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/net/net_error.hpp"
#include "statusbar/net/net_tc_launch_time.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cerrno>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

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

// The auto backend through plain open(), as the AM824 and stereo entities call it: xdp, then rawnet, xdp's
// refusal kept. Neither opens on an interface that does not exist; auto is not refused as a name.
TEST(stream_port, the_auto_backend_tries_xdp_then_rawnet)
{
    StreamPort port;
    auto const status = port.open({.backend = STREAM_BACKEND_AUTO, .interface_name = "sb-no-such0"});
    EXPECT_FALSE(status.has_value());
    EXPECT_TRUE(static_cast<bool>(port.xdp_error()));
    EXPECT_FALSE(port.valid());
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

// The xdp backend's frames go to the queue it is bound to; every other backend's go wherever the
// interface's priority map sends the stream priority.
TEST(stream_port, the_frames_reach_a_queue_by_the_stream_priority_or_by_the_queue_xdp_is_bound_to)
{
    using net::EthernetBackend;
    using net::tc::TxQueuePath;
    StreamPortConfig const config{.stream_pcp = 2, .xdp_queue = 9};
    auto const same = [](TxQueuePath const& a, TxQueuePath const& b) {
        return (a.bound_queue == b.bound_queue) && (a.priority == b.priority);
    };
    EXPECT_TRUE(same(tx_queue_path_of(EthernetBackend::rawnet, config), TxQueuePath{.priority = 2}));
    EXPECT_TRUE(same(tx_queue_path_of(EthernetBackend::mmap, config), TxQueuePath{.priority = 2}));
    EXPECT_TRUE(same(tx_queue_path_of(EthernetBackend::driver, config), TxQueuePath{.priority = 2}));
    EXPECT_TRUE(same(tx_queue_path_of(EthernetBackend::xdp, config), TxQueuePath{.bound_queue = 9, .priority = 2}));
    StreamPortConfig const past_any_queue{.stream_pcp = 3, .xdp_queue = 0x12345};
    EXPECT_TRUE(same(tx_queue_path_of(EthernetBackend::xdp, past_any_queue), TxQueuePath{.bound_queue = 0xFFFF, .priority = 3}));
}

// A closed port and a test port are on no interface: nothing is read, and they reach no queue.
TEST(stream_port, a_closed_port_and_a_test_port_reach_no_timed_queue_without_asking)
{
    StreamPort port;
    auto const closed = port.untimed_frames_reach();
    EXPECT_TRUE(closed.has_value() && (!closed->has_value()));
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    auto const test = port.untimed_frames_reach();
    EXPECT_TRUE(test.has_value() && (!test->has_value()));
}

// What is said of it: a warning that names the queue and the cure for a launch-time queue, nothing
// for none, and a debug line where the queues could not be read.
TEST(stream_port, a_timed_queue_the_frames_reach_untimed_is_warned_of)
{
    using Reached = StatusValue<std::optional<net::tc::TimedQueue>>;
    logging::LogChannel<4> channel{logging::lit("test"), logging::LogLevel::Debug};
    log_untimed_frames_reach(channel.logger(), "eth7", Reached{std::nullopt});
    EXPECT_FALSE(channel.drain_one().has_value());

    log_untimed_frames_reach(channel.logger(), "eth7", Reached{net::tc::TimedQueue{.queue = 9, .etf_delta_ns = 150'000}});
    auto const warned = channel.drain_one();
    EXPECT_TRUE(warned.has_value());
    if (logging::compiled_in && warned.has_value()) {
        EXPECT_TRUE(warned->level == logging::LogLevel::Warning);
        EXPECT_EQ(
            warned->message(),
            std::string{"stream port on eth7: TX queue 9 is in launch-time mode (an offloaded etf, delta 150000 ns) and this "
                        "port gives its frames no launch time: they will leave late and sends will be refused "
                        "(tx_commit_would_block). Remove the etf, or send by a queue without one"});
    }

    log_untimed_frames_reach(channel.logger(), "eth7", Reached{failure(net::NetError::not_supported)});
    auto const unread = channel.drain_one();
    EXPECT_TRUE(unread.has_value());
    if (logging::compiled_in && unread.has_value()) {
        EXPECT_TRUE(unread->level == logging::LogLevel::Debug);
        EXPECT_TRUE(unread->message().starts_with("stream port on eth7: its TX queues were not read"));
    }
    EXPECT_FALSE(channel.drain_one().has_value());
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

TEST(stream_port, a_port_without_an_xdp_socket_gives_no_launch_time)
{
    StreamPort port;
    port.set_phc_clock([] { return int64_t{5'000'000'000}; });
    EXPECT_FALSE(port.tx_launch_time());
    EXPECT_TRUE(port.xdp() == nullptr);
    EXPECT_EQ(port.launch_time(6'000'000'000), int64_t{0});
    EXPECT_EQ(port.launch_order().launched_late(), uint64_t{0});
}

// A PHC that gives no reading (0) tells the order nothing: a timed frame keeps its place after the
// frame before it (held at the last launch time; the NIC sends it at once, in order), an untimed
// one stays untimed, nothing is counted; a reading back, the order continues.
TEST(stream_port, a_stalled_phc_holds_frames_in_order)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 2}}, /*launch_time=*/true).has_value());
    int64_t phc = 5'000'000'000;
    port.set_phc_clock([&phc] { return phc; });
    EXPECT_EQ(port.launch_time(5'000'500'000), int64_t{5'000'500'000});
    phc = 0;
    EXPECT_EQ(port.launch_time(5'000'400'000), int64_t{5'000'500'000});  // behind the last: held, in order
    EXPECT_EQ(port.launch_time(5'000'600'000), int64_t{5'000'600'000});
    EXPECT_EQ(port.launch_time(0), int64_t{0});
    EXPECT_EQ(port.launch_order().steps(), uint64_t{0});
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{0});
    phc = 5'000'700'000;
    EXPECT_EQ(port.launch_time(5'000'100'000), int64_t{5'000'600'000});  // held and, with a reading, counted
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{1});
}

// A counter reset asked for from any thread zeroes the launch order's counters at the next
// end_cycle(), on the thread that drives the port, and not before.
TEST(stream_port, a_counter_reset_applies_at_the_end_of_the_cycle)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 2}}, /*launch_time=*/true).has_value());
    port.set_phc_clock([] { return int64_t{5'000'000'000}; });
    (void)port.launch_time(5'000'500'000);
    (void)port.launch_time(5'000'100'000);  // 400 us behind the last: held, one clamp
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{1});
    port.reset_counters();
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{1});
    EXPECT_TRUE(port.end_cycle().has_value());
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{0});
}

// The threading is chosen before the port opens, adopted by the open, and refused while open.
TEST(stream_port, single_threaded_is_adopted_at_the_open_and_refused_while_open)
{
    StreamPort port;
    EXPECT_TRUE(port.set_single_threaded(true).has_value());
    EXPECT_FALSE(port.single_threaded());  // not open yet
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 3}}).has_value());
    EXPECT_TRUE(port.single_threaded() && !port.serialized() && port.writes_in_place());
    EXPECT_FALSE(port.set_single_threaded(false).has_value());
    port.close();
    EXPECT_TRUE(port.set_single_threaded(false).has_value());
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 3}}).has_value());
    EXPECT_TRUE(!port.single_threaded() && port.serialized() && !port.writes_in_place());
}

namespace {

/// The sending PHC's time in the late_at_kick tests: well past zero.
constexpr uint64_t KICK_T = 5'000'000'000;

/// Start a frame on @p port, time it for @p wanted_ns and commit it: whether the port took it, the
/// time withdrawn when not (as TalkerStreams does).
auto commit_timed(StreamPort& port, uint64_t const wanted_ns) -> bool
{
    auto const slot = port.port().tx_start();
    if (!slot) {
        return false;
    }
    if (!port.stamp_launch_time(slot->handle, wanted_ns)) {
        (void)port.port().tx_cancel(slot->handle);  // refused by the window: dropped
        return false;
    }
    bool const committed = port.port().tx_commit(slot->handle, 60).has_value();
    if (!committed) {
        port.withdraw_launch_time();
    }
    return committed;
}

}  // namespace

// By default the kick checks nothing and a withdrawn time keeps its place: the port behaves as it always has.
TEST(stream_port, by_default_a_kick_checks_nothing_and_a_withdraw_changes_nothing)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, /*launch_time=*/true).has_value());
    int64_t phc = KICK_T;
    port.set_phc_clock([&phc] { return phc; });
    EXPECT_EQ(port.launch_time(KICK_T + 500'000), int64_t{KICK_T + 500'000});
    port.withdraw_launch_time();
    EXPECT_EQ(port.launch_time(KICK_T + 100'000), int64_t{KICK_T + 500'000});  // held at the last, as before
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{1});
    phc = KICK_T + 600'000;
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(port.test_port()->tx_flushes(), size_t{1});
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{0});
}

// With late_at_kick, a frame committed before its launch time but kicked after it counts late at the kick, the PHC
// read once after it; the frame on the wire keeps the time it was given.
TEST(stream_port, at_the_kick_a_frame_kicked_after_its_time_counts_late)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, true, /*late_at_kick=*/true).has_value());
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
    EXPECT_EQ(port.kick_check().max_kicked_late(), realtime::Nanoseconds{10'000});
    EXPECT_EQ(port.launch_order().launched_late(), uint64_t{0});
    auto const first = port.test_port()->pop_tx();
    EXPECT_TRUE(first.has_value() && first->launch_time_ns == int64_t{KICK_T + 50'000});
    EXPECT_TRUE(port.tx_flush().has_value());  // nothing held: no read
    EXPECT_EQ(reads, 3);
}

// With late_at_kick, a frame the ring refused is withdrawn: the next frame is not held at its time, and only the
// committed frames are checked at the kick.
TEST(stream_port, at_the_kick_a_refused_frame_is_withdrawn)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, true, /*late_at_kick=*/true).has_value());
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

// With late_at_kick, frames another thread kicks are forgotten unchecked, and a counter reset zeroes the kick
// check's counters with the order's at the end of the cycle.
TEST(stream_port, at_the_kick_frames_kicked_elsewhere_are_forgotten_and_a_reset_clears_the_count)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, true, /*late_at_kick=*/true).has_value());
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
    port.reset_counters();
    EXPECT_TRUE(port.end_cycle().has_value());
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{0});
}

// A kick refused with ENETDOWN (the adapter down through a reset, before its carrier loss is told) forgets its frames
// unread: they wait for the adapter, not the kick. One refused otherwise (EAGAIN) keeps them for the next kick, which
// counts a frame kicked after its time late.
TEST(stream_port, frames_at_a_kick_refused_while_the_adapter_is_down_are_not_late)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 5}}, true, /*late_at_kick=*/true).has_value());
    int64_t phc = KICK_T;
    port.set_phc_clock([&phc] { return phc; });
    port.test_port()->refuse_flushes_with_errno(ENETDOWN);
    EXPECT_TRUE(commit_timed(port, KICK_T + 50'000));
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_FALSE(port.kick_check().holding());
    port.test_port()->refuse_flushes_with_errno(0);
    phc = KICK_T + 45'000'000;  // the first kick the adapter accepts after its reset
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{0});
    port.test_port()->refuse_flushes_with_errno(EAGAIN);
    EXPECT_TRUE(commit_timed(port, KICK_T + 45'050'000));
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_TRUE(port.kick_check().holding());
    port.test_port()->refuse_flushes_with_errno(0);
    phc = KICK_T + 45'060'000;
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{1});
    EXPECT_EQ(port.test_port()->tx_flush_refusals(), size_t{2});
}

// Without a carrier no frame counts late at the kick, however long the link was away (a driver may reset its queue
// under the frames): they are forgotten unread. With the carrier back a frame kicked after its time counts again.
TEST(stream_port, without_a_carrier_no_frame_counts_late_at_the_kick)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, true, /*late_at_kick=*/true).has_value());
    int64_t phc = KICK_T;
    port.set_phc_clock([&phc] { return phc; });
    EXPECT_TRUE(port.carrier());
    port.set_carrier(false);
    EXPECT_TRUE(commit_timed(port, KICK_T + 50'000));
    EXPECT_TRUE(commit_timed(port, KICK_T + 100'000));
    phc = KICK_T + 53'000'000;  // kicked after an adapter reset
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{0});
    EXPECT_FALSE(port.kick_check().holding());
    EXPECT_EQ(port.test_port()->tx_flushes(), size_t{1});
    port.set_carrier(true);
    EXPECT_TRUE(commit_timed(port, KICK_T + 53'050'000));
    phc = KICK_T + 53'060'000;
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{1});
}

// With a kick clock, the commits read the PHC clock (a reading cached at the tick's start) and the kick reads the kick
// clock, once, with a frame held: a frame on time at the cached reading counts late at the kick clock's.
TEST(stream_port, the_kick_is_checked_against_the_kick_clock_when_one_is_set)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, true, /*late_at_kick=*/true).has_value());
    int phc_reads = 0;
    int kick_reads = 0;
    port.set_phc_clock([&phc_reads] {
        ++phc_reads;
        return int64_t{KICK_T};
    });
    port.set_kick_clock([&kick_reads] {
        ++kick_reads;
        return int64_t{KICK_T + 60'000};
    });
    EXPECT_TRUE(commit_timed(port, KICK_T + 50'000));
    EXPECT_TRUE(commit_timed(port, KICK_T + 200'000));
    EXPECT_TRUE(port.tx_flush().has_value());
    EXPECT_EQ(phc_reads, 2);
    EXPECT_EQ(kick_reads, 1);
    EXPECT_EQ(port.kick_check().kicked_late(), uint64_t{1});
    EXPECT_TRUE(port.tx_flush().has_value());  // nothing held: no read
    EXPECT_EQ(kick_reads, 1);
}

// With a launch window and send_untimed, a frame past its horizon goes untimed, counted, and holds back no later frame,
// and a frame with no wanted time goes untimed rather than at the PHC's reading. Without a window, as before.
TEST(stream_port, a_launch_window_untimes_a_frame_past_its_horizon)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, true, /*late_at_kick=*/true).has_value());
    port.set_phc_clock([] { return int64_t{KICK_T}; });
    EXPECT_EQ(port.launch_time(0), int64_t{KICK_T});  // no window: now
    EXPECT_TRUE(port.set_launch_window({.horizon = realtime::Nanoseconds{1'000'000}, .send_untimed = true}));
    EXPECT_TRUE(commit_timed(port, KICK_T + 100'000));
    EXPECT_TRUE(commit_timed(port, KICK_T + 5'000'000));
    EXPECT_TRUE(commit_timed(port, 0));
    EXPECT_TRUE(commit_timed(port, KICK_T + 200'000));
    auto const next_launch = [wire = port.test_port()] {
        auto const frame = wire->pop_tx();
        return frame ? frame->launch_time_ns : int64_t{-1};
    };
    EXPECT_EQ(next_launch(), int64_t{KICK_T + 100'000});
    EXPECT_EQ(next_launch(), int64_t{0});  // past the horizon
    EXPECT_EQ(next_launch(), int64_t{0});  // no time wanted
    EXPECT_EQ(next_launch(), int64_t{KICK_T + 200'000});
    EXPECT_EQ(port.out_of_window(), uint64_t{1});
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{0});
}

// Without send_untimed (a NIC that needs every frame timed), a frame past the window's horizon is refused and dropped,
// counted, and holds back no later frame; the frames inside it keep their times.
TEST(stream_port, a_frame_past_the_horizon_is_dropped_without_send_untimed)
{
    StreamPort port;
    EXPECT_TRUE(port.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 4}}, true, /*late_at_kick=*/true).has_value());
    port.set_phc_clock([] { return int64_t{KICK_T}; });
    EXPECT_TRUE(port.set_launch_window({.horizon = realtime::Nanoseconds{1'000'000}}));
    EXPECT_EQ(port.launch_time(KICK_T + 5'000'000), StreamPort::LAUNCH_REFUSED);
    EXPECT_TRUE(commit_timed(port, KICK_T + 100'000));
    EXPECT_FALSE(commit_timed(port, KICK_T + 5'000'000));
    EXPECT_TRUE(commit_timed(port, KICK_T + 200'000));
    auto* const wire = port.test_port();
    auto const next_launch = [wire] {
        auto const frame = wire->pop_tx();
        return frame ? frame->launch_time_ns : int64_t{-1};
    };
    EXPECT_EQ(next_launch(), int64_t{KICK_T + 100'000});
    EXPECT_EQ(next_launch(), int64_t{KICK_T + 200'000});
    EXPECT_EQ(next_launch(), int64_t{-1});  // the far frame never reached the wire
    EXPECT_EQ(port.out_of_window(), uint64_t{2});
    EXPECT_EQ(port.launch_order().clamped(), uint64_t{0});
}

// The groups a handler joins at its start are joined in its constructor, which has nobody to tell.
// It keeps how many the port would not join and the error the port gave for the first of them, so
// the one that made the handler can warn and say why. A group that is not set is not joined at all.
TEST(stream_port, a_handler_keeps_why_its_port_would_not_join_a_group)
{
    std::array<ieee::Eui48, 3> const groups{
        ieee::Eui48{0x91, 0xe0, 0xf0, 0x00, 0x01, 0x01}, ieee::Eui48{}, ieee::Eui48{0x91, 0xe0, 0xf0, 0x00, 0x01, 0x02}};

    StreamPort open;
    EXPECT_TRUE(open.open_test({.hardware_address = ieee::Eui48{0x02, 0, 0, 0, 0, 1}}).has_value());
    StreamRxHandler const joined{open, groups, [] {}};
    EXPECT_EQ(joined.groups_not_joined(), size_t{0});
    EXPECT_TRUE(joined.join_status().has_value());
    EXPECT_EQ(open.test_port()->joined_multicast_groups().size(), size_t{2});

    StreamPort closed;  // never opened: every join on it is refused, not_connected
    StreamRxHandler const refused{closed, groups, [] {}};
    EXPECT_EQ(refused.groups_not_joined(), size_t{2});
    EXPECT_TRUE(refused.join_status() == Status{failure(net::NetError::not_connected)});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_stream_port_test)
