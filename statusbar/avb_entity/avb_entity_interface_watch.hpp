#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_interface_watch.hpp
/// @brief What the entity tools' main loop does on each AVB interface of an
/// entity (Milan v1.3 8.3.4: each its own gPTP end station, Ready on its own).
///
/// The adapters take an entity's per-interface surface where it has one
/// (avb_interface_count(), on_link_up(i, t), ...) and its interface-0 surface
/// where it has not: such an entity has one interface, and the loop runs as it
/// always did. InterfaceWatch is the part of each cycle that is per interface:
/// the grandmaster edge and the gPTP lock timeout.

#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace statusbar::avb_entity {

/// The AVB interfaces @p entity runs: avb_interface_count(), or 1.
template <typename Entity>
[[nodiscard]] auto avb_interfaces_of(Entity const& entity) -> uint16_t
{
    if constexpr (requires { entity.avb_interface_count(); }) {
        return static_cast<uint16_t>(entity.avb_interface_count());
    } else {
        return 1;
    }
}

/// Link Up, Link Down, a grandmaster seen or lost, the gPTP lock timeout: of
/// AVB interface @p i of @p entity (interface 0 of one with no indexed form).
template <typename Entity>
void entity_link_up(Entity& entity, uint16_t const i, sm::TimePoint const time)
{
    if constexpr (requires { entity.on_link_up(uint16_t{}, time); }) {
        entity.on_link_up(i, time);
    } else {
        entity.on_link_up(time);
    }
}

template <typename Entity>
void entity_link_down(Entity& entity, uint16_t const i, sm::TimePoint const time)
{
    if constexpr (requires { entity.on_link_down(uint16_t{}, time); }) {
        entity.on_link_down(i, time);
    } else {
        entity.on_link_down(time);
    }
}

/// The speed @p mbps of AVB interface @p i's link, told to an @p entity that asks for it: its
/// tell_link_speed(i, mbps), or for interface 0 of one with no indexed form its tell_link_speed(mbps).
/// Nothing to an entity with neither.
template <typename Entity>
void entity_tell_link_speed(
    [[maybe_unused]] Entity& entity, [[maybe_unused]] uint16_t const i, [[maybe_unused]] uint32_t const mbps)
{
    if constexpr (requires { entity.tell_link_speed(uint16_t{}, uint32_t{}); }) {
        entity.tell_link_speed(i, mbps);
    } else if constexpr (requires { entity.tell_link_speed(uint32_t{}); }) {
        if (i == 0) {
            entity.tell_link_speed(mbps);
        }
    }
}

template <typename Entity>
void entity_gptp_announce(Entity& entity, uint16_t const i, sm::TimePoint const time, bool const has_grandmaster)
{
    if constexpr (requires { entity.on_gptp_announce(uint16_t{}, time, has_grandmaster); }) {
        entity.on_gptp_announce(i, time, has_grandmaster);
    } else {
        entity.on_gptp_announce(time, has_grandmaster);
    }
}

template <typename Entity>
void entity_timeout(Entity& entity, uint16_t const i, sm::TimePoint const time)
{
    if constexpr (requires { entity.on_timeout(uint16_t{}, time); }) {
        entity.on_timeout(i, time);
    } else {
        entity.on_timeout(time);
    }
}

/// AVB interface @p i's gPTP time less interface 0's, in nanoseconds, to @p entity's streams on it, for an
/// entity that runs streams on more than one (set_interface_time_offset); nothing for any other.
/// What the entity said of it; success from one that takes no offset.
template <typename Entity>
[[nodiscard]] auto entity_set_interface_time_offset(Entity& entity, uint16_t const i, realtime::Nanoseconds const offset) -> Status
{
    if constexpr (requires { entity.set_interface_time_offset(uint16_t{}, realtime::Nanoseconds{}); }) {
        return entity.set_interface_time_offset(i, offset);
    } else {
        return success();
    }
}

/// The same in bare nanoseconds, to an entity that takes them so.
template <typename Entity>
void entity_set_interface_time_offset(Entity& entity, uint16_t const i, int64_t const offset_ns)
{
    if constexpr (requires { entity.set_interface_time_offset(uint16_t{}, int64_t{}); }) {
        entity.set_interface_time_offset(i, offset_ns);
    }
}

/// Whether AVB interface @p i's inputs may be rendered by their redundant pairs, to an @p entity that
/// gates them (set_interface_usable); nothing for any other.
template <typename Entity>
void entity_set_interface_usable(Entity& entity, uint16_t const i, bool const usable)
{
    if constexpr (requires { entity.set_interface_usable(uint16_t{}, bool{}); }) {
        entity.set_interface_usable(i, usable);
    }
}

/// The supervisor state of AVB interface @p i of @p entity.
template <typename Entity>
[[nodiscard]] auto entity_state(Entity const& entity, uint16_t const i) -> std::string_view
{
    if constexpr (requires { entity.state_string(uint16_t{}); }) {
        return entity.state_string(i);
    } else {
        return entity.state_string();
    }
}

/// The state of an entity and of each of its AVB interfaces, as read at one moment.
struct EntityStates
{
    std::string_view entity{};
    std::array<std::string_view, nanoavb::MAX_AVB_INTERFACES> interfaces{};
    uint16_t interface_count{0};  ///< how many of `interfaces` the entity has

    auto operator==(EntityStates const&) const -> bool = default;
};

/// @p entity's states now.
template <typename Entity>
[[nodiscard]] auto entity_states_of(Entity const& entity) -> EntityStates
{
    EntityStates states{.entity = entity.state_string()};
    states.interface_count = static_cast<uint16_t>(std::min<size_t>(avb_interfaces_of(entity), nanoavb::MAX_AVB_INTERFACES));
    for (uint16_t i = 0; i < states.interface_count; ++i) {
        states.interfaces.at(i) = entity_state(entity, i);
    }
    return states;
}

/// Each state that differs between @p before and @p after, told to @p fn(avb_interface, from, to): the
/// entity's own first, with no interface, then each AVB interface's of an entity on more than one. The one
/// interface of any other entity is not told apart: its state is the entity's.
template <typename Fn>
void for_each_state_change(EntityStates const& before, EntityStates const& after, Fn&& fn)
{
    if (before.entity != after.entity) {
        fn(std::optional<uint16_t>{}, before.entity, after.entity);
    }
    for (uint16_t i = 0; (after.interface_count > 1) && (i < after.interface_count); ++i) {
        if (before.interfaces.at(i) != after.interfaces.at(i)) {
            fn(std::optional<uint16_t>{i}, before.interfaces.at(i), after.interfaces.at(i));
        }
    }
}

/// The net handlers of AVB interface @p i of @p entity while its control plane is up; null otherwise.
template <typename Entity>
[[nodiscard]] auto entity_net_handlers(Entity& entity, uint16_t const i) -> nanoavb::NanoAvbNetHandlers*
{
    if constexpr (requires { entity.net_handlers(uint16_t{}); }) {
        return entity.net_handlers(i);
    } else {
        return entity.net_handlers();
    }
}

/// The network interface of AVB interface @p i of @p entity: config().interface_name for 0, else
/// config().further_interfaces[i - 1].
template <typename Entity>
[[nodiscard]] auto entity_interface_name(Entity const& entity, uint16_t const i) -> std::string_view
{
    auto const& config = entity.config();
    return i == 0 || i > config.further_interfaces.size() ? std::string_view{config.interface_name}
                                                          : std::string_view{config.further_interfaces[i - 1U].name};
}

/// Whether AVB interface @p i of @p entity has a grandmaster, as its Announce handler last saw: the
/// entity's has_grandmaster(i) where it has one (a test's), else its net handlers'; false without.
template <typename Entity>
[[nodiscard]] auto entity_has_grandmaster(Entity& entity, uint16_t const i) -> bool
{
    if constexpr (requires { entity.has_grandmaster(uint16_t{}); }) {
        return entity.has_grandmaster(i);
    } else {
        auto const* const handlers = entity_net_handlers(entity, i);
        return handlers != nullptr && handlers->gptp_handler().has_grandmaster();
    }
}

/// The grandmaster AVB interface @p i of @p entity follows, as its Announce handler last saw it, as a
/// number; 0 without one.
template <typename Entity>
[[nodiscard]] auto entity_grandmaster(Entity& entity, uint16_t const i) -> uint64_t
{
    // The handler names no identity while it follows none: a lost grandmaster reads 0 here.
    auto const* const handlers = entity_net_handlers(entity, i);
    return handlers != nullptr ? handlers->gptp_handler().grandmaster_identity().to_eui64().to_uint64() : 0;
}

/// The per-interface part of each main-loop cycle, on the reactor thread, told the steady-clock
/// time the loop read. For each AVB interface of the entity: a grandmaster gained or lost since the
/// last cycle goes to on_gptp_announce (one that comes back with the same identity raises no
/// Announce callback, and a loss raises none at all), and an interface that stays in Init, waiting
/// for gPTP, past GPTP_LOCK_TIMEOUT is told on_timeout, again each timeout while it waits: a report, the
/// interface stays up and advertised. The Announce handler's own callback reports a first grandmaster at
/// once; this covers the rest.
template <typename Entity>
class InterfaceWatch
{
  public:
    using SteadyTime = std::chrono::steady_clock::time_point;
    /// How long an interface may wait in Init for gPTP before it is told on_timeout.
    static constexpr auto GPTP_LOCK_TIMEOUT = std::chrono::seconds{10};

    /// Watch @p entity from @p now: each interface's state and grandmaster as they are now.
    InterfaceWatch(Entity& entity, SteadyTime const now)
        : entity_{entity}
        , count_{static_cast<uint16_t>(std::min<size_t>(avb_interfaces_of(entity), nanoavb::MAX_AVB_INTERFACES))}
    {
        for (uint16_t i = 0; i < count_; ++i) {
            note(i, now);
        }
    }

    /// One cycle at @p now: each interface's grandmaster edge, then its gPTP lock timeout.
    void cycle(SteadyTime const now)
    {
        for (uint16_t i = 0; i < count_; ++i) {
            follow_grandmaster(i, now);
            follow_lock_timeout(i, now);
        }
    }

    /// The interfaces watched.
    [[nodiscard]] auto count() const noexcept -> uint16_t { return count_; }

  private:
    [[nodiscard]] static auto sm_time(SteadyTime const now) noexcept -> sm::TimePoint
    {
        return sm::TimePoint{now.time_since_epoch()};
    }

    void note(uint16_t const i, SteadyTime const now)
    {
        had_grandmaster_.at(i) = entity_has_grandmaster(entity_, i);
        state_.at(i) = entity_state(entity_, i);
        since_.at(i) = now;
    }

    void follow_grandmaster(uint16_t const i, SteadyTime const now)
    {
        bool const has = entity_has_grandmaster(entity_, i);
        if (has != had_grandmaster_.at(i)) {
            entity_gptp_announce(entity_, i, sm_time(now), has);
        }
        had_grandmaster_.at(i) = has;
    }

    void follow_lock_timeout(uint16_t const i, SteadyTime const now)
    {
        auto const state = entity_state(entity_, i);
        if (state != state_.at(i)) {
            state_.at(i) = state;
            since_.at(i) = now;
            return;
        }
        if (state == "Init" && now - since_.at(i) > GPTP_LOCK_TIMEOUT) {
            entity_timeout(entity_, i, sm_time(now));
            since_.at(i) = now;
        }
    }

    Entity& entity_;
    uint16_t count_;
    std::array<bool, nanoavb::MAX_AVB_INTERFACES> had_grandmaster_{};
    std::array<std::string_view, nanoavb::MAX_AVB_INTERFACES> state_{};
    std::array<SteadyTime, nanoavb::MAX_AVB_INTERFACES> since_{};
};

}  // namespace statusbar::avb_entity
