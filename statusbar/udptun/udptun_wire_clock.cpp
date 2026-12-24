// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_wire_clock.hpp"

#include "statusbar/gptp/gptp_time_bridge.hpp"
#include "statusbar/ptpclient/ptpclient_bridge.hpp"

namespace statusbar::udptun {

auto make_gptp_slave_translator(gptp::GptpTimeBridge const& bridge) -> WireClock::Translator
{
    // The bridge's offset-only line: a RAW instant goes straight through it,
    // and the translator reads no clock of its own.
    return [&bridge](int64_t mraw_ns) noexcept -> int64_t {
        return realtime::GptpClock0::to_ns(
            bridge.gptp_offset_line().load().to_other(realtime::MonotonicRawClock::from_ns(mraw_ns)).time);
    };
}

auto make_gptp_slave_line(gptp::GptpTimeBridge const& bridge) -> WireClock::Line
{
    return [&bridge](realtime::MonotonicRawClock::time_point const raw) noexcept -> BoundedWireTime {
        return as_wire_time(bridge.gptp_offset_line().load().to_other(raw));
    };
}

auto make_ptp4l_line(ptpclient::PtpTimeBridge const& bridge) -> WireClock::Line
{
    return [&bridge](realtime::MonotonicRawClock::time_point const raw) noexcept -> BoundedWireTime {
        return as_wire_time(bridge.phc_line().load().to_other(raw));
    };
}

auto make_ptp4l_translator(ptpclient::PtpTimeBridge const& bridge) -> WireClock::Translator
{
    // The bridge's reference clock is CLOCK_MONOTONIC_RAW, the clock the
    // wire timeline runs on, so a RAW instant goes straight through the
    // bridge's PHC line: the translator reads no clock of its own.
    return [&bridge](int64_t mraw_ns) noexcept -> int64_t {
        return realtime::GptpClock0::to_ns(bridge.phc_line().load().to_other(realtime::MonotonicRawClock::from_ns(mraw_ns)).time);
    };
}

}  // namespace statusbar::udptun
