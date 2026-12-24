#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_reactor_time.hpp
/// @brief The reactor's clock as the control plane's time point.
///
/// The reactor that drives an entity hands every handler one reading of its clock for the cycle,
/// as a count of nanoseconds (net::ClockFn). The control plane's state machines take the same
/// clock as sm::TimePoint. These are the two ways across, and the loop's three per-cycle calls
/// to an entity, each made by the form the entity has. All are told the time: the loop reads
/// the clock.

#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sm/sm_core.hpp"

#include <chrono>
#include <cstdint>

namespace statusbar::avb_entity {

/// The reactor's clock reading @p now_ns as the time point it is.
[[nodiscard]] constexpr auto reactor_time(int64_t const now_ns) noexcept -> sm::TimePoint
{
    return sm::TimePoint{std::chrono::duration_cast<sm::TimePoint::duration>(realtime::Nanoseconds{now_ns})};
}

/// The time point @p now of the reactor's clock as the count of nanoseconds the reactor hands out.
[[nodiscard]] constexpr auto reactor_ns(sm::TimePoint const now) noexcept -> int64_t
{
    return std::chrono::duration_cast<realtime::Nanoseconds>(now.time_since_epoch()).count();
}

/// The reactor cycle's pair told to @p entity by the form it has: tell_cycle_time(now, raw_now) with the
/// reactor's reading @p now_ns as a time point, else the older tell_cycle_time(now_ns, raw_now) where it
/// has only that, else nothing.
template <typename Entity>
void entity_tell_cycle_time(Entity& entity, int64_t const now_ns, realtime::MonotonicRawClock::time_point const raw_now)
{
    if constexpr (requires { entity.tell_cycle_time(sm::TimePoint{}, raw_now); }) {
        entity.tell_cycle_time(reactor_time(now_ns), raw_now);
    } else if constexpr (requires { entity.tell_cycle_time(now_ns, raw_now); }) {
        entity.tell_cycle_time(now_ns, raw_now);
    }
}

/// @p max_ms, or the bound of @p entity at the reactor's reading @p now_ns when it has one
/// (poll_timeout_ms(max_ms, now), else the older poll_timeout_ms(max_ms, now_ns)): a MAAP probe or
/// announce due sooner than @p max_ms must not wait for the whole of it.
template <typename Entity>
[[nodiscard]] auto entity_poll_timeout_ms(Entity const& entity, int const max_ms, int64_t const now_ns) -> int
{
    if constexpr (requires { entity.poll_timeout_ms(max_ms, sm::TimePoint{}); }) {
        return entity.poll_timeout_ms(max_ms, reactor_time(now_ns));
    } else if constexpr (requires { entity.poll_timeout_ms(max_ms, now_ns); }) {
        return entity.poll_timeout_ms(max_ms, now_ns);
    } else {
        return max_ms;
    }
}

/// The end of a reactor cycle to @p entity at the reactor's reading @p now_ns, for an entity that asks
/// for it (end_cycle(now), else the older end_cycle(now_ns)).
template <typename Entity>
void entity_end_cycle(Entity& entity, int64_t const now_ns)
{
    if constexpr (requires { entity.end_cycle(sm::TimePoint{}); }) {
        entity.end_cycle(reactor_time(now_ns));
    } else if constexpr (requires { entity.end_cycle(now_ns); }) {
        entity.end_cycle(now_ns);
    }
}

}  // namespace statusbar::avb_entity
