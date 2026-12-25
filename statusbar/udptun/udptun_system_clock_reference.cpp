// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_system_clock_reference.hpp"

#include <utility>

namespace statusbar::udptun {

SystemClockReference::SystemClockReference(std::unique_ptr<SystemClock> clock, SystemClockReferenceSettings const& settings)
    : clock_{std::move(clock)}
    , watch_{*clock_, {.drift_bound_ppb = settings.holdover_drift_ppb, .fixed_error = settings.fixed_error}}
    , mapping_{{.wire_offset = settings.wire_offset, .filter = settings.mapping_filter}}
    , name_{(settings.wire_offset == realtime::Nanoseconds::zero()) ? NAME : OFFSET_NAME}
{}

void SystemClockReference::service(realtime::MonotonicRawClock::time_point const raw) noexcept
{
    watch_.service(raw);
    if (pair_taken_ && (!pair_due(raw))) {
        return;
    }
    pair_taken_ = true;
    last_pair_at_ = raw;
    mapping_.tell(watch_.read_sample(), watch_.quality());
}

auto SystemClockReference::quality() const noexcept -> TimeReferenceQuality
{
    realtime::ClockQuality utc = watch_.quality().widened_by(mapping_.residual());
    utc.epoch = mapping_.epoch();
    return {
        .utc = utc,
        .has_link = false,
        .tracks_utc = true,
        .mapping_self_corrections = mapping_.self_corrections(),
        .mapping_steps = mapping_.steps(),
        .mapping_far_pairs = mapping_.far_pairs(),
        .mapping_settled = mapping_.settled()};
}

auto SystemClockReference::pair_due(realtime::MonotonicRawClock::time_point const now) const noexcept -> bool
{
    // A difference that cannot be held is a long time.
    auto const since = realtime::checked_subtract(now.time_since_epoch(), last_pair_at_.time_since_epoch());
    return (!since.has_value()) || (*since >= PAIR_INTERVAL);
}

auto make_system_clock_reference(SystemClockReferenceSettings const& settings) -> std::unique_ptr<TimeReference>
{
    return std::make_unique<SystemClockReference>(std::make_unique<KernelSystemClock>(SystemClockReference::PAIR_TRIES), settings);
}

void offer_system_clock_reference(TimeReferenceMenu& menu, SystemClockReferenceSettings const& settings)
{
    menu.offer(SystemClockReference::NAME, [&settings]() -> StatusValue<std::unique_ptr<TimeReference>> {
        return make_system_clock_reference(settings);
    });
}

}  // namespace statusbar::udptun
