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

/// The identity of a NIC whose MAC is @p mac (ptp4l derives its clockIdentity
/// from the MAC the same way); nothing known without one.
auto nic_runtime(std::optional<ieee::Eui48> const& mac) -> nanoavb::AvbInterfaceRuntime
{
    nanoavb::AvbInterfaceRuntime rt{};
    if (mac.has_value()) {
        rt.identity_valid = true;
        rt.mac_address = *mac;
        rt.clock_identity = mac->to_modified_eui64();
        rt.port_number = 1;
    }
    return rt;
}

/// @p rt's gPTP group from a PTP Instance's @p params in @p domain (IEEE 1722.1-2021 Clause 7.2.8).
void set_gptp_params(nanoavb::AvbInterfaceRuntime& rt, nanoavb::PtpInstanceParams const& params, uint8_t const domain) noexcept
{  // NOLINT(statusbar-block-statements) one descriptor field per statement
    rt.gptp_valid = true;
    rt.priority1 = params.priority1;
    rt.clock_class = params.clock_class;
    rt.offset_scaled_log_variance = params.offset_scaled_log_variance;
    rt.clock_accuracy = params.clock_accuracy;
    rt.priority2 = params.priority2;
    rt.domain_number = domain;
    rt.log_sync_interval = params.log_sync_interval;
    rt.log_announce_interval = params.log_announce_interval;
    rt.log_pdelay_interval = params.log_pdelay_interval;
}

/// The Class A priority and VID of @p info (its traffic class the SRclassID); zeros when it has none.
auto class_a_mapping(nanoavb::AvbInfo const& info) -> std::pair<uint8_t, uint16_t>
{
    auto const* const m =
        std::ranges::find_if(info.msrp_mappings, [](auto const& x) { return x.traffic_class == srp::msrp::SR_CLASS_A; });
    return m != info.msrp_mappings.end() ? std::pair{m->priority, m->vlan_id} : std::pair<uint8_t, uint16_t>{};
}

/// Whether GET_AVB_INFO's answer moved from @p before to @p now in a field it is notified for; the propagation
/// delay once it became known or unknown or moved LINK_DELAY_NOTIFY_NS (link_change_is_notified).
auto avb_info_changed(NotifiedAvbInfo const& before_notified, NotifiedAvbInfo const& now_notified) -> bool
{
    using atdecc::aem::avb_info_flags::AS_CAPABLE;
    auto const& before = before_notified.info;
    auto const& now = now_notified.info;
    bool const delay_moved = link_change_is_notified(
        Ptp4lLink{.propagation_delay_ns = before_notified.propagation_delay_ns},
        Ptp4lLink{.propagation_delay_ns = now_notified.propagation_delay_ns});
    return now.gptp_grandmaster_id != before.gptp_grandmaster_id || delay_moved ||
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
    for (size_t i = 0; i < gptp_state_sources_.size(); ++i) {
        detach_gptp_state_source(static_cast<uint16_t>(i));  // the sources outlive the host
    }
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
    run(0).interface_name = std::string{interface_name};
    install_net_handlers(reactor);
    wire_net_handlers(reactor);
    join_reactor(reactor);
    return success();
}

auto AvbEntityHost::add_avb_interface(std::string_view const interface_name) -> StatusValue<uint16_t>
{
    if (running_) {
        return failure(std::make_error_code(std::errc::already_connected));
    }
    auto const index = static_cast<uint16_t>(run_count_);
    if (components_.avb_interface_count() <= index) {
        if (auto const added = components_.add_avb_interface(); !added) {
            return failure(added.error());
        }
    }
    run(index).interface_name = std::string{interface_name};
    ++run_count_;
    return success(index);
}

void AvbEntityHost::install_net_handlers(net::MessageReactor& reactor)
{
    for (uint16_t i = 0; i < run_count_; ++i) {
        auto& r = run(i);
        r.net_handlers = std::make_unique<nanoavb::NanoAvbNetHandlers>(r.interface_name, components_, i);
        configure_net_handlers(i);
        r.net_handlers->add_to_reactor(reactor);
        r.net_handlers->print_warnings(r.interface_name);
        set_net_loggers(i);
    }
}

void AvbEntityHost::configure_net_handlers(uint16_t const i)
{
    auto& handlers = *run(i).net_handlers;
    if (i == 0) {
        handlers.set_local_port_config(local_atdecc_socket_);  // the local controllers are interface 0's
    }
    handlers.set_announce_tap(gptp_state_sources_.at(i) == nullptr);  // a supplied state's interface: no Announces
}

void AvbEntityHost::set_net_loggers(uint16_t const i)
{
    // Reactor-thread logging for the local ATDECC socket, the ATDECC handler's once-per-second
    // status and the MSRP participant's Debug-level MRP diagnostics.
    auto& handlers = *run(i).net_handlers;
    if (auto* local = handlers.local_port(); local != nullptr) {
        local->set_logger(ctl_log());
    }
    handlers.atdecc_handler().set_logger(ctl_log());
    components_.msrp(i).set_logger(ctl_log());
}

void AvbEntityHost::wire_net_handlers(net::MessageReactor& reactor)
{
    for (uint16_t i = 0; i < run_count_; ++i) {
        nanoavb::setup_nanoavb_callbacks(components_, *run(i).net_handlers);
        wire_callbacks(i);
    }
    attach_ptp4l(reactor);
}

void AvbEntityHost::set_announces_own_clock(uint16_t const i)
{
    // The clock the interface reports as its own, the host gPTP instance's; without a model to say, the NIC's
    // MAC as an EUI-64, as linuxptp derives its own (IEEE 802.1AS-2020 Clause 8.5.2.2).
    auto own = interface_clock_identity(i);
    if (auto const mac = net::read_interface_mac(run(i).interface_name); !own.has_value() && mac.has_value()) {
        own = mac->to_modified_eui64();
    }
    if (own.has_value()) {
        run(i).net_handlers->gptp_handler().set_own_clock_identity(gptp::ClockIdentity{*own});
    }
}

void AvbEntityHost::join_reactor(net::MessageReactor& reactor)
{
    running_ = true;
    reactor_ = &reactor;
    // The AVB_INTERFACE descriptor reports the NIC we are actually on from
    // the start; a mirrored device's descriptors refine it as they arrive.
    apply_interface_runtime();
    for (uint16_t i = 0; i < run_count_; ++i) {
        set_announces_own_clock(i);  // after the AVB_INTERFACEs know their clocks
    }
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
    // for the join timer would never go. Then ENTITY_DEPARTING. On each AVB interface,
    // each then Down, whatever the link: the owner's Link Up after the next start runs start_protocols again.
    for (uint16_t i = 0; i < run_count_; ++i) {
        components_.msrp(i).withdraw_all(now);
        components_.mvrp(i).withdraw_all(now);
        components_.adp(i).stop(now);
        run(i).supervisor.handle_event(run(i).supervisor_ctx, nanoavb::supervisor_sm::Def::Event::LinkDown, now);
    }
}

void AvbEntityHost::release_net_handlers()
{
    // The senders first: they reach into the net handlers, and a Leave or
    // re-declaration falling due after this has nowhere stale to go. The
    // next start_control_plane() installs the new ones.
    for (uint16_t i = 0; i < run_count_; ++i) {
        components_.msrp(i).drop_sender();
        components_.mvrp(i).drop_sender();
        run(i).net_handlers->close_local_port();
    }
    detach_ptp4l();
    for (auto& r : runs_) {
        r.net_handlers.reset();
    }
    if (mirror_ != nullptr) {
        mirror_->mirror().set_on_update({});
        mirror_ = nullptr;
    }
}

//
// The grandmaster ptp4l follows
//

void AvbEntityHost::follow_ptp4l_grandmaster(ptpclient::PtpManagementConfig config, uint16_t const avb_interface)
{
    if (avb_interface < ptp4l_.size()) {
        ptp4l_.at(avb_interface).config = std::move(config);
    }
}

void AvbEntityHost::attach_ptp4l(net::MessageReactor& reactor)
{
    for (uint16_t i = 0; i < run_count_; ++i) {
        attach_ptp4l_on(i, reactor);
    }
}

void AvbEntityHost::attach_ptp4l_on(uint16_t const avb_interface, net::MessageReactor& reactor)
{
    if (!wants_ptp4l_port(avb_interface)) {
        return;
    }
    auto port = Ptp4lGrandmasterPort::create(
        *ptp4l_.at(avb_interface).config, [this, avb_interface](int64_t const now_ns, ptpclient::PtpManagementState const& state) {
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
    ptp4l_.at(avb_interface).port = port->get();
    reactor.add(std::move(*port));
}

auto AvbEntityHost::wants_ptp4l_port(uint16_t const avb_interface) const -> bool
{
    auto const& client = ptp4l_.at(avb_interface);
    return client.config.has_value() && client.port == nullptr && run(avb_interface).net_handlers != nullptr;
}

void AvbEntityHost::detach_ptp4l() noexcept
{
    for (auto& client : ptp4l_) {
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
    auto& client = ptp4l_.at(avb_interface);
    if (!client.config.has_value()) {
        return;
    }
    if (state.status != client.status || state.error != client.error) {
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

void AvbEntityHost::follow_instance(uint16_t const avb_interface, std::optional<Ptp4lInstance> const& now)
{
    auto& client = ptp4l_.at(avb_interface);
    if (client.instance == now) {
        return;
    }
    client.instance = now;
    apply_interface_runtime();
}

void AvbEntityHost::follow_link(uint16_t const avb_interface, Ptp4lLink const& now)
{
    // Milan v1.3 Table 5.20: GET_AVB_INFO is sent when the gPTP propagation delay or asCapable changes.
    // What a GET reads is the link as it is; a notification waits for a change worth one.
    ptp4l_.at(avb_interface).link = now;
    refresh_avb_info(avb_interface);
}

auto AvbEntityHost::reported_link(uint16_t const i) const noexcept -> Ptp4lLink
{
    auto link = ptp4l_.at(i).link;
    if (auto const told = propagation_delay_told_ns_.at(i); told.has_value()) {
        link.propagation_delay_ns = told;
    }
    return link;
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
    path = reported_as_path(index);
    return true;
}

auto AvbEntityHost::reported_as_path(uint16_t const index) const -> nanoavb::AsPath
{
    // An interface the control plane runs on answers its own path; one the model has beyond them, interface 0's. A
    // supplied path is complete as given; the Announce tap's trace gets this interface's clock (IEEE 802.1AS-2020 10.3.9.23).
    auto const i = index < run_count_ ? index : uint16_t{0};
    if (auto const* const supplied = gptp_state_sources_.at(i); supplied != nullptr) {
        return supplied->gptp_state().path_trace;
    }
    auto const* const tap = gptp_source(i);
    return tap != nullptr ? compose_as_path(tap->gptp_state().path_trace, interface_clock_identity(index)) : nanoavb::AsPath{};
}

auto AvbEntityHost::gptp_source(uint16_t const i) const -> nanoavb::GptpStateSource const*
{
    if (auto const* const source = gptp_state_sources_.at(i); source != nullptr) {
        return source;
    }
    auto const* const handlers = run(i).net_handlers.get();
    return handlers != nullptr ? &handlers->gptp_handler() : nullptr;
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

void AvbEntityHost::refresh_avb_info(uint16_t const i)
{
    if (mirror_config_.has_value()) {
        return;
    }
    // The delay's baseline holds known and unknown apart: a measured 0 ns is a known delay.
    NotifiedAvbInfo const now{.info = avb_info(i), .propagation_delay_ns = reported_link(i).propagation_delay_ns};
    if (avb_info_owed(i, now)) {
        notified_avb_info_.at(i) = now;
        send_avb_info(i, now.info);
    }
}

auto AvbEntityHost::avb_info_owed(uint16_t const i, NotifiedAvbInfo const& now) const -> bool
{
    bool const adp_differs = components_.adp(i).adpdu().gptp_grandmaster_id != tsn::ClockIdentity{now.info.gptp_grandmaster_id};
    return adp_differs || avb_info_changed(notified_avb_info_.at(i), now);
}

void AvbEntityHost::send_avb_info(uint16_t const i, nanoavb::AvbInfo const& info)
{
    // Each interface's ADP names the grandmaster and domain its GET_AVB_INFO does (IEEE 1722.1-2021 Clause 6.2.2.16).
    auto const domain = i == 0 ? reported_domain() : info.gptp_domain_number;
    report_gptp_info(i, tsn::ClockIdentity{info.gptp_grandmaster_id}, domain);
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

auto AvbEntityHost::open_mirror_port() -> std::unique_ptr<AvbInfoMirrorPort>
{
    auto port = std::make_unique<AvbInfoMirrorPort>(run(0).interface_name, *mirror_config_);
    if (Status const opened = port->open_status(); !opened) {
        ctl_log().warning("avb info mirror: cannot open the ATDECC socket: {}", logging::embed<48>(opened.error().message()));
        return nullptr;
    }
    port->mirror().set_on_update(
        [this](uint16_t const index, atdecc::aem::DescriptorAvbInterface const* desc, nanoavb::AvbInfo const* info) {
            on_mirror_update(index, desc, info);
        });
    return port;
}

void AvbEntityHost::attach_mirror(net::MessageReactor& reactor)
{
    if (!mirror_config_.has_value() || mirror_ != nullptr) {
        return;
    }
    auto port = open_mirror_port();
    if (port == nullptr) {
        return;
    }
    mirror_ = port.get();
    reactor.add(std::move(port));
    ctl_log().status("avb info mirror: following entity {:016x}", mirror_config_->target_entity_id.to_uint64());
}

void AvbEntityHost::notify_port_as_capable(std::optional<bool> const as_capable)
{
    port_as_capable_ = as_capable;
    refresh_avb_info();  // a change notifies GET_AVB_INFO's subscribers
}

void AvbEntityHost::set_propagation_delay_ns(uint32_t const ns, uint16_t const avb_interface)
{
    if (avb_interface >= propagation_delay_told_ns_.size()) {
        return;
    }
    propagation_delay_told_ns_.at(avb_interface) = ns;
    follow_link(avb_interface, ptp4l_.at(avb_interface).link);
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
                follow_parent_grandmaster(info->gptp_grandmaster_id, false);  // the mirrored device's parent data set
            }
            // ADP and the unsolicited GET_AVB_INFO (IEEE 1722.1 7.5.2) carry the mirrored grandmaster.
            report_gptp_info(0, tsn::ClockIdentity{info->gptp_grandmaster_id}, info->gptp_domain_number);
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
    auto const* storage = descriptor_storage();
    // Each AVB_INTERFACE the control plane runs on is its own NIC; one the
    // model authors beyond them is interface 0's. A mirrored device's
    // descriptor supplies the gPTP port fields; else the interface's ptp4l
    // does, with its own clock identity (IEEE 1722.1-2021 7.2.8: they are
    // the PTP instance's); otherwise only the NIC identity is known
    // (nic_runtime).
    for (uint16_t index = 0;; ++index) {
        if (index > 0 && (storage == nullptr || !storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_AVB_INTERFACE, index))) {
            break;
        }
        auto const mac = net::read_interface_mac(run(index < run_count_ ? index : 0).interface_name);
        auto const rt = interface_runtime(index, mac);  // pushed even with nothing valid: what was pushed is gone
        if (index == 0 && rt.identity_valid) {
            own_clock_identity_ = rt.clock_identity;
        }
        // Told even when nothing is known: what a ptp4l or a mirrored device said before it went is taken back.
        handler_->set_avb_interface_runtime(index, rt);
    }
}

auto AvbEntityHost::interface_runtime(uint16_t const index, std::optional<ieee::Eui48> const& mac) const
    -> nanoavb::AvbInterfaceRuntime
{
    auto rt = interface_runtime_with(nic_runtime(mac), ptp4l_.at(index < run_count_ ? index : 0).instance);
    apply_supplied_instance(index, rt);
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

void AvbEntityHost::apply_supplied_instance(uint16_t const index, nanoavb::AvbInterfaceRuntime& rt) const
{
    auto const* const source = gptp_state_sources_.at(index < run_count_ ? index : 0);
    if (source == nullptr) {
        return;
    }
    auto const& state = source->gptp_state();
    if (state.clock_identity.is_set() && (rt.identity_valid || served_identity(index, rt))) {
        rt.clock_identity = state.clock_identity.to_eui64();  // the PTP Instance's: one clockIdentity for all of its ports
        rt.port_number = state.port_number != 0 ? state.port_number : rt.port_number;  // its port on this link
    }
    if (state.instance_params.has_value()) {
        set_gptp_params(rt, *state.instance_params, state.domain_number);
    }
}

auto AvbEntityHost::served_identity(uint16_t const index, nanoavb::AvbInterfaceRuntime& rt) const -> bool
{
    atdecc::aem::DescriptorAvbInterface desc{};
    nanoavb::DescriptorId const id{
        .ref = {.configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_AVB_INTERFACE, .descriptor_index = index}};
    if (handler_ == nullptr || !handler_->on_get_avb_interface(id, desc)) {
        return false;
    }
    rt = nanoavb::AvbInterfaceRuntime{
        .identity_valid = true, .mac_address = desc.mac_address, .port_number = desc.port_number.get()};
    return true;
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
    return own_avb_info(index < run_count_ ? index : 0);
}

auto AvbEntityHost::own_avb_info(uint16_t const i) const -> nanoavb::AvbInfo
{
    nanoavb::AvbInfo info{};
    info.flags = own_avb_flags(i);
    add_srp_mapping(i, info);
    add_gptp_state(i, info);
    return info;
}

auto AvbEntityHost::own_avb_flags(uint16_t const i) const -> uint8_t
{
    namespace flags = atdecc::aem::avb_info_flags;
    uint8_t value = flags::GPTP_ENABLED | flags::AVTP_DOWN_VALID;
    if (!run(i).supervisor_ctx.link_up) {
        value |= flags::AVTP_DOWN;
    }
    return value;
}

void AvbEntityHost::add_srp_mapping(uint16_t const i, nanoavb::AvbInfo& info) const
{
    using namespace atdecc::aem::avb_info_flags;
    auto const* const handlers = run(i).net_handlers.get();
    if (handlers == nullptr || !handlers->msrp_handler().valid()) {
        return;
    }
    info.flags |= SRP_ENABLED;
    // One mapping per declared SR class, its traffic_class the MSRP
    // SRclassID itself (6 = class A, 5 = class B): see AvbInfoMsrpMapping.
    auto const& domain = components_.msrp(i).domain();
    info.msrp_mappings.push_back(
        {.traffic_class = domain.sr_class_id, .priority = domain.sr_class_priority, .vlan_id = domain.sr_class_vid});
}

void AvbEntityHost::add_gptp_state(uint16_t const i, nanoavb::AvbInfo& info) const
{  // NOLINT(statusbar-block-statements) GET_AVB_INFO's gPTP fields, one by one
    using namespace atdecc::aem::avb_info_flags;
    auto const* const source = gptp_source(i);
    auto const state = source != nullptr ? source->gptp_state() : nanoavb::GptpState{};
    // Interface 0 names the grandmaster in force; a further one, what its own gPTP state names.
    info.gptp_grandmaster_id = i == 0 ? reported_grandmaster() : state.grandmaster.to_eui64();
    info.gptp_domain_number = state.domain_number;
    auto const link = reported_link(i);
    if (as_capable(i, link)) {
        info.flags |= AS_CAPABLE;
    }
    info.propagation_delay = link.propagation_delay_ns.value_or(0);
}

auto AvbEntityHost::as_capable(uint16_t const i, Ptp4lLink const& link) const -> bool
{
    // The link's asCapable is its ptp4l's when it tells it (IEEE 1722.1-2021 7.4.40.2). Else an owner's
    // (notify_port_as_capable), or once the gPTP state says so or the time is locked; neither on a link that
    // is down (IEEE 802.1AS-2020 Clause 10.2.5.1). A ptp4l before 4.3 tells no asCapable.
    auto const& r = run(i);
    if (!(i == 0 && port_as_capable_.has_value()) && link.as_capable.has_value()) {
        return *link.as_capable;
    }
    auto const told = i == 0 ? port_as_capable_ : std::nullopt;
    return r.supervisor_ctx.link_up && told.value_or(r.gptp_ctx.as_capable || r.gptp_ctx.time_locked);
}

//
// Event handlers (drive the SM stack)
//

void AvbEntityHost::on_link_up(uint16_t const avb_interface, TimePoint const time)
{
    auto& r = run(avb_interface);
    r.supervisor_ctx.link_up = true;
    r.supervisor.handle_event(r.supervisor_ctx, nanoavb::supervisor_sm::Def::Event::LinkUp, time);
    follow_gptp_lock(avb_interface, time);  // a state source's grandmaster named before this Link Up
    refresh_avb_info(avb_interface);
}

void AvbEntityHost::on_link_down(uint16_t const avb_interface, TimePoint const time)
{
    auto& r = run(avb_interface);
    r.supervisor_ctx.link_up = false;
    r.adp_owed = false;  // the next Link Up asks again
    r.supervisor.handle_event(r.supervisor_ctx, nanoavb::supervisor_sm::Def::Event::LinkDown, time);
    refresh_avb_info(avb_interface);
}

void AvbEntityHost::register_vlan(uint16_t const avb_interface, uint16_t const vlan_id, TimePoint const now)
{
    auto const declared = components_.mvrp(avb_interface).register_vlan(vlan_id, now);
    if (declared.has_value()) {
        return;
    }
    // No record for it yet is not a failure of the VLAN: the handler holds it and declares it at a
    // tick when a record is free (after a Domain adoption, the next one). Anything else is.
    if (declared.error() == make_error_code(nanoavb::NanoAvbError::VlanTableFull)) {
        ctl_log().warning(
            "mvrp: VLAN {} waits for a record on AVB interface {}: it is declared when the VLAN table has one free",
            vlan_id,
            avb_interface);
    } else {
        ctl_log().warning(
            "mvrp: VLAN {} is not declared on AVB interface {} (error {})", vlan_id, avb_interface, declared.error().value());
    }
}

void AvbEntityHost::restart_srp(uint16_t const i, TimePoint const time)
{
    // A Link Up after a Link Down: what the bridge declared before is gone with the link, and it
    // has forgotten ours. Without this the listener kept its old Talker registration and declared
    // nothing new, and the reservation came back only after the bridge's next LeaveAll and our
    // LeaveTime, up to 40 s for a 3 s link drop (IEEE 802.1Q 10.3, 10.7.5.2, 10.7.5.3).
    //
    // Milan v1.3 4.2.7.2.1: after a Link Up the Class A Domain is the
    // configured one again and is declared at once; "Transmission of MSRP
    // Domain Messages shall not be dependent on the state of gPTP on the
    // port". An adoption follows from what the wire then says. The return
    // comes before the restart, whose LeaveAll goes out at once with what is
    // declared: the first MSRPDU and MVRPDU on the new link then carry the
    // configured Domain and its VLAN, not the ones adopted from the bridge
    // the link went to before.
    (void)components_.msrp(i).return_to_configured_domain(time);
    components_.msrp(i).restart_port(time);
    components_.mvrp(i).restart_port(time);
    if (!components_.msrp(i).declare_domain(time)) {
        ctl_log().warning("msrp: an SR class Domain was refused on AVB interface {}: its attribute table is full", i);
    }
}

void AvbEntityHost::release_adp(uint16_t const avb_interface, TimePoint const time)
{
    auto& r = run(avb_interface);
    if (!r.adp_owed) {
        return;
    }
    r.adp_owed = false;
    components_.adp(avb_interface).hold(false, time);  // owed since the Link Up: at once if its TMR_DELAY has ended
}

void AvbEntityHost::leave_adp(uint16_t const i, TimePoint const time)
{
    // A link that went down pauses ADP and keeps available_index (Milan v1.3
    // 5.6.3.5.6, 5.6.3.5.10; IEEE 1722.1-2021 6.2.2.15). Down with the link
    // up (the gPTP lock timeout) is a stop: ENTITY_DEPARTING, index from zero.
    if (!run(i).supervisor_ctx.link_up) {
        components_.adp(i).link_down(time);
        return;
    }
    components_.adp(i).stop(time);
}

void AvbEntityHost::reset_protocols(uint16_t const i)
{
    run(i).gptp.reset();
    run(i).mvrp.reset();
    run(i).msrp_talker.reset();
}

void AvbEntityHost::start_adp(uint16_t const i, TimePoint const time)
{
    if (auto const result = components_.adp(i).start(time); !result) {
        ctl_log().error("ADP start failed on AVB interface {}: errno {}", i, result.error().value());
    }
}

void AvbEntityHost::advertise_streams(uint16_t const i, TimePoint const time)
{
    if (advertise_streams_on_) {
        advertise_streams_on_(i, time);
    } else if (i == 0 && advertise_streams_) {
        advertise_streams_(time);
    }
}

void AvbEntityHost::withdraw_streams(uint16_t const i, TimePoint const time)
{
    if (withdraw_streams_on_) {
        withdraw_streams_on_(i, time);
    } else if (i == 0 && withdraw_streams_) {
        withdraw_streams_(time);
    }
}

void AvbEntityHost::on_gptp_announce(uint16_t const avb_interface, TimePoint const time, bool const has_grandmaster)
{
    if (gptp_state_sources_.at(avb_interface) == nullptr) {
        drive_gptp_lock(avb_interface, time, has_grandmaster);
    }
}

void AvbEntityHost::drive_gptp_lock(uint16_t const avb_interface, TimePoint const time, bool const has_grandmaster)
{
    auto& r = run(avb_interface);
    if (has_grandmaster && !r.gptp_ctx.time_locked) {
        r.gptp.handle_event(r.gptp_ctx, nanoavb::gptp_sm::Def::Event::LockedStable, time);
        return;
    }
    if (!has_grandmaster && r.gptp.current_state() == nanoavb::gptp_sm::Def::State::Locked) {
        r.gptp.handle_event(r.gptp_ctx, nanoavb::gptp_sm::Def::Event::LockLost, time);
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

auto AvbEntityHost::use_gptp_state_source(uint16_t const avb_interface, nanoavb::GptpStateSource& source) -> Status
{
    if (avb_interface >= run_count_) {
        return failure(std::make_error_code(std::errc::invalid_argument));  // not an interface the control plane runs
    }
    if (running_) {
        return failure(std::make_error_code(std::errc::already_connected));  // the Announce sockets are open by now
    }
    if (source_used_elsewhere(avb_interface, source)) {
        return failure(std::make_error_code(std::errc::device_or_resource_busy));  // a source has one observer
    }
    if (gptp_state_sources_.at(avb_interface) != &source) {
        follow_gptp_state_source(avb_interface, source);
    }
    return success();
}

auto AvbEntityHost::source_used_elsewhere(uint16_t const i, nanoavb::GptpStateSource const& source) const noexcept -> bool
{
    auto const used = std::ranges::find(gptp_state_sources_, &source);
    return used != gptp_state_sources_.end() && std::distance(gptp_state_sources_.begin(), used) != i;
}

void AvbEntityHost::follow_gptp_state_source(uint16_t const i, nanoavb::GptpStateSource& source)
{
    // What the new source names is measured from the state the interface had: the replaced source's, else none.
    auto const* const replaced = gptp_state_sources_.at(i);
    auto const before = replaced != nullptr ? replaced->gptp_state() : nanoavb::GptpState{};
    observe_gptp_state_source(i, source);
    if (i == 0) {
        drop_announced_grandmaster();
    }
    follow_gptp_state(i, 0, before);
}

void AvbEntityHost::observe_gptp_state_source(uint16_t const i, nanoavb::GptpStateSource& source)
{
    detach_gptp_state_source(i);
    gptp_state_sources_.at(i) = &source;
    source.set_on_gptp_state_changed(
        [this, i](int64_t const now_ns, nanoavb::GptpState const& before) { follow_gptp_state(i, now_ns, before); });
}

void AvbEntityHost::drop_announced_grandmaster()
{
    if (!std::exchange(grandmaster_from_parent_, true)) {
        grandmaster_in_force_.reset();
        own_grandmaster_ = false;
        refresh_avb_info();
        notify_grandmaster_transition(GrandmasterTransition::lost);  // uncertain until the stack names one
    }
}

void AvbEntityHost::detach_gptp_state_source(uint16_t const i) noexcept
{
    if (auto*& source = gptp_state_sources_.at(i); source != nullptr) {
        source->set_on_gptp_state_changed({});
        source = nullptr;
    }
}

void AvbEntityHost::follow_gptp_state(uint16_t const i, int64_t const now_ns, nanoavb::GptpState const& before)
{
    auto const state = gptp_state_sources_.at(i)->gptp_state();
    follow_source_grandmaster(i, state, before);
    follow_source_instance(state, before);
    follow_source_path(i, state, before);
    // The lock first: one GET_AVB_INFO carries the grandmaster with the AS_CAPABLE the lock brings.
    follow_gptp_lock(i, TimePoint{std::chrono::nanoseconds{now_ns}});
    refresh_avb_info(i);
}

void AvbEntityHost::follow_source_instance(nanoavb::GptpState const& state, nanoavb::GptpState const& before)
{
    // AVB_INTERFACE's clock_identity, port_number, gPTP params and domain_number are the PTP Instance's
    // (IEEE 1722.1-2021 Clause 7.2.8).
    bool const moved = state.clock_identity != before.clock_identity || state.port_number != before.port_number ||
        state.instance_params != before.instance_params || state.domain_number != before.domain_number;
    if (moved) {
        apply_interface_runtime();
    }
}

void AvbEntityHost::follow_source_path(uint16_t const i, nanoavb::GptpState const& state, nanoavb::GptpState const& before)
{
    if (!std::ranges::equal(state.path_trace, before.path_trace)) {
        (void)components_.aem_handler.notify_as_path_changed(i);  // IEEE 1722.1-2021 Clause 7.4.41
    }
}

void AvbEntityHost::follow_source_grandmaster(uint16_t const i, nanoavb::GptpState const& state, nanoavb::GptpState const& before)
{
    // Interface 0's grandmaster is the entity's (AVTP tu, GPTP_GM_CHANGED); a further one's is its GET_AVB_INFO's.
    if (i != 0) {
        return;
    }
    if (state.grandmaster.is_set()) {
        follow_parent_grandmaster(state.grandmaster.to_eui64(), state.own_grandmaster);
    } else if (before.grandmaster.is_set()) {
        lose_parent_grandmaster();
    }
}

void AvbEntityHost::follow_gptp_lock(uint16_t const i, TimePoint const time)
{
    if (auto const* const source = gptp_state_sources_.at(i); running_ && source != nullptr) {
        drive_gptp_lock(i, time, source->grandmaster().is_set());
    }
}

void AvbEntityHost::follow_parent_grandmaster(ieee::Eui64 const& grandmaster, bool const own)
{
    auto const transition = parent_transition(grandmaster, own);
    record_parent_report(false, own);
    notify_grandmaster_in_force(grandmaster);
    notify_grandmaster_transition(transition);
}

void AvbEntityHost::lose_parent_grandmaster()
{
    record_parent_report(true, false);                           // the one in force stays, for the next comparison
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
    grandmaster_in_force_ = grandmaster;
}

auto AvbEntityHost::reported_grandmaster() const -> ieee::Eui64
{
    if (grandmaster_from_parent_) {
        return parent_names_none_ ? ieee::Eui64{} : grandmaster_in_force_.value_or(ieee::Eui64{});
    }
    if (announced_grandmaster_.has_value()) {
        return *announced_grandmaster_;
    }
    if (auto const* const source = gptp_source(0); source != nullptr && source->grandmaster().is_set()) {
        return source->grandmaster().to_eui64();
    }
    bool const own = run(0).supervisor_ctx.link_up && grandmaster_capable();  // Milan v1.3 Section 4.2.6.2.1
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

auto AvbEntityHost::reported_domain() const -> uint8_t
{
    if (auto const* const source = gptp_state_sources_.at(0); source != nullptr) {
        return source->gptp_state().domain_number;
    }
    auto const* const announce =
        run(0).net_handlers != nullptr && !grandmaster_from_parent_ ? run(0).net_handlers->gptp_handler().last_announce() : nullptr;
    return announce != nullptr ? announce->header.domain_number.get() : components_.adp_advertiser.adpdu().gptp_domain_number.get();
}

void AvbEntityHost::report_gptp_info(uint16_t const i, tsn::ClockIdentity const& grandmaster, uint8_t const domain)
{
    // ADP changes only with the grandmaster or the domain: another ENTITY_AVAILABLE restarts TMR_DELAY.
    auto const& adpdu = components_.adp(i).adpdu();
    if (adpdu.gptp_grandmaster_id == grandmaster && adpdu.gptp_domain_number.get() == domain) {
        (void)components_.aem_handler.notify_avb_info_changed(i);
        return;
    }
    nanoavb::report_grandmaster(components_, grandmaster, domain, i);
}

auto AvbEntityHost::grandmaster_capable() const -> bool
{
    atdecc::aem::DescriptorAvbInterface desc{};
    return interface_zero(desc) && static_cast<uint8_t>(desc.priority1) != 255;
}

void AvbEntityHost::on_timeout(uint16_t const avb_interface, TimePoint const time)
{
    using nanoavb::supervisor_sm::Def;
    auto& r = run(avb_interface);
    if (r.supervisor.current_state() == Def::State::Init) {
        r.supervisor.handle_event(r.supervisor_ctx, Def::Event::Timeout, time);
    }
}

//
// State queries
//

auto AvbEntityHost::is_ready(uint16_t const avb_interface) const noexcept -> bool
{
    return run(avb_interface).supervisor.current_state() == nanoavb::supervisor_sm::Def::State::Ready;
}

auto AvbEntityHost::streams_up(uint16_t const avb_interface) const noexcept -> bool
{
    // Degraded holds the streams over (Milan v1.3 Annex B.1), so SRP and
    // streaming are as up there as in Ready.
    auto const state = run(avb_interface).supervisor.current_state();
    return state == nanoavb::supervisor_sm::Def::State::Ready || state == nanoavb::supervisor_sm::Def::State::Degraded;
}

auto AvbEntityHost::state_string(uint16_t const avb_interface) const -> std::string_view
{
    using nanoavb::supervisor_sm::Def;
    switch (run(avb_interface).supervisor.current_state()) {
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

void AvbEntityHost::wire_callbacks(uint16_t const i)
{
    wire_supervisor_callbacks(i);
    wire_grandmaster_callbacks(i);
    wire_gptp_callbacks(i);
    wire_mvrp_callbacks(i);
    wire_srp_callbacks(i);
}

void AvbEntityHost::start_adp_under_hold(uint16_t const i, TimePoint const time)
{
    // Under the hold ADP starts too, its TMR_DELAY drawn now (Milan v1.3 5.6.3.5.2, 5.6.3.5.3) and running while the
    // talker addresses are acquired; release_adp() lets the ENTITY_AVAILABLE go once they are defended.
    auto& r = run(i);
    r.adp_owed = r.adp_held;
    components_.adp(i).hold(r.adp_held, time);
    start_adp(i, time);
}

void AvbEntityHost::wire_supervisor_callbacks(uint16_t const i)
{
    auto& callbacks = run(i).supervisor_ctx.callbacks;
    callbacks.init_iface = [this, i](auto& /*ctx*/, TimePoint /*time*/) -> void {
        run(i).gptp.reset();
        run(i).mvrp.reset();
    };
    callbacks.start_protocols = [this, i](auto& /*ctx*/, TimePoint time) -> void {
        auto& r = run(i);
        r.gptp.handle_event(r.gptp_ctx, nanoavb::gptp_sm::Def::Event::AsCapableUp, time);
        restart_srp(i, time);
        r.gptp_wait_told = false;
        start_adp_under_hold(i, time);
    };
    callbacks.enter_ready = [this, i](auto& /*ctx*/, TimePoint time) -> void {
        auto& r = run(i);
        r.mvrp.handle_event(r.mvrp_ctx, nanoavb::mvrp_sm::Def::Event::Acquire, time);
        r.msrp_talker.handle_event(r.msrp_talker_ctx, nanoavb::msrp_talker_sm::Def::Event::StartAdvertise, time);
    };
    callbacks.stop_all = [this, i](auto& /*ctx*/, TimePoint time) -> void {
        leave_adp(i, time);
        reset_protocols(i);
    };
    // The watchdog expires again and again while the interface waits (Milan v1.3 5.6.3: it stays advertised).
    // One line for each stay in Init says so.
    callbacks.timeout_gptp = [this, i](auto& /*ctx*/, TimePoint /*time*/) -> void {
        if (!std::exchange(run(i).gptp_wait_told, true)) {
            ctl_log().warning("supervisor: no gPTP lock on AVB interface {}: still advertised, waiting in Init", i);
        }
    };
}

void AvbEntityHost::wire_grandmaster_callbacks(uint16_t const i)
{
    // Milan v1.3 Annex B.1: across a grandmaster change the media clocks hold
    // over and the streams keep flowing. Degraded reports the loss and stops
    // nothing: the talker stays advertised, SRP stays declared, the streams
    // run on; the talkers' tu is already set by notify_grandmaster_lost.
    auto& callbacks = run(i).supervisor_ctx.callbacks;
    callbacks.report_degraded = [log = ctl_log(), i](auto& /*ctx*/, TimePoint /*time*/) mutable -> void {
        log.warning("supervisor: grandmaster lost on AVB interface {}; streams and SRP held over (Degraded)", i);
    };
    callbacks.report_relocked = [log = ctl_log(), i](auto& /*ctx*/, TimePoint /*time*/) mutable -> void {
        log.status("supervisor: grandmaster back on AVB interface {}; Ready", i);
    };
}

void AvbEntityHost::wire_gptp_callbacks(uint16_t const i)
{
    auto& callbacks = run(i).gptp_ctx.callbacks;
    callbacks.init = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    callbacks.start_servo = [](auto& /*ctx*/, TimePoint /*time*/) -> void {};
    callbacks.report_locked = [this, i](auto& /*ctx*/, TimePoint time) -> void {
        refresh_avb_info(i);  // asCapable follows the gPTP lock
        run(i).supervisor.handle_event(run(i).supervisor_ctx, nanoavb::supervisor_sm::Def::Event::GptpLocked, time);
    };
    callbacks.report_unlocked = [this, i](auto& /*ctx*/, TimePoint time) -> void {
        refresh_avb_info(i);  // asCapable follows the gPTP lock
        run(i).supervisor.handle_event(run(i).supervisor_ctx, nanoavb::supervisor_sm::Def::Event::GptpLost, time);
    };
}

void AvbEntityHost::wire_mvrp_callbacks(uint16_t const i)
{
    auto const nothing = [](nanoavb::mvrp_sm::Context& /*ctx*/, TimePoint /*time*/) -> void {};
    run(i).mvrp_ctx.callbacks = nanoavb::mvrp_sm::Callbacks{
        .init = nothing,
        .send_join = nothing,
        .send_leave = nothing,
        .mark_joined = nothing,
        .mark_left = nothing,
        .mark_error = [log = ctl_log(), i](auto& /*ctx*/, TimePoint /*time*/) mutable -> void {
            log.error("mvrp: VLAN registration failed on AVB interface {}", i);
        },
        .reset = nothing,
    };
}

void AvbEntityHost::wire_srp_callbacks(uint16_t const i)
{
    wire_msrp_talker_callbacks(i);
    wire_talker_listener_bridge(i);
}

void AvbEntityHost::wire_msrp_talker_callbacks(uint16_t const i)
{
    auto const nothing = [](nanoavb::msrp_talker_sm::Context& /*ctx*/, TimePoint /*time*/) -> void {};
    run(i).msrp_talker_ctx.callbacks = nanoavb::msrp_talker_sm::Callbacks{
        .init = nothing,
        .msrp_talker_advertise = [this, i](auto& /*ctx*/, TimePoint time) -> void {
            // Declare our SR class domain(s) before advertising streams so the bridge
            // includes this port in the SRP domain; otherwise inbound Talker Advertise
            // declarations are converted to Talker Failed (failure_code 8). This is
            // generic; the per-stream reservations are the entity's job (the hook).
            if (!components_.msrp(i).declare_domain(time)) {
                ctl_log().warning("msrp: an SR class Domain was refused on AVB interface {}: its attribute table is full", i);
            }
            advertise_streams(i, time);
        },
        // A listener ready for one of our streams: the kit's talker gate and
        // TalkerStreams do the sending (on_listener_ready_, below).
        .mark_ready = nothing,
        .mark_failed = nothing,
        .msrp_talker_withdraw = [this, i](auto& /*ctx*/, TimePoint time) -> void { withdraw_streams(i, time); },
        .mark_idle = nothing,
    };
}

void AvbEntityHost::wire_talker_listener_bridge(uint16_t const i)
{
    components_.msrp(i).set_on_talker_listener(
        [this, i](nanoavb::StreamId const& stream_id, bool const ready, TimePoint const now) {
            run(i).msrp_talker.handle_event(
                run(i).msrp_talker_ctx,
                ready ? nanoavb::msrp_talker_sm::Def::Event::Ready : nanoavb::msrp_talker_sm::Def::Event::Lost,
                now);
            log_listener_permit(i, stream_id);
            // The entity's transmit gate tracks readiness (TalkerGate::note_listener_ready).
            if (on_listener_ready_) {
                on_listener_ready_(stream_id, ready, now);
            }
        });
}

void AvbEntityHost::log_listener_permit(uint16_t const i, nanoavb::StreamId const& stream_id)
{
    // Diagnostic: log the EXACT reason behind every gate decision (fires on each
    // listener register/leave for one of our talker streams), so a listener-ready
    // flap is explained -- which of the four conditions (record present,
    // operation==Register, registrar In, Ready substate) is flipping. The
    // enabled() gate skips the permit-debug computation when Debug is off.
    if (!ctl_log().enabled(logging::LogLevel::Debug)) {
        return;
    }
    auto const dbg = components_.msrp(i).listener_permit_debug(stream_id);
    ctl_log().debug(
        "srp-gate sid={:016x} permits={} | record={} op={} registrar_in={} substate={}",
        stream_id.to_uint64(),
        dbg.permits,
        dbg.has_record,
        dbg.operation == statusbar::srp::msrp::Operation::Register ? logging::lit("Register") : logging::lit("Declare"),
        dbg.registrar_in,
        logging::static_str(statusbar::srp::msrp::listener_declaration_name(dbg.substate)));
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
