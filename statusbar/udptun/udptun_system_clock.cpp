// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_system_clock.hpp"

namespace statusbar::udptun {

auto KernelSystemClock::read_pair() noexcept -> realtime::RawSample<realtime::UtcClock::time_point>
{
    return realtime::read_raw_sample([]() noexcept { return realtime::read_utc(); }, tries_);
}

auto KernelSystemClock::read_report() noexcept -> realtime::ClockErrorReport
{
    return realtime::ClockReporting<realtime::UtcClock>::read_report();
}

}  // namespace statusbar::udptun
