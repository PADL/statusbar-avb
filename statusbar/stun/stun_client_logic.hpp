#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file stun_client_logic.hpp
/// @brief What a STUN client decides, apart from its socket.
///
/// The logic is told the time and handed its datagrams, and reaches everything else through a
/// replay::Outside, so a recorded session can be gone through again with the same code.

#include "statusbar/crypto/aes_siv/aes128_siv.hpp"
#include "statusbar/ieee/ieee_ethernet.hpp"
#include "statusbar/net/net_address.hpp"
#include "statusbar/replay/replay.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/status/status.hpp"
#include "statusbar/stun/stun_client_sm.hpp"
#include "statusbar/stun/stun_constants.hpp"
#include "statusbar/stun/stun_register.hpp"
#include "statusbar/stun/stun_types.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <system_error>

namespace statusbar::stun {

/// Callback fired exactly once when the client receives a Paired response
/// (i.e. learns its peer's reflexive address). The Pollable continues to
/// refresh after this point as a NAT keepalive, but additional pairings
/// do not re-fire the callback.
using OnPairedFn = statusbar::sg14::inplace_function<void(RegisterResponseSuccess const&), 128>;

/// Callback fired on terminal failure. After this fires, the Pollable
/// reports `finished()` true on the next tick.
using OnFailureFn = statusbar::sg14::inplace_function<void(std::error_code), 128>;

struct ClientConfig
{
    statusbar::net::SocketAddress server_address{};
    SessionId session_id{};
    statusbar::ieee::Eui64 client_eui64{};
    Role role{Role::Initiator};
    statusbar::crypto::Aes128SivKey shared_key{};
    OnPairedFn on_paired{};
    OnFailureFn on_failure{};
    // Qualified: inside the struct the bare name is the member itself.
    int64_t initial_rto_ms{stun::initial_rto_ms};
    int max_retransmits{stun::max_retransmits};
    /// How often to re-REGISTER while Waiting for the peer (ms). Short by
    /// design so pairing is discovered within ~1s of the peer arriving;
    /// distinct from the server-dictated post-pairing keepalive refresh.
    uint32_t waiting_poll_interval_ms{default_waiting_poll_interval_ms};
    /// Print one stderr line per send / recv / refresh / retransmit.
    /// Off by default so unit tests stay quiet.
    bool verbose{false};
    /// Record what the client is told and does here, from its start. The recording must outlive the
    /// client. It holds the addresses and the traffic of the session, and not the key.
    statusbar::replay::Recording* recording{nullptr};
};

/// How many octets encode_client_settings() makes.
inline constexpr size_t CLIENT_SETTINGS_SIZE = 37;

/// What @p config has that the client's decisions depend on, for a recording: neither the key nor
/// the server's address.
[[nodiscard]] auto encode_client_settings(ClientConfig const& config) noexcept -> std::array<uint8_t, CLIENT_SETTINGS_SIZE>;

/// A client's configuration from a recording, with the key it had. The callbacks are left empty.
/// @return StunError::InvalidRecording for settings no client can run with
[[nodiscard]] auto decode_client_settings(std::span<uint8_t const> octets, statusbar::crypto::Aes128SivKey const& key)
    -> statusbar::StatusValue<ClientConfig>;

/// Tells an Outside each transition of the client's state machine.
struct ClientTransitions
{
    statusbar::replay::Outside* outside{nullptr};

    void operator()(ClientDef::State from, ClientDef::Event event, std::string_view action, ClientDef::State to) const;
};

/// One registration session. It must not outlive its Outside.
class StunClientLogic
{
  public:
    StunClientLogic(ClientConfig config, statusbar::replay::Outside& outside);

    void tick(std::chrono::nanoseconds now);
    void arrived(std::span<uint8_t const> datagram, std::chrono::nanoseconds now);

    [[nodiscard]] auto finished() const noexcept -> bool { return finished_; }
    [[nodiscard]] auto state() const noexcept -> ClientDef::State { return sm_.current_state(); }

  private:
    void handle_event(ClientDef::Event event) { sm_.handle_event(ctx_, event, told()); }
    void send_register_request(int64_t now_ns);
    /// send_register_request()'s encoding, then send_encoded_register_request().
    void encode_and_send_register_request(RegisterRequest const& req, int64_t now_ns);
    /// Send an encoded request and note when it went; a failure is emitted.
    void send_encoded_register_request(std::span<uint8_t const> buf, size_t written, int64_t now_ns);
    /// arrived()'s decoded response: a stale one is dropped.
    void handle_response(bool is_success, RegisterResponseSuccess const& success, RegisterResponseError const& err, int64_t now_ns);
    void apply_action_flags();
    void handle_success(RegisterResponseSuccess const& success, int64_t now_ns);
    /// The first time the session is paired: tell the application.
    void conclude_paired(RegisterResponseSuccess const& success);
    void handle_error(RegisterResponseError const& err);
    void emit_failure(std::error_code ec);

    [[nodiscard]] auto current_rto_ns() const noexcept -> int64_t;
    /// tick()'s last part, for a Waiting or Paired client: re-register when the refresh interval has passed.
    void tick_refresh(int64_t now_ns);
    /// The time of the datagram or tick being handled, as the state machine
    /// takes it: the reactor's count, which arrived() and tick() were told.
    [[nodiscard]] auto told() const noexcept -> sm::TimePoint { return sm::TimePoint{std::chrono::nanoseconds{ctx_.now_ns}}; }

    ClientConfig config_;
    statusbar::replay::Outside& outside_;
    bool finished_{false};
    bool paired_callback_fired_{false};
    bool failure_callback_fired_{false};

    TransactionId outstanding_txid_{};
    int64_t request_sent_ns_{0};
    int64_t last_paired_response_ns_{0};

    ClientContext ctx_{};
    statusbar::sm::StateMachine<ClientDef, client_table, ClientTransitions> sm_;
};

}  // namespace statusbar::stun
