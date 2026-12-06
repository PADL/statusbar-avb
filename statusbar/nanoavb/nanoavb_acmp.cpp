// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/nanoavb/nanoavb_acmp.hpp"

#include <algorithm>
#include <cstddef>

namespace statusbar::nanoavb {

NanoAvbAcmpTalker::NanoAvbAcmpTalker(
    Eui64 entity_id, AcmpTalkerCallbacks callbacks, size_t max_streams, size_t max_listeners_per_stream)
    : callbacks_{std::move(callbacks)}
    , ctx_{max_streams, max_listeners_per_stream}
{
    ctx_.my_id = entity_id;

    // Wire up the internal state machine callback to our callback interface
    wire_talker_tx_response();
}

void NanoAvbAcmpTalker::set_callbacks(AcmpTalkerCallbacks callbacks)
{
    callbacks_ = std::move(callbacks);
    wire_talker_tx_response();
}

void NanoAvbAcmpTalker::wire_talker_tx_response()
{
    ctx_.tx_response = [this](AcmpCommandResponse const& resp) -> bool {
        if (resp.status() == ACMP_STATUS_SUCCESS) {
            if (resp.message_type() == ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE) {
                if (callbacks_.on_connect) {
                    callbacks_.on_connect(resp.talker_unique_id.get(), resp.listener_entity_id, resp.listener_unique_id.get());
                }
            } else if (resp.message_type() == ACMP_MESSAGE_TYPE_DISCONNECT_TX_RESPONSE) {
                if (callbacks_.on_disconnect) {
                    callbacks_.on_disconnect(resp.talker_unique_id.get(), resp.listener_entity_id, resp.listener_unique_id.get());
                }
            }
        }
        if (callbacks_.tx_response) {
            return callbacks_.tx_response(resp);
        }
        return false;
    };
}

auto NanoAvbAcmpTalker::configure_stream(
    uint16_t const stream_index, Eui64 const stream_id, Eui48 const dest_mac, uint16_t const vlan_id) -> Status
{
    auto* stream = ctx_.get_stream(stream_index);
    if (stream == nullptr) {
        return failure(make_error_code(NanoAvbError::InvalidStreamIndex));
    }

    stream->stream_id = stream_id;
    stream->stream_dest_mac = dest_mac;
    stream->stream_vlan_id = vlan_id;
    return success();
}

auto NanoAvbAcmpTalker::receive_command(AcmpCommandResponse const& cmd, TimePoint event_time) -> bool
{
    // Check if this command is for us
    auto event = talker_event_for_command(ctx_, cmd);
    if (!event) {
        return false;
    }

    // The probe is told first: a talker that declares its stream on a probe
    // has the declaration under way when the response reaches the listener.
    report_probe(cmd, event_time);
    if (waits_for_address(cmd)) {
        hold(cmd, event_time);
        return true;
    }
    run(cmd, *event, event_time);
    return true;
}

void NanoAvbAcmpTalker::run(AcmpCommandResponse const& cmd, TalkerEvent const event, TimePoint const event_time)
{
    ctx_.rcvd_cmd_resp = cmd;
    sm_.handle_event(ctx_, event, event_time);
}

auto NanoAvbAcmpTalker::waits_for_address(AcmpCommandResponse const& cmd) const -> bool
{
    uint16_t const stream_index = cmd.talker_unique_id.get();
    return cmd.message_type() == ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND && static_cast<bool>(address_ready_) &&
        ctx_.get_stream(stream_index) != nullptr && !address_ready_(stream_index);
}

void NanoAvbAcmpTalker::hold(AcmpCommandResponse const& cmd, TimePoint const now)
{
    auto const same = [&cmd](HeldConnect const& held) {
        return held.cmd.talker_unique_id.get() == cmd.talker_unique_id.get() &&
            held.cmd.listener_entity_id == cmd.listener_entity_id &&
            held.cmd.listener_unique_id.get() == cmd.listener_unique_id.get();
    };
    held_.erase(std::remove_if(held_.begin(), held_.end(), same), held_.end());
    if (held_.try_push_back(HeldConnect{.cmd = cmd, .deadline = now + ADDRESS_WAIT}) == nullptr) {
        answer_dest_mac_fail(cmd);
    }
}

void NanoAvbAcmpTalker::tick(TimePoint const now)
{
    size_t i = 0;
    while (i < held_.size()) {
        if (answer_held(held_[i], now)) {
            held_.erase(held_.begin() + static_cast<std::ptrdiff_t>(i));
        } else {
            ++i;
        }
    }
}

auto NanoAvbAcmpTalker::answer_held(HeldConnect const& held, TimePoint const now) -> bool
{
    auto const cmd = held.cmd;  // the state machine's callbacks may reach held_
    if (address_ready_(cmd.talker_unique_id.get())) {
        run(cmd, TalkerEvent::RcvdConnectTx, now);
        return true;
    }
    if (now >= held.deadline) {
        answer_dest_mac_fail(cmd);
        return true;
    }
    return false;
}

void NanoAvbAcmpTalker::answer_dest_mac_fail(AcmpCommandResponse const& cmd)
{
    // TALKER_DEST_MAC_FAIL, IEEE 1722.1-2021 8.2.1: "Talker could not allocate a destination MAC for the stream".
    auto resp = cmd;
    resp.set_message_type(ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
    resp.set_status(ACMP_STATUS_TALKER_DEST_MAC_FAIL);
    (void)ctx_.tx_response(resp);
}

void NanoAvbAcmpTalker::report_probe(AcmpCommandResponse const& cmd, TimePoint const event_time)
{
    bool const is_probe = cmd.message_type() == ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND;
    if (is_probe && callbacks_.on_probe && ctx_.get_stream(cmd.talker_unique_id.get()) != nullptr) {
        callbacks_.on_probe(cmd.talker_unique_id.get(), event_time);
    }
}

NanoAvbAcmpListener::NanoAvbAcmpListener(Eui64 entity_id, AcmpListenerCallbacks callbacks, size_t max_streams)
    : callbacks_{std::move(callbacks)}
    , ctx_{max_streams}
{
    ctx_.my_id = entity_id;

    wire_listener_callbacks();
}

void NanoAvbAcmpListener::set_callbacks(AcmpListenerCallbacks callbacks)
{
    callbacks_ = std::move(callbacks);
    wire_listener_callbacks();
}

void NanoAvbAcmpListener::step(ListenerEvent const ev, TimePoint const now)
{
    // The connect/disconnect callbacks fire from inside the machine's actions
    // and are told this time.
    last_event_time_ = now;
    sm_.handle_event(ctx_, ev, now);
}

void NanoAvbAcmpListener::wire_listener_callbacks()
{
    ctx_.tx_command = [this](AcmpCommandResponse const& cmd) -> bool {
        if (callbacks_.tx_command) {
            return callbacks_.tx_command(cmd);
        }
        return false;
    };

    ctx_.tx_response = [this](AcmpCommandResponse const& resp) -> bool {
        if (resp.status() == ACMP_STATUS_SUCCESS) {
            if (resp.message_type() == ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE) {
                auto const* stream = ctx_.get_stream(resp.listener_unique_id.get());
                if (stream != nullptr && sticky_bindings_) {
                    // Sticky bindings: every successful connect becomes a
                    // fast-connect goal (a fast connect re-recording its own
                    // goal is a no-op upsert).
                    set_fast_connect_goal(resp.listener_unique_id.get(), stream->talker_entity_id, stream->talker_unique_id);
                }
                if (callbacks_.on_connect && stream != nullptr) {
                    callbacks_.on_connect(
                        resp.listener_unique_id.get(), stream->stream_id, stream->stream_dest_mac, last_event_time_);
                }
            }
        }
        if (callbacks_.tx_response) {
            return callbacks_.tx_response(resp);
        }
        return false;
    };

    // A freed sink is told as the machine frees it, once: at the
    // DISCONNECT_RX_COMMAND, whatever the talker then answers (IEEE
    // 1722.1-2021 Figure 8-3, DISCONNECT RX COMMAND; 8.2.4.2.7). Telling it
    // only on a SUCCESS DISCONNECT_RX_RESPONSE left the SRP registration and
    // the group membership standing after a refusal or a timeout.
    ctx_.on_disconnect_listener = [this](uint16_t const unique_id) {
        if (callbacks_.on_disconnect) {
            callbacks_.on_disconnect(unique_id, last_event_time_);
        }
    };
}

auto NanoAvbAcmpListener::receive_controller_command(AcmpCommandResponse const& cmd, TimePoint event_time) -> bool
{
    // Check if this command is for us
    auto event = listener_event_for_controller_command(ctx_, cmd);
    if (!event) {
        return false;
    }

    // A controller DISCONNECT is deliberate: forget any fast-connect goal
    // for the sink so we do not immediately re-connect what an operator
    // just tore down. (A talker departure keeps the goal — that is the
    // half-open case fast connect exists to heal.)
    if (*event == ListenerEvent::RcvdDisconnectRx) {
        clear_fast_connect_goal(cmd.listener_unique_id.get());
    }

    // Store the command in context
    ctx_.rcvd_cmd_resp = cmd;

    // Handle the event with the state machine
    step(*event, event_time);

    return true;
}

namespace {

/// The CONNECT_RX_COMMAND a listener gives itself for a fast connect, the
/// talker and the sink still to name: entity @p my_id is its controller and
/// its listener. Made as a controller makes one (init_command), since the
/// machine copies it into the CONNECT_TX_COMMAND it sends: the subtype and
/// the control_data_length of that ACMPDU are this command's (IEEE
/// 1722.1-2021 Clauses 8.2.1.1 and 8.2.1.6). Its flags stay clear: the
/// FAST_CONNECT bit an IEEE 1722.1-2013 listener set on a CONNECT_TX_COMMAND
/// it sent while restoring from saved state is reserved in IEEE 1722.1-2021,
/// and entities conformant to it do not set it (Table 8-4 and its NOTE).
[[nodiscard]] auto fast_connect_command(Eui64 const& my_id, uint16_t const sequence_id) -> AcmpCommandResponse
{
    AcmpCommandResponse cmd{};
    cmd.init_command(ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND);
    cmd.controller_entity_id = cmd.listener_entity_id = my_id;
    cmd.sequence_id = sequence_id;
    return cmd;
}

}  // namespace

auto NanoAvbAcmpListener::fast_connect(
    uint16_t const listener_unique_id, Eui64 const& talker_id, uint16_t const talker_unique_id, TimePoint const now) -> bool
{
    if (ctx_.has_pending || listener_unique_id >= ctx_.max_streams() || is_connected(listener_unique_id)) {
        return false;
    }
    // The Fast Connect mode of IEEE 1722.1-2013 (1722.1-2021 Table 8-4 and
    // its NOTE): the listener acts as its own controller. The
    // synthesized CONNECT_RX_COMMAND drives the normal state machine, so
    // the CONNECT_TX handshake with the talker, the SRP attach and the
    // on_connect callback all run exactly as for a controller connect;
    // the CONNECT_RX_RESPONSE the machine emits is addressed to ourselves
    // on the ACMP multicast and ignored like any other foreign response.
    auto cmd = fast_connect_command(ctx_.my_id, fast_connect_sequence_++);
    cmd.talker_entity_id = talker_id;
    cmd.talker_unique_id = talker_unique_id;
    cmd.listener_unique_id = listener_unique_id;
    return receive_controller_command(cmd, now);
}

void NanoAvbAcmpListener::set_fast_connect_goal(
    uint16_t const listener_unique_id, Eui64 const& talker_id, uint16_t const talker_unique_id)
{
    for (auto& goal : fast_connect_goals_) {
        if (goal.listener_unique_id == listener_unique_id) {
            if (goal.talker_entity_id == talker_id && goal.talker_unique_id == talker_unique_id) {
                return;  // no-op upsert: don't churn the persistence hook
            }
            goal.talker_entity_id = talker_id;
            goal.talker_unique_id = talker_unique_id;
            if (on_goals_changed_) {
                on_goals_changed_();
            }
            return;
        }
    }
    if (fast_connect_goals_.try_push_back(FastConnectGoal{
            .listener_unique_id = listener_unique_id, .talker_entity_id = talker_id, .talker_unique_id = talker_unique_id}) !=
            nullptr &&
        on_goals_changed_) {
        on_goals_changed_();
    }
}

void NanoAvbAcmpListener::clear_fast_connect_goal(uint16_t const listener_unique_id)
{
    for (auto* it = fast_connect_goals_.begin(); it != fast_connect_goals_.end(); ++it) {
        if (it->listener_unique_id == listener_unique_id) {
            fast_connect_goals_.erase(it);
            if (on_goals_changed_) {
                on_goals_changed_();
            }
            return;
        }
    }
}

void NanoAvbAcmpListener::fast_connect_tick(TimePoint const now)
{
    if (fast_connect_goals_.empty() || ctx_.has_pending) {
        return;
    }
    if (next_fast_connect_attempt_ != TimePoint{} && now < next_fast_connect_attempt_) {
        return;
    }
    next_fast_connect_attempt_ = now + FAST_CONNECT_RETRY;
    // One attempt in flight at a time (the state machine is single-pending),
    // and the disconnected goals take turns: the search starts after the
    // goal tried last. A goal whose talker never answers holds the one
    // exchange for its CONNECT_TX_COMMAND and the retry (2000 ms each, IEEE
    // 1722.1-2021 Table 8-1 and 8.2.4.2.4), and then the next goal has it.
    if (auto const index = next_unconnected_goal()) {
        auto const& goal = fast_connect_goals_[*index];
        next_fast_connect_goal_ = *index + 1;
        (void)fast_connect(goal.listener_unique_id, goal.talker_entity_id, goal.talker_unique_id, now);
    }
}

auto NanoAvbAcmpListener::next_unconnected_goal() const noexcept -> std::optional<size_t>
{
    size_t const count = fast_connect_goals_.size();
    for (size_t offset = 0; offset < count; ++offset) {
        size_t const index = (next_fast_connect_goal_ + offset) % count;
        if (!is_connected(fast_connect_goals_[index].listener_unique_id)) {
            return index;
        }
    }
    return std::nullopt;
}

auto NanoAvbAcmpListener::receive_talker_response(AcmpCommandResponse const& resp, TimePoint event_time) -> bool
{
    // Check if this response is for our pending command
    auto event = listener_event_for_talker_response(ctx_, resp);
    if (!event) {
        return false;
    }

    // Store the response in context
    ctx_.rcvd_cmd_resp = resp;

    // Handle the event with the state machine
    step(*event, event_time);

    return true;
}

auto NanoAvbAcmpListener::check_timeout(TimePoint current_time) -> bool
{
    if (listener_has_timeout(ctx_, current_time)) {
        step(ListenerEvent::TxTimeout, current_time);
        return true;
    }

    // Belt-and-suspenders against a wedged listener. The root cause is now fixed in
    // the listener transition table: send_connect_tx / send_disconnect_tx took an
    // immediate synchronous response path (LISTENER_UNKNOWN_ID for an out-of-range
    // stream, CONTROLLER_NOT_AUTHORIZED, LISTENER_EXCLUSIVE, or an idempotent hit)
    // that clear_pending()d and returned, yet the table still advanced the SM into a
    // response-wait state with nothing pending and no timeout to escape -- so the
    // listener silently ignored every later controller command (hardware-observed on
    // node-a: it went silent after hours while the talker kept working). Those send
    // actions now return to Waiting, so at rest the SM is only ever in Waiting (or
    // Start before its initial UCT); every other state is transient within a single
    // handle_event UCT chain, or a wait that persists strictly while a request is
    // pending. A non-Waiting, non-Start state with NO pending request should now be
    // impossible -- but recover to Waiting if it ever occurs.
    auto const st = sm_.current_state();
    if (!ctx_.has_pending && st != ListenerState::Waiting && st != ListenerState::Start) {
        ctx_.clear_pending();
        sm_.reset();          // -> Start
        start(current_time);  // UCT: Start -> Waiting
        return true;
    }
    return false;
}

auto NanoAvbAcmpListener::on_talker_departed(Eui64 const& talker_id, TimePoint const now) -> size_t
{
    return ctx_.clear_talker_connections(talker_id, [this, now](uint16_t stream_index) {
        if (callbacks_.on_disconnect) {
            callbacks_.on_disconnect(stream_index, now);
        }
    });
}

//
// NanoAvbAcmpController
//

NanoAvbAcmpController::NanoAvbAcmpController(Eui64 entity_id, AcmpControllerCallbacks callbacks, size_t max_inflight)
    : callbacks_{std::move(callbacks)}
    , ctx_{max_inflight}
{
    ctx_.my_id = entity_id;
    wire_callbacks();
}

void NanoAvbAcmpController::set_callbacks(AcmpControllerCallbacks callbacks)
{
    callbacks_ = std::move(callbacks);
    wire_callbacks();
}

void NanoAvbAcmpController::wire_callbacks()
{
    ctx_.tx_command = [this](AcmpCommandResponse const& cmd) -> bool {
        if (callbacks_.tx_command) {
            return callbacks_.tx_command(cmd);
        }
        return false;
    };

    ctx_.process_response = [this](AcmpCommandResponse const& resp) {
        if (callbacks_.on_response) {
            callbacks_.on_response(resp, last_event_time_);
        }
    };
}

auto NanoAvbAcmpController::send_command(
    uint8_t message_type,
    Eui64 talker_id,
    uint16_t talker_uid,
    Eui64 listener_id,
    uint16_t listener_uid,
    TimePoint const now,
    uint16_t connection_count) -> bool
{
    ctx_.command_params = AcmpCommandParams{
        .message_type = message_type,
        .talker_entity_id = talker_id,
        .listener_entity_id = listener_id,
        .talker_unique_id = talker_uid,
        .listener_unique_id = listener_uid,
        .connection_count = connection_count,
    };

    auto const before = ctx_.inflight_count();
    sm_.handle_event(ctx_, ControllerEvent::DoCommand, now);
    return ctx_.inflight_count() > before;
}

auto NanoAvbAcmpController::connect(
    Eui64 talker_id, uint16_t talker_uid, Eui64 listener_id, uint16_t listener_uid, TimePoint const now) -> bool
{
    return send_command(ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND, talker_id, talker_uid, listener_id, listener_uid, now);
}

auto NanoAvbAcmpController::disconnect(
    Eui64 talker_id, uint16_t talker_uid, Eui64 listener_id, uint16_t listener_uid, TimePoint const now) -> bool
{
    return send_command(ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND, talker_id, talker_uid, listener_id, listener_uid, now);
}

auto NanoAvbAcmpController::connect_tx(
    Eui64 talker_id, uint16_t talker_uid, Eui64 listener_id, uint16_t listener_uid, TimePoint const now) -> bool
{
    return send_command(ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, talker_id, talker_uid, listener_id, listener_uid, now);
}

auto NanoAvbAcmpController::disconnect_tx(
    Eui64 talker_id, uint16_t talker_uid, Eui64 listener_id, uint16_t listener_uid, TimePoint const now) -> bool
{
    return send_command(ACMP_MESSAGE_TYPE_DISCONNECT_TX_COMMAND, talker_id, talker_uid, listener_id, listener_uid, now);
}

auto NanoAvbAcmpController::get_rx_state(Eui64 listener_id, uint16_t listener_uid, TimePoint const now) -> bool
{
    return send_command(ACMP_MESSAGE_TYPE_GET_RX_STATE_COMMAND, {}, 0, listener_id, listener_uid, now);
}

auto NanoAvbAcmpController::get_tx_state(Eui64 talker_id, uint16_t talker_uid, TimePoint const now) -> bool
{
    return send_command(ACMP_MESSAGE_TYPE_GET_TX_STATE_COMMAND, talker_id, talker_uid, {}, 0, now);
}

auto NanoAvbAcmpController::get_tx_connection(Eui64 talker_id, uint16_t talker_uid, uint16_t index, TimePoint const now) -> bool
{
    return send_command(ACMP_MESSAGE_TYPE_GET_TX_CONNECTION_COMMAND, talker_id, talker_uid, {}, 0, now, index);
}

auto NanoAvbAcmpController::receive_response(AcmpCommandResponse const& resp, TimePoint event_time) -> bool
{
    auto idx = ctx_.find_inflight(resp);
    if (idx >= ctx_.max_inflight()) {
        return false;
    }
    ctx_.rcvd_cmd_resp = resp;
    ctx_.current_inflight_index = idx;
    step(ControllerEvent::RcvdResponse, event_time);
    return true;
}

void NanoAvbAcmpController::step(ControllerEvent const ev, TimePoint const now)
{
    last_event_time_ = now;
    sm_.handle_event(ctx_, ev, now);
}

void NanoAvbAcmpController::tick(TimePoint now)
{
    auto idx = ctx_.find_timed_out(now);
    while (idx < ctx_.max_inflight()) {
        expire_inflight(idx, now);
        idx = ctx_.find_timed_out(now);
    }
}

void NanoAvbAcmpController::expire_inflight(size_t const idx, TimePoint const now)
{
    // What the timeout notification names is copied out before the step: a
    // command that has had its retry is removed by it, and SlotTable::remove
    // moves the last entry into the index, so a pointer taken here would name
    // another command afterwards (or storage that is no longer an entry).
    ctx_.current_inflight_index = idx;
    auto const* entry = ctx_.get_inflight(idx);
    bool const gives_up = entry != nullptr && entry->retried;
    AcmpCommandResponse const command = gives_up ? entry->command : AcmpCommandResponse{};
    step(ControllerEvent::Timeout, now);
    if (gives_up && callbacks_.on_timeout) {
        callbacks_.on_timeout(command, now);
    }
}

}  // namespace statusbar::nanoavb
