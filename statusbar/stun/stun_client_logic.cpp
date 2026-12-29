// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/stun/stun_client_logic.hpp"

#include "statusbar/buffer/buffer.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/stun/stun_error.hpp"

#include <algorithm>
#include <limits>
#include <string>
#include <string_view>
#include <utility>

namespace statusbar::stun {

namespace {

[[nodiscard]] auto txid_prefix(TransactionId const& tx) -> std::string
{
    char buf[17];
    for (size_t i = 0; i < 8; ++i) {
        std::snprintf(buf + (i * 2), 3, "%02x", tx.bytes[i]);
    }
    return std::string{buf, 16};
}

[[nodiscard]] auto state_label(SessionState s) -> std::string_view
{
    switch (s) {
        case SessionState::Waiting:
            return "WAITING";
        case SessionState::Paired:
            return "PAIRED";
        case SessionState::Expired:
            return "EXPIRED";
        case SessionState::Full:
            return "FULL";
    }
    return "?";
}

/// The most a recording's settings may ask for: doubling the first wait at every retransmission stays
/// far inside 63 bits of nanoseconds.
constexpr uint32_t MAX_RECORDED_RTO_MS = 3'600'000;
constexpr uint32_t MAX_RECORDED_RETRANSMITS = 20;

/// The settings as a recording has them.
struct ClientSettings
{
    ieee::Eui64 client_eui64{};
    ieee::octet_t role{};
    ieee::quadlet_t initial_rto_ms{};
    ieee::quadlet_t max_retransmits{};
    ieee::quadlet_t waiting_poll_interval_ms{};
};

/// The settings in @p octets, which are as many as they take.
[[nodiscard]] auto load_settings(std::span<uint8_t const> const octets) noexcept -> ClientSettings
{
    ClientSettings settings{};
    BufferDeserializerBuilder{octets}
        .parse_unchecked(&settings.client_eui64)
        .parse_unchecked(&settings.role)
        .parse_unchecked(&settings.initial_rto_ms)
        .parse_unchecked(&settings.max_retransmits)
        .parse_unchecked(&settings.waiting_poll_interval_ms);
    return settings;
}

[[nodiscard]] auto client_can_run_with(ClientSettings const& settings) noexcept -> bool
{
    bool const rto = (settings.initial_rto_ms > 0) && (settings.initial_rto_ms <= MAX_RECORDED_RTO_MS);
    bool const role = settings.role <= std::to_underlying(Role::Responder);
    return rto && role && (settings.max_retransmits <= MAX_RECORDED_RETRANSMITS);
}

/// A setting as a quadlet: the nearest one, where it does not fit.
[[nodiscard]] constexpr auto whole_quadlet(int64_t const value) noexcept -> uint32_t
{
    return static_cast<uint32_t>(std::clamp<int64_t>(value, 0, std::numeric_limits<uint32_t>::max()));
}

/// What the client told the application, for a recording: which callback, and the peer or the error.
[[nodiscard]] auto conclusion(bool const paired, uint64_t const value) noexcept -> std::array<uint8_t, 9>
{
    std::array<uint8_t, 9> octets{};
    BufferSerializerBuilderWithBuffer{std::span<uint8_t>{octets}}
        .append_unchecked(ieee::octet_t{static_cast<uint8_t>(paired ? 1 : 0)})
        .append_unchecked(ieee::octlet_t{value});
    return octets;
}

}  // namespace

auto encode_client_settings(ClientConfig const& config) noexcept -> std::array<uint8_t, CLIENT_SETTINGS_SIZE>
{
    std::array<uint8_t, CLIENT_SETTINGS_SIZE> octets{};
    BufferSerializerBuilderWithBuffer{std::span<uint8_t>{octets}}
        .append_unchecked(std::span<uint8_t const>{config.session_id.bytes})
        .append_unchecked(config.client_eui64)
        .append_unchecked(ieee::octet_t{std::to_underlying(config.role)})
        .append_unchecked(ieee::quadlet_t{whole_quadlet(config.initial_rto_ms)})
        .append_unchecked(ieee::quadlet_t{whole_quadlet(config.max_retransmits)})
        .append_unchecked(ieee::quadlet_t{config.waiting_poll_interval_ms});
    return octets;
}

auto decode_client_settings(std::span<uint8_t const> const octets, statusbar::crypto::Aes128SivKey const& key)
    -> statusbar::StatusValue<ClientConfig>
{
    if (octets.size() != CLIENT_SETTINGS_SIZE) {
        return failure(StunError::InvalidRecording);
    }
    ClientSettings const settings = load_settings(octets.subspan(SESSION_ID_SIZE));
    if (!client_can_run_with(settings)) {
        return failure(StunError::InvalidRecording);
    }
    ClientConfig config{
        .client_eui64 = settings.client_eui64,
        .role = static_cast<Role>(uint8_t{settings.role}),
        .shared_key = key,
        .initial_rto_ms = int64_t{uint32_t{settings.initial_rto_ms}},
        .max_retransmits = static_cast<int>(uint32_t{settings.max_retransmits}),
        .waiting_poll_interval_ms = settings.waiting_poll_interval_ms};
    std::ranges::copy(octets.first(SESSION_ID_SIZE), config.session_id.bytes.begin());
    return config;
}

void ClientTransitions::operator()(
    ClientDef::State const from, ClientDef::Event const event, std::string_view /*action*/, ClientDef::State const to) const
{
    outside->changed(std::to_underlying(from), std::to_underlying(event), std::to_underlying(to));
}

StunClientLogic::StunClientLogic(ClientConfig config, statusbar::replay::Outside& outside)
    : config_{std::move(config)}
    , outside_{outside}
    , sm_{ClientTransitions{&outside}}
{
    ctx_.refresh_interval_ms = default_refresh_interval_ms;
}

auto StunClientLogic::current_rto_ns() const noexcept -> int64_t
{
    int64_t rto_ms = config_.initial_rto_ms;
    for (int i = 0; i < ctx_.retransmits; ++i) {
        rto_ms *= 2;
    }
    return rto_ms * 1'000'000LL;
}

void StunClientLogic::send_register_request(int64_t now_ns)
{
    // RFC 8489 section 5 requires cryptographic randomness for transaction IDs
    // to prevent same-port off-path injection and cross-transaction
    // confusion attacks.
    outside_.random(outstanding_txid_.bytes);
    RegisterRequest const req{
        .transaction_id = outstanding_txid_,
        .session_id = config_.session_id,
        .client_eui64 = config_.client_eui64,
        .role = config_.role,
    };
    encode_and_send_register_request(req, now_ns);
}

void StunClientLogic::encode_and_send_register_request(RegisterRequest const& req, int64_t now_ns)
{
    std::array<uint8_t, max_message_length> buf{};
    size_t written = 0;
    if (auto ec = encode_register_request(req, config_.shared_key, buf, written); ec) {
        emit_failure(ec);
        return;
    }
    send_encoded_register_request(buf, written, now_ns);
}

void StunClientLogic::send_encoded_register_request(std::span<uint8_t const> buf, size_t written, int64_t now_ns)
{
    if (auto const error = outside_.send(buf.first(written)); error) {
        emit_failure(error);
        return;
    }
    request_sent_ns_ = now_ns;
    ctx_.request_sent_ns = now_ns;
    if (config_.verbose) {
        logging::console().debug(
            "[stun-client] -> REGISTER txid={} retransmit={} bytes={}",
            logging::embed<17>(txid_prefix(outstanding_txid_)),
            ctx_.retransmits,
            written);
    }
}

void StunClientLogic::apply_action_flags()
{
    if (!ctx_.emit_send) {
        return;
    }
    ctx_.emit_send = false;
    send_register_request(ctx_.now_ns);
}

void StunClientLogic::handle_success(RegisterResponseSuccess const& success, int64_t now_ns)
{
    if (config_.verbose) {
        logging::console().debug(
            "[stun-client] <- {} reflexive={} refresh={}ms",
            logging::static_str(state_label(success.state)),
            logging::embed<48>(success.xor_mapped_address.to_string()),
            success.refresh_interval_ms);
    }
    if (success.state == SessionState::Paired) {
        handle_event(ClientDef::Event::ResponsePaired);
        last_paired_response_ns_ = now_ns;
        ctx_.refresh_interval_ms = success.refresh_interval_ms;
        conclude_paired(success);
        return;
    }
    if (success.state == SessionState::Waiting) {
        handle_event(ClientDef::Event::ResponseWaiting);
        ctx_.refresh_interval_ms = success.refresh_interval_ms;
        return;
    }
    if (success.state == SessionState::Expired) {
        handle_event(ClientDef::Event::ResponseSessionExpired);
        return;
    }
    handle_event(ClientDef::Event::ResponseError);
}

void StunClientLogic::conclude_paired(RegisterResponseSuccess const& success)
{
    if (paired_callback_fired_) {
        return;
    }
    paired_callback_fired_ = true;
    outside_.concluded(conclusion(true, success.peer_eui64.value_or(ieee::Eui64{}).to_uint64()));
    if (config_.on_paired) {
        config_.on_paired(success);
    }
}

void StunClientLogic::handle_error(RegisterResponseError const& err)
{
    if (config_.verbose) {
        logging::console().debug("[stun-client] <- ERROR code={}", err.error_code);
    }
    handle_event(ClientDef::Event::ResponseError);
}

void StunClientLogic::arrived(std::span<uint8_t const> const datagram, std::chrono::nanoseconds const now)
{
    bool is_success = false;
    RegisterResponseSuccess success{};
    RegisterResponseError err{};
    if (auto ec = decode_register_response(datagram, config_.shared_key, is_success, success, err); ec) {
        if (config_.verbose) {
            logging::console().debug("[stun-client] <- dropped reason={}", logging::embed<48>(ec.message()));
        }
        return;
    }
    handle_response(is_success, success, err, now.count());
}

void StunClientLogic::handle_response(
    bool is_success, RegisterResponseSuccess const& success, RegisterResponseError const& err, int64_t now_ns)
{
    auto const& reply_txid = is_success ? success.transaction_id : err.transaction_id;
    if (reply_txid != outstanding_txid_) {
        if (config_.verbose) {
            logging::console().debug("[stun-client] <- stale txid={}", logging::embed<17>(txid_prefix(reply_txid)));
        }
        return;
    }

    ctx_.now_ns = now_ns;
    if (is_success) {
        handle_success(success, now_ns);
    } else {
        handle_error(err);
    }
    apply_action_flags();
}

void StunClientLogic::emit_failure(std::error_code ec)
{
    if (failure_callback_fired_) {
        finished_ = true;
        return;
    }
    failure_callback_fired_ = true;
    outside_.concluded(conclusion(false, static_cast<uint32_t>(ec.value())));
    finished_ = true;
    if (config_.on_failure) {
        config_.on_failure(ec);
    }
}

void StunClientLogic::tick(std::chrono::nanoseconds const now)
{
    int64_t const now_ns = now.count();
    ctx_.now_ns = now_ns;

    if (sm_.current_state() == ClientDef::State::Idle) {
        handle_event(ClientDef::Event::Start);
        apply_action_flags();
        return;
    }

    if (sm_.current_state() == ClientDef::State::Failed) {
        if (ctx_.emit_failure) {
            ctx_.emit_failure = false;
            emit_failure(make_error_code(StunError::SessionExpired));
        }
        return;
    }

    if (sm_.current_state() == ClientDef::State::Registering) {
        int64_t const elapsed = now_ns - request_sent_ns_;
        if (elapsed >= current_rto_ns()) {
            if (ctx_.retransmits >= config_.max_retransmits) {
                handle_event(ClientDef::Event::RetryBudgetExhausted);
            } else {
                handle_event(ClientDef::Event::Rto);
            }
            apply_action_flags();
        }
        return;
    }

    tick_refresh(now_ns);
}

void StunClientLogic::tick_refresh(int64_t const now_ns)
{
    // While Waiting, poll fast so pairing is discovered quickly after the
    // peer arrives (the server is reactive and never pushes Paired to an
    // idle waiter): re-register at the FASTER of our waiting-poll cap and
    // the server-suggested refresh, so a short server refresh still drives
    // quick re-registration while the cap bounds a long one (e.g. 15s) to
    // ~1s. Once Paired, use the server refresh alone as the NAT keepalive.
    uint32_t interval_ms = ctx_.refresh_interval_ms;
    if (sm_.current_state() == ClientDef::State::Waiting) {
        interval_ms = std::min(config_.waiting_poll_interval_ms, ctx_.refresh_interval_ms);
    }
    int64_t const refresh_ns = static_cast<int64_t>(interval_ms) * 1'000'000LL;
    if ((now_ns - request_sent_ns_) >= refresh_ns) {
        handle_event(ClientDef::Event::RefreshTick);
        apply_action_flags();
    }
}

}  // namespace statusbar::stun
