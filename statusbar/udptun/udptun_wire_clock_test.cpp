// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_wire_clock.hpp"

#include "statusbar/gptp/gptp_time_bridge.hpp"
#include "statusbar/gptp/gptp_time_bridge_test_support.hpp"
#include "statusbar/ptpclient/ptpclient_bridge.hpp"
#include "statusbar/ptpclient/ptpclient_bridge_test_support.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <cstdlib>

using namespace statusbar;
using namespace statusbar::gptp::test_support;

TEST(wire_clock, empty_translator_falls_back_to_realtime)
{
    udptun::WireClock clock{};
    EXPECT_FALSE(static_cast<bool>(clock.translate));

    int64_t const before = udptun::realtime_ns();
    int64_t const w = clock.wire_ns(/*mraw_ns=*/12345);
    int64_t const after = udptun::realtime_ns();

    EXPECT_TRUE(w >= before);
    EXPECT_TRUE(w <= after);
}

TEST(wire_clock, gptp_slave_translator_forwards_to_to_gptp)
{
    gptp::GptpTimeBridge bridge{};
    constexpr int64_t app_anchor = 100'000;
    constexpr int64_t master_anchor = 1'000'000;
    bridge.get_app_time_ns = []() noexcept { return app_anchor; };
    anchor(bridge, /*sync_rx_app_ns=*/app_anchor, /*tx_master_ns=*/master_anchor);

    constexpr int64_t expected_offset = master_anchor - app_anchor;  // 900'000

    udptun::WireClock clock{.translate = udptun::make_gptp_slave_translator(bridge)};
    EXPECT_TRUE(static_cast<bool>(clock.translate));
    EXPECT_EQ(clock.wire_ns(0), expected_offset);
    EXPECT_EQ(clock.wire_ns(500'000), 500'000 + expected_offset);
    EXPECT_EQ(clock.wire_ns(-1'000'000), -1'000'000 + expected_offset);
}

// The ptp4l translator is the bridge's primary PHC<->RAW line applied to
// the RAW instant it is given, nothing else: with a default-constructed
// PtpTimeBridge (rate=1.0, offset=0) it is the identity, exactly, and it
// reads no clock of its own, so two calls with the same input agree.
// The gPTP slave's translator is the bridge's offset-only line: with a rate
// fitted (an app clock 50 ppm fast of master) it reads what to_gptp() does,
// and not what the rated line reads 100 ms past the last Sync, 5 us away.
TEST(wire_clock, gptp_slave_translator_follows_the_offset_line_not_the_rated_one)
{
    gptp::GptpTimeBridge bridge{};
    int64_t master = 1'000'000'000'000;
    int64_t app = 50'000'000'000;
    for (int i = 0; i < 32; ++i) {
        master += 125'000'000;
        app += 125'006'250;
        anchor(bridge, app, master);
    }
    auto translator = udptun::make_gptp_slave_translator(bridge);
    int64_t const later = app + 100'000'000;
    EXPECT_EQ(translator(later), to_gptp_ns(bridge, later));
    EXPECT_EQ(
        translator(later),
        realtime::GptpClock0::to_ns(bridge.gptp_offset_line().load().to_other(realtime::MonotonicRawClock::from_ns(later)).time));
    EXPECT_TRUE(std::abs(translator(later) - to_gptp_rated_ns(bridge, later)) > 4'000);
}

TEST(wire_clock, ptp4l_translator_is_the_bridge_raw_line)
{
    ptpclient::PtpTimeBridge bridge{};

    auto translator = udptun::make_ptp4l_translator(bridge);

    EXPECT_EQ(translator(0), 0);
    EXPECT_EQ(translator(1'000'000), 1'000'000);
    EXPECT_EQ(translator(1'000'000 + 50'000), 1'050'000);
    EXPECT_EQ(translator(-1'000'000), -1'000'000);

    int64_t const mraw_now = udptun::monotonic_raw_ns();
    EXPECT_EQ(translator(mraw_now), bridge.from_raw_ns(mraw_now));
    EXPECT_EQ(translator(mraw_now), translator(mraw_now));
}

// After a fit the translator reads the bridge's PHC line, and is within a
// nanosecond of the bare conversion, which rounds apart from it by that.
TEST(wire_clock, ptp4l_translator_follows_the_bridges_phc_line)
{
    namespace told = statusbar::ptpclient::test_support;
    ptpclient::PtpTimeBridge bridge{};
    auto state = bridge.begin_told_sampling(told::told_params());
    told::ToldPhc phc{.ppm = 37};
    told::feed(bridge, state, phc, 64);

    auto translator = udptun::make_ptp4l_translator(bridge);
    int64_t const on_line = realtime::GptpClock0::to_ns(bridge.phc_line().load().to_other(told::raw(phc.raw_ns)).time);
    EXPECT_EQ(translator(phc.raw_ns), on_line);
    EXPECT_TRUE(std::abs(translator(phc.raw_ns) - bridge.from_raw_ns(phc.raw_ns)) <= 1);
    EXPECT_TRUE(std::abs(translator(phc.raw_ns) - phc.phc_ns) <= 1);
}

TEST_MAIN(statusbar_udptun, udptun_wire_clock_test)
