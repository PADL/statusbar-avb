// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_system_clock.hpp"

namespace statusbar::udptun {

auto KernelSystemClock::read_pair(realtime::ClockQuality const& quality) noexcept -> realtime::ClockSample<realtime::UtcClock>
{
    return realtime::read_clock_sample([]() noexcept { return realtime::read_utc(); }, quality);
}

auto KernelSystemClock::read_report() noexcept -> realtime::ClockErrorReport
{
    return realtime::ClockReporting<realtime::UtcClock>::read_report();
}

}  // namespace statusbar::udptun
