// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#pragma once

/// @file stun_client_replay.hpp
/// @brief Run a recorded client session again.

#include "statusbar/crypto/aes_siv/aes128_siv.hpp"
#include "statusbar/replay/replay.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/stun/stun_client_logic.hpp"
#include "statusbar/stun/stun_client_sm.hpp"

#include <optional>

namespace statusbar::stun {

/// What a replay needs beside the recording, and whom it tells.
struct ClientReplay
{
    statusbar::crypto::Aes128SivKey shared_key{};  ///< the session's key, which a recording does not have
    OnPairedFn on_paired{};
    OnFailureFn on_failure{};
    bool verbose{false};  ///< trace as ClientConfig::verbose does
};

/// How a replay went.
struct ClientReplayOutcome
{
    std::optional<statusbar::replay::Difference> difference{};  ///< the first thing the client did otherwise
    bool complete{false};                                       ///< every entry was gone through without a difference
    ClientDef::State state{};                                   ///< the client's state where the replay stopped
};

/// Run the client's decisions again from @p recording. No socket is opened and no clock is read.
/// @return StunError::InvalidRecording for a recording that no client's session began
[[nodiscard]] auto replay_client_session(statusbar::replay::Recording const& recording, ClientReplay const& with)
    -> statusbar::StatusValue<ClientReplayOutcome>;

}  // namespace statusbar::stun
