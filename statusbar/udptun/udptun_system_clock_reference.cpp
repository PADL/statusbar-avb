// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_system_clock_reference.hpp"

#include <utility>

namespace statusbar::udptun {

SystemClockReference::SystemClockReference(
    std::unique_ptr<SystemClock> clock, SystemClockReferenceSettings const& settings) noexcept
    : clock_{std::move(clock)}
    , watch_{*clock_, {.drift_bound_ppb = settings.holdover_drift_ppb, .fixed_error = settings.fixed_error}}
{}

auto SystemClockReference::wire(realtime::MonotonicRawClock::time_point const raw) noexcept -> BoundedWireTime
{
    line_.tell(watch_.read_pair());
    return as_wire_time(line_.utc(raw));
}

auto SystemClockReference::quality() const noexcept -> TimeReferenceQuality
{
    return {.utc = watch_.quality(), .has_link = false, .tracks_utc = true};
}

void offer_system_clock_reference(TimeReferenceMenu& menu, SystemClockReferenceSettings const& settings)
{
    menu.offer(SystemClockReference::NAME, [&settings]() -> StatusValue<std::unique_ptr<TimeReference>> {
        return std::make_unique<SystemClockReference>(std::make_unique<KernelSystemClock>(), settings);
    });
}

}  // namespace statusbar::udptun
