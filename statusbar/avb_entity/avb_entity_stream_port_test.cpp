// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// StreamPort: the backend name is parsed and refused when it is not one,
// the guard is free on a closed port, a test port carries frames in process,
// and the frame builder writes the tagged header the stream entities have
// always put on the wire.

#include "statusbar/avb_entity/avb_entity_stream_port.hpp"

#include "statusbar/avb_entity/avb_entity_stream_rx_handler.hpp"
#include "statusbar/net/net_error.hpp"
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
