// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_ptp4l_grandmaster.hpp"

#include "statusbar/gptp/gptp_base.hpp"

#include <algorithm>
#include <cstddef>
#include <limits>
#include <optional>
#include <span>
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

/// @p trace as an AS path, as much as one holds.
[[nodiscard]] auto as_path_for_trace(ptpclient::PathTraceList const& trace) -> nanoavb::AsPath
{
    nanoavb::AsPath path{};
    auto const kept = std::min(trace.path.size(), nanoavb::AsPath::capacity());
    path.insert(path.end(), trace.path.begin(), trace.path.begin() + static_cast<std::ptrdiff_t>(kept));
    return path;
}

/// @p grandmaster then @p clock, ptp4l's own, when that is known and another.
[[nodiscard]] auto grandmaster_then_clock(ieee::Eui64 const& grandmaster, gptp::ClockIdentity const& clock) -> nanoavb::AsPath
{
    nanoavb::AsPath path{};
    path.push_back(grandmaster);
    if (clock.is_set() && clock.to_eui64() != grandmaster) {
        path.push_back(clock.to_eui64());
    }
    return path;
}

/// The path from @p grandmaster to ptp4l's @p clock in its @p state: its PATH_TRACE_LIST when that starts at the
/// grandmaster, the last non-empty one held while the new one's is awaited (one change per grandmaster), none while
/// awaited with none held, else the grandmaster then the clock: an empty list, held or not, is a parent without a
/// path trace (IEEE 802.1AS-2020 Clause 10.3.11.2.1 (d)).
[[nodiscard]] auto path_trace_from_grandmaster(
    ieee::Eui64 const& grandmaster, gptp::ClockIdentity const& clock, PtpManagementState const& state) -> nanoavb::AsPath
{
    auto const& trace = state.path_trace;
    bool const listed = trace.has_value() && !trace->path.empty();
    if ((listed && trace->path.front() == grandmaster) || (listed && state.path_trace_awaited)) {
        return as_path_for_trace(*trace);
    }
    bool const none_held = state.path_trace_awaited && !trace.has_value();
    return none_held ? nanoavb::AsPath{} : grandmaster_then_clock(grandmaster, clock);
}

/// @p params's clockQuality: @p clock_class, @p accuracy and @p variance.
void set_clock_quality(
    nanoavb::PtpInstanceParams& params, uint8_t const clock_class, uint8_t const accuracy, uint16_t const variance) noexcept
{
    params.clock_class = clock_class;
    params.clock_accuracy = accuracy;
    params.offset_scaled_log_variance = variance;
}

/// The params AVB_INTERFACE reports for ptp4l's @p state: DEFAULT_DATA_SET's priorities and clockQuality, the latter as
/// ptp4l last answered GRANDMASTER_SETTINGS_NP (a SET changes it while ptp4l runs), both as PARENT_DATA_SET notifies
/// them while ptp4l is its own grandmaster (IEEE 1588-2019 Table 30), and the followed port's intervals.
[[nodiscard]] auto instance_params_for_ptp4l(PtpManagementState const& state) noexcept -> std::optional<nanoavb::PtpInstanceParams>
{
    if (!state.default_data_set || !state.port_intervals) {
        return std::nullopt;
    }
    auto const& d = *state.default_data_set;
    nanoavb::PtpInstanceParams params{
        .priority1 = d.priority1,
        .clock_class = d.clock_class,
        .offset_scaled_log_variance = d.offset_scaled_log_variance,
        .clock_accuracy = d.clock_accuracy,
        .priority2 = d.priority2,
        .log_sync_interval = state.port_intervals->log_sync_interval,
        .log_announce_interval = state.port_intervals->log_announce_interval,
        .log_pdelay_interval = state.port_intervals->log_min_pdelay_req_interval};
    if (auto const& s = state.grandmaster_settings) {
        set_clock_quality(params, s->clock_class, s->clock_accuracy, s->offset_scaled_log_variance);
    }
    if (auto const& own = state.parent; own && state.status == PtpManagementStatus::no_grandmaster) {
        set_clock_quality(
            params, own->grandmaster_clock_class, own->grandmaster_clock_accuracy, own->grandmaster_offset_scaled_log_variance);
        params.priority1 = own->grandmaster_priority1;
        params.priority2 = own->grandmaster_priority2;
    }
    return params;
}

/// Whether a port in @p port is in the clock's domain, so the clock's grandmaster (parentDS, IEEE 1588-2019 Clause
/// 8.2.3) is its link's too: every state but INITIALIZING, FAULTY and DISABLED (IEEE 1588-2019 Table 20).
[[nodiscard]] auto port_in_domain(PortState const port) noexcept -> bool
{
    return port != PortState::initializing && port != PortState::faulty && port != PortState::disabled;
}

/// Whether ptp4l's clock in @p state has a grandmaster: it follows another clock, or it is the grandmaster itself with
/// a port in MASTER (linuxptp reports PS_GRAND_MASTER as MASTER).
[[nodiscard]] auto clock_has_grandmaster(PtpManagementState const& state) noexcept -> bool
{
    if (state.status == PtpManagementStatus::locked) {
        return true;
    }
    return state.status == PtpManagementStatus::no_grandmaster &&
        std::ranges::any_of(state.port_states, [](std::optional<PortState> const& s) { return s == PortState::master; });
}

/// The portNumber of the port @p state follows, as PORT_PROPERTIES_NP names it; 0 while none is named.
[[nodiscard]] auto followed_port_number(PtpManagementState const& state) noexcept -> uint16_t
{
    return state.port.has_value() ? state.port->port_number.get() : uint16_t{0};
}

}  // namespace

auto ptp4l_has_grandmaster(PtpManagementState const& state) noexcept -> bool
{
    // The grandmaster is the clock's, on every port in its domain: a followed port only says whether its link is in it.
    bool const in_domain = !state.port.has_value() || (state.port_state && port_in_domain(*state.port_state));
    return in_domain && clock_has_grandmaster(state);
}

auto ptp4l_names_grandmaster(PtpManagementState const& state) noexcept -> bool
{
    if (!state.grandmaster.has_value() || !state.parent.has_value() || !ptp4l_has_grandmaster(state)) {
        return false;
    }
    bool const own = state.status == PtpManagementStatus::no_grandmaster;
    return !own || (state.parent->grandmaster_priority1 != 255 && state.parent->grandmaster_clock_class != 255);
}

auto ptp4l_report_settled(PtpManagementState const& state) noexcept -> bool
{
    if (state.status == PtpManagementStatus::unreachable || !state.default_data_set.has_value()) {
        return false;
    }
    auto const ports = std::min<size_t>(state.default_data_set->number_ports, ptpclient::MAX_PTP4L_PORTS);
    return std::ranges::all_of(
        std::span{state.port_states}.first(ports), [](std::optional<PortState> const& s) { return s.has_value(); });
}

auto gptp_state_for_ptp4l(PtpManagementState const& state, uint8_t const domain) -> nanoavb::GptpState
{
    // ptp4l's clockIdentity is this system's on every port (DEFAULT_DATA_SET), not the AVB NIC's; the port is the followed one.
    auto const clock = state.default_data_set ? gptp::ClockIdentity{state.default_data_set->clock_identity} : gptp::ClockIdentity{};
    // A client told to follow a port names nothing until ptp4l names that port; one told none follows any port.
    bool const port_unnamed = state.follows_port && !state.port.has_value();
    if (port_unnamed || !ptp4l_names_grandmaster(state)) {
        return nanoavb::GptpState{
            .domain_number = domain,
            .clock_identity = clock,
            .port_number = followed_port_number(state),
            .instance_params = instance_params_for_ptp4l(state)};
    }
    auto const grandmaster = state.grandmaster.value_or(ieee::Eui64{});  // named: ptp4l_names_grandmaster
    return nanoavb::GptpState{
        .grandmaster = gptp::ClockIdentity{grandmaster},
        .own_grandmaster = state.status == PtpManagementStatus::no_grandmaster,
        .domain_number = domain,
        .path_trace = path_trace_from_grandmaster(grandmaster, clock, state),
        .clock_identity = clock,
        .port_number = followed_port_number(state),
        .instance_params = instance_params_for_ptp4l(state)};
}

auto followed_grandmaster(PtpManagementState const& state, uint8_t const domain) noexcept -> nanoavb::FollowedGrandmaster
{
    nanoavb::FollowedGrandmaster followed{.domain_number = domain};
    if (!state.parent.has_value() || !ptp4l_names_grandmaster(state)) {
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
        .intervals = state.port_intervals};
}

auto interface_runtime_with(nanoavb::AvbInterfaceRuntime const& nic, std::optional<Ptp4lInstance> const& instance) noexcept
    -> nanoavb::AvbInterfaceRuntime
{
    if (!instance.has_value()) {
        return nic;
    }
    auto const intervals = instance->intervals.value_or(GPTP_DEFAULT_INTERVALS);
    return nanoavb::AvbInterfaceRuntime{
        .identity_valid = true,
        .mac_address = nic.mac_address,
        .clock_identity = instance->clock_identity,
        .port_number = instance->port_number,
        .gptp_valid = true,
        .priority1 = instance->priority1,
        .clock_class = instance->clock_class,
        .offset_scaled_log_variance = instance->offset_scaled_log_variance,
        .clock_accuracy = instance->clock_accuracy,
        .priority2 = instance->priority2,
        .domain_number = instance->domain_number,
        .log_sync_interval = intervals.log_sync_interval,
        .log_announce_interval = intervals.log_announce_interval,
        .log_pdelay_interval = intervals.log_min_pdelay_req_interval};
}

auto link_change_is_notified(Ptp4lLink const& told, Ptp4lLink const& now) noexcept -> bool
{
    if (told.as_capable != now.as_capable || told.propagation_delay_ns.has_value() != now.propagation_delay_ns.has_value()) {
        return true;
    }
    int64_t const moved = int64_t{now.propagation_delay_ns.value_or(0)} - int64_t{told.propagation_delay_ns.value_or(0)};
    return moved >= int64_t{LINK_DELAY_NOTIFY_NS} || moved <= -int64_t{LINK_DELAY_NOTIFY_NS};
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
