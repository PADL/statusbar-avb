// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The host's gPTP source in a build with STATUSBAR_GPTP_SOURCE=ptp4l, the default (avb's
/// cmake/avb_platform_choices.cmake): each interface's ptp4l, over its management socket.

#include "statusbar/avb_entity/avb_entity_host.hpp"
#include "statusbar/avb_entity/avb_entity_ptp4l_grandmaster.hpp"
#include "statusbar/ptpclient/ptpclient_management.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <utility>

namespace statusbar::avb_entity {

//
// The grandmaster ptp4l follows
//

void AvbEntityHost::follow_ptp4l_grandmaster(ptpclient::PtpManagementConfig config, uint16_t const avb_interface)
{
    if (avb_interface < sources_.size()) {
        sources_.at(avb_interface).config = std::move(config);
    }
}

void AvbEntityHost::attach_gptp_source(net::MessageReactor& reactor)
{
    for (uint16_t i = 0; i < run_count_; ++i) {
        attach_gptp_source_on(i, reactor);
    }
}

void AvbEntityHost::attach_gptp_source_on(uint16_t const avb_interface, net::MessageReactor& reactor)
{
    if (!wants_ptp4l_port(avb_interface)) {
        return;
    }
    auto port = Ptp4lGrandmasterPort::create(
        *sources_.at(avb_interface).config,
        [this, avb_interface](int64_t const now_ns, ptpclient::PtpManagementState const& state) {
            on_ptp4l_state(avb_interface, now_ns, state);
        });
    if (!port) {
        ctl_log().warning(
            "ptp4l of interface {}: no management client (errno {}): its grandmaster comes from the Announces",
            avb_interface,
            port.error().value());
        return;
    }
    run(avb_interface).net_handlers->gptp_handler().use_followed_grandmaster();  // that interface's own ptp4l
    sources_.at(avb_interface).port = port->get();
    reactor.add(std::move(*port));
}

auto AvbEntityHost::wants_ptp4l_port(uint16_t const avb_interface) const -> bool
{
    auto const& client = sources_.at(avb_interface);
    return client.config.has_value() && (client.port == nullptr) && (run(avb_interface).net_handlers != nullptr);
}

void AvbEntityHost::detach_gptp_source() noexcept
{
    for (auto& client : sources_) {
        if (client.port != nullptr) {
            client.port->detach();
            client.port = nullptr;
        }
        client.status = ptpclient::PtpManagementStatus::unreachable;
        client.error = {};
    }
}

void AvbEntityHost::on_ptp4l_state(uint16_t const avb_interface, int64_t const now_ns, ptpclient::PtpManagementState const& state)
{
    // Logged on a change of status or error: a socket ptp4l refuses (EACCES off root) is unreachable from the start.
    // An interface told from its start (tell_gptp_from_start) takes its stack's facts, not the client's.
    auto& client = sources_.at(avb_interface);
    if (!client.config.has_value() || gptp_.at(avb_interface).from_start) {
        return;
    }
    if ((state.status != client.status) || (state.error != client.error)) {
        client.status = state.status;
        client.error = state.error;
        ctl_log().status(
            "ptp4l of interface {}: status {} grandmaster {:016x} (errno {})",
            avb_interface,
            static_cast<uint8_t>(state.status),
            state.grandmaster.has_value() ? state.grandmaster->to_uint64() : uint64_t{0},
            state.error.value());
    }
    if (auto* const handlers = run(avb_interface).net_handlers.get(); handlers != nullptr) {
        handlers->gptp_handler().follow_grandmaster(now_ns, followed_grandmaster(state, client.config->domain));
    }
    follow_link(avb_interface, followed_link(state));
    follow_instance(avb_interface, followed_instance(state));
}

auto AvbEntityHost::ptp4l_socket(uint16_t const avb_interface) const -> std::optional<std::string>
{
    auto const* const client = avb_interface < sources_.size() ? &sources_.at(avb_interface) : nullptr;
    return (client != nullptr) && client->config.has_value() ? std::optional{client->config->uds_address} : std::nullopt;
}

auto AvbEntityHost::ptp4l_state(uint16_t const avb_interface) const noexcept -> ptpclient::PtpManagementState const*
{
    auto const* const port = avb_interface < sources_.size() ? sources_.at(avb_interface).port : nullptr;
    return port != nullptr ? &port->state() : nullptr;
}

}  // namespace statusbar::avb_entity
