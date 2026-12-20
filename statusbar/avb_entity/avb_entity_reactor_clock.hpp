// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#pragma once

/// The clock of the reactor that drives an entity.
///
/// An entity's control plane is told its time: the reactor reads its clock
/// once per cycle and hands that reading to every handler. The talker's
/// transmit gate is on another clock, CLOCK_MONOTONIC_RAW, the one a media
/// wake is told. So that nothing under the loop has to read that clock, the
/// loop reads the two together, once per cycle, and tells the entity the pair
/// (tell_cycle_time) before any handler of the cycle runs.
///
/// The local real-time clock is a third: an entity wants it once, before it
/// starts, for what has to differ from boot to boot (the MAAP seed). The loop
/// reads it here too, when it makes the reactor's clock, and tells the entity
/// (tell_realtime).
///
/// The speed of the link is read by the loop as well, before each Link Up it
/// tells the entity (tell_link_speed_of).

#include "statusbar/avb_entity/avb_entity_interface_watch.hpp"
#include "statusbar/net/net_ethernet_port.hpp"
#include "statusbar/net/net_interface_info.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/realtime/realtime_clock.hpp"

#include <cstdint>
#include <string_view>

namespace statusbar::avb_entity {

/// The clock to give the net::MessageReactor that drives @p entity: the
/// reactor's own clock (net::monotonic_ns), with an entity that asks for it
/// (tell_cycle_time(now_ns, raw_now)) told that reading and
/// CLOCK_MONOTONIC_RAW read at the same moment. @p entity outlives the reactor.
///
/// Making it reads the local real-time clock once and tells an entity that
/// asks for it (tell_realtime(realtime_ns)): the reactor is made before the
/// entity starts on it, so the entity has been told by then.
template <typename Entity>
[[nodiscard]] auto entity_reactor_clock(Entity& entity) -> net::ClockFn
{
    if constexpr (requires { entity.tell_realtime(int64_t{}); }) {
        entity.tell_realtime(realtime::read_utc_ns());
    }
    return [&entity]() -> int64_t {
        int64_t const now_ns = net::monotonic_ns();
        if constexpr (requires { entity.tell_cycle_time(now_ns, net::rx_clock_now()); }) {
            entity.tell_cycle_time(now_ns, net::rx_clock_now());
        }
        return now_ns;
    };
}

/// The speed of network interface @p interface_name, read now and told to @p entity as that of
/// its AVB interface @p i (entity_tell_link_speed). Nothing is told while the interface has no
/// speed to give, as with its link down. The interface facts are Linux's: elsewhere nothing is
/// read and nothing told.
template <typename Entity>
void tell_link_speed_read(
    [[maybe_unused]] Entity& entity, [[maybe_unused]] uint16_t const i, [[maybe_unused]] std::string_view const interface_name)
{
#if defined(__linux__)
    if (auto const mbps = net::link_speed_mbps(interface_name); mbps.has_value()) {
        entity_tell_link_speed(entity, i, *mbps);
    }
#endif
}

/// The speed of the link the streams of AVB interface @p i of @p entity go out on
/// (entity_interface_name(entity, i)), read now and told to an entity that asks for it. The loop
/// calls this before each Link Up of the interface it tells the entity, so the entity knows the
/// speed when it declares the streams on it.
template <typename Entity>
void tell_link_speed_of(Entity& entity, uint16_t const i)
{
    tell_link_speed_read(entity, i, entity_interface_name(entity, i));
}

/// The same of AVB interface 0 (entity.config().interface_name), for an entity with
/// tell_link_speed(mbps); nothing for one without.
template <typename Entity>
void tell_link_speed_of([[maybe_unused]] Entity& entity)
{
    if constexpr (requires { entity.tell_link_speed(uint32_t{}); }) {
        tell_link_speed_read(entity, 0, entity.config().interface_name);
    }
}

}  // namespace statusbar::avb_entity
