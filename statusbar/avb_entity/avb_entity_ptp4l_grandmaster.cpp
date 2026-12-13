// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_ptp4l_grandmaster.hpp"

#include "statusbar/gptp/gptp_base.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <utility>

namespace statusbar::avb_entity {

namespace {

using ptpclient::PortState;
using ptpclient::PtpManagementState;
using ptpclient::PtpManagementStatus;

/// @p followed's grandmaster fields from @p parent.
void describe(nanoavb::FollowedGrandmaster& followed, ptpclient::ParentDataSet const& parent) noexcept
{
    followed.identity = gptp::ClockIdentity{parent.grandmaster_identity};
    followed.priority1 = parent.grandmaster_priority1;
    followed.priority2 = parent.grandmaster_priority2;
    followed.clock_quality.clock_class = parent.grandmaster_clock_class;
    followed.clock_quality.clock_accuracy = parent.grandmaster_clock_accuracy;
    followed.clock_quality.offset_scaled_log_variance = parent.grandmaster_offset_scaled_log_variance;
}

/// ptp4l's message intervals as the gPTP facts carry them.
[[nodiscard]] auto gptp_intervals(std::optional<ptpclient::PortIntervals> const& port) noexcept -> std::optional<GptpPortIntervals>
{
    if (!port.has_value()) {
        return std::nullopt;
    }
    return GptpPortIntervals{
        .log_sync_interval = port->log_sync_interval,
        .log_announce_interval = port->log_announce_interval,
        .log_min_pdelay_req_interval = port->log_min_pdelay_req_interval};
}

}  // namespace

auto ptp4l_has_grandmaster(PtpManagementState const& state) noexcept -> bool
{
    if (state.status == PtpManagementStatus::locked) {
        return true;
    }
    // linuxptp reports its grandmaster state (PS_GRAND_MASTER) as MASTER.
    return state.status == PtpManagementStatus::no_grandmaster &&
        std::ranges::any_of(state.port_states, [](std::optional<PortState> const& s) { return s == PortState::master; });
}

auto followed_grandmaster(PtpManagementState const& state, uint8_t const domain) noexcept -> nanoavb::FollowedGrandmaster
{
    nanoavb::FollowedGrandmaster followed{.domain_number = domain};
    if (!state.parent.has_value() || !ptp4l_has_grandmaster(state)) {
        return followed;
    }
    describe(followed, *state.parent);
    followed.steps_removed = state.current.has_value() ? state.current->steps_removed : uint16_t{0};
    return followed;
}

auto followed_link(PtpManagementState const& state) noexcept -> Ptp4lLink
{
    Ptp4lLink link{};
    if (state.status == ptpclient::PtpManagementStatus::unreachable) {
        return link;
    }
    if (state.peer_mean_path_delay_ns.has_value()) {
        link.propagation_delay_ns =
            static_cast<uint32_t>(std::clamp<int64_t>(*state.peer_mean_path_delay_ns, 0, std::numeric_limits<uint32_t>::max()));
    }
    if (state.as_capable.has_value()) {
        link.as_capable = *state.as_capable != ptpclient::AsCapable::not_capable;
    }
    return link;
}

auto followed_instance(PtpManagementState const& state) noexcept -> std::optional<Ptp4lInstance>
{
    if (state.status == PtpManagementStatus::unreachable || !state.default_data_set.has_value()) {
        return std::nullopt;
    }
    auto const& own = *state.default_data_set;
    return Ptp4lInstance{
        .clock_identity = own.clock_identity,
        .port_number = state.port.has_value() ? state.port->port_number.get() : uint16_t{1},
        .priority1 = own.priority1,
        .clock_class = own.clock_class,
        .clock_accuracy = own.clock_accuracy,
        .offset_scaled_log_variance = own.offset_scaled_log_variance,
        .priority2 = own.priority2,
        .domain_number = own.domain_number,
        .intervals = gptp_intervals(state.port_intervals)};
}

Ptp4lGrandmasterPort::Ptp4lGrandmasterPort(Target target) noexcept
    : target_{std::move(target)}
{}

auto Ptp4lGrandmasterPort::create(ptpclient::PtpManagementConfig config, Target target)
    -> StatusValue<std::unique_ptr<Ptp4lGrandmasterPort>>
{
    auto port = std::unique_ptr<Ptp4lGrandmasterPort>{new Ptp4lGrandmasterPort{std::move(target)}};
    auto client = ptpclient::PtpManagementClient::create(
        std::move(config), [raw = port.get()](PtpManagementState const& state) { raw->tell(state); });
    if (!client) {
        return failure(client.error());
    }
    port->client_ = std::move(*client);
    return success(std::move(port));
}

void Ptp4lGrandmasterPort::detach() noexcept
{
    target_ = {};
    detached_ = true;
}

auto Ptp4lGrandmasterPort::fd() const noexcept -> int
{
    // A failed socket is not polled again, and the port stays until detach().
    return detached_ || client_->finished() ? -1 : client_->fd();
}

void Ptp4lGrandmasterPort::on_ready(int64_t const now_ns)
{
    now_ns_ = now_ns;
    client_->on_ready(now_ns);
}

void Ptp4lGrandmasterPort::tick(int64_t const now_ns)
{
    if (detached_ || client_->finished()) {
        return;
    }
    now_ns_ = now_ns;
    client_->tick(now_ns);
}

void Ptp4lGrandmasterPort::tell(PtpManagementState const& state)
{
    if (target_) {
        target_(now_ns_, state);
    }
}

}  // namespace statusbar::avb_entity
