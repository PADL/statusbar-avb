// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// ACMP Listener State Machine action implementations

#include "statusbar/atdecc/atdecc_acmp_listener_sm.hpp"

#include "statusbar/atdecc/atdecc_acmp.hpp"
#include "statusbar/ieee/ieee_ethernet.hpp"
#include "statusbar/sm/sm_core.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <optional>

namespace statusbar::atdecc::listener_actions {

namespace {

/// Finish ctx.response (already seeded from the command) with the message type
/// and status, send it to the controller, and leave nothing pending.
void finish_response(ListenerContext<>& ctx, uint8_t const response_type, uint8_t const status)
{
    ctx.response.set_message_type(response_type);
    ctx.response.set_status(status);
    if (ctx.tx_response) {
        ctx.tx_response(ctx.response);
    }
    ctx.clear_pending();
}

/// Answer the controller straight from its command: the figure's txResponse on
/// a path that never reaches the talker.
void answer_now(ListenerContext<>& ctx, AcmpCommandResponse const& cmd, uint8_t const response_type, uint8_t const status)
{
    ctx.response = cmd;
    finish_response(ctx, response_type, status);
}

/// Record tx_cmd as the talker exchange in flight for cmd, with the retry budget
/// fresh. retried is reset here (not only in clear_pending) so a new transaction
/// never inherits how the previous one ended.
void arm_pending(ListenerContext<>& ctx, AcmpCommandResponse const& cmd, AcmpCommandResponse const& tx_cmd)
{
    ctx.pending_command = cmd;
    ctx.pending_tx_command = tx_cmd;
    ctx.current_stream_index = cmd.listener_unique_id.get();
    ctx.has_pending = true;
    ctx.retried = false;
}

/// txCommand(..., FALSE) of IEEE 1722.1-2021 8.2.4.2.4: track tx_cmd for cmd,
/// start its timeout and send it to the talker.
void start_talker_exchange(
    ListenerContext<>& ctx, AcmpCommandResponse const& cmd, AcmpCommandResponse const& tx_cmd, sm::TimePoint const event_time)
{
    arm_pending(ctx, cmd, tx_cmd);
    ctx.pending_timeout = event_time + acmp_timeout_for_message_type(tx_cmd.message_type());
    if (ctx.tx_command) {
        ctx.tx_command(tx_cmd);
    }
}

/// The status a CONNECT_RX_COMMAND is refused with before any talker exchange,
/// or nullopt when it goes on to the talker.
[[nodiscard]] auto connect_rx_refusal(
    ListenerContext<> const& ctx, AcmpCommandResponse const& cmd, ListenerStreamInfo const* stream) -> std::optional<uint8_t>
{
    if (stream == nullptr) {
        return ACMP_STATUS_LISTENER_UNKNOWN_ID;
    }
    if (ctx.is_authorized && !ctx.is_authorized(cmd.controller_entity_id)) {
        return ACMP_STATUS_CONTROLLER_NOT_AUTHORIZED;
    }
    // listenerIsConnected (IEEE 1722.1-2021 8.2.4.2.2) is TRUE only for a sink
    // on another stream source: LISTENER_EXCLUSIVE. For the source the sink is
    // already on it is FALSE, so that a controller restoring a connection whose
    // talker went away and came back gets it (the clause's NOTE): such a
    // command goes on to the talker like any other.
    bool const same_talker =
        stream->talker_entity_id == cmd.talker_entity_id && stream->talker_unique_id == cmd.talker_unique_id.get();
    if (stream->connected && !same_talker) {
        return ACMP_STATUS_LISTENER_EXCLUSIVE;
    }
    return std::nullopt;
}

/// The CONNECT_TX_COMMAND relayed to the talker for cmd.
[[nodiscard]] auto make_connect_tx(ListenerContext<> const& ctx, AcmpCommandResponse const& cmd) -> AcmpCommandResponse
{
    AcmpCommandResponse tx_cmd = cmd;
    tx_cmd.set_message_type(ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    tx_cmd.listener_entity_id = ctx.my_id;
    tx_cmd.connection_count = 0;
    return tx_cmd;
}

/// The status a DISCONNECT_RX_COMMAND is answered with without a talker
/// exchange, or nullopt when the sink is connected to the named talker and the
/// disconnect proceeds.
[[nodiscard]] auto disconnect_rx_immediate_status(
    ListenerContext<> const& ctx, AcmpCommandResponse const& cmd, ListenerStreamInfo const* stream) -> std::optional<uint8_t>
{
    if (stream == nullptr) {
        return ACMP_STATUS_LISTENER_UNKNOWN_ID;
    }
    if (ctx.is_authorized && !ctx.is_authorized(cmd.controller_entity_id)) {
        return ACMP_STATUS_CONTROLLER_NOT_AUTHORIZED;
    }
    // IEEE 1722.1-2021 Figure 8-3: the disconnect proceeds only when
    // listenerIsConnectedTo(command) holds (8.2.4.2.3: connected, and to the
    // talker_entity_id and talker_unique_id the command names); otherwise the
    // answer is NOT_CONNECTED, which Table 8-3 defines as "trying to disconnect
    // when not connected or not connected to the ATDECC Talker specified". A
    // command for a different talker therefore never tears down the live
    // connection to the one this sink is connected to.
    bool const same_talker =
        stream->talker_entity_id == cmd.talker_entity_id && stream->talker_unique_id == cmd.talker_unique_id.get();
    if (!stream->connected || !same_talker) {
        return ACMP_STATUS_NOT_CONNECTED;
    }
    return std::nullopt;
}

/// The DISCONNECT_TX_COMMAND relayed to the talker for cmd. The command's talker
/// fields were checked against the stored connection, so they are the stored
/// talker's; the VLAN is the connection's.
[[nodiscard]] auto make_disconnect_tx(
    ListenerContext<> const& ctx, AcmpCommandResponse const& cmd, ListenerStreamInfo const& stream) -> AcmpCommandResponse
{
    AcmpCommandResponse tx_cmd = cmd;
    tx_cmd.set_message_type(ACMP_MESSAGE_TYPE_DISCONNECT_TX_COMMAND);
    tx_cmd.listener_entity_id = ctx.my_id;
    tx_cmd.connection_count = 0;
    tx_cmd.stream_vlan_id = stream.stream_vlan_id;
    return tx_cmd;
}

/// disconnectListener (IEEE 1722.1-2021 8.2.4.2.7): the sink's fields go back
/// to zero, and whoever holds its SRP registration is told so it can end it.
void disconnect_listener(ListenerContext<>& ctx, ListenerStreamInfo& stream, uint16_t const unique_id)
{
    stream.reset();
    if (ctx.on_disconnect_listener) {
        ctx.on_disconnect_listener(unique_id);
    }
}

/// connectListener (IEEE 1722.1-2021 8.2.4.2.6): every field of the sink takes
/// the equivalent field of the talker's response, connected is set and
/// pending_connection is cleared (Figure 8-3, CONNECT TX RESPONSE).
void connect_listener(ListenerStreamInfo& stream, AcmpCommandResponse const& resp)
{
    stream = ListenerStreamInfo{
        .talker_entity_id = resp.talker_entity_id,
        .talker_unique_id = resp.talker_unique_id.get(),
        .connected = true,
        .stream_id = resp.stream_id,
        .stream_dest_mac = resp.stream_dest_mac,
        .controller_entity_id = resp.controller_entity_id,
        .flags = resp.flags.get(),
        .stream_vlan_id = resp.stream_vlan_id.get(),
        .pending_connection = false};
}

/// The talker's stream fields of its CONNECT_TX_RESPONSE, which the
/// controller's CONNECT_RX_RESPONSE carries (Figure 8-3, CONNECT TX RESPONSE:
/// the response is the talker's, under the original sequence_id).
void relay_talker_stream(AcmpCommandResponse& response, AcmpCommandResponse const& talker)
{
    response.stream_id = talker.stream_id;
    response.stream_dest_mac = talker.stream_dest_mac;
    response.stream_vlan_id = talker.stream_vlan_id;
    response.connection_count = talker.connection_count;
    response.flags = talker.flags;
}

/// The CONNECT_RX_RESPONSE for the exchange that just ended, SUCCESS or not:
/// the talker's stream fields and status, with the identity fields and the
/// sequence_id of the controller's command, so that the controller matches it
/// (8.2: controller_entity_id, sequence_id and message_type) whatever a talker
/// echoes back.
void answer_with_talker_response(ListenerContext<>& ctx, AcmpCommandResponse const& talker)
{
    ctx.response = ctx.pending_command;
    relay_talker_stream(ctx.response, talker);
    finish_response(ctx, ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE, talker.status());
}

/// getState (IEEE 1722.1-2021 8.2.4.2.10), the stream half: the sink's stream as
/// the talker gave it, and whether it is connected.
void put_rx_stream(AcmpCommandResponse& response, ListenerStreamInfo const& stream)
{
    response.stream_id = stream.stream_id;
    response.stream_dest_mac = stream.stream_dest_mac;
    response.stream_vlan_id = stream.stream_vlan_id;
    response.flags = stream.flags;
    response.connection_count = stream.connected ? 1 : 0;
}

/// getState (8.2.4.2.10): the sink's talker and its stream.
void put_rx_state(AcmpCommandResponse& response, ListenerStreamInfo const& stream)
{
    response.talker_entity_id = stream.talker_entity_id;
    response.talker_unique_id = stream.talker_unique_id;
    put_rx_stream(response, stream);
}

}  // namespace

void send_connect_tx(ListenerContext<>& ctx, sm::TimePoint const event_time)
{
    // A talker exchange is already in flight: drop this command rather than
    // overwrite pending_command (the in-flight response would then be matched to
    // the wrong sequence_id and dropped) or let it inherit the in-flight command's
    // retried flag. The controller retries; the slot frees when the pending
    // exchange completes or times out (bounded by the ACMP timeout).
    if (ctx.has_pending) {
        return;
    }
    auto* stream = ctx.get_stream(ctx.rcvd_cmd_resp.listener_unique_id.get());
    if (auto const refusal = connect_rx_refusal(ctx, ctx.rcvd_cmd_resp, stream)) {
        answer_now(ctx, ctx.rcvd_cmd_resp, ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE, *refusal);
        return;
    }
    // A sink already on this source asks the talker again too (Figure 8-3,
    // CONNECT RX COMMAND): the talker may have lost the connection the sink
    // still holds. The sink stays connected meanwhile. CONNECT TX RESPONSE
    // runs connectListener only on SUCCESS, which leaves an unchanged stream
    // as it is; a refusal or CONNECT TX TIMEOUT clears only the pending
    // exchange, so the connection stays as it was.
    start_talker_exchange(ctx, ctx.rcvd_cmd_resp, make_connect_tx(ctx, ctx.rcvd_cmd_resp), event_time);
}

void send_disconnect_tx(ListenerContext<>& ctx, sm::TimePoint const event_time)
{
    // Already-in-flight guard: see send_connect_tx. Don't clobber a pending
    // transaction or inherit its retried flag; drop and let the controller retry.
    if (ctx.has_pending) {
        return;
    }
    auto* stream = ctx.get_stream(ctx.rcvd_cmd_resp.listener_unique_id.get());
    if (auto const status = disconnect_rx_immediate_status(ctx, ctx.rcvd_cmd_resp, stream)) {
        answer_now(ctx, ctx.rcvd_cmd_resp, ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE, *status);
        return;
    }
    auto const tx_cmd = make_disconnect_tx(ctx, ctx.rcvd_cmd_resp, *stream);
    // disconnectListener runs BEFORE the DISCONNECT_TX_COMMAND goes out (IEEE
    // 1722.1-2021 Figure 8-3, DISCONNECT RX COMMAND; 8.2.4.2.7): the sink is
    // free from here whatever the talker answers, or if it never does. Waiting
    // for the talker's SUCCESS left a sink connected to a dead talker for good.
    disconnect_listener(ctx, *stream, ctx.rcvd_cmd_resp.listener_unique_id.get());
    start_talker_exchange(ctx, ctx.rcvd_cmd_resp, tx_cmd, event_time);
}

void handle_connect_tx_response(ListenerContext<>& ctx, sm::TimePoint /*event_time*/)
{
    auto const& resp = ctx.rcvd_cmd_resp;
    auto* stream = ctx.get_stream(ctx.current_stream_index);
    if (stream == nullptr) {
        ctx.clear_pending();
        return;
    }
    // Figure 8-3, CONNECT TX RESPONSE: connectListener on SUCCESS, and the
    // controller is answered with the talker's response either way.
    if (resp.status() == ACMP_STATUS_SUCCESS) {
        connect_listener(*stream, resp);
    }
    answer_with_talker_response(ctx, resp);
}

void handle_disconnect_tx_response(ListenerContext<>& ctx, sm::TimePoint /*event_time*/)
{
    // The sink was cleared when the DISCONNECT_TX_COMMAND went out; the talker's
    // status is relayed to the controller as it stands (Figure 8-3, DISCONNECT
    // TX RESPONSE), whatever it is.
    answer_now(ctx, ctx.pending_command, ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE, ctx.rcvd_cmd_resp.status());
}

void handle_get_rx_state(ListenerContext<>& ctx, sm::TimePoint /*event_time*/)
{
    // Figure 8-3, GET STATE: getState for a valid sink, else LISTENER_UNKNOWN_ID.
    // A talker exchange in flight is left as it is: this answers nothing of it.
    ctx.response = ctx.rcvd_cmd_resp;
    ctx.response.set_message_type(ACMP_MESSAGE_TYPE_GET_RX_STATE_RESPONSE);
    auto const* stream = ctx.get_stream(ctx.rcvd_cmd_resp.listener_unique_id.get());
    ctx.response.set_status(stream != nullptr ? ACMP_STATUS_SUCCESS : ACMP_STATUS_LISTENER_UNKNOWN_ID);
    if (stream != nullptr) {
        put_rx_state(ctx.response, *stream);
    }
    if (ctx.tx_response) {
        ctx.tx_response(ctx.response);
    }
}

void handle_timeout(ListenerContext<>& ctx, sm::TimePoint const event_time)
{
    // One retry for CONNECT_TX and DISCONNECT_TX alike (Figure 8-3 CONNECT TX
    // TIMEOUT and DISCONNECT TX TIMEOUT; 8.1.1 and 8.1.2): txCommand(..., TRUE)
    // re-sends the same command and restarts its timeout.
    if (!ctx.retried) {
        ctx.retried = true;
        ctx.pending_timeout = event_time + acmp_timeout_for_message_type(ctx.pending_tx_command.message_type());
        if (ctx.tx_command) {
            ctx.tx_command(ctx.pending_tx_command);
        }
        return;
    }
    // The retry timed out too: the controller hears LISTENER_TALKER_TIMEOUT.
    bool const is_disconnect = ctx.pending_command.message_type() == ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND;
    uint8_t const response_type = is_disconnect ? ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE : ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE;
    answer_now(ctx, ctx.pending_command, response_type, ACMP_STATUS_LISTENER_TALKER_TIMEOUT);
}

}  // namespace statusbar::atdecc::listener_actions
