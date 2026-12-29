// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/stun/stun_client_replay.hpp"

#include <cstdint>
#include <span>

namespace statusbar::stun {

namespace {

/// The recorded client's configuration, with what a recording does not have.
[[nodiscard]] auto config_for(std::span<uint8_t const> const settings, ClientReplay const& with)
    -> statusbar::StatusValue<ClientConfig>
{
    auto config = decode_client_settings(settings, with.shared_key);
    if (config) {
        config->on_paired = with.on_paired;
        config->on_failure = with.on_failure;
        config->verbose = with.verbose;
    }
    return config;
}

/// The whole of @p replay through a client with @p config.
[[nodiscard]] auto outcome_of(statusbar::replay::Replay& replay, ClientConfig const& config) -> ClientReplayOutcome
{
    statusbar::replay::ReplayedOutside outside{replay};
    StunClientLogic logic{config, outside};
    statusbar::replay::run(replay, logic);
    return {.difference = replay.difference(), .complete = replay.is_complete(), .state = logic.state()};
}

}  // namespace

auto replay_client_session(statusbar::replay::Recording const& recording, ClientReplay const& with)
    -> statusbar::StatusValue<ClientReplayOutcome>
{
    statusbar::replay::Replay replay{recording};
    auto const config = config_for(replay.configuration(), with);
    if (!config) {
        return statusbar::failure(config.error());
    }
    return outcome_of(replay, *config);
}

}  // namespace statusbar::stun
