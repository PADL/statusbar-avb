// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// StreamPort on a real interface: a veth pair, which accepts an xdp socket but
// honours no launch time. Needs root; skipped without it.

#include "statusbar/avb_entity/avb_entity_stream_port.hpp"
#include "statusbar/net/net_error.hpp"
#include "statusbar/test/test.hpp"

#include <cstdlib>
#include <string>
#include <system_error>

#if defined(__linux__)
#    include <unistd.h>
#endif

using namespace statusbar;
using namespace statusbar::avb_entity;

#if defined(__linux__)

namespace {

constexpr char const* VETH_A = "sbport0";
constexpr char const* VETH_B = "sbport1";

auto run(std::string const& command) -> bool
{
    return std::system(command.c_str()) == 0;  // NOLINT(cert-env33-c): a test's ip(8) call, fixed names
}

/// A veth pair, up, removed when the value goes.
struct VethPair
{
    bool made{false};
    VethPair()
    {
        (void)run(std::string{"ip link del "} + VETH_A + " 2>/dev/null");
        made =
            run(std::string{"ip link add "} + VETH_A + " type veth peer name " + VETH_B + " && ip link set " + VETH_A +
                " up && ip link set " + VETH_B + " up");
    }
    ~VethPair() { (void)run(std::string{"ip link del "} + VETH_A + " 2>/dev/null"); }
    VethPair(VethPair const&) = delete;
    auto operator=(VethPair const&) -> VethPair& = delete;
};

}  // namespace

// A veth accepts an xdp socket but no launch time: asked for one, the port opens xdp untimed and says why.
TEST(stream_port_veth, a_refused_launch_time_opens_the_port_untimed_with_its_reason)
{
    if (::geteuid() != 0) {
        SKIP("needs root");
    }
    VethPair const veth;
    if (!veth.made) {
        SKIP("could not create a veth pair");
    }
    StreamPort port;
    if (!port.open({.backend = "xdp", .interface_name = VETH_A})) {
        SKIP("no xdp socket on this host");
    }
    port.close();
    auto const opened = port.open_resolved({.backend = "xdp", .interface_name = VETH_A, .tx_launch_time = true});
    EXPECT_TRUE(opened.has_value());
    EXPECT_TRUE(port.xdp() != nullptr);
    EXPECT_FALSE(port.tx_launch_time());
    EXPECT_TRUE(static_cast<bool>(port.launch_time_error()));
}

// rawnet carries no launch time at all: asked for one, it opens and says it is not supported.
TEST(stream_port_veth, rawnet_asked_for_launch_time_opens_untimed)
{
    if (::geteuid() != 0) {
        SKIP("needs root");
    }
    VethPair const veth;
    if (!veth.made) {
        SKIP("could not create a veth pair");
    }
    StreamPort port;
    EXPECT_TRUE(port.open_resolved({.backend = "rawnet", .interface_name = VETH_A, .tx_launch_time = true}).has_value());
    EXPECT_FALSE(port.tx_launch_time());
    EXPECT_EQ(port.launch_time_error(), make_error_code(net::NetError::not_supported));
}

#endif  // __linux__

TEST_MAIN(statusbar_avb_entity, avb_entity_stream_port_functional_test)
