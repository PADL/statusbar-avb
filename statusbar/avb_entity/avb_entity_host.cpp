// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// AvbEntityHost — the reusable AVB entity control plane. Owns the nanoavb state
// machines + NanoAvbComponents + net handlers and the lifecycle that drives them.
// The generic SM-callback wiring lives here once (it was duplicated verbatim in
// every entity); the stream-specific bits are reached through the three typed hooks
// (advertise / withdraw / on-listener-ready) and through components() (ACMP/MSRP).

#include "statusbar/avb_entity/avb_entity_host.hpp"

#include "statusbar/atdecc/atdecc_aem_control_types.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/net/net_posix_util.hpp"
#include "statusbar/srp/srp_msrp.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <print>
#include <utility>

namespace statusbar::avb_entity {

namespace {

/// The Class A priority and VID of @p info (its traffic class the SRclassID); zeros when it has none.
auto class_a_mapping(nanoavb::AvbInfo const& info) -> std::pair<uint8_t, uint16_t>
{
    auto const* const m =
        std::ranges::find_if(info.msrp_mappings, [](auto const& x) { return x.traffic_class == srp::msrp::SR_CLASS_A; });
    return m != info.msrp_mappings.end() ? std::pair{m->priority, m->vlan_id} : std::pair<uint8_t, uint16_t>{};
}

/// Whether GET_AVB_INFO's answer moved from @p before to @p now in a field it is notified for.
auto avb_info_changed(nanoavb::AvbInfo const& before, nanoavb::AvbInfo const& now) -> bool
{
    using atdecc::aem::avb_info_flags::AS_CAPABLE;
    return now.gptp_grandmaster_id != before.gptp_grandmaster_id || now.propagation_delay != before.propagation_delay ||
        now.gptp_domain_number != before.gptp_domain_number || (now.flags & AS_CAPABLE) != (before.flags & AS_CAPABLE) ||
        class_a_mapping(now) != class_a_mapping(before);
}

}  // namespace

AvbEntityHost::AvbEntityHost(
    nanoavb::EntityModel model,
    nanoavb::AdpAdvertiserConfig adp_config,
    size_t const talker_max_streams,
    size_t const talker_max_listeners,
    size_t const listener_max_streams)
    : components_{std::move(model), adp_config, talker_max_streams, talker_max_listeners, listener_max_streams}
{}

AvbEntityHost::AvbEntityHost(
    nanoavb::AemEntityHandler& handler,
    nanoavb::AdpAdvertiserConfig adp_config,
    size_t const talker_max_streams,
    size_t const talker_max_listeners,
    size_t const listener_max_streams)
    : handler_{&handler}
    , components_{handler, adp_config, talker_max_streams, talker_max_listeners, listener_max_streams}
{
    wire_identify_control();
    wire_avb_info();
}

AvbEntityHost::~AvbEntityHost()
{
    // The reactor owns the mirror port; make sure it stops calling back into
    // a host that is going away.
    if (mirror_ != nullptr) {
        mirror_->mirror().set_on_update({});
    }
    detach_ptp4l();
}

void AvbEntityHost::wire_identify_control()
{
    auto const* storage = descriptor_storage();
    if (storage == nullptr) {
        return;
    }
    for (uint16_t index = 0;; ++index) {
        auto const desc = storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_CONTROL, index);
        if (!desc) {
            return;
        }
        if (desc.value().size() < atdecc::aem::DescriptorControl::LENGTH) {
            continue;
        }
        // control_type is the EUI-64 at offset 82 of the CONTROL descriptor.
        ieee::Eui64 control_type{};
        span_load(control_type, desc.value().subspan(82));
        if (control_type == atdecc::aem::CONTROL_TYPE_IDENTIFY) {
            components_.aem_handler.set_identify_control_index(index);
            components_.adp_advertiser.set_identify_control_index(index);
            // Default identify indicator: these entities have no LED, so log to
            // the journal. Entities with a real indicator can override via
            // components().aem_handler.set_identify_changed().
            components_.aem_handler.set_identify_changed([log = ctl_log()](bool const active) mutable {
                log.status(
                    "identify {}", active ? logging::lit("ON — a controller is identifying this entity") : logging::lit("off"));
            });
            return;
        }
    }
}

//
// Lifecycle
//

auto AvbEntityHost::start_control_plane(net::MessageReactor& reactor, std::string_view const interface_name) -> Status
{  // NOLINT(statusbar-block-statements) the control plane's bring-up, in order; pre-dates the gate
    if (running_) {
        return failure(std::make_error_code(std::errc::already_connected));
    }
    interface_name_ = std::string{interface_name};
    install_net_handlers(reactor);
    wire_net_handlers(reactor);
    join_reactor(reactor);
    return success();
}

void AvbEntityHost::install_net_handlers(net::MessageReactor& reactor)
{
    net_handlers_ = std::make_unique<nanoavb::NanoAvbNetHandlers>(interface_name_, components_);
    net_handlers_->set_local_port_config(local_atdecc_socket_);
    net_handlers_->add_to_reactor(reactor);
    net_handlers_->print_warnings(interface_name_);
    set_net_loggers();
}

void AvbEntityHost::set_net_loggers()
{
    // Reactor-thread logging for the local ATDECC socket, the ATDECC handler's once-per-second
    // status and the MSRP participant's Debug-level MRP diagnostics.
    if (auto* local = net_handlers_->local_port(); local != nullptr) {
        local->set_logger(ctl_log());
    }
    net_handlers_->atdecc_handler().set_logger(ctl_log());
    components_.msrp_handler.set_logger(ctl_log());
}

void AvbEntityHost::wire_net_handlers(net::MessageReactor& reactor)
{
    nanoavb::setup_nanoavb_callbacks(components_, *net_handlers_);
    wire_callbacks();
    attach_ptp4l(reactor);
}

void AvbEntityHost::join_reactor(net::MessageReactor& reactor)
{
    running_ = true;
    reactor_ = &reactor;
    // The AVB_INTERFACE descriptor reports the NIC we are actually on from
    // the start; a mirrored device's descriptors refine it as they arrive.
    apply_interface_runtime();
    attach_mirror(reactor);
}

auto AvbEntityHost::stop_control_plane(TimePoint const now) -> Status
{
    if (!running_) {
        return failure(std::make_error_code(std::errc::not_connected));
    }
    withdraw_from_the_network(now);
    release_net_handlers();
    reactor_ = nullptr;
    running_ = false;
    return success();
}

void AvbEntityHost::withdraw_from_the_network(TimePoint const now)
{
    // The reservations and the VID first, their Leaves sent at once: the net
    // handlers that carry them are released right after, and a Leave left
    // for the join timer would never go. Then ENTITY_DEPARTING.
    components_.msrp_handler.withdraw_all(now);
    components_.mvrp_handler.withdraw_all(now);
    (void)components_.adp_advertiser.stop(now);
    // Down, whatever the link: the owner's Link Up after the next start runs start_protocols again.
    supervisor_.handle_event(supervisor_ctx_, nanoavb::supervisor_sm::Def::Event::LinkDown, now);
}

void AvbEntityHost::release_net_handlers()
{
    // The senders first: they reach into the net handlers, and a Leave or
    // re-declaration falling due after this has nowhere stale to go. The
    // next start_control_plane() installs the new ones.
    components_.msrp_handler.drop_sender();
    components_.mvrp_handler.drop_sender();
    net_handlers_->close_local_port();
    detach_ptp4l();
    net_handlers_.reset();
    if (mirror_ != nullptr) {
        mirror_->mirror().set_on_update({});
        mirror_ = nullptr;
    }
}

//
// The grandmaster ptp4l follows
//

void AvbEntityHost::follow_ptp4l_grandmaster(ptpclient::PtpManagementConfig config)
{
    ptp4l_config_ = std::move(config);
}

void AvbEntityHost::attach_ptp4l(net::MessageReactor& reactor)
{
    if (!ptp4l_config_.has_value() || ptp4l_port_ != nullptr) {
        return;
    }
    auto port =
        Ptp4lGrandmasterPort::create(*ptp4l_config_, [this](int64_t const now_ns, ptpclient::PtpManagementState const& state) {
            on_ptp4l_state(now_ns, state);
        });
    if (!port) {
        ctl_log().warning("ptp4l: no management client (errno {}): the grandmaster comes from the Announces", port.error().value());
        return;
    }
    net_handlers_->gptp_handler().use_followed_grandmaster();
    ptp4l_port_ = port->get();
    reactor.add(std::move(*port));
}

void AvbEntityHost::detach_ptp4l() noexcept
{
    if (ptp4l_port_ != nullptr) {
        ptp4l_port_->detach();
        ptp4l_port_ = nullptr;
    }
    ptp4l_status_ = ptpclient::PtpManagementStatus::unreachable;
    ptp4l_error_ = {};
}

void AvbEntityHost::on_ptp4l_state(int64_t const now_ns, ptpclient::PtpManagementState const& state)
{
    // Logged on a change of status or error: a socket ptp4l refuses (EACCES off root) is unreachable from the start.
    if (state.status != ptp4l_status_ || state.error != ptp4l_error_) {
        ptp4l_status_ = state.status;
        ptp4l_error_ = state.error;
        ctl_log().status(
            "ptp4l: status {} grandmaster {:016x} (errno {})",
            static_cast<uint8_t>(state.status),
            state.grandmaster.has_value() ? state.grandmaster->to_uint64() : uint64_t{0},
            state.error.value());
    }
    if (net_handlers_ != nullptr) {
        net_handlers_->gptp_handler().follow_grandmaster(now_ns, followed_grandmaster(state, ptp4l_config_->domain));
    }
}

//
// Live gPTP state: AVB_INTERFACE and GET_AVB_INFO
//

void AvbEntityHost::wire_avb_info()
{
    components_.aem_handler.set_get_avb_info([this](uint16_t const index, nanoavb::AvbInfo& out) -> bool {
        // Index 0 is this host's NIC; any further AVB_INTERFACE the model
        // authors is answered with the same state (one port, one clock).
        if (index != 0) {
            auto const* storage = descriptor_storage();
            if (storage == nullptr || !storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_AVB_INTERFACE, index)) {
                return false;
            }
        }
        out = avb_info(index);
        return true;
    });
    components_.aem_handler.set_get_as_path(
        [this](uint16_t const index, nanoavb::AsPath& path) -> bool { return as_path(index, path); });
}

auto AvbEntityHost::as_path(uint16_t const index, nanoavb::AsPath& path) const -> bool
{
    // Every AVB_INTERFACE is this host's one NIC, as for GET_AVB_INFO.
    auto const* storage = descriptor_storage();
    if (index != 0 && (storage == nullptr || !storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_AVB_INTERFACE, index))) {
        return false;
    }
    path = net_handlers_ != nullptr ? compose_as_path(net_handlers_->gptp_handler().path_trace(), interface_clock_identity(index))
                                    : nanoavb::AsPath{};
    return true;
}

auto AvbEntityHost::interface_clock_identity(uint16_t const index) const -> std::optional<ieee::Eui64>
{
    nanoavb::DescriptorId const id{
        .ref = {.configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_AVB_INTERFACE, .descriptor_index = index}};
    atdecc::aem::DescriptorAvbInterface desc{};
    if (handler_ == nullptr || !handler_->on_get_avb_interface(id, desc) || desc.clock_identity == ieee::Eui64{}) {
        return std::nullopt;
    }
    return desc.clock_identity;
}

auto compose_as_path(nanoavb::AsPath const& path_trace, std::optional<ieee::Eui64> const& own_clock_identity) -> nanoavb::AsPath
{
    nanoavb::AsPath path = path_trace;
    if (!path.empty() && own_clock_identity.has_value() && path.back() != *own_clock_identity &&
        path.size() < nanoavb::AsPath::capacity()) {
        path.push_back(*own_clock_identity);
    }
    return path;
}

void AvbEntityHost::notify_as_path_changed()
{
    (void)components_.aem_handler.notify_as_path_changed(0);
}

void AvbEntityHost::refresh_avb_info()
{
    if (mirror_config_.has_value()) {
        return;
    }
    auto const info = avb_info(0);
    bool const changed = avb_info_changed(last_avb_info_, info) ||
        components_.adp_advertiser.adpdu().gptp_grandmaster_id != tsn::ClockIdentity{info.gptp_grandmaster_id};
    last_avb_info_ = info;
    if (changed) {
        report_grandmaster(info.gptp_grandmaster_id);  // ADP names the grandmaster GET_AVB_INFO does
    }
}

void AvbEntityHost::mirror_avb_info_from(
    ieee::Eui64 const target_entity_id, ieee::Eui64 const controller_entity_id, int64_t const poll_interval_ns)
{
    AvbInfoMirror::Config cfg{};
    cfg.target_entity_id = target_entity_id;
    cfg.controller_entity_id = controller_entity_id;
    cfg.poll_interval_ns = poll_interval_ns;
    mirror_config_ = cfg;
    if (reactor_ != nullptr && mirror_ == nullptr) {
        attach_mirror(*reactor_);
    }
}

auto AvbEntityHost::mirror_target() const noexcept -> std::optional<ieee::Eui64>
{
    if (!mirror_config_.has_value()) {
        return std::nullopt;
    }
    return mirror_config_->target_entity_id;
}

void AvbEntityHost::attach_mirror(net::MessageReactor& reactor)
{  // NOLINT(statusbar-block-statements) the mirror's wiring; pre-dates the gate
    if (!mirror_config_.has_value() || mirror_ != nullptr) {
        return;
    }
    auto const& cfg = *mirror_config_;
    auto port = std::make_unique<AvbInfoMirrorPort>(interface_name_, cfg);
    if (!port->valid()) {
        ctl_log().warning("avb info mirror: cannot open the ATDECC socket");
        return;
    }
    port->mirror().set_on_update(
        [this](uint16_t const index, atdecc::aem::DescriptorAvbInterface const* desc, nanoavb::AvbInfo const* info) {
            on_mirror_update(index, desc, info);
        });
    mirror_ = port.get();
    reactor.add(std::move(port));
    ctl_log().status("avb info mirror: following entity {:016x}", cfg.target_entity_id.to_uint64());
}

void AvbEntityHost::notify_port_as_capable(std::optional<bool> const as_capable)
{
    port_as_capable_ = as_capable;
    refresh_avb_info();  // a change notifies GET_AVB_INFO's subscribers
}

void AvbEntityHost::set_propagation_delay_ns(uint32_t const ns)
{
    propagation_delay_override_ = true;
    propagation_delay_override_ns_ = ns;
    refresh_avb_info();  // a change notifies GET_AVB_INFO's subscribers
}

void AvbEntityHost::on_mirror_update(
    uint16_t const index, atdecc::aem::DescriptorAvbInterface const* desc, nanoavb::AvbInfo const* info)
{
    auto it = std::find_if(mirrored_.begin(), mirrored_.end(), [index](MirroredInterface const& m) { return m.index == index; });
    if (it == mirrored_.end()) {
        mirrored_.push_back({.index = index});
        it = std::prev(mirrored_.end());
    }
    if (desc != nullptr) {
        it->descriptor = *desc;
        ctl_log().status(
            "avb info mirror: interface {} clock {:016x} priority1={} priority2={} domain={}",
            index,
            desc->clock_identity.to_uint64(),
            static_cast<uint8_t>(desc->priority1),
            static_cast<uint8_t>(desc->priority2),
            static_cast<uint8_t>(desc->domain_number));
        apply_interface_runtime();
    }
    if (info != nullptr) {
        it->info = *info;
        ctl_log().status(
            "avb info mirror: interface {} gm {:016x} domain={} flags={:#04x} propagation_delay={}ns",
            index,
            info->gptp_grandmaster_id.to_uint64(),
            info->gptp_domain_number,
            info->flags,
            info->propagation_delay);
        if (index == 0) {
            if (info->gptp_grandmaster_id.to_uint64() != 0) {
                notify_parent_grandmaster(info->gptp_grandmaster_id);  // the mirrored device's parent data set
            }
            // ADP and the unsolicited GET_AVB_INFO (IEEE 1722.1 7.5.2) carry the mirrored grandmaster.
            report_gptp_info(tsn::ClockIdentity{info->gptp_grandmaster_id}, info->gptp_domain_number);
            return;
        }
        (void)components_.aem_handler.notify_avb_info_changed(index);  // IEEE 1722.1 7.5.2
    }
}

void AvbEntityHost::apply_interface_runtime()
{
    if (handler_ == nullptr) {
        return;
    }
    auto const mac = net::read_interface_mac(interface_name_);
    auto const* storage = descriptor_storage();
    // Every AVB_INTERFACE the model authors is this one NIC. A mirrored
    // device's descriptor supplies the gPTP port fields; otherwise only the
    // NIC identity is known (ptp4l derives its clockIdentity from the MAC the
    // same way, so the fallback agrees with a local gPTP daemon).
    for (uint16_t index = 0;; ++index) {
        if (index > 0 && (storage == nullptr || !storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_AVB_INTERFACE, index))) {
            break;
        }
        auto const rt = interface_runtime(index, mac);
        if (!rt.identity_valid && !rt.gptp_valid) {
            continue;
        }
        if (index == 0) {
            own_clock_identity_ = rt.clock_identity;
        }
        handler_->set_avb_interface_runtime(index, rt);
    }
}

auto AvbEntityHost::interface_runtime(uint16_t const index, std::optional<ieee::Eui48> const& mac) const
    -> nanoavb::AvbInterfaceRuntime
{
    nanoavb::AvbInterfaceRuntime rt{};
    if (mac.has_value()) {
        rt.identity_valid = true;
        rt.mac_address = *mac;
        rt.clock_identity = mac->to_modified_eui64();
        rt.port_number = 1;
    }
    auto const m = std::find_if(mirrored_.begin(), mirrored_.end(), [index](MirroredInterface const& x) {
        return x.index == index && x.descriptor.has_value();
    });
    auto const* const mirrored = m != mirrored_.end() ? &*m : nullptr;
    if (mirrored != nullptr && mirrored->descriptor.has_value()) {  // NOLINT(statusbar-block-statements): field copy
        auto const& d = *mirrored->descriptor;
        rt.identity_valid = true;
        if (!mac.has_value()) {
            rt.mac_address = d.mac_address;
        }
        rt.clock_identity = d.clock_identity;
        rt.port_number = d.port_number.get();
        rt.gptp_valid = true;
        rt.priority1 = static_cast<uint8_t>(d.priority1);
        rt.clock_class = static_cast<uint8_t>(d.clock_class);
        rt.offset_scaled_log_variance = d.offset_scaled_log_variance.get();
        rt.clock_accuracy = static_cast<uint8_t>(d.clock_accuracy);
        rt.priority2 = static_cast<uint8_t>(d.priority2);
        rt.domain_number = static_cast<uint8_t>(d.domain_number);
        rt.log_sync_interval = static_cast<int8_t>(static_cast<uint8_t>(d.log_sync_interval));
        rt.log_announce_interval = static_cast<int8_t>(static_cast<uint8_t>(d.log_announce_interval));
        rt.log_pdelay_interval = static_cast<int8_t>(static_cast<uint8_t>(d.log_pdelay_interval));
    }
    return rt;
}

auto AvbEntityHost::avb_info(uint16_t const index) const -> nanoavb::AvbInfo
{
    // A mirrored device's answer is reported as-is: it IS the state.
    auto const m = std::find_if(
        mirrored_.begin(), mirrored_.end(), [index](MirroredInterface const& x) { return x.index == index && x.info.has_value(); });
    auto const* const mirrored = m != mirrored_.end() ? &*m : nullptr;
    if (mirrored != nullptr && mirrored->info.has_value()) {
        return *mirrored->info;
    }
    return own_avb_info();
}

auto AvbEntityHost::own_avb_info() const -> nanoavb::AvbInfo
{
    nanoavb::AvbInfo info{};
    info.flags = own_avb_flags();
    add_srp_mapping(info);
    add_gptp_state(info);
    return info;
}

auto AvbEntityHost::own_avb_flags() const -> uint8_t
{
    namespace flags = atdecc::aem::avb_info_flags;
    uint8_t value = flags::GPTP_ENABLED | flags::AVTP_DOWN_VALID;
    if (!supervisor_ctx_.link_up) {
        value |= flags::AVTP_DOWN;
    }
    return value;
}

void AvbEntityHost::add_srp_mapping(nanoavb::AvbInfo& info) const
{
    using namespace atdecc::aem::avb_info_flags;
    if (net_handlers_ == nullptr || !net_handlers_->msrp_handler().valid()) {
        return;
    }
    info.flags |= SRP_ENABLED;
    // One mapping per declared SR class, its traffic_class the MSRP
    // SRclassID itself (6 = class A, 5 = class B): see AvbInfoMsrpMapping.
    auto const& domain = components_.msrp_handler.domain();
    info.msrp_mappings.push_back(
        {.traffic_class = domain.sr_class_id, .priority = domain.sr_class_priority, .vlan_id = domain.sr_class_vid});
}

void AvbEntityHost::add_gptp_state(nanoavb::AvbInfo& info) const
{
    using namespace atdecc::aem::avb_info_flags;
    info.gptp_grandmaster_id = reported_grandmaster();
    if (net_handlers_ != nullptr) {
        if (auto const* last = net_handlers_->gptp_handler().last_announce()) {
            info.gptp_domain_number = last->header.domain_number.get();
        }
    }
    // No asCapable on a link that is down (IEEE 802.1AS-2020 Clause 10.2.5.1).
    if (supervisor_ctx_.link_up && port_as_capable_.value_or(gptp_ctx_.as_capable || gptp_ctx_.time_locked)) {
        info.flags |= AS_CAPABLE;
    }
    if (propagation_delay_override_) {
        info.propagation_delay = propagation_delay_override_ns_;
    }
}

//
// Event handlers (drive the SM stack)
//

void AvbEntityHost::on_link_up(TimePoint const time)
{
    if (!supervisor_ctx_.link_up) {
        ++link_up_count_;
        (void)components_.aem_handler.notify_counters_changed(atdecc::aem::DESCRIPTOR_AVB_INTERFACE, 0);
    }
    supervisor_ctx_.link_up = true;
    supervisor_.handle_event(supervisor_ctx_, nanoavb::supervisor_sm::Def::Event::LinkUp, time);
    refresh_avb_info();
}

void AvbEntityHost::on_link_down(TimePoint const time)
{
    if (supervisor_ctx_.link_up) {
        ++link_down_count_;
        (void)components_.aem_handler.notify_counters_changed(atdecc::aem::DESCRIPTOR_AVB_INTERFACE, 0);
    }
    supervisor_ctx_.link_up = false;
    adp_owed_ = false;  // the next Link Up asks again
    supervisor_.handle_event(supervisor_ctx_, nanoavb::supervisor_sm::Def::Event::LinkDown, time);
    refresh_avb_info();
}

void AvbEntityHost::restart_srp(TimePoint const time)
{
    // A Link Up after a Link Down: what the bridge declared before is gone with the link, and it
    // has forgotten ours. Without this the listener kept its old Talker registration and declared
    // nothing new, and the reservation came back only after the bridge's next LeaveAll and our
    // LeaveTime, up to 40 s for a 3 s link drop (IEEE 802.1Q 10.3, 10.7.5.2, 10.7.5.3).
    components_.msrp_handler.restart_port(time);
    components_.mvrp_handler.restart_port(time);
    // Milan v1.3 4.2.7.2.1: after a Link Up the Class A Domain is the
    // configured one again and is declared at once; "Transmission of MSRP
    // Domain Messages shall not be dependent on the state of gPTP on the
    // port". An adoption follows from what the wire then says.
    (void)components_.msrp_handler.return_to_configured_domain(time);
    (void)components_.msrp_handler.declare_domain(time);
}

void AvbEntityHost::release_adp(TimePoint const time)
{
    if (!adp_owed_) {
        return;
    }
    adp_owed_ = false;
    components_.adp_advertiser.hold(false, time);  // owed since the Link Up: at once if its TMR_DELAY has ended
}

void AvbEntityHost::leave_adp(TimePoint const time)
{
    // A link that went down pauses ADP and keeps available_index (Milan v1.3
    // 5.6.3.5.6, 5.6.3.5.10; IEEE 1722.1-2021 6.2.2.15). Down with the link
    // up (the gPTP lock timeout) is a stop: ENTITY_DEPARTING, index from zero.
    if (!supervisor_ctx_.link_up) {
        components_.adp_advertiser.link_down(time);
        return;
    }
    (void)components_.adp_advertiser.stop(time);
}

void AvbEntityHost::stop_engines(TimePoint const time)
{
    talker_engine_.handle_event(talker_engine_ctx_, nanoavb::talker_engine_sm::Def::Event::Fatal, time);
    listener_engine_.handle_event(listener_engine_ctx_, nanoavb::listener_engine_sm::Def::Event::GateStop, time);
    talker_engine_ctx_.send_allowed = false;
    listener_engine_ctx_.play_allowed = false;
}

void AvbEntityHost::reset_protocols()
{
    gptp_.reset();
    mvrp_.reset();
    msrp_talker_.reset();
    msrp_listener_.reset();
}

void AvbEntityHost::start_adp(TimePoint const time)
{
    if (auto const result = components_.adp_advertiser.start(time); !result) {
        ctl_log().error("ADP start failed: errno {}", result.error().value());
    }
}

void AvbEntityHost::on_gptp_announce(TimePoint const time, bool const has_grandmaster)
{
    if (has_grandmaster && !gptp_ctx_.time_locked) {
        gptp_.handle_event(gptp_ctx_, nanoavb::gptp_sm::Def::Event::LockedStable, time);
    }
}

void AvbEntityHost::notify_grandmaster_changed(gptp::ClockIdentity const& grandmaster)
{
    announced_grandmaster_ = grandmaster.to_eui64();
    if (!grandmaster_from_parent_) {
        own_grandmaster_ = false;
        notify_grandmaster_in_force(grandmaster.to_eui64());
    }
    refresh_avb_info();
}

void AvbEntityHost::notify_grandmaster_lost()
{
    // Nothing announced: a grandmaster-capable entity is grandmaster itself (Milan v1.3 Section 4.2.6.2.1).
    announced_grandmaster_.reset();
    if (!grandmaster_from_parent_ && grandmaster_capable()) {
        own_grandmaster_ = true;
        notify_grandmaster_in_force(own_clock());
    }
    refresh_avb_info();
}

void AvbEntityHost::use_parent_grandmaster()
{
    if (!std::exchange(grandmaster_from_parent_, true)) {
        grandmaster_in_force_.reset();
        own_grandmaster_ = false;
        refresh_avb_info();
        notify_grandmaster_transition(GrandmasterTransition::lost);  // uncertain until the stack names one
    }
}

void AvbEntityHost::notify_parent_grandmaster(ieee::Eui64 const& grandmaster)
{
    follow_parent_grandmaster(grandmaster, false);
}

void AvbEntityHost::notify_own_grandmaster(ieee::Eui64 const& grandmaster)
{
    follow_parent_grandmaster(grandmaster, true);
}

void AvbEntityHost::follow_parent_grandmaster(ieee::Eui64 const& grandmaster, bool const own)
{
    auto const transition = parent_transition(grandmaster, own);
    record_parent_report(false, own);
    notify_grandmaster_in_force(grandmaster);
    refresh_avb_info();
    notify_grandmaster_transition(transition);
}

void AvbEntityHost::notify_parent_grandmaster_loss()
{
    record_parent_report(true, false);  // the one in force stays, for GPTP_GM_CHANGED's next comparison
    refresh_avb_info();
    notify_grandmaster_transition(GrandmasterTransition::lost);  // uncertain until one is named
}

void AvbEntityHost::record_parent_report(bool const names_none, bool const own) noexcept
{
    grandmaster_from_parent_ = true;
    parent_names_none_ = names_none;
    own_grandmaster_ = own;
}

auto AvbEntityHost::parent_transition(ieee::Eui64 const& grandmaster, bool const own) const -> GrandmasterTransition
{
    bool const same = grandmaster_from_parent_ && !parent_names_none_ && own == own_grandmaster_ &&
        grandmaster_in_force_.has_value() && grandmaster == *grandmaster_in_force_;
    if (same) {
        return GrandmasterTransition::unchanged;
    }
    return own ? GrandmasterTransition::own : GrandmasterTransition::changed;
}

void AvbEntityHost::notify_grandmaster_transition(GrandmasterTransition const transition)
{
    if (on_grandmaster_transition_) {
        on_grandmaster_transition_(transition);
    }
}

void AvbEntityHost::notify_grandmaster_in_force(ieee::Eui64 const& grandmaster)
{
    bool const changed = grandmaster_in_force_.has_value() && grandmaster != *grandmaster_in_force_;
    grandmaster_in_force_ = grandmaster;
    if (!changed) {
        return;
    }
    ++gm_changed_count_;
    (void)components_.aem_handler.notify_counters_changed(atdecc::aem::DESCRIPTOR_AVB_INTERFACE, 0);
}

auto AvbEntityHost::reported_grandmaster() const -> ieee::Eui64
{
    if (grandmaster_from_parent_) {
        return parent_names_none_ ? ieee::Eui64{} : grandmaster_in_force_.value_or(ieee::Eui64{});
    }
    if (announced_grandmaster_.has_value()) {
        return *announced_grandmaster_;
    }
    if (net_handlers_ != nullptr && net_handlers_->gptp_handler().has_grandmaster()) {
        return net_handlers_->gptp_handler().grandmaster_identity().to_eui64();
    }
    bool const own = supervisor_ctx_.link_up && grandmaster_capable();  // Milan v1.3 Section 4.2.6.2.1
    return own ? own_clock() : ieee::Eui64{};
}

auto AvbEntityHost::own_clock() const -> ieee::Eui64
{
    atdecc::aem::DescriptorAvbInterface desc{};
    if (own_clock_identity_.has_value() || !interface_zero(desc)) {
        return own_clock_identity_.value_or(ieee::Eui64{});
    }
    return desc.clock_identity;
}

auto AvbEntityHost::interface_zero(atdecc::aem::DescriptorAvbInterface& desc) const -> bool
{
    nanoavb::DescriptorId const id{
        .ref = {.configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_AVB_INTERFACE, .descriptor_index = 0}};
    return handler_ != nullptr && handler_->on_get_avb_interface(id, desc);
}

void AvbEntityHost::report_grandmaster(ieee::Eui64 const& grandmaster)
{
    auto const* const announce =
        net_handlers_ != nullptr && !grandmaster_from_parent_ ? net_handlers_->gptp_handler().last_announce() : nullptr;
    uint8_t const domain =
        announce != nullptr ? announce->header.domain_number.get() : components_.adp_advertiser.adpdu().gptp_domain_number.get();
    report_gptp_info(tsn::ClockIdentity{grandmaster}, domain);
}

void AvbEntityHost::report_gptp_info(tsn::ClockIdentity const& grandmaster, uint8_t const domain)
{
    // ADP changes only with the grandmaster or the domain: another ENTITY_AVAILABLE restarts TMR_DELAY.
    auto const& adpdu = components_.adp_advertiser.adpdu();
    if (adpdu.gptp_grandmaster_id == grandmaster && adpdu.gptp_domain_number.get() == domain) {
        (void)components_.aem_handler.notify_avb_info_changed(0);
        return;
    }
    nanoavb::report_grandmaster(components_, grandmaster, domain, sm::Clock::now());
}

auto AvbEntityHost::grandmaster_capable() const -> bool
{
    atdecc::aem::DescriptorAvbInterface desc{};
    return interface_zero(desc) && static_cast<uint8_t>(desc.priority1) != 255;
}

void AvbEntityHost::notify_media_clock_locked(bool const locked)
{
    if (!clock_domain_locks_[0].entity_driven) {
        count_clock_domain_lock(0, locked);
    }
    refresh_avb_info();  // asCapable follows the gPTP lock
}

void AvbEntityHost::count_clock_domain_lock(uint16_t const index, bool const locked)
{
    auto& domain = clock_domain_locks_[index];
    if (locked == domain.locked) {
        return;
    }
    domain.locked = locked;
    ++(locked ? domain.locked_count : domain.unlocked_count);
    (void)components_.aem_handler.notify_counters_changed(atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, index);
}

auto AvbEntityHost::has_clock_domain(uint16_t const index) const noexcept -> bool
{
    auto const* store = descriptor_storage();
    bool const exists =
        store != nullptr ? store->get_descriptor(0, atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, index).has_value() : index == 0;
    return exists && index < MAX_CLOCK_DOMAINS;
}

auto AvbEntityHost::notify_clock_domain_locked(uint16_t const index, bool const locked) -> bool
{
    if (!has_clock_domain(index)) {
        return false;
    }
    clock_domain_locks_[index].entity_driven = true;
    count_clock_domain_lock(index, locked);
    return true;
}

auto AvbEntityHost::release_clock_domain_lock(uint16_t const index) -> bool
{
    if (!has_clock_domain(index)) {
        return false;
    }
    if (clock_domain_locks_[index].entity_driven) {
        hand_back_clock_domain(index);
    }
    return true;
}

void AvbEntityHost::hand_back_clock_domain(uint16_t const index)
{
    auto& domain = clock_domain_locks_[index];
    if (index == 0) {
        domain.entity_driven = false;
        count_clock_domain_lock(0, gptp_locked());
        return;
    }
    bool const was_locked = domain.locked;
    count_clock_domain_lock(index, false);  // a released domain is unlocked: its next lock counts
    domain.entity_driven = false;
    if (!was_locked) {
        (void)components_.aem_handler.notify_counters_changed(atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, index);
    }
}

auto AvbEntityHost::fill_counters(
    uint16_t const descriptor_type, uint16_t const descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& counters) const
    -> bool
{
    using namespace atdecc::aem;
    // On the legacy (parsed-model) path there is no blob to check against:
    // the one ENTITY, AVB_INTERFACE and CLOCK_DOMAIN every model has.
    auto const exists = [this, descriptor_type, descriptor_index] {
        auto const* store = descriptor_storage();
        return store != nullptr ? store->get_descriptor(0, descriptor_type, descriptor_index).has_value() : descriptor_index == 0;
    };
    // Bit value (1 << i) flags counters[i] (bit 31 - i in IEEE 1722.1's numbering).
    switch (descriptor_type) {
        case DESCRIPTOR_ENTITY:
            return descriptor_index == 0;  // only ENTITY_SPECIFIC_1..8 are defined: none valid
        case DESCRIPTOR_AVB_INTERFACE:
            if (!exists()) {
                return false;
            }
            if (descriptor_index != 0) {
                return true;  // the host accounts for interface 0, the one it runs on
            }
            valid |= 0x00000001U | 0x00000002U | 0x00000020U;  // LINK_UP, LINK_DOWN, GPTP_GM_CHANGED
            counters[0] = link_up_count_;
            counters[1] = link_down_count_;
            counters[5] = gm_changed_count_;
            return true;
        case DESCRIPTOR_CLOCK_DOMAIN:
            if (!exists()) {
                return false;
            }
            if (descriptor_index >= MAX_CLOCK_DOMAINS ||
                (descriptor_index != 0 && !clock_domain_locks_[descriptor_index].entity_driven)) {
                return true;  // domain 0 follows gPTP; another is accounted for once the entity drives it
            }
            valid |= 0x00000001U | 0x00000002U;  // LOCKED, UNLOCKED
            counters[0] = clock_domain_locks_[descriptor_index].locked_count;
            counters[1] = clock_domain_locks_[descriptor_index].unlocked_count;
            return true;
        default:
            return false;
    }
}

void AvbEntityHost::on_timeout(TimePoint const time)
{
    using nanoavb::supervisor_sm::Def;
    if (supervisor_.current_state() == Def::State::Init) {
        supervisor_.handle_event(supervisor_ctx_, Def::Event::Timeout, time);
    }
}

//
// State queries
//

auto AvbEntityHost::is_ready() const noexcept -> bool
{
    return supervisor_.current_state() == nanoavb::supervisor_sm::Def::State::Ready;
}

auto AvbEntityHost::state_string() const -> std::string_view
{
    using nanoavb::supervisor_sm::Def;
    switch (supervisor_.current_state()) {
        case Def::State::Start:
            return "Start";
        case Def::State::Down:
            return "Down";
        case Def::State::Init:
            return "Init";
        case Def::State::Ready:
            return "Ready";
        case Def::State::Degraded:
            return "Degraded";
        default:
            return "Unknown";
    }
}

//
// Generic SM-callback wiring (no stream specifics)
//

void AvbEntityHost::wire_callbacks()
{
    wire_supervisor_callbacks();
    wire_gptp_callbacks();
    wire_mvrp_callbacks();
    wire_srp_callbacks();
    wire_engine_callbacks();
}

void AvbEntityHost::wire_supervisor_callbacks()
{
    supervisor_ctx_.callbacks.init_iface = [this](auto& /*ctx*/, TimePoint /*time*/) -> void {
        gptp_.reset();
        mvrp_.reset();
    };

    supervisor_ctx_.callbacks.start_protocols = [this](auto& /*ctx*/, TimePoint time) -> void {
        gptp_.handle_event(gptp_ctx_, nanoavb::gptp_sm::Def::Event::AsCapableUp, time);
        restart_srp(time);
        // Under the hold ADP starts too, its TMR_DELAY drawn now (Milan v1.3 5.6.3.5.2, 5.6.3.5.3) and running while the
        // talker addresses are acquired; release_adp() lets the ENTITY_AVAILABLE go once they are defended.
        adp_owed_ = adp_held_;
        components_.adp_advertiser.hold(adp_held_, time);
        start_adp(time);
    };

    supervisor_ctx_.callbacks.enter_ready = [this](auto& /*ctx*/, TimePoint time) -> void {
        mvrp_.handle_event(mvrp_ctx_, nanoavb::mvrp_sm::Def::Event::Acquire, time);
        msrp_talker_.handle_event(msrp_talker_ctx_, nanoavb::msrp_talker_sm::Def::Event::StartAdvertise, time);
        talker_engine_ctx_.send_allowed = true;
        listener_engine_ctx_.play_allowed = true;
    };

    supervisor_ctx_.callbacks.degrade_stop_streams = [this](auto& /*ctx*/, TimePoint time) -> void {
        close_stream_gates(time, nanoavb::talker_engine_sm::Def::Event::GateStop);
        msrp_talker_.handle_event(msrp_talker_ctx_, nanoavb::msrp_talker_sm::Def::Event::StopAdvertise, time);
        reset_srp();
    };

    supervisor_ctx_.callbacks.stop_all = [this](auto& /*ctx*/, TimePoint time) -> void {
        leave_adp(time);
        stop_engines(time);
        reset_protocols();
    };

    supervisor_ctx_.callbacks.timeout_gptp = [log = ctl_log()](auto& /*ctx*/, TimePoint /*time*/) mutable -> void {
        log.warning("supervisor: gPTP lock timeout");
    };
}

void AvbEntityHost::close_stream_gates(TimePoint const time, nanoavb::talker_engine_sm::Def::Event const talker_event)
{
    talker_engine_.handle_event(talker_engine_ctx_, talker_event, time);
    listener_engine_.handle_event(listener_engine_ctx_, nanoavb::listener_engine_sm::Def::Event::GateStop, time);
    talker_engine_ctx_.send_allowed = false;
    listener_engine_ctx_.play_allowed = false;
}

void AvbEntityHost::reset_srp()
{
    mvrp_.reset();
    msrp_talker_.reset();
    msrp_listener_.reset();
}

void AvbEntityHost::wire_gptp_callbacks()
{
    gptp_ctx_.callbacks.init = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    gptp_ctx_.callbacks.start_servo = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    gptp_ctx_.callbacks.report_locked = [this](auto& /*ctx*/, TimePoint time) -> void {
        notify_media_clock_locked(true);
        supervisor_.handle_event(supervisor_ctx_, nanoavb::supervisor_sm::Def::Event::GptpLocked, time);
    };
    gptp_ctx_.callbacks.report_unlocked = [this](auto& /*ctx*/, TimePoint time) -> void {
        notify_media_clock_locked(false);
        supervisor_.handle_event(supervisor_ctx_, nanoavb::supervisor_sm::Def::Event::GptpLost, time);
    };
}

void AvbEntityHost::wire_mvrp_callbacks()
{
    mvrp_ctx_.callbacks.init = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    mvrp_ctx_.callbacks.send_join = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    mvrp_ctx_.callbacks.mark_joined = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    mvrp_ctx_.callbacks.mark_error = [log = ctl_log()](auto& /*ctx*/, TimePoint /*time*/) mutable -> void {
        log.error("mvrp: VLAN registration failed");
    };
    mvrp_ctx_.callbacks.send_leave = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    mvrp_ctx_.callbacks.mark_left = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    mvrp_ctx_.callbacks.reset = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
}

void AvbEntityHost::wire_srp_callbacks()
{  // NOLINT(statusbar-block-statements) the SRP callback wiring, one install per hook; pre-dates the gate
    msrp_talker_ctx_.callbacks.init = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    msrp_talker_ctx_.callbacks.msrp_talker_advertise = [this](auto& /*ctx*/, TimePoint time) -> void {
        // Declare our SR class domain(s) before advertising streams so the bridge
        // includes this port in the SRP domain; otherwise inbound Talker Advertise
        // declarations are converted to Talker Failed (failure_code 8). This is
        // generic; the per-stream reservations are the entity's job (the hook).
        (void)components_.msrp_handler.declare_domain(time);
        if (advertise_streams_) {
            advertise_streams_(time);
        }
    };
    msrp_talker_ctx_.callbacks.mark_ready = [this](auto& /*ctx*/, TimePoint time) -> void {
        if (supervisor_.current_state() == nanoavb::supervisor_sm::Def::State::Ready) {
            talker_engine_.handle_event(talker_engine_ctx_, nanoavb::talker_engine_sm::Def::Event::AudioReady, time);
        }
    };
    msrp_talker_ctx_.callbacks.mark_failed = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    msrp_talker_ctx_.callbacks.msrp_talker_withdraw = [this](auto& /*ctx*/, TimePoint time) -> void {
        if (withdraw_streams_) {
            withdraw_streams_(time);
        }
    };
    msrp_talker_ctx_.callbacks.mark_idle = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};

    components_.msrp_handler.set_on_talker_listener([this](
                                                        nanoavb::StreamId const& stream_id, bool const ready, TimePoint const now) {
        msrp_talker_.handle_event(
            msrp_talker_ctx_, ready ? nanoavb::msrp_talker_sm::Def::Event::Ready : nanoavb::msrp_talker_sm::Def::Event::Lost, now);

        // Diagnostic: log the EXACT reason behind every gate decision (fires on each
        // listener register/leave for one of our talker streams), so a listener-ready
        // flap is explained -- which of the four conditions (record present,
        // operation==Register, registrar In, Ready substate) is flipping. The
        // enabled() gate skips the permit-debug computation when Debug is off.
        if (ctl_log().enabled(logging::LogLevel::Debug)) {
            auto const dbg = components_.msrp_handler.listener_permit_debug(stream_id);
            ctl_log().debug(
                "srp-gate sid={:016x} permits={} | record={} op={} registrar_in={} substate={}",
                stream_id.to_uint64(),
                dbg.permits,
                dbg.has_record,
                dbg.operation == statusbar::srp::msrp::Operation::Register ? logging::lit("Register") : logging::lit("Declare"),
                dbg.registrar_in,
                logging::static_str(statusbar::srp::msrp::listener_declaration_name(dbg.substate)));
        }

        // The entity's transmit gate tracks readiness (TalkerGate::note_listener_ready).
        if (on_listener_ready_) {
            on_listener_ready_(stream_id, ready, now);
        }
    });

    msrp_listener_ctx_.callbacks.init = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    msrp_listener_ctx_.callbacks.msrp_listener_ready = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    msrp_listener_ctx_.callbacks.mark_ready = [this](auto& /*ctx*/, TimePoint time) -> void {
        if (supervisor_.current_state() == nanoavb::supervisor_sm::Def::State::Ready) {
            listener_engine_.handle_event(listener_engine_ctx_, nanoavb::listener_engine_sm::Def::Event::GateListen, time);
        }
    };
    msrp_listener_ctx_.callbacks.mark_failed = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    msrp_listener_ctx_.callbacks.msrp_listener_leave = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    msrp_listener_ctx_.callbacks.mark_idle = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
}

void AvbEntityHost::wire_engine_callbacks()
{
    talker_engine_ctx_.callbacks.init = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    talker_engine_ctx_.callbacks.start_audio_source = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    talker_engine_ctx_.callbacks.arm_stream = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    talker_engine_ctx_.callbacks.start_tx = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    talker_engine_ctx_.callbacks.stop_tx = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    talker_engine_ctx_.callbacks.mute_tx = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    talker_engine_ctx_.callbacks.unmute_tx = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    talker_engine_ctx_.callbacks.stop_all = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};

    listener_engine_ctx_.callbacks.init = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    listener_engine_ctx_.callbacks.enable_rx_filter = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    listener_engine_ctx_.callbacks.start_sync = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    listener_engine_ctx_.callbacks.start_audio_sink = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    listener_engine_ctx_.callbacks.stop_all = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    listener_engine_ctx_.callbacks.resync = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    listener_engine_ctx_.callbacks.mute_out = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    listener_engine_ctx_.callbacks.unmute_out = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
}

void AvbEntityHost::enable_listener_binding_persistence(std::string path)
{
    listener_bindings_path_ = std::move(path);
    if (components_.acmp_is_milan()) {
        enable_milan_binding_persistence();
        return;
    }
    if (!listener_bindings_path_.empty()) {
        enable_fast_connect_persistence();
    }
}

void AvbEntityHost::enable_fast_connect_persistence()
{
    auto& listener = components_.acmp_listener;

    // Reload yesterday's bindings as fast-connect goals: the listener's
    // reactor tick re-connects each remembered talker until it answers,
    // healing the half-open state an entity or talker restart leaves.
    if (auto loaded = load_listener_bindings(listener_bindings_path_)) {
        for (auto const& binding : *loaded) {
            // The file is the entity ID's, and every kind of node on one
            // interface has the same entity ID: a binding for a stream
            // input this model lacks is left out, as the Milan listener
            // leaves out one for a sink it does not have.
            if (binding.listener_unique_id >= listener.max_streams()) {
                continue;
            }
            listener.set_fast_connect_goal(binding.listener_unique_id, binding.talker_entity_id, binding.talker_unique_id);
        }
        if (auto const armed = listener.fast_connect_goals().size(); armed != 0) {
            ctl_log().status("acmp: {} persisted listener binding(s) loaded; fast-connect armed", armed);
        }
    } else {
        ctl_log().status("acmp: listener bindings file unreadable; starting with no fast-connect goals");
    }

    // Sticky from here on: every successful connect is remembered, every
    // goal change (connect, retarget, controller DISCONNECT) mirrors to disk.
    listener.enable_sticky_bindings();
    listener.set_on_goals_changed([this]() {
        auto const goals = components_.acmp_listener.fast_connect_goals();
        if (auto const st = save_listener_bindings(listener_bindings_path_, goals); !st) {
            ctl_log().status("acmp: could not persist {} listener binding(s)", goals.size());
        }
    });
}

void AvbEntityHost::enable_milan_binding_persistence()
{
    components_.milan_acmp_listener->set_on_bindings_changed([this]() { milan_bindings_changed(); });
    if (listener_bindings_path_.empty()) {
        // Milan v1.3 5.3.8.3 wants the binding parameters in non-volatile
        // memory: listener.bindings, or the entity's state directory. With
        // neither they last as long as the process.
        ctl_log().status("acmp: no listener.bindings file and no state directory; Milan bindings are kept until the process ends");
        return;
    }
    load_milan_bindings();
}

void AvbEntityHost::milan_bindings_changed()
{
    if (!listener_bindings_path_.empty()) {
        save_milan_bindings();
    }
    if (on_milan_bindings_changed_) {
        on_milan_bindings_changed_();
    }
}

void AvbEntityHost::load_milan_bindings()
{
    auto const loaded = load_saved_listener_bindings(listener_bindings_path_);
    if (!loaded.has_value()) {
        ctl_log().status("acmp: listener bindings file unreadable; starting with every stream input unbound");
        return;
    }
    // 5.5.3.6.2: each sink with a saved binding waits for its talker's ADP.
    // Startup has no event of its own to time anything by: nothing is sent
    // and no timer runs until that ADP arrives.
    for (auto const& binding : *loaded) {
        (void)components_.milan_acmp_listener->restore_binding(binding, TimePoint{});
    }
    if (!loaded->empty()) {
        ctl_log().status("acmp: {} persisted Milan binding(s) loaded; waiting for their talkers", loaded->size());
    }
}

void AvbEntityHost::save_milan_bindings()
{
    auto const bindings = components_.milan_acmp_listener->bindings();
    if (auto const st = save_milan_listener_bindings(listener_bindings_path_, {bindings.data(), bindings.size()}); !st) {
        ctl_log().status("acmp: could not persist {} Milan binding(s)", bindings.size());
    }
}

}  // namespace statusbar::avb_entity
