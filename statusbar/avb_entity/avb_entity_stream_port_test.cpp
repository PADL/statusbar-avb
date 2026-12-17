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
