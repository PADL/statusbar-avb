// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// AvbEntityKit methods — the Entity Construction Kit facade (refactor phase D;
// the wiring bodies come verbatim from AvbEntityToneGenerator/AvbEntityAudioIO,
// which each carried a copy).

#include "statusbar/avb_entity/avb_entity_kit.hpp"

#include "statusbar/atdecc/atdecc_aecp_mvu.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_shaper.hpp"
#include "statusbar/avb_entity/avb_entity_stream_info.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/net/net_interface_info.hpp"
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstddef>
#include <initializer_list>
#include <limits>
#include <memory>
#include <span>
#include <utility>

namespace statusbar::avb_entity {

using statusbar::atdecc::aem::DESCRIPTOR_AUDIO_UNIT;
using statusbar::atdecc::aem::DESCRIPTOR_STREAM_INPUT;
using statusbar::atdecc::aem::DESCRIPTOR_STREAM_OUTPUT;
using statusbar::atdecc::aem::DescriptorRef;
using statusbar::nanoavb::DomainInfo;

namespace {

/// The frames a stream output sends in one class measurement interval: its TSpec's MaxIntervalFrames.
constexpr uint16_t TALKER_MAX_INTERVAL_FRAMES = 1;

/// An ACMP stream_id as the StreamID SRP knows the stream by.
[[nodiscard]] auto srp_stream_id(ieee::Eui64 const& acmp_stream_id) noexcept -> nanoavb::StreamId
{
    nanoavb::StreamId stream_id{};
    (void)statusbar::tsn::load_unchecked(acmp_stream_id.span(), &stream_id);
    return stream_id;
}

/// Stream (@p type, @p index) of configuration 0, the one the kit runs.
[[nodiscard]] constexpr auto stream_ref(uint16_t const type, uint16_t const index) noexcept -> DescriptorRef
{
    return DescriptorRef{.configuration_index = 0, .descriptor_type = type, .descriptor_index = index};
}

/// AUDIO_UNIT 0's CLOCK_DOMAIN in @p storage, unless the unit is missing or another unit shares
/// its domain: a stream runs at the rate of the unit in its domain (IEEE 1722.1-2021 Clause 7.2.3).
[[nodiscard]] auto retimed_clock_domain(atdecc::aem::DescriptorStorage const& storage) -> std::optional<uint16_t>
{
    auto const unit_zero = load_descriptor<atdecc::aem::DescriptorAudioUnit>(storage, 0, DESCRIPTOR_AUDIO_UNIT, 0);
    if (!unit_zero) {
        return std::nullopt;
    }
    for (uint16_t k = 1; k < std::numeric_limits<uint16_t>::max(); ++k) {
        auto const unit = load_descriptor<atdecc::aem::DescriptorAudioUnit>(storage, 0, DESCRIPTOR_AUDIO_UNIT, k);
        if (!unit || unit->clock_domain_index == unit_zero->clock_domain_index) {
            return unit ? std::nullopt : std::optional<uint16_t>{unit_zero->clock_domain_index.get()};
        }
    }
    return std::nullopt;
}

}  // namespace

AvbEntityKit::AvbEntityKit(
    AvbEntityAudioIOConfig const& config,
    nanoavb::DescriptorStorageHandler& handler,
    StreamSpecs talker_specs,
    StreamSpecs listener_specs,
    uint32_t const sample_rate,
    uint16_t const initial_clock_source,
    std::optional<uint16_t> const crf_clock_source_index,
    ptpclient::MediaClockGenerator& media_clock,
    std::atomic<int64_t>& last_gptp_ns,
    StreamRxAudioSink* audio_sink,
    std::pmr::memory_resource* memory_resource)
    : config_{config}
    , talker_specs_{talker_specs}
    , listener_specs_{listener_specs}
    , sample_rate_{sample_rate}
    , storage_handler_{handler}
    , host_{handler, default_adp_advertiser_config(), talker_specs_.size(), 4, listener_specs_.size(), config.milan}
    , gate_{config.gate_talker_on_listener, host_.components()}
    , declarations_{host_.components().profile.milan}
    , talker_{std::make_unique<TalkerStreams>(
          TalkerStreamsConfig{.sample_rate = sample_rate, .vlan_id = config.vlan_id, .stream_pcp = config.stream_pcp},
          media_clock,
          last_gptp_ns,
          memory_resource)}
    , crf_recovery_{CrfClockRecovery::Config{.event_rate_hz = sample_rate}}
    , stream_recovery_{CrfClockRecovery::Config{.event_rate_hz = sample_rate}}
    , media_clock_{media_clock}
    , media_gptp_ns_{last_gptp_ns}
    , admitted_{admitted_talker_streams(RawTimePoint{})}  // a new gate has no stamp: any instant will do
{
    add_further_interfaces();
    adopt_saved_state(initial_clock_source, crf_clock_source_index);
    make_listener_streams(last_gptp_ns, audio_sink);
    configure_control_plane();
    seed_talker_streams();
    install_hooks();
}

void AvbEntityKit::add_further_interfaces()
{
    for (auto const& further : config_.further_interfaces) {
        if (auto const added = host_.add_avb_interface(further.name); !added) {
            interfaces_error_ = added.error();
            break;
        }
    }
    route_streams_by_interface();
}

void AvbEntityKit::route_streams_by_interface()
{
    // ACMP is taken and answered on the interface of its stream (Milan v1.3 8.3.2.5). A stream on an
    // interface the host does not run stays on 0, and start() refuses the entity (check_avb_interfaces).
    auto& components = host_.components();
    auto const count = host_.avb_interface_count();
    for (auto const& spec : talker_specs_) {
        components.set_talker_stream_interface(spec.index, spec.avb_interface_index < count ? spec.avb_interface_index : 0);
    }
    for (auto const& spec : listener_specs_) {
        components.set_listener_stream_interface(spec.index, spec.avb_interface_index < count ? spec.avb_interface_index : 0);
    }
    keep_talker_records();
    keep_vlan_records();
}

void AvbEntityKit::keep_vlan_records()
{
    // The VLANs a bridge declares arrive from link-up on, in the records the entity's own VLAN
    // needs one of. The VLAN it registers at a start has its record then; the one a Domain adopted
    // from the wire moves it to (follow_domain) comes later, to a table the network may have filled.
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        host_.components().mvrp(i).keep_vlan_records(1);
    }
}

void AvbEntityKit::keep_talker_records()
{
    // Each interface's MSRP keeps a Talker Advertise record for every talker stream it will be handed:
    // the streams the network declares arrive from link-up on, before the hand-over, and would
    // otherwise take them all on a network with as many streams as the table has records.
    auto& components = host_.components();
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        auto const on_i = [&components, i](StreamSpec const& spec) { return components.talker_stream_interface(spec.index) == i; };
        components.msrp(i).keep_talker_records(static_cast<size_t>(std::ranges::count_if(talker_specs_, on_i)));
    }
}

auto AvbEntityKit::check_avb_interfaces() -> Status
{
    if (interfaces_error_) {
        host_.ctl_log().error("interfaces: the further AVB interfaces cannot run (error {})", interfaces_error_.value());
        return failure(interfaces_error_);
    }
    if (auto status = check_distinct_interfaces(); !status) {
        return status;
    }
    for (auto const* const specs : {&talker_specs_, &listener_specs_}) {
        for (auto const& spec : *specs) {
            if (spec.avb_interface_index >= host_.avb_interface_count()) {
                host_.ctl_log().error(
                    "interfaces: stream {} is on AVB_INTERFACE {}, which no network interface is configured for",
                    spec.index,
                    spec.avb_interface_index);
                return failure(std::make_error_code(std::errc::invalid_argument));
            }
        }
    }
    return success();
}

auto AvbEntityKit::check_talker_stream_indexes() -> Status
{
    for (uint16_t index = 0; index < talker_specs_.size(); ++index) {
        if (std::ranges::none_of(talker_specs_, [index](StreamSpec const& spec) { return spec.index == index; })) {
            host_.ctl_log().error(
                "streams: the {} talker streams are not numbered from 0 with none left out: STREAM_OUTPUT {} is missing",
                talker_specs_.size(),
                index);
            return failure(std::make_error_code(std::errc::invalid_argument));
        }
    }
    return success();
}

auto AvbEntityKit::check_model() -> Status
{
    if (auto status = check_avb_interfaces(); !status) {
        return status;
    }
    return check_talker_stream_indexes();
}

auto AvbEntityKit::known_interface_mac(uint16_t const avb_interface) const -> std::optional<ieee::Eui48>
{
    bool const first = avb_interface == 0 || avb_interface > config_.further_interfaces.size();
    auto const& told = first ? config_.interface_mac : config_.further_interfaces[avb_interface - 1U].mac;
    return told.has_value() ? told : net::read_interface_mac(interface_name(avb_interface));
}

auto AvbEntityKit::check_distinct_interfaces() -> Status
{
    // Milan v1.3 8.3.1: an entity on two AVB interfaces has two Ethernet ports, and "The Primary AVB
    // Interface of the R-PAAD shall not use the same MAC address as the Secondary AVB Interface". One
    // network interface named twice would also run two gPTP, ADP and SRP participants on one port.
    // The interfaces the configuration names: one a host added by itself has no name here to compare.
    for (uint16_t i = 1; i <= config_.further_interfaces.size(); ++i) {
        auto const mac = known_interface_mac(i);
        bool const same_port = interface_name(i) == interface_name(0);
        if (same_port || (mac.has_value() && mac == known_interface_mac(0))) {
            host_.ctl_log().error(
                "interfaces: AVB_INTERFACE {} is on the same {} as AVB_INTERFACE 0",
                i,
                same_port ? logging::lit("network interface") : logging::lit("MAC address"));
            return failure(std::make_error_code(std::errc::invalid_argument));
        }
    }
    return success();
}

auto AvbEntityKit::talker_msrp(uint16_t const index) noexcept -> nanoavb::MsrpHandler<>&
{
    return host_.components().msrp(host_.components().talker_stream_interface(index));
}

auto AvbEntityKit::talker_msrp(uint16_t const index) const noexcept -> nanoavb::MsrpHandler<> const&
{
    return host_.components().msrp(host_.components().talker_stream_interface(index));
}

auto AvbEntityKit::msrp_of_stream_id(nanoavb::StreamId const& stream_id) noexcept -> nanoavb::MsrpHandler<>&
{
    auto const* const spec =
        std::ranges::find_if(talker_specs_, [&](StreamSpec const& s) { return make_talker_srp_info(s).stream_id == stream_id; });
    return talker_msrp(spec != talker_specs_.end() ? spec->index : uint16_t{0xFFFF});
}

auto AvbEntityKit::stream_base_mac(uint16_t const avb_interface) const -> ieee::Eui48
{
    if (avb_interface == 0 || avb_interface > config_.further_interfaces.size()) {
        return stream_base_mac_for(config_.interface_mac, config_.interface_name, config_.entity_id);
    }
    auto const& further = config_.further_interfaces[avb_interface - 1U];
    return stream_base_mac_for(further.mac, further.name, config_.entity_id);
}

auto AvbEntityKit::runs_redundant_streams() const noexcept -> bool
{
    auto const paired = [](StreamSpec const& spec) { return spec.redundant_peer.has_value(); };
    return host_.avb_interface_count() > 1 &&
        (std::ranges::any_of(talker_specs_, paired) || std::ranges::any_of(listener_specs_, paired));
}

void AvbEntityKit::on_link_up(uint16_t const avb_interface, TimePoint const time)
{
    // MAAP first, the host after: the host's Link Up starts ADP, held while
    // the block is being probed (a first acquisition, or a bounce re-probing
    // the range held), its TMR_DELAY running meanwhile. The first
    // ENTITY_AVAILABLE goes out once the addresses are defended, from the
    // acquirer's ready callback, so no listener probes a talker whose
    // destination address is not yet its own. A repeat (the link already up)
    // reaches neither MAAP nor the hold. Each interface has its own acquirer, on its own link.
    auto& maap = maaps_.at(avb_interface);
    if (!std::exchange(link_up_.at(avb_interface), true)) {
        maap.port_operational(time);
    }
    if (avb_interface == 0) {
        count_link(true);
    }
    host_.hold_adp(avb_interface, !maap.ready());
    host_.on_link_up(avb_interface, time);
}

void AvbEntityKit::on_link_down(uint16_t const avb_interface, TimePoint const time)
{
    link_up_.at(avb_interface) = false;
    if (avb_interface == 0) {
        count_link(false);
    }
    host_.on_link_down(avb_interface, time);
}

void AvbEntityKit::adopt_saved_state(uint16_t const initial_clock_source, std::optional<uint16_t> const crf_clock_source_index)
{
    // The saved files are made this model's before the first of them, the clock sources, is read.
    settle_state_for_model();
    adopt_clock_sources(initial_clock_source, crf_clock_source_index);
}

void AvbEntityKit::adopt_clock_sources(uint16_t const initial_clock_source, std::optional<uint16_t> const crf_clock_source_index)
{
    active_clock_source_.store(initial_clock_source, std::memory_order_relaxed);
    crf_clock_source_index_ = crf_clock_source_index;
    auto const crf_input = crf_clock_source_input();
    auto const peer = crf_input ? redundant_peer_of(DESCRIPTOR_STREAM_INPUT, *crf_input) : std::nullopt;
    crf_pair_clock_source_ = peer ? find_input_stream_clock_source(storage_handler_.storage(), *peer) : std::nullopt;
    am824_clock_source_ = find_am824_clock_source();
}

void AvbEntityKit::install_hooks()
{
    install_storage_hooks();
    watch_audio_mappings();
    host_.components().aem_handler.set_redundant_peer_of(
        [this](uint16_t const type, uint16_t const index) { return redundant_peer_of(type, index); });
    host_.components().aem_handler.set_stream_running(
        [this](uint16_t const type, uint16_t const index) { return stream_running(type, index); });
}

void AvbEntityKit::make_listener_streams(std::atomic<int64_t>& last_gptp_ns, StreamRxAudioSink* const audio_sink)
{
    if (listener_specs_.empty()) {
        return;
    }
    listener_ =
        std::make_unique<ListenerStreams>(config_.lock_tolerance_ns, sample_rate_, host_.components(), last_gptp_ns, audio_sink);
    listener_->set_presentation_offset_ns(effective_presentation_offset_ns(config_));
}

void AvbEntityKit::show_identify_on_led()
{
    if (config_.identify_led.empty()) {
        return;  // the host's line in the log stays the only sign
    }
    identify_led_.emplace(config_.identify_led);
    host_.components().aem_handler.set_identify_changed([this](bool const identifying) { on_identify_changed(identifying); });
}

void AvbEntityKit::on_identify_changed(bool const identifying)
{
    // Milan v1.3 5.3.12: in identification mode the PAAD shows it; here, an LED that blinks.
    bool const shown = identify_led_->show(identifying);
    host_.ctl_log().status(
        "identify {}{}",
        identifying ? logging::lit("ON: a controller is identifying this entity") : logging::lit("off"),
        shown ? logging::lit("") : logging::lit(" (the identify LED could not be written)"));
}

void AvbEntityKit::configure_control_plane()
{
    // ATDECC descriptor wire version. "2016" emits descriptors at their
    // 1722.1-2013/2016 lengths so controllers that reject 2021-length descriptors
    // can enumerate the model; "2021" emits the full 2021 forms. Nothing said:
    // the profile's (effective_atdecc_version).
    host_.components().aem_handler.set_legacy_2016(effective_atdecc_version(config_) != "2021");
    // IDENTIFY honours acquire and lock unless the configuration says otherwise.
    host_.components().aem_handler.set_identify_bypasses_exclusive_access(config_.identify_bypasses_lock);
    // Where 1722.1 and Milan differ, the profile decides: the AEM handler's
    // answers, and on the SRP side the MRP timers (Table 4.3), the Class A
    // Domain adopted from the wire (4.2.7.2.1) and the instant leave
    // (4.2.7.2.2). A Milan model also has GET_MILAN_INFO to answer, whichever
    // profile it is held to.
    bool const milan = milan_profile();
    host_.components().aem_handler.set_profile(
        milan ? nanoavb::AemCommandHandler::Profile::milan13 : nanoavb::AemCommandHandler::Profile::classic);
    install_milan_info();
    host_.components().msrp_handler.set_adopt_domain(milan);
    host_.components().msrp_handler.set_instant_leave(milan);
    apply_mrp_timers(milan);
    host_.components().msrp_handler.set_on_domain_adopted(
        [this](DomainInfo const& domain, TimePoint const now) { follow_domain(domain, now); });

    // Base the talker stream_ids on the NIC MAC (globally unique per box), and
    // seed the static dest MACs by kind (MAAP mode reassigns after acquisition).
    ieee::Eui48 const stream_base_mac = stream_base_mac_for(config_.interface_mac, config_.interface_name, config_.entity_id);
    for (auto const& spec : talker_specs_) {
        ieee::Eui48 dest{};
        switch (spec.format.kind) {
            case StreamKind::am824:
                dest = config_.am824_talker_dest_mac;
                break;
            case StreamKind::aaf:
                dest = config_.aaf_talker_dest_mac;
                break;
            case StreamKind::crf:
                dest = config_.crf_talker_dest_mac;
                break;
            case StreamKind::other:
            default:
                break;
        }
        (void)host_.components().acmp_talker.configure_stream(
            spec.index, stream_id_for(stream_base_mac, spec.index), dest, config_.vlan_id);
        if (spec.index < talker_interface_.size()) {
            if (auto const desc = host_.get_descriptor(DESCRIPTOR_STREAM_OUTPUT, spec.index); desc.has_value()) {
                atdecc::aem::DescriptorStream stream_desc{};
                span_load_padded(stream_desc, *desc);
                talker_interface_[spec.index] = stream_desc.avb_interface_index.get();
                if (talker_interface_[spec.index] != 0) {
                    // The entity runs on one AVB interface (0): probes for this
                    // output will be refused INCOMPATIBLE_REQUEST.
                    host_.ctl_log().warning(
                        "kit: STREAM_OUTPUT {} names AVB_INTERFACE {}; the entity has only interface 0",
                        spec.index,
                        talker_interface_[spec.index]);
                }
            }
        }
    }
    // Static destination addresses are valid from the start; MAAP's once
    // its block is defended (start() and the acquirer's callbacks).
    for (auto const& spec : talker_specs_) {
        declarations_.note_address_valid(spec.index, config_.stream_address_mode != "maap");
    }
    // Milan v1.2 Section 5.3.7.6: every stream output starts at the
    // configured presentation offset (2 ms by default), within the range a
    // controller may set (0..0x7FFFFFFF ns).
    for (auto& offset : presentation_offset_ns_) {
        offset.store(default_presentation_offset_ns(), std::memory_order_relaxed);
    }
    // The name the entity was given (a saved one replaces it only while the
    // configuration still says this).
    configured_entity_name_ = std::string{storage_handler_.entity_name().as_string_view()};

    // The VID itself is registered at start() (stop() withdraws it).
    host_.components().msrp_handler.set_domain(
        DomainInfo{.sr_class_id = 6, .sr_class_priority = 3, .sr_class_vid = config_.vlan_id});
    host_.components().msrp_handler.set_redeclare_registered_listeners(config_.redeclare_registered_listeners);
    host_.components().msrp_handler.set_suppress_leaveall(config_.suppress_leaveall);
}

void AvbEntityKit::apply_profile()
{
    // Where 1722.1 and Milan differ, the profile decides: the AEM handler's
    // answers, connection management, and the SRP rules (apply_srp_profile).
    // A Milan model also has GET_MILAN_INFO to answer, whichever profile it
    // is held to.
    bool const milan = milan_profile();
    host_.components().aem_handler.set_profile(
        milan ? nanoavb::AemCommandHandler::Profile::milan13 : nanoavb::AemCommandHandler::Profile::classic);
    install_milan_info();
    apply_acmp_profile(milan);
    apply_srp_profile(milan);
    apply_acquire_mode();
}

void AvbEntityKit::apply_acquire_mode()
{
    // An acquisition shuts the other controllers out unless the configuration says it is shared.
    host_.components().aem_handler.set_acquire_mode(
        config_.acquire_shared ? nanoavb::AemCommandHandler::AcquireMode::shared
                               : nanoavb::AemCommandHandler::AcquireMode::exclusive);
    // The Milan profile grants none (Milan v1.3 5.4.2.1); its variant "milan13-shared-acquire" grants every one.
    host_.components().aem_handler.set_milan_acquire(milan_grants_acquire(config_));
}

void AvbEntityKit::apply_acmp_profile(bool const milan)
{
    // Connection management is one of two implementations, chosen here once
    // for the life of the entity: IEEE 1722.1-2021 clause 8 as written, or
    // Milan v1.3 section 5.5 (bind and probe, no talker-side connections).
    // Everything after this asks the components for "the ACMP that runs".
    if (!milan) {
        return;
    }
    host_.components().use_milan_acmp();
    // 5.5.4.1: a Milan talker streams "as long as bandwidth is reserved for
    // its stream"; there is no connection for the gate to wait for, and no
    // disconnect to close it, so it closes with the Listener's registration.
    gate_.set_needs_acmp_connection(false);
    gate_.set_listener_grace(std::chrono::seconds{0});
}

void AvbEntityKit::apply_srp_profile(bool const milan)
{
    // On the SRP side the profile decides the MRP timers (Table 4.3), the
    // Class A Domain adopted from the wire (4.2.7.2.1), the instant leave
    // (4.2.7.2.2) and a Talker attribute declared only while a listener
    // wants the stream (4.3.3.1).
    // Each AVB interface adopts its network's Domain, and its streams move with it (follow_domain): the two
    // networks of a redundant entity need not agree (Milan v1.3 8.3.5).
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        auto& msrp = host_.components().msrp(i);
        msrp.set_adopt_domain(milan);
        msrp.set_instant_leave(milan);
        msrp.set_talker_waits_for_listener(milan);
        msrp.set_on_domain_adopted([this, i](DomainInfo const& domain, TimePoint const now) { follow_domain(i, domain, now); });
    }
    apply_mrp_timers(milan);
}

auto AvbEntityKit::static_dest_mac_for(StreamKind const kind) const noexcept -> ieee::Eui48
{
    switch (kind) {
        case StreamKind::am824:
            return config_.am824_talker_dest_mac;
        case StreamKind::aaf:
            return config_.aaf_talker_dest_mac;
        case StreamKind::crf:
            return config_.crf_talker_dest_mac;
        case StreamKind::other:
        default:
            return ieee::Eui48{};
    }
}

void AvbEntityKit::seed_talker_streams()
{
    // Base the talker stream_ids on the MAC of the NIC each stream goes out
    // of (globally unique per box), and seed the static dest MACs by kind
    // (MAAP mode reassigns after acquisition).
    std::array<ieee::Eui48, nanoavb::MAX_AVB_INTERFACES> bases{};
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        bases.at(i) = stream_base_mac(i);
    }
    for (auto const& spec : talker_specs_) {
        auto const i = host_.components().talker_stream_interface(spec.index);
        // The host was made with a talker stream for each spec, and an index with no slot is all
        // this refuses. Specs numbered from 0 with none left out have none: stream_table() makes
        // them so, and start() refuses a kit handed any others (check_talker_stream_indexes).
        (void)host_.components().configure_talker_stream(
            spec.index, stream_id_for(bases.at(i), spec.index, i), static_dest_mac_for(spec.format.kind), config_.vlan_id);
    }
}

void AvbEntityKit::install_storage_hooks()
{
    // Storage-handler built-in hooks (all reactor thread):
    // Per-control dispatch (kit phase 4): the generic CONTROL built-in calls
    // back with each accepted SET_CONTROL; bound symbols get their handler's
    // verdict, everything else is accepted (store/serve only).
    storage_handler_.set_on_control_changed([this](uint16_t control_index, std::span<uint8_t const> value) -> uint8_t {
        return control_changed(control_index, value);
    });
    // Kit phase 5: a controller's STOP_STREAMING gates the talker slot
    // (the media thread treats it as a closed SRP gate); START reopens.
    // The change shows in GET_STREAM_INFO as STREAMING_WAIT (IEEE 1722.1-2021
    // Table 7-145), so every subscribed controller is told by an unsolicited
    // GET_STREAM_INFO response (7.5.2), beside the command's own echo.
    storage_handler_.set_on_streaming_changed([this](uint16_t type, uint16_t index, bool streaming) -> uint8_t {
        if (type == DESCRIPTOR_STREAM_OUTPUT) {
            talker_->set_stream_stopped(index, !streaming);
            note_admission(steady_now_ns());  // STREAM_START / STREAM_STOP now
            (void)host_.components().aem_handler.notify_stream_info_changed(type, index);
        }
        // Milan v1.2 Sections 5.4.2.19-20: a bound input becomes started or
        // stopped (no effect on an unbound one); the AEM lock was checked.
        if (type == DESCRIPTOR_STREAM_INPUT && host_.components().profile.milan) {
            (void)host_.components().acmp_listener.milan_sinks().set_started(index, streaming);
        }
        return atdecc::AEM_STATUS_SUCCESS;
    });
    // SET_STREAM_FORMAT and SET_SAMPLING_RATE: the kit's checks, then the
    // entity's data plane (see the header), so no descriptor reports a format
    // or rate the streams are not using (and none is saved).
    storage_handler_.set_on_stream_format_changed([this](uint16_t const type, uint16_t const index, uint64_t const format) -> uint8_t {
        return change_stream_format(type, index, format);
    });
    storage_handler_.set_on_sampling_rate_changed(
        [this](uint16_t const unit, uint32_t const rate) -> uint8_t { return change_sampling_rate(unit, rate); });
    // Kit phase 3c: a controller's SET_CLOCK_SOURCE switches the active
    // source; the media thread reads it per tick (media_rate()).
    storage_handler_.set_on_clock_source_changed([this](uint16_t domain, uint16_t source) -> uint8_t {
        if (domain == 0) {
            active_clock_source_.store(source, std::memory_order_release);
        }
        return atdecc::AEM_STATUS_SUCCESS;
    });
    // Dynamic input mappings (Milan v1.2 Section 5.3.10): each port starts at its default
    // (the identity the data plane routes); a controller's change goes
    // through the entity's hook.
    auto& aem = host_.components().aem_handler;
    for (uint16_t port = 0; port < UINT16_MAX && host_.get_descriptor(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port).has_value();
         ++port) {
        if (aem.has_dynamic_input_map(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port)) {
            dynamic_input_ports_.push_back(port);
        }
    }
    reset_input_mappings();
    aem.set_on_audio_mappings_changed(
        [this](uint16_t const port_type, uint16_t const port_index, std::span<nanoavb::DynamicAudioMapping const> const mappings) -> uint8_t {
            if (port_type != atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT || !on_input_mappings_changed_) {
                return atdecc::AEM_STATUS_NOT_SUPPORTED;
            }
            auto const status = on_input_mappings_changed_(port_index, mappings);
            if (status == atdecc::AEM_STATUS_SUCCESS) {
                host_.ctl_log().status("aem: STREAM_PORT_INPUT {}: {} dynamic mapping(s)", port_index, mappings.size());
            }
            return status;
        });
    // The Milan talker's and listener's hooks need no network.
    wire_milan_talker();
}

auto AvbEntityKit::input_mappings(uint16_t const port_index) const -> nanoavb::DynamicAudioMaps::Mappings
{
    return host_.components().aem_handler.dynamic_audio_maps().port(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index);
}

auto AvbEntityKit::default_input_mappings(uint16_t const port_index) const -> nanoavb::DynamicAudioMaps::Mappings
{
    nanoavb::DynamicAudioMaps::Mappings out{};
    auto const* spec = std::ranges::find(listener_specs_, port_index, &StreamSpec::index);
    auto const port_blob = host_.get_descriptor(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index);
    if (spec == listener_specs_.end() || !port_blob.has_value()) {
        return out;
    }
    atdecc::aem::DescriptorStreamPort port{};
    span_load_padded(port, *port_blob);
    uint16_t stream_channel = 0;
    uint16_t const channels = spec->format.channels;
    for (uint16_t offset = 0; offset < port.number_of_clusters.get() && stream_channel < channels; ++offset) {
        auto const cluster_blob =
            host_.get_descriptor(atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER, static_cast<uint16_t>(port.base_cluster.get() + offset));
        if (!cluster_blob.has_value()) {
            break;
        }
        atdecc::aem::DescriptorAudioCluster cluster{};
        span_load_padded(cluster, *cluster_blob);
        for (uint16_t ch = 0; ch < cluster.channel_count.get() && stream_channel < channels && out.size() < out.capacity(); ++ch) {
            out.push_back(
                {.stream_index = port_index, .stream_channel = stream_channel++, .cluster_offset = offset, .cluster_channel = ch});
        }
    }
    return out;
}

auto AvbEntityKit::input_cluster_channel(uint16_t const port_index, nanoavb::DynamicAudioMapping const& mapping) const
    -> std::optional<uint16_t>
{
    auto const port_blob = host_.get_descriptor(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index);
    if (!port_blob.has_value()) {
        return std::nullopt;
    }
    atdecc::aem::DescriptorStreamPort port{};
    span_load_padded(port, *port_blob);
    if (mapping.cluster_offset >= port.number_of_clusters.get()) {
        return std::nullopt;
    }
    uint32_t ordinal = 0;
    for (uint16_t offset = 0; offset <= mapping.cluster_offset; ++offset) {
        auto const cluster_blob =
            host_.get_descriptor(atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER, static_cast<uint16_t>(port.base_cluster.get() + offset));
        if (!cluster_blob.has_value()) {
            return std::nullopt;
        }
        atdecc::aem::DescriptorAudioCluster cluster{};
        span_load_padded(cluster, *cluster_blob);
        uint16_t const channels = cluster.channel_count.get();
        if (offset == mapping.cluster_offset) {
            if (mapping.cluster_channel >= channels) {
                return std::nullopt;
            }
            ordinal += mapping.cluster_channel;
        } else {
            ordinal += channels;
        }
    }
    return ordinal <= UINT16_MAX ? std::optional{static_cast<uint16_t>(ordinal)} : std::nullopt;
}

auto AvbEntityKit::fall_back_to_default_mappings(uint16_t const port_index) -> nanoavb::DynamicAudioMaps::Mappings
{
    auto& aem = host_.components().aem_handler;
    auto mappings = default_input_mappings(port_index);
    if (aem.set_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index, mappings, false) != atdecc::AEM_STATUS_SUCCESS) {
        mappings.clear();
        (void)aem.set_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index, {}, false);
    }
    host_.ctl_log().warning(
        "kit: STREAM_PORT_INPUT {}: the entity cannot route its mappings: {} default mapping(s) instead",
        port_index,
        mappings.size());
    save_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index, mappings);
    return mappings;
}

void AvbEntityKit::reset_input_mappings()
{
    auto& aem = host_.components().aem_handler;
    for (auto const port : dynamic_input_ports_) {
        auto const mappings = default_input_mappings(port);
        if (auto const status = aem.set_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port, mappings, /*apply=*/false);
            status != atdecc::AEM_STATUS_SUCCESS) {
            host_.ctl_log().warning("kit: STREAM_PORT_INPUT {}: its default mappings were refused (status {})", port, status);
            (void)aem.set_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port, {}, false);
        }
    }
}

void AvbEntityKit::apply_saved_audio_maps(PersistentState const& saved)
{
    auto& aem = host_.components().aem_handler;
    using atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT;
    // Through the entity's hook when there is one (a restarted kit's data
    // plane may route another map); without it validated and kept only: the
    // entity routes kit.input_mappings() when its data plane comes up.
    bool const apply = static_cast<bool>(on_input_mappings_changed_);
    for (auto it = saved.audio_maps.begin(); it != saved.audio_maps.end(); ++it) {
        auto const& map = *it;
        bool const repeated = std::any_of(saved.audio_maps.begin(), it, [&map](PersistedAudioMap const& m) {
            return m.descriptor_type == map.descriptor_type && m.descriptor_index == map.descriptor_index;
        });
        if (map.descriptor_type != DESCRIPTOR_STREAM_PORT_INPUT || !has_dynamic_input_map(map.descriptor_index) || repeated) {
            host_.ctl_log().warning(
                "kit: saved audio mappings of descriptor {}:{}: {}: dropped",
                map.descriptor_type,
                map.descriptor_index,
                logging::static_str(repeated ? "listed again" : "no such dynamic input port"));
        }
    }
    for (auto const port : dynamic_input_ports_) {
        // Each port once: its saved set, else (none, or refused) its default
        // for the formats now in force, else (refused too) unmapped.
        auto const saved_map = std::ranges::find_if(saved.audio_maps, [port](PersistedAudioMap const& m) {
            return m.descriptor_type == DESCRIPTOR_STREAM_PORT_INPUT && m.descriptor_index == port;
        });
        if (saved_map != saved.audio_maps.end()) {
            nanoavb::DynamicAudioMaps::Mappings mappings{};
            for (auto const& m : saved_map->mappings) {
                if (mappings.size() < mappings.capacity()) {
                    mappings.push_back(
                        {.stream_index = m.stream_index,
                         .stream_channel = m.stream_channel,
                         .cluster_offset = m.cluster_offset,
                         .cluster_channel = m.cluster_channel});
                }
            }
            auto const status = aem.set_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, port, mappings, apply);
            if (status == atdecc::AEM_STATUS_SUCCESS) {
                continue;
            }
            host_.ctl_log().warning("kit: saved audio mappings of STREAM_PORT_INPUT {} refused (status {}): the default", port, status);
        }
        if (auto const status = aem.set_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, port, default_input_mappings(port), apply);
            status != atdecc::AEM_STATUS_SUCCESS) {
            // Unmapped (silent), and the data plane told so: never a map
            // the entity reports but does not route.
            host_.ctl_log().warning("kit: STREAM_PORT_INPUT {}: its default mappings were refused (status {}): unmapped", port, status);
            (void)aem.set_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, port, {}, apply);
        }
    }
}

auto AvbEntityKit::output_static_map_channels(uint16_t const stream_index) const -> uint16_t
{
    // Every STREAM_PORT_OUTPUT's static AUDIO_MAPs (the model's): the
    // channels of STREAM_OUTPUT @p stream_index they name.
    uint16_t needed = 0;
    for (uint16_t p = 0; p < UINT16_MAX; ++p) {
        auto const port_blob = host_.get_descriptor(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, p);
        if (!port_blob.has_value()) {
            break;
        }
        atdecc::aem::DescriptorStreamPort port{};
        span_load_padded(port, *port_blob);
        for (uint16_t i = 0; i < port.number_of_maps.get(); ++i) {
            auto const map_blob =
                host_.get_descriptor(atdecc::aem::DESCRIPTOR_AUDIO_MAP, static_cast<uint16_t>(port.base_map.get() + i));
            if (!map_blob.has_value()) {
                continue;
            }
            atdecc::aem::DescriptorAudioMap map{};
            span_load_padded(map, *map_blob);
            map.clamp_trailer_count();
            for (auto const& m : map.used_mappings()) {
                if (m.mapping_stream_index.get() == stream_index) {
                    needed = std::max<uint16_t>(needed, static_cast<uint16_t>(m.mapping_stream_channel.get() + 1));
                }
            }
        }
    }
    return needed;
}

auto AvbEntityKit::input_running(uint16_t const idx) const noexcept -> bool
{
    auto const& components = host_.components();
    if (components.profile.milan) {
        auto const* sink = components.acmp_listener.milan_sinks().sink(idx);
        return sink != nullptr && sink->bound();
    }
    auto const* stream = components.acmp_listener.get_stream(idx);
    return stream != nullptr && stream->connected;
}

auto AvbEntityKit::output_streaming(uint16_t const idx, int64_t const now_ns) const noexcept -> bool
{
    return talker_should_transmit(idx, now_ns) || (declarations_.declared(idx) && gate_.listener_admitted(idx, now_ns));
}

auto AvbEntityKit::reshape_stream(bool const output, StreamSpec const& spec) -> Status
{
    if (output) {
        return talker_->reformat_stream(spec);
    }
    return listener_ != nullptr ? listener_->reformat_stream(spec) : Status{};
}

auto AvbEntityKit::change_stream_format(uint16_t const type, uint16_t const index, uint64_t const format) -> uint8_t
{
    bool const output = type == DESCRIPTOR_STREAM_OUTPUT;
    auto& specs = output ? talker_specs_ : listener_specs_;
    auto* const spec = std::ranges::find(specs, index, &StreamSpec::index);
    if (spec == specs.end()) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;  // a stream the kit does not run
    }
    if (spec->format_word == format) {
        return atdecc::AEM_STATUS_SUCCESS;
    }
    // The stream's kind, at the kit's one media-clock rate (SET_SAMPLING_RATE
    // moves every stream to another): an audio stream's format changes, a
    // CRF's never.
    auto const updated = with_format(*spec, format);
    bool const audio = updated.format.kind == StreamKind::aaf || updated.format.kind == StreamKind::am824;
    if (!audio || updated.format.kind != spec->format.kind || updated.format.sample_rate_hz != sample_rate_) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    // Milan v1.2 Section 5.4.2.7.
    if (output ? output_streaming(index, steady_now_ns()) : input_running(index)) {
        return atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    }
    // ... and no mapped channel of the stream may go: an output's static
    // map is the model's (the generator lists no narrower format; this is
    // the backstop), an input's dynamic ones the controller removes first.
    if (output && updated.format.channels < output_static_map_channels(index)) {
        return atdecc::AEM_STATUS_BAD_ARGUMENTS;
    }
    if (!output) {
        bool lost = false;
        host_.components().aem_handler.dynamic_audio_maps().for_each(
            [&](uint16_t const port_type, uint16_t /*port_index*/, nanoavb::DynamicAudioMapping const& m) {
                lost = lost ||
                    (port_type == atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT && m.stream_index == index &&
                     m.stream_channel >= updated.format.channels);
            });
        if (lost) {
            return atdecc::AEM_STATUS_BAD_ARGUMENTS;
        }
    }
    if (!on_stream_format_changed_) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    // IEEE 802.1Q-2022 Clause 34.3.1: class A's share of the link. Milan v1.2 Section
    // 5.4.2.7 names no status for it; NO_RESOURCES says what is short.
    if (output && !talkers_fit(std::array{RetimedFormat{.type = type, .index = index, .word = format}})) {
        return atdecc::AEM_STATUS_NO_RESOURCES;
    }
    // The stream path first (it may refuse the format; no slot before
    // start(), which opens it with the spec), then the entity's data plane;
    // either refusing leaves both as they were.
    auto const original = *spec;
    if (auto const reshaped = reshape_stream(output, updated); !reshaped && reshaped.error() != std::errc::no_such_device) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    if (auto const status = on_stream_format_changed_(type, index, updated.format); status != atdecc::AEM_STATUS_SUCCESS) {
        (void)reshape_stream(output, original);
        return status;
    }
    *spec = updated;
    host_.ctl_log().status(
        "aem: {} stream {} format {:016x} -> {:016x}",
        output ? logging::lit("talker") : logging::lit("listener"),
        index,
        original.format_word,
        format);
    if (output && declarations_.declared(index)) {
        update_talker_declarations(steady_now_ns(), true);  // its TSpec
    }
    return atdecc::AEM_STATUS_SUCCESS;
}

auto AvbEntityKit::retimed_formats(uint32_t const rate) const -> StatusValue<RetimedFormats>
{
    RetimedFormats out{};
    for (auto const type : {DESCRIPTOR_STREAM_OUTPUT, DESCRIPTOR_STREAM_INPUT}) {
        for (auto const& spec : type == DESCRIPTOR_STREAM_OUTPUT ? talker_specs_ : listener_specs_) {
            if (spec.format.kind == StreamKind::crf) {
                continue;  // its format stays
            }
            auto const word = aaf_format_at_rate(spec.format_word, rate);
            ieee::Eui64 value{};
            if (word) {
                value.from_uint64(*word);
            }
            if (!word ||
                !storage_handler_.stream_format_listed(
                    {.configuration_index = 0, .descriptor_type = type, .descriptor_index = spec.index}, value)) {
                return failure(std::errc::not_supported);
            }
            (void)out.try_push_back({.type = type, .index = spec.index, .word = *word});
        }
    }
    return out;
}

auto AvbEntityKit::talkers_fit(std::span<RetimedFormat const> const changed) const noexcept -> bool
{
    auto const kbps = [](StreamSpec const& s) {
        return uint64_t{stream_bandwidth_kbps(talker_tspec(s), CLASS_A_INTERVALS_PER_SEC)};
    };
    uint64_t before = 0;
    uint64_t after = 0;
    for (auto const& spec : talker_specs_) {
        auto const change = std::ranges::find_if(
            changed, [&spec](RetimedFormat const& r) { return r.type == DESCRIPTOR_STREAM_OUTPUT && r.index == spec.index; });
        before += kbps(spec);
        after += change == changed.end() ? kbps(spec) : kbps(with_format(spec, change->word));
    }
    return after <= before || after <= static_cast<uint64_t>(sr_budget_kbps(link_mbps_ * 1000U));
}

auto AvbEntityKit::change_sampling_rate(uint16_t const audio_unit, uint32_t const rate) -> uint8_t
{
    if (rate == sample_rate_) {
        return atdecc::AEM_STATUS_SUCCESS;
    }
    if (audio_unit != 0) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;  // the kit's one media clock is AUDIO_UNIT 0's
    }
    // Every audio stream follows: its current format at the new rate must be
    // one it lists (an AM824 stream cannot be re-timed).
    auto const retimed = retimed_formats(rate);
    if (!retimed) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    // Each re-timing is a SET_STREAM_FORMAT, refused on a bound input or a
    // streaming output (Milan v1.2 Section 5.4.2.7); the CRF output's format
    // stays, but its talker is re-clocked with the rest.
    int64_t const now_ns = steady_now_ns();
    for (auto const& spec : listener_specs_) {
        if (input_running(spec.index)) {
            return atdecc::AEM_STATUS_STREAM_IS_RUNNING;
        }
    }
    for (auto const& spec : talker_specs_) {
        if (output_streaming(spec.index, now_ns)) {
            return atdecc::AEM_STATUS_STREAM_IS_RUNNING;
        }
    }
    if (!on_sampling_rate_changed_) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    if (!talkers_fit(*retimed)) {
        return atdecc::AEM_STATUS_NO_RESOURCES;  // as each SET_STREAM_FORMAT would be
    }
    // What a refusal restores exactly: the rate, the specs, the runtime formats.
    uint32_t const before = sample_rate_;
    auto const talkers_before = talker_specs_;
    auto const listeners_before = listener_specs_;
    auto const notifications_before = format_notifications_;
    if (auto const status = on_sampling_rate_changed_(rate); status != atdecc::AEM_STATUS_SUCCESS) {
        // Exactly as before, whether the hook left the new rate applied or
        // re-timed back itself (restore_streams touches only what differs),
        // and nothing changed after all: no notifications.
        restore_streams(before, talkers_before, listeners_before);
        format_notifications_ = notifications_before;
        return status;
    }
    if (sample_rate_ != rate && !apply_sampling_rate(rate)) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;  // cannot be: checked above
    }
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::set_streams_rate(uint32_t const rate)
{
    sample_rate_ = rate;
    talker_->set_sample_rate(rate);
    if (listener_ != nullptr) {
        listener_->set_sample_rate(rate);
    }
}

void AvbEntityKit::restore_streams(uint32_t const rate, StreamSpecs const& talkers, StreamSpecs const& listeners)
{
    set_streams_rate(rate);
    bool declared = false;
    for (auto const type : {DESCRIPTOR_STREAM_OUTPUT, DESCRIPTOR_STREAM_INPUT}) {
        bool const output = type == DESCRIPTOR_STREAM_OUTPUT;
        auto& specs = output ? talker_specs_ : listener_specs_;
        for (auto const& saved : output ? talkers : listeners) {
            auto* const spec = std::ranges::find(specs, saved.index, &StreamSpec::index);
            if (spec == specs.end() || spec->format_word == saved.format_word) {
                continue;
            }
            ieee::Eui64 value{};
            value.from_uint64(saved.format_word);
            (void)storage_handler_.set_runtime_stream_format(
                {.configuration_index = 0, .descriptor_type = type, .descriptor_index = saved.index}, value);
            *spec = saved;
            (void)reshape_stream(output, saved);
            declared = declared || (output && declarations_.declared(saved.index));
        }
    }
    if (declared) {
        update_talker_declarations(steady_now_ns(), true);
    }
}

auto AvbEntityKit::apply_sampling_rate(uint32_t const rate) -> bool
{
    if (rate == sample_rate_) {
        return true;
    }
    // All or nothing: every stream's format at the new rate is checked first.
    auto const retimed = retimed_formats(rate);
    if (!retimed) {
        host_.ctl_log().warning("aem: sampling rate {} Hz: a stream lists no format at it; nothing changed", rate);
        return false;
    }
    uint32_t const before = sample_rate_;
    set_streams_rate(rate);
    bool declared = false;
    for (auto const& [type, index, word] : *retimed) {
        bool const output = type == DESCRIPTOR_STREAM_OUTPUT;
        auto& specs = output ? talker_specs_ : listener_specs_;
        auto* const spec = std::ranges::find(specs, index, &StreamSpec::index);
        ieee::Eui64 value{};
        value.from_uint64(word);
        (void)storage_handler_.set_runtime_stream_format(
            {.configuration_index = 0, .descriptor_type = type, .descriptor_index = index}, value);  // listed: checked
        *spec = with_format(*spec, word);
        if (auto const reshaped = reshape_stream(output, *spec); !reshaped && reshaped.error() != std::errc::no_such_device) {
            host_.ctl_log().warning(  // cannot be: the format is a listed AAF one at a rate AAF codes
                "aem: {} stream {}: the stream path refused {:016x} (error {})",
                output ? logging::lit("talker") : logging::lit("listener"),
                index,
                word,
                reshaped.error().value());
        }
        declared = declared || (output && declarations_.declared(index));
        if (std::ranges::find(format_notifications_, std::pair{type, index}) == format_notifications_.end()) {
            (void)format_notifications_.try_push_back({type, index});
        }
    }
    host_.ctl_log().status("aem: sampling rate {} -> {} Hz: {} stream format(s) re-timed", before, rate, retimed->size());
    if (declared) {
        update_talker_declarations(steady_now_ns(), true);  // their TSpecs
    }
    return true;
}

auto AvbEntityKit::request_sampling_rate(uint32_t const rate) -> uint8_t
{
    auto& aem = host_.components().aem_handler;
    if (aem.is_locked() || aem.is_acquired()) {
        return atdecc::AEM_STATUS_ENTITY_LOCKED;
    }
    // SET_SAMPLING_RATE on AUDIO_UNIT 0: descriptor type, index, sampling rate.
    std::array<uint8_t, 8> const body{
        static_cast<uint8_t>(atdecc::aem::DESCRIPTOR_AUDIO_UNIT >> 8U),
        static_cast<uint8_t>(atdecc::aem::DESCRIPTOR_AUDIO_UNIT & 0xFFU),
        0,
        0,
        static_cast<uint8_t>(rate >> 24U),
        static_cast<uint8_t>(rate >> 16U),
        static_cast<uint8_t>(rate >> 8U),
        static_cast<uint8_t>(rate)};
    return aem.apply_local_descriptor_value(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, body);
}

auto AvbEntityKit::request_entity_name(std::string_view const name) -> uint8_t
{
    auto& aem = host_.components().aem_handler;
    if (aem.is_locked() || aem.is_acquired()) {
        return atdecc::AEM_STATUS_ENTITY_LOCKED;
    }
    if (name.size() > atdecc::aem::AtdeccString::LENGTH) {
        return atdecc::AEM_STATUS_BAD_ARGUMENTS;
    }
    // SET_NAME of the ENTITY's entity_name: ENTITY 0, name_index 0, configuration 0, the name.
    std::array<uint8_t, 8 + atdecc::aem::AtdeccString::LENGTH> body{};
    std::ranges::copy(name, body.begin() + 8);
    return aem.apply_local_name(body);
}

void AvbEntityKit::flush_format_notifications()
{
    auto& aem = host_.components().aem_handler;
    for (auto const& [type, index] : format_notifications_) {
        auto const format = storage_handler_.current_stream_format(
            {.configuration_index = 0, .descriptor_type = type, .descriptor_index = index});
        if (!format) {
            continue;
        }
        // As if a controller had sent the SET_STREAM_FORMAT (Milan v1.2 Section
        // 5.4.5.2): its response's body, descriptor type, index and stream format.
        std::array<uint8_t, 12> body{
            static_cast<uint8_t>(type >> 8U), static_cast<uint8_t>(type), static_cast<uint8_t>(index >> 8U), static_cast<uint8_t>(index)};
        span_store(std::span<uint8_t>{body}.subspan(4, 8), *format);
        aem.emit_unsolicited(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, body);
    }
    format_notifications_.clear();
}

auto AvbEntityKit::control_changed(uint16_t const control_index, std::span<uint8_t const> const value) -> uint8_t
{
    auto const bound = std::ranges::find_if(control_bindings_, [control_index](ControlBinding const& binding) {
        return binding.resolved && binding.control_index == control_index && binding.fn;
    });
    uint8_t const status = bound != control_bindings_.end() ? bound->fn(value) : atdecc::AEM_STATUS_SUCCESS;
    // The value is the control's once this returns SUCCESS: a kept control's is saved at the pacer's next turn.
    if (status == atdecc::AEM_STATUS_SUCCESS && std::ranges::contains(kept_controls_, control_index)) {
        control_values_pacer_.note_change();
    }
    return status;
}

void AvbEntityKit::keep_control_value(uint32_t const symbol_code)
{
    auto const entry = host_.descriptor_for_symbol(symbol_code);
    bool const a_control = entry.has_value() && entry->descriptor_type == atdecc::aem::DESCRIPTOR_CONTROL;
    if (a_control && !std::ranges::contains(kept_controls_, entry->descriptor_index.get())) {
        (void)kept_controls_.try_push_back(entry->descriptor_index.get());
    }
}

void AvbEntityKit::save_control_values_if_due(int64_t const now_ns)
{
    if (control_values_pacer_.take_due(now_ns)) {
        save_control_values();
    }
}

void AvbEntityKit::save_control_values()
{
    auto const path = state_kind_file(entity_state_file::CONTROL_VALUES, true);
    if (path.empty()) {
        return;
    }
    // Each kept control a controller has set; one nobody set has its model's values and no line.
    SavedControlValues values{};
    for (uint16_t const index : kept_controls_) {
        SavedControlValue one{.control = index, .value = {}};
        std::ranges::copy(storage_handler_.set_control_values(index), std::back_inserter(one.value));
        (void)values.try_push_back(one);
    }
    if (auto const saved = avb_entity::save_control_values(path, values); !saved) {
        host_.ctl_log().error("state: the control values were not saved (error {})", saved.error().value());
    }
}

void AvbEntityKit::restore_control_values()
{
    auto const path = state_kind_file(entity_state_file::CONTROL_VALUES, false);
    auto const saved = path.empty() ? success(SavedControlValues{}) : load_control_values(path);
    if (!saved) {
        host_.ctl_log().error(
            "state: the saved control values could not be read (error {}); the model's are used", saved.error().value());
        return;
    }
    for (auto const& one : *saved) {
        restore_control_value(one);
    }
    // Putting the values back was no change of them: nothing waits to be saved.
    control_values_pacer_.reset();
}

void AvbEntityKit::restore_control_value(SavedControlValue const& saved)
{
    // A value saved for a control the entity no longer keeps is left where it is: the control has its model's.
    if (!std::ranges::contains(kept_controls_, saved.control)) {
        return;
    }
    uint8_t const status =
        storage_handler_.restore_control_values(saved.control, std::span<uint8_t const>{saved.value.data(), saved.value.size()});
    if (status != atdecc::AEM_STATUS_SUCCESS) {
        host_.ctl_log().status(
            "state: the saved value of CONTROL {} was not put back (status {}); it has its model's", saved.control, status);
    }
}

auto AvbEntityKit::control_of_symbol(uint32_t const symbol_code) const -> std::optional<uint16_t>
{
    auto const entry = host_.descriptor_for_symbol(symbol_code);
    bool const a_control = entry.has_value() && entry->descriptor_type == atdecc::aem::DESCRIPTOR_CONTROL;
    return a_control ? std::optional<uint16_t>{entry->descriptor_index.get()} : std::nullopt;
}

auto AvbEntityKit::publish_control_value(uint32_t const symbol_code, std::span<uint8_t const> const value) -> bool
{
    auto const control = control_of_symbol(symbol_code);
    return control.has_value() && publish_measured(*control, value);
}

auto AvbEntityKit::publish_measured(uint16_t const control_index, std::span<uint8_t const> const value) -> bool
{
    using Measured = nanoavb::DescriptorStorageHandler::Measured;
    auto const measured = storage_handler_.set_measured_control_values(control_index, value);
    if (measured == Measured::changed) {
        tell_measured_control(control_index, value);
    }
    return measured != Measured::refused;
}

void AvbEntityKit::tell_measured_control(uint16_t const control_index, std::span<uint8_t const> const value)
{
    // IEEE 1722.1-2021 7.5.2: "If the object, such as a CONTROL, is read only then the GET version of
    // the response is sent." The body is a GET_CONTROL response's: the control, then its values.
    atdecc::aem::AemControlPayloadHeader const header{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CONTROL, .descriptor_index = control_index};
    sg14::inplace_vector<uint8_t, atdecc::aem::AemControlPayloadHeader::LENGTH + MAX_SAVED_CONTROL_VALUE_OCTETS> body(
        atdecc::aem::AemControlPayloadHeader::LENGTH);
    span_store(std::span<uint8_t>{body.data(), body.size()}, header);
    std::ranges::copy(value.first(std::min(value.size(), MAX_SAVED_CONTROL_VALUE_OCTETS)), std::back_inserter(body));
    host_.components().aem_handler.emit_unsolicited(
        atdecc::AEM_COMMAND_GET_CONTROL, std::span<uint8_t const>{body.data(), body.size()});
}

auto AvbEntityKit::current_readings(uint16_t const control_index) const -> Readings
{
    Readings readings(MAX_SAVED_CONTROL_VALUE_OCTETS);
    readings.resize(storage_handler_.current_control_values(control_index, std::span<uint8_t>{readings.data(), readings.size()}));
    return readings;
}

void AvbEntityKit::put_reading(Readings& readings, size_t const item, int16_t const value)
{
    span_store(
        std::span<uint8_t>{readings.data(), readings.size()}.subspan(item * READING_ITEM_OCTETS, READING_ITEM_OCTETS),
        atdecc::doublet_t{static_cast<uint16_t>(value)});
}

void AvbEntityKit::publish_readings(uint16_t const control_index, Readings const& readings, bool const every_item_read)
{
    // The u bit first, so that a controller that reads the descriptor on hearing of the values finds
    // it as it is now. An item that was not read keeps the number it had, and the bit is what says
    // not to trust it: no number is set aside to mean "not known".
    storage_handler_.set_control_values_unknown(control_index, !every_item_read);
    // What the store refuses is logged nowhere: reading_control() took the control for one of INT16
    // items, and the items written here are the ones read from it.
    (void)publish_measured(control_index, std::span<uint8_t const>{readings.data(), readings.size()});
}

void AvbEntityKit::poll_host_sensors(int64_t const now_ns)
{
    if (next_host_sensor_poll_ns_.has_value() && now_ns < *next_host_sensor_poll_ns_) {
        return;
    }
    if (!next_host_sensor_poll_ns_.has_value()) {
        find_host_sensor_controls();
    }
    next_host_sensor_poll_ns_ = now_ns + (int64_t{config_.sensors_period_ms} * 1'000'000);
    publish_temperatures();
    publish_cpu_usage();
}

void AvbEntityKit::find_host_sensor_controls()
{
    host_sensors_.temperature = reading_control(TEMPERATURE_SYMBOL);
    host_sensors_.cpu_usage = reading_control(CPU_USAGE_SYMBOL);
    host_sensors_.temperature_sensors = sensor_names(config_.sensors_temperatures);
}

auto AvbEntityKit::reading_control(std::string_view const symbol) const -> std::optional<ReadingControl>
{
    auto const control = control_of_symbol(symbol_code(symbol));
    auto const type = control.has_value() ? storage_handler_.control_value_type(*control) : std::nullopt;
    if (!type.has_value() || !shows_readings(*type)) {
        return std::nullopt;
    }
    // The scale is the control's own: a model whose items are tenths says so in their units, and one
    // that says nothing of a power of ten holds whole kelvin or whole percent.
    auto const units = storage_handler_.control_value_units(*control, 0);
    return ReadingControl{.index = *control, .multiplier = units.has_value() ? units->signed_multiplier() : int8_t{0}};
}

void AvbEntityKit::publish_temperatures()
{
    // The sensors are read for a model that has the control, and for no other.
    if (!host_sensors_.temperature.has_value()) {
        return;
    }
    auto const& control = *host_sensors_.temperature;
    auto readings = current_readings(control.index);
    size_t const read = take_temperatures(readings, control.multiplier);
    publish_readings(control.index, readings, read == readings.size() / READING_ITEM_OCTETS);
}

auto AvbEntityKit::take_temperatures(Readings& readings, int8_t const multiplier) const -> size_t
{
    // The control has an item for each sensor the configuration names, in its order. Fewer items
    // than names shows the first sensors. An item no sensor is named for, like one whose sensor the
    // host lacks or that holds no temperature now, is not read: it keeps the number it had.
    size_t const items = std::min(readings.size() / READING_ITEM_OCTETS, host_sensors_.temperature_sensors.size());
    size_t read = 0;
    for (size_t item = 0; item < items; ++item) {
        auto const millikelvin = read_hwmon_temperature_millikelvin(config_.sensors_hwmon, host_sensors_.temperature_sensors[item]);
        if (millikelvin.has_value()) {
            put_reading(readings, item, reading_item(*millikelvin, multiplier));
            ++read;
        }
    }
    return read;
}

void AvbEntityKit::publish_cpu_usage()
{
    if (!host_sensors_.cpu_usage.has_value()) {
        return;
    }
    auto const& control = *host_sensors_.cpu_usage;
    auto const now = read_cpu_times(config_.sensors_cpu_times);
    auto readings = current_readings(control.index);
    size_t const read = take_cpu_usages(readings, std::exchange(host_sensors_.cpu_times, now), now, control.multiplier);
    publish_readings(control.index, readings, read == readings.size() / READING_ITEM_OCTETS);
}

auto AvbEntityKit::take_cpu_usages(
    Readings& readings, CpuTimesByNumber const& before, CpuTimesByNumber const& now, int8_t const multiplier) -> size_t
{
    // Item n is cpu<n>: a control with fewer items than the host has CPUs shows the first of them,
    // and an item with no CPU behind it is not read.
    size_t read = 0;
    for (size_t cpu = 0; cpu < std::min(readings.size() / READING_ITEM_OCTETS, now.size()); ++cpu) {
        // The first reading of a CPU has none before it to measure from: its usage is known from the
        // second on. A CPU that is offline keeps the figure it had, and is not read.
        bool const both = before[cpu].has_value() && now[cpu].has_value();
        auto const usage = both ? cpu_usage_millipercent(*before[cpu], *now[cpu]) : std::nullopt;
        if (usage.has_value()) {
            put_reading(readings, cpu, reading_item(*usage, multiplier));
            ++read;
        }
    }
    return read;
}

void AvbEntityKit::on_control_symbol(uint32_t const symbol_code, ControlChangedFn fn)
{
    ControlBinding binding{};
    binding.symbol = symbol_code;
    binding.fn = std::move(fn);
    if (auto const entry = host_.descriptor_for_symbol(symbol_code);
        entry.has_value() && entry->descriptor_type == atdecc::aem::DESCRIPTOR_CONTROL) {
        binding.control_index = entry->descriptor_index;
        binding.resolved = true;
    }
    for (auto& existing : control_bindings_) {
        if (existing.symbol == symbol_code) {
            existing = std::move(binding);
            return;
        }
    }
    if (control_bindings_.size() < MAX_CONTROL_BINDINGS) {
        control_bindings_.push_back(std::move(binding));
    }
}

auto AvbEntityKit::talker_kind_of(uint16_t const index) const noexcept -> StreamKind
{
    for (auto const& spec : talker_specs_) {
        if (spec.index == index) {
            return spec.format.kind;
        }
    }
    return StreamKind::other;
}

void AvbEntityKit::follow_domain(uint16_t const avb_interface, DomainInfo const& domain, TimePoint const now)
{
    // Milan v1.3 4.2.7.2.1: the Class A Domain registered from the wire has
    // replaced ours, or a startup or Link Up has brought the configured one
    // back, and the SRP handler has re-declared it. MVRP follows the VLAN,
    // the streams move (move_talker_streams_to), and the registered
    // controllers hear the new mapping (GET_AVB_INFO, Table 5.20). All of it
    // on the interface whose Domain it is.
    if (uint16_t const old_vlan = current_vlan_id(avb_interface); domain.sr_class_vid != old_vlan) {
        host_.components().mvrp(avb_interface).withdraw_vlan(old_vlan, now);
        host_.register_vlan(avb_interface, domain.sr_class_vid, now);
    }
    move_talker_streams_to(domain, now);
#if defined(__linux__)
    listener_vlan_.follow(domain.sr_class_vid);  // past the NIC's receive VLAN filter
#endif
    (void)host_.components().aem_handler.notify_avb_info_changed(0);
    host_.ctl_log().status(
        "msrp: the Class A domain in force on interface {}: priority {} vlan {} ({})",
        avb_interface,
        domain.sr_class_priority,
        domain.sr_class_vid,
        active_vlan_ids_.at(avb_interface) == 0 && domain.sr_class_priority == 3 ? logging::lit("configured")
                                                                                 : logging::lit("adopted from the wire"));
}

void AvbEntityKit::move_talker_streams_to(uint16_t const avb_interface, DomainInfo const& domain, TimePoint const now)
{
    // The stream frames take the new VLAN and priority at once; ACMP's
    // picture of each stream (what a TX_RESPONSE and GET_STREAM_INFO carry)
    // moves with them; and each Talker Advertise is declared again with the
    // new VLAN and priority, the participant leaving its old value first
    // (IEEE 802.1Q 10.7). A host not yet advertising declares them when it
    // does, from the same picture (make_talker_srp_info).
    active_vlan_ids_.at(avb_interface) = domain.sr_class_vid == config_.vlan_id ? 0 : domain.sr_class_vid;
    talker_->set_vlan_on(avb_interface, domain.sr_class_vid, domain.sr_class_priority);
    for (auto const& spec : talker_specs_) {
        if (auto const stream = host_.components().talker_stream(spec.index);
            stream.has_value() && spec.avb_interface_index == avb_interface) {
            // Taken: the stream was read from this index a line above, so it has its slot.
            (void)host_.components().configure_talker_stream(
                spec.index, stream->stream_id, stream->stream_dest_mac, domain.sr_class_vid);
        }
    }
    advertise_talker_streams(now);
}

auto AvbEntityKit::current_vlan_id(uint16_t const avb_interface) const noexcept -> uint16_t
{
    auto const adopted = active_vlan_ids_.at(std::min<size_t>(avb_interface, active_vlan_ids_.size() - 1U));
    return adopted != 0 ? adopted : config_.vlan_id;
}

auto AvbEntityKit::admitted_talker_streams(int64_t const now_ns) const noexcept -> AdmittedStreams
{
    AdmittedStreams admitted{};
    for (auto const& spec : talker_specs_) {
        if (gate_.admitted(spec.index, now_ns)) {
            (void)admitted.try_push_back(spec.index);
        }
    }
    return admitted;
}

void AvbEntityKit::note_admission(int64_t const now_ns)
{
    update_output_streaming(now_ns);
    auto admitted = admitted_talker_streams(now_ns);
    if (std::ranges::equal(admitted, admitted_)) {
        return;
    }
    admitted_ = admitted;
    if (on_admission_changed_) {
        on_admission_changed_(std::span<uint16_t const>{admitted_.data(), admitted_.size()});
    }
}

void AvbEntityKit::update_output_streaming(int64_t const now_ns)
{
    if (talker_ == nullptr) {
        return;
    }
    for (auto const& spec : talker_specs_) {
        bool const on = talker_should_transmit(spec.index, realtime::MonotonicRawClock::from_ns(now_ns));
        if (output_counters_[spec.index].set_streaming(on, talker_stream_totals(*talker_, spec.index))) {
            (void)host_.components().aem_handler.notify_counters_changed(DESCRIPTOR_STREAM_OUTPUT, spec.index);
        }
    }
}

void AvbEntityKit::poll_counters(int64_t const now_ns)
{
    if (next_counters_fold_ns_.has_value() && now_ns < *next_counters_fold_ns_) {
        return;
    }
    bool const first = !next_counters_fold_ns_.has_value();
    next_counters_fold_ns_ = now_ns + COUNTERS_INTERVAL_NS;
    if (first) {
        return;  // the first interval starts now
    }
    auto& aem = host_.components().aem_handler;
    if (talker_ != nullptr) {
        for (auto const& spec : talker_specs_) {
            if (output_counters_[spec.index].fold(talker_stream_totals(*talker_, spec.index))) {
                (void)aem.notify_counters_changed(DESCRIPTOR_STREAM_OUTPUT, spec.index);
            }
        }
    }
    if (listener_ != nullptr) {
        for (auto const& spec : listener_specs_) {
            if (listener_->fold_input_counters(spec.index)) {
                (void)aem.notify_counters_changed(DESCRIPTOR_STREAM_INPUT, spec.index);
            }
        }
    }
}

void AvbEntityKit::note_listener_ready(nanoavb::StreamId const& stream_id, bool const ready, int64_t const now_ns)
{
    auto const idx = talker_index_of(stream_id);
    // Only a declared stream streams (Milan v1.2 Section 5.3.7.3): a Listener
    // registered for a withdrawn stream opens nothing; re-declaring re-learns it.
    if (!idx || declarations_.declared(*idx)) {
        gate_.note_listener_ready(stream_id, ready, now_ns);
    }
    // Any Listener registration keeps the stream declared (Section 4.3.3.1),
    // and GET_STREAM_INFO reports REGISTERING / REGISTERING_FAILED.
    if (idx && refresh_talker_listener(*idx, now_ns)) {
        bool const was_declared = declarations_.declared(*idx);
        update_talker_declarations(now_ns);
        if (declarations_.declared(*idx) == was_declared) {
            notify_talker_stream_info(*idx);  // else the (un)declaration notified
        }
    }
    note_admission(now_ns);
}

auto AvbEntityKit::is_talker_index(uint16_t const idx) const noexcept -> bool
{
    return std::ranges::any_of(talker_specs_, [idx](StreamSpec const& spec) { return spec.index == idx; });
}

auto AvbEntityKit::talker_index_of(nanoavb::StreamId const& stream_id) const noexcept -> std::optional<uint16_t>
{
    uint64_t const sid = stream_id.to_uint64();
    for (auto const& spec : talker_specs_) {
        if (auto const* s = host_.components().acmp_talker.get_stream(spec.index);
            s != nullptr && s->stream_id.to_uint64() == sid) {
            return spec.index;
        }
    }
    return std::nullopt;
}

auto AvbEntityKit::refresh_talker_listener(uint16_t const idx, int64_t const now_ns) -> bool
{
    if (idx >= talker_listener_.size()) {
        return false;
    }
    auto const* s = host_.components().acmp_talker.get_stream(idx);
    if (s == nullptr) {
        return false;
    }
    statusbar::tsn::StreamId sid{};
    (void)statusbar::tsn::load_unchecked(s->stream_id.span(), &sid);
    auto const listener = host_.components().msrp_handler.registered_listener(sid);
    bool const changed = listener != talker_listener_[idx];
    talker_listener_[idx] = listener;
    declarations_.note_listener_registered(idx, listener != srp::msrp::ListenerDeclaration::Ignore, now_ns);
    return changed;
}

void AvbEntityKit::notify_talker_stream_info(uint16_t const idx)
{
    (void)host_.components().aem_handler.notify_stream_info_changed(DESCRIPTOR_STREAM_OUTPUT, idx);
}

void AvbEntityKit::note_talker_probe(uint16_t const idx, int64_t const now_ns)
{
    if (!is_talker_index(idx)) {
        return;
    }
    if (!declarations_.probe_window_open(idx, now_ns)) {
        host_.ctl_log().status(
            "acmp: talker stream {} ({}) probed (PROBE_TX): Talker Advertise wanted for 15 s",
            idx,
            logging::static_str(stream_kind_name(talker_kind_of(idx))));
    }
    declarations_.note_probe(idx, now_ns);
    update_talker_declarations(now_ns);
}

void AvbEntityKit::note_talker_addresses(bool const valid, int64_t const now_ns)
{
    std::array<bool, MAX_ENTITY_STREAMS> was_declared{};
    for (auto const& spec : talker_specs_) {
        declarations_.note_address_valid(spec.index, valid);
        was_declared[spec.index] = declarations_.declared(spec.index);
    }
    update_talker_declarations(now_ns);
    // The destination address changed: notify the streams whose declaration
    // did not (that notified already).
    for (auto const& spec : talker_specs_) {
        if (declarations_.declared(spec.index) == was_declared[spec.index]) {
            notify_talker_stream_info(spec.index);
        }
    }
}

void AvbEntityKit::update_talker_declarations(int64_t const now_ns, bool const refresh)
{
    // MSRP calls back on the reactor; a nested evaluation would act on the
    // table the outer one is walking: it is noted, and the outer one runs
    // again once its pass is done.
    if (updating_declarations_) {
        declarations_pending_ = true;
        declarations_pending_refresh_ = declarations_pending_refresh_ || refresh;
        return;
    }
    updating_declarations_ = true;
    run_talker_declarations(now_ns, refresh);
    for (int pass = 0; declarations_pending_ && pass < 4; ++pass) {
        bool const again_refresh = declarations_pending_refresh_;
        declarations_pending_ = false;
        declarations_pending_refresh_ = false;
        run_talker_declarations(now_ns, again_refresh);
    }
    declarations_pending_ = false;
    declarations_pending_refresh_ = false;
    updating_declarations_ = false;
    declaration_deadline_ns_ = declarations_.next_deadline(now_ns);
    note_admission(now_ns);
}

void AvbEntityKit::run_talker_declarations(int64_t const now_ns, bool const refresh)
{
    using Action = TalkerDeclarations::Action;
    auto& msrp = host_.components().msrp_handler;
    TimePoint const time = sm::Clock::now();
    for (auto const& spec : talker_specs_) {
        auto const info = make_talker_srp_info(spec);
        TalkerDeclarations::Params params{.dest_mac = info.dest_address, .vlan_id = info.vlan_id};
        if (auto const* s = host_.components().acmp_talker.get_stream(spec.index); s != nullptr) {
            params.stream_id = s->stream_id;
        }
        bool const was_declared = declarations_.declared(spec.index);
        switch (declarations_.evaluate(spec.index, now_ns, params, refresh)) {
            case Action::declare: {
                if (auto result = msrp.talker_advertise(info, time); !result) {
                    host_.ctl_log().warning(
                        "msrp: talker_advertise (stream {}) failed: errno {}", spec.index, result.error().value());
                    break;
                }
                declarations_.note_declared(spec.index, params);
                // Re-learn the gate from the live registration: a withdraw forgot it,
                // and a registration that stayed raises no fresh MSRP event.
                gate_.note_listener_ready(info.stream_id, msrp.listener_permit_debug(info.stream_id).permits, now_ns);
                (void)refresh_talker_listener(spec.index, now_ns);
                if (!was_declared) {
                    host_.ctl_log().status(
                        "msrp: talker stream {} ({}) Talker Advertise declared",
                        spec.index,
                        logging::static_str(stream_kind_name(spec.format.kind)));
                    notify_talker_stream_info(spec.index);
                }
                break;
            }
            case Action::withdraw:
                (void)msrp.talker_withdraw(info.stream_id, time);
                declarations_.note_withdrawn(spec.index, now_ns);
                // No Talker Advertise, no streaming (Milan v1.2 5.3.7.3).
                gate_.note_talker_withdrawn(spec.index);
                host_.ctl_log().status(
                    "msrp: talker stream {} ({}) Talker Advertise withdrawn",
                    spec.index,
                    logging::static_str(stream_kind_name(spec.format.kind)));
                notify_talker_stream_info(spec.index);
                break;
            case Action::none:
            default:
                break;
        }
    }
}

void AvbEntityKit::withdraw_talker_streams(TimePoint const time)
{
    for (auto const& spec : talker_specs_) {
        (void)host_.components().msrp_handler.talker_withdraw(make_talker_srp_info(spec).stream_id, time);
    }
    int64_t const now_ns = steady_now_ns();
    bool any = false;
    for (auto const& spec : talker_specs_) {
        any = any || declarations_.declared(spec.index);
    }
    declarations_.set_active(false);
    declarations_.note_all_withdrawn(now_ns);
    declaration_deadline_ns_ = declarations_.next_deadline(now_ns);
    // No Talker Advertise, no streaming (Milan 1.2 5.3.7.3): close every
    // stream now, without the grace window.
    gate_.note_talker_withdrawn();
    note_admission(now_ns);
    if (any) {
        for (auto const& spec : talker_specs_) {
            notify_talker_stream_info(spec.index);
        }
    }
}

void AvbEntityKit::wire_stream_callbacks()
{
    wire_srp_callbacks();
    wire_acmp_callbacks();
    wire_aem_stream_callbacks();
}

void AvbEntityKit::wire_srp_callbacks()
{
    // MSRP reservations for the talker streams. The host declares the SR class
    // domain before calling these, then advertises/withdraws on the MSRP cycle.
    host_.set_advertise_streams([this](TimePoint time) { advertise_talker_streams(time); });
    host_.set_withdraw_streams([this](TimePoint time) { withdraw_talker_streams(time); });
    // The transmit gate tracks the MSRP listener declarations against our talker
    // streams; that alone admits a stream (docs/AVB_ENTITY_KIT.md).
    host_.set_on_listener_ready(
        [this](nanoavb::StreamId const& stream_id, bool ready) { note_listener_ready(stream_id, ready, steady_now_ns()); });

    // ACMP: log talker connections (classic only: they no longer gate
    // anything); drive the listener (MSRP attach + mcast join) on listener
    // connect/disconnect.
    host_.components().acmp_talker.set_connection_callbacks(
        [this](uint16_t stream_index, ieee::Eui64 listener_entity_id, uint16_t listener_unique_id) {
            host_.ctl_log().status(
                "acmp: talker stream {} ({}) CONNECTED by listener {:012x} unique_id {}",
                stream_index,
                logging::static_str(stream_kind_name(talker_kind_of(stream_index))),
                listener_entity_id.to_uint64(),
                listener_unique_id);
        },
        [this](uint16_t stream_index, ieee::Eui64 listener_entity_id, uint16_t listener_unique_id) {
            host_.ctl_log().status(
                "acmp: talker stream {} ({}) DISCONNECTED by listener {:012x} unique_id {}",
                stream_index,
                logging::static_str(stream_kind_name(talker_kind_of(stream_index))),
                listener_entity_id.to_uint64(),
                listener_unique_id);
        });
    if (listener_ != nullptr) {
        // A connected (classic) or settled (Milan) input: the MSRP Listener
        // declaration, the multicast join and, for Milan, the stream's VID with
        // MVRP (Milan v1.2 Section 4.4.1).
        host_.components().acmp_listener.set_connection_callbacks(
            [this](uint16_t stream_index, ieee::Eui64 const& stream_id, ieee::Eui48 dest_mac, TimePoint now) {
                listener_->on_listener_connected(stream_index, stream_id, dest_mac, now);
                if (host_.components().profile.milan) {
                    if (auto const* s = host_.components().acmp_listener.get_stream(stream_index); s != nullptr) {
                        join_sink_vlan(s->stream_vlan_id, now);
                    }
                    refresh_sink_registration(stream_index);
                }
            },
            [this](uint16_t stream_index, TimePoint now) {
                if (auto const* s = host_.components().acmp_listener.get_stream(stream_index);
                    host_.components().profile.milan && s != nullptr && s->connected) {
                    leave_sink_vlan(s->stream_vlan_id, now);
                }
                // A classic disconnect is the controller's: no interruption.
                // (A Milan input unsettles for other reasons too; its unbind is
                // the sink's binding change.)
                listener_->on_listener_disconnected(stream_index, now);
                if (!host_.components().profile.milan) {
                    listener_->note_input_unbound(stream_index);
                }
            });
    }

void AvbEntityKit::wire_aem_stream_callbacks()
{
    // AECP GET_COUNTERS (STREAM_OUTPUT talker rate + STREAM_INPUT listener
    // health; ENTITY, AVB_INTERFACE and CLOCK_DOMAIN from the host) and GET_STREAM_INFO (talker stream identity, queried by a Milan
    // listener to verify the stream before sustaining a connection; listener
    // sink identity so a controller can read what an input is connected to).
    host_.components().aem_handler.set_get_counters(
        [this](uint16_t descriptor_type, uint16_t descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& counters) -> bool {
            bool const milan = host_.components().profile.milan;
            if (descriptor_type == DESCRIPTOR_STREAM_OUTPUT) {
                return is_talker_index(descriptor_index) &&
                    fill_talker_stream_counters(*talker_, descriptor_index, output_counters_[descriptor_index], milan, valid, counters);
            }
            if (descriptor_type == DESCRIPTOR_STREAM_INPUT && listener_ != nullptr) {
                // Classic keeps IEEE 1722.1's running totals.
                return milan ? listener_->fill_interval_stream_input_counters(descriptor_index, valid, counters)
                             : listener_->fill_stream_input_counters(descriptor_index, valid, counters);
            }
            return host_.fill_counters(descriptor_type, descriptor_index, valid, counters);
        });
    host_.components().aem_handler.set_get_stream_info(
        [this](
            uint16_t descriptor_type,
            uint16_t descriptor_index,
            atdecc::aem::AemStreamInfoPayload& out,
            atdecc::aem::AemStreamInfoMilanExtension& ext) -> bool {
            bool const milan = host_.components().profile.milan;
            bool filled = false;
            if (descriptor_type == DESCRIPTOR_STREAM_OUTPUT) {
                if (!is_talker_index(descriptor_index)) {
                    return false;
                }
                TalkerStreamStatus const status{
                    .milan = milan,
                    .declaring = declarations_.declared(descriptor_index),
                    .listener = talker_listener_[descriptor_index],
                    .presentation_offset_ns = presentation_offset_ns(descriptor_index),
                    .stopped = talker_->stream_stopped(descriptor_index)};
                filled = fill_talker_stream_info(host_, descriptor_index, status, out, ext);
            } else if (descriptor_type == DESCRIPTOR_STREAM_INPUT && listener_ != nullptr) {
                filled = milan ? fill_milan_listener_stream_info(host_, descriptor_index, out, ext)
                               : fill_listener_stream_info(host_, descriptor_index, out);
            }
            // The fills read the blob's authored format: the stream's current
            // one is the runtime format (a SET_STREAM_FORMAT, a rate change).
            if (filled) {
                if (auto const format = storage_handler_.current_stream_format(
                        {.configuration_index = 0, .descriptor_type = descriptor_type, .descriptor_index = descriptor_index})) {
                    span_copy(make_span(out.stream_format), format->span());
                }
            }
            return filled;
        });
    host_.components().aem_handler.set_presentation_offset_hooks(
        [this](uint16_t const idx) -> std::optional<uint32_t> {
            return is_talker_index(idx) ? std::optional<uint32_t>{presentation_offset_ns(idx)} : std::nullopt;
        },
        [this](uint16_t const idx, uint32_t const offset_ns) -> uint8_t { return change_presentation_offset(idx, offset_ns); });
}

auto AvbEntityKit::change_presentation_offset(uint16_t const idx, uint32_t const offset_ns) -> uint8_t
{
    auto const status = apply_pair_presentation_offset(idx, offset_ns);
    if (status == atdecc::AEM_STATUS_SUCCESS) {
        host_.ctl_log().status("aem: talker stream {} presentation offset {} ns", idx, offset_ns);
        // Milan v1.3 5.3.7.6: "The Presentation time offset shall be saved in a non-volatile memory".
        save_presentation_offsets();
    }
    return status;
}

auto AvbEntityKit::apply_pair_presentation_offset(uint16_t const idx, uint32_t const offset_ns) -> uint8_t
{
    // Milan v1.3 8.3.2.3.2: both streams of a redundant pair take the offset; the peer's is notified
    // after the response.
    auto const peer = redundant_peer_of(DESCRIPTOR_STREAM_OUTPUT, idx);
    auto const before = presentation_offset_ns(idx);
    if (auto const status = apply_presentation_offset(idx, offset_ns); status != atdecc::AEM_STATUS_SUCCESS || !peer) {
        return status;
    }
    if (auto const status = apply_presentation_offset(*peer, offset_ns); status != atdecc::AEM_STATUS_SUCCESS) {
        (void)apply_presentation_offset(idx, before);  // the first put back: no change to either
        return status;
    }
    host_.components().aem_handler.call_after_response([this, other = *peer] { notify_presentation_offset(other); });
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::notify_presentation_offset(uint16_t const idx)
{
    std::array<uint8_t, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH> body{};
    span_store(
        std::span{body},
        atdecc::aem::AemSetMaxTransitTimePayload{
            .descriptor_type = DESCRIPTOR_STREAM_OUTPUT, .descriptor_index = idx, .max_transit_time = presentation_offset_ns(idx)});
    host_.components().aem_handler.emit_unsolicited(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, body);
}

auto AvbEntityKit::apply_presentation_offset(uint16_t const idx, uint32_t const offset_ns) -> uint8_t
{
    auto const status =
        on_presentation_offset_changed_ ? on_presentation_offset_changed_(idx, offset_ns) : shift_presentation(idx, offset_ns);
    if (status == atdecc::AEM_STATUS_SUCCESS) {
        presentation_offsets_[idx] = offset_ns;  // the handler asks only for a talker's index
    }
    // The kit keeps no deferred offset to finish later: IN_PROGRESS is not an answer here.
    return status == atdecc::AEM_STATUS_IN_PROGRESS ? atdecc::AEM_STATUS_ENTITY_MISBEHAVING : status;
}

auto AvbEntityKit::shift_presentation(uint16_t const idx, uint32_t const offset_ns) -> uint8_t
{
    if (offset_ns > MAX_PRESENTATION_OFFSET_NS) {
        return atdecc::AEM_STATUS_BAD_ARGUMENTS;
    }
    // Milan v1.3 5.4.2.30: "If the STREAM_OUTPUT is streaming then the PAAD-AE shall refuse the
    // command with the STREAM_IS_RUNNING error code."
    if (std::ranges::contains(admitted_talker_streams(), idx)) {
        return atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    }
    auto const configured = static_cast<int64_t>(effective_presentation_offset_ns(config_));
    talker_->set_presentation_shift(idx, int64_t{offset_ns} - configured);
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::save_presentation_offsets()
{
    auto const path = state_kind_file(entity_state_file::MAX_TRANSIT_TIMES, true);
    if (path.empty()) {
        return;
    }
    SavedMaxTransitTimes times{};
    for (auto const& spec : talker_specs_) {
        if (presentation_offsets_[spec.index].has_value()) {
            (void)times.try_push_back({.stream_index = spec.index, .offset_ns = *presentation_offsets_[spec.index]});
        }
    }
    if (auto const saved = save_max_transit_times(path, times); !saved) {
        host_.ctl_log().error("state: the presentation time offsets were not saved (error {})", saved.error().value());
    }
}

void AvbEntityKit::restore_presentation_offsets()
{
    auto const path = state_kind_file(entity_state_file::MAX_TRANSIT_TIMES, false);
    auto const saved = path.empty() ? success(SavedMaxTransitTimes{}) : load_max_transit_times(path);
    if (!saved) {
        host_.ctl_log().error(
            "state: the saved presentation time offsets could not be read (error {}); the configured one is used",
            saved.error().value());
        return;
    }
    for (auto const& one : *saved) {
        bool const back = is_talker_index(one.stream_index) &&
            apply_presentation_offset(one.stream_index, one.offset_ns) == atdecc::AEM_STATUS_SUCCESS;
        host_.ctl_log().status(
            "state: talker stream {} presentation offset {} ns {}",
            one.stream_index,
            one.offset_ns,
            back ? logging::lit("back in force") : logging::lit("was saved and could not be put back in force"));
    }
}

auto AvbEntityKit::is_talker_index(uint16_t const idx) const noexcept -> bool
{
    return idx < MAX_ENTITY_STREAMS && std::ranges::any_of(talker_specs_, [idx](StreamSpec const& s) { return s.index == idx; });
}

auto AvbEntityKit::presentation_offset_ns(uint16_t const idx) const noexcept -> uint32_t
{
    if (!is_talker_index(idx)) {
        return 0;
    }
    auto const configured = std::min<uint64_t>(effective_presentation_offset_ns(config_), std::numeric_limits<uint32_t>::max());
    return presentation_offsets_[idx].value_or(static_cast<uint32_t>(configured));
}

auto AvbEntityKit::output_stream_info(uint16_t const index, atdecc::aem::AemStreamInfoPayload& out) -> bool
{
    // The latency field goes by the layout the response is sent in: the 48 octets of IEEE
    // 1722.1-2013 carry the presentation time offset, the 84 of IEEE 1722.1-2021 the latency the
    // Talker attribute declares (7.4.16.2; Milan v1.3 5.4.2.10.2: "the value the talker announces").
    auto const milan = milan_source_stream_info(index);
    uint64_t const latency = talker_latency_field(
        host_.components().aem_handler.stream_info_length(), talker_accumulated_latency_ns(), presentation_offset_ns(index));
    bool const filled = fill_talker_stream_info(host_, index, latency, talker_->stream_stopped(index), milan, out);
    // Milan v1.3 Table 5.9 leaves the address's validity open while nothing is declared; IEEE
    // 1722.1-2021 7.4.16.2 does not.
    if (filled && !milan.has_value() && !talker_addresses_valid(index)) {
        withhold_talker_address(out);
    }
    return filled;
}

auto AvbEntityKit::stream_info(uint16_t const type, uint16_t const index, atdecc::aem::AemStreamInfoPayload& out) -> bool
{
    bool filled = false;
    if (type == DESCRIPTOR_STREAM_OUTPUT) {
        filled = output_stream_info(index, out);
    } else if (type == DESCRIPTOR_STREAM_INPUT && listener_ != nullptr) {
        filled = fill_listener_stream_info(host_, index, listener_->stream_stopped(index), milan_sink_stream_info(index), out);
    }
    // The fillers read the format the model authors; the one in force is the
    // descriptor's, which a SET_STREAM_FORMAT or a restored format changes.
    auto const format = filled ? storage_handler_.current_stream_format(stream_ref(type, index)) : std::nullopt;
    if (format.has_value()) {
        span_copy(make_span(out.stream_format), format->span());
    }
    return filled;
}

auto AvbEntityKit::change_sampling_rate(uint16_t const audio_unit, uint32_t const rate) -> uint8_t
{
    // IEEE 1722.1-2021 Clause 7.4.21: the rate in force is a no-op; another moves the data plane or is refused.
    auto const in_force = storage_handler_.current_sampling_rate(
        {.configuration_index = 0, .descriptor_type = DESCRIPTOR_AUDIO_UNIT, .descriptor_index = audio_unit});
    if (in_force == rate) {
        return atdecc::AEM_STATUS_SUCCESS;
    }
    if (audio_unit != 0 || !in_force || !on_unit_rate_changed_ || !retimed_clock_domain_) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    auto const retimed = retimed_formats(*in_force, rate);
    return retimed ? retime_streams(rate, *retimed) : retimed.error();
}

auto AvbEntityKit::retimed_formats(uint32_t const from, uint32_t const rate) -> std::expected<RetimedFormats, uint8_t>
{
    RetimedFormats out{};
    for (bool const output : {true, false}) {
        for (auto const& spec : output ? talker_specs_ : listener_specs_) {
            if (auto const status = add_retimed(output, spec, from, rate, out); status != atdecc::AEM_STATUS_SUCCESS) {
                return std::unexpected(status);
            }
        }
    }
    return out;
}

auto AvbEntityKit::add_retimed(
    bool const output, StreamSpec const& spec, uint32_t const from, uint32_t const rate, RetimedFormats& out) -> uint8_t
{
    auto const word = retimed_from(output, spec, from);
    if (!word) {
        return atdecc::AEM_STATUS_SUCCESS;  // a CRF's format stays, as does one at another rate or in another domain
    }
    auto const to = retimed_to(output, spec.index, *word, rate);
    if (!to) {
        return to.error();
    }
    (void)out.try_push_back(
        {.type = output ? DESCRIPTOR_STREAM_OUTPUT : DESCRIPTOR_STREAM_INPUT, .index = spec.index, .from = *word, .to = *to});
    return atdecc::AEM_STATUS_SUCCESS;
}

auto AvbEntityKit::retimed_from(bool const output, StreamSpec const& spec, uint32_t const from) -> std::optional<uint64_t>
{
    auto const in_force =
        storage_handler_.current_stream_format(stream_ref(output ? DESCRIPTOR_STREAM_OUTPUT : DESCRIPTOR_STREAM_INPUT, spec.index));
    uint64_t const word = in_force.value_or(ieee::Eui64{}).to_uint64();
    auto const format = decode_stream_format(word);
    bool const audio = format.kind == StreamKind::aaf || format.kind == StreamKind::am824;
    bool const moves = audio && format.sample_rate_hz == from && spec.clock_domain_index == retimed_clock_domain_;
    return moves ? std::optional<uint64_t>{word} : std::nullopt;
}

auto AvbEntityKit::retimed_to(bool const output, uint16_t const index, uint64_t const word, uint32_t const rate) const
    -> std::expected<uint64_t, uint8_t>
{
    auto const to = aaf_format_at_rate(word, rate);
    if (!to ||
        !storage_handler_.stream_format_listed(
            stream_ref(output ? DESCRIPTOR_STREAM_OUTPUT : DESCRIPTOR_STREAM_INPUT, index), ieee::Eui64{}.from_uint64(*to))) {
        return std::unexpected(atdecc::AEM_STATUS_NOT_SUPPORTED);  // AM824, or a stream that lists no such format
    }
    // Milan v1.3 Section 5.4.2.7: refused as the input's own SET_STREAM_FORMAT would be; an output is the hook's.
    if (!output && input_running(index)) {
        return std::unexpected(atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    }
    return *to;
}

auto AvbEntityKit::stream_running(uint16_t const type, uint16_t const index) const noexcept -> bool
{
    return type == DESCRIPTOR_STREAM_INPUT ? input_running(index) : std::ranges::contains(admitted_talker_streams(), index);
}

auto AvbEntityKit::input_running(uint16_t const index) const noexcept -> bool
{
    auto const& components = host_.components();
    if (components.acmp_is_milan()) {
        return components.milan_acmp_listener->is_bound(index);
    }
    return components.acmp_listener.is_connected(index);
}

auto AvbEntityKit::retime_streams(uint32_t const rate, RetimedFormats const& retimed) -> uint8_t
{
    // The data plane first, all or none; then the descriptors, reactor-side state, follow it. The
    // kit's own specs and engines are not touched: the media thread reads them unguarded.
    if (auto const status = on_unit_rate_changed_(rate, retimed); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    for (auto const& r : retimed) {
        (void)storage_handler_.set_runtime_stream_format(stream_ref(r.type, r.index), ieee::Eui64{}.from_uint64(r.to));
        if (r.type == DESCRIPTOR_STREAM_OUTPUT) {
            (void)talker_->toggle_media_clock_restart(r.index);  // its media clock restarts (IEEE 1722-2016 Clause 4.4.4.3)
        }
    }
    follow_unit_rate(rate);
    notify_after_response(retimed);
    host_.ctl_log().status("aem: AUDIO_UNIT 0 at {} Hz, {} streams re-timed", rate, retimed.size());
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::follow_unit_rate(uint32_t const rate)
{
    crf_recovery_.set_event_rate(rate);     // a CRF stream followed is counted in events of the new rate
    stream_recovery_.set_event_rate(rate);  // and an AM824 stream's samples are at the new rate
    // Milan v1.3 5.3.5.1: "The current sampling rate shall be saved in a non-volatile memory".
    save_sampling_rate(rate);
}

void AvbEntityKit::save_sampling_rate(uint32_t const rate)
{
    auto const path = state_kind_file(entity_state_file::SAMPLING_RATES, true);
    if (path.empty()) {
        return;
    }
    std::array<SavedSamplingRate, 1> const rates{{{.audio_unit = 0, .rate_hz = rate}}};
    if (auto const saved = save_sampling_rates(path, rates); !saved) {
        host_.ctl_log().error("state: the sampling rate was not saved (error {})", saved.error().value());
    }
}

void AvbEntityKit::restore_sampling_rates()
{
    auto const path = state_kind_file(entity_state_file::SAMPLING_RATES, false);
    auto const saved = path.empty() ? success(SavedSamplingRates{}) : load_sampling_rates(path);
    if (!saved) {
        host_.ctl_log().error(
            "state: the saved sampling rate could not be read (error {}); the model's is used", saved.error().value());
        return;
    }
    // The re-timed streams' notifications go out at once, outside a command, to the controllers
    // registered then: at a start, none.
    for (auto const& one : *saved) {
        restore_sampling_rate(one);
    }
}

void AvbEntityKit::restore_sampling_rate(SavedSamplingRate const& saved)
{
    uint8_t const status = storage_handler_.restore_sampling_rate(saved.audio_unit, saved.rate_hz);
    host_.ctl_log().status(
        "state: AUDIO_UNIT {} sampling rate {} Hz {}",
        saved.audio_unit,
        saved.rate_hz,
        status == atdecc::AEM_STATUS_SUCCESS ? logging::lit("back in force")
                                             : logging::lit("was saved and could not be put back in force"));
}

void AvbEntityKit::notify_after_response(RetimedFormats const& retimed)
{
    retimed_notices_ = retimed;
    host_.components().aem_handler.call_after_response([this] { notify_retimed(); });
}

void AvbEntityKit::notify_retimed()
{
    // Framed as each stream's own SET_STREAM_FORMAT (IEEE 1722.1-2021 Clause 7.5.2), and sent to
    // every registered controller, the requester included (Milan v1.3 Section 5.4.5.3).
    for (auto const& r : std::exchange(retimed_notices_, {})) {
        std::array<uint8_t, atdecc::aem::AemStreamFormatPayload::LENGTH> body{};
        span_store(
            std::span{body},
            atdecc::aem::AemStreamFormatPayload{
                .descriptor_type = r.type,
                .descriptor_index = r.index,
                .stream_format = std::bit_cast<std::array<ieee::octet_t, 8>>(ieee::octlet_t{r.to})});
        host_.components().aem_handler.emit_unsolicited(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, body);
    }
}

void AvbEntityKit::wire_milan_talker()
{
    auto& components = host_.components();
    // Milan v1.2 Section 5.5.4: the ACMP talker answers from what only the kit
    // knows (MAAP's address, the registered Listener, the interface), and a
    // probe opens the stream's declaration window.
    components.acmp_talker.set_milan_callbacks(
        [this](uint16_t const idx) -> nanoavb::MilanTalkerStreamState {
            auto const* s = host_.components().acmp_talker.get_stream(idx);
            return nanoavb::MilanTalkerStreamState{
                .dest_mac_valid = declarations_.address_valid(idx) && s != nullptr && s->stream_dest_mac != ieee::Eui48{},
                .registering_failed = idx < talker_listener_.size() && declarations_.declared(idx) &&
                    talker_listener_[idx] == srp::msrp::ListenerDeclaration::AskingFailed,
                .avb_interface_index = idx < talker_interface_.size() ? talker_interface_[idx] : uint16_t{0}};
        },
        [this](uint16_t const idx, TimePoint) { note_talker_probe(idx, steady_now_ns()); });

    // The presentation time offset (Milan v1.2 Sections 5.4.2.9-10): refused
    // while the output is streaming and when the entity cannot apply it.
    components.aem_handler.set_presentation_offset_hooks(
        [this](uint16_t const idx) -> std::optional<uint32_t> {
            return is_talker_index(idx) ? std::optional<uint32_t>{presentation_offset_ns(idx)} : std::nullopt;
        },
        [this](uint16_t const idx, uint32_t const offset_ns) -> uint8_t {
            if (!on_presentation_offset_changed_) {
                return atdecc::AEM_STATUS_NOT_SUPPORTED;
            }
            // Streaming as Milan v1.2 Section 5.3.7.3 has it: declaring and a
            // Listener Ready / Ready Failed registered (the grace window
            // included), even with the transmit gate disabled.
            if (declarations_.declared(idx) && gate_.listener_admitted(idx, steady_now_ns())) {
                return atdecc::AEM_STATUS_STREAM_IS_RUNNING;
            }
            uint32_t const before = presentation_offset_ns(idx);
            if (offset_ns == before) {
                return atdecc::AEM_STATUS_SUCCESS;
            }
            if (auto const status = on_presentation_offset_changed_(idx, offset_ns); status != atdecc::AEM_STATUS_SUCCESS) {
                return status;
            }
            presentation_offset_ns_[idx].store(offset_ns, std::memory_order_relaxed);
            host_.ctl_log().status("aem: talker stream {} presentation offset {} -> {} ns", idx, before, offset_ns);
            return atdecc::AEM_STATUS_SUCCESS;
        });
}

void AvbEntityKit::wire_milan_listener()
{
    auto& components = host_.components();
    auto& sinks = components.acmp_listener.milan_sinks();
    // A binding change is saved after the reactor pass that made it (after the
    // ACMP response); a stopped input discards its stream (Milan v1.2 5.3.8.7).
    sinks.set_on_binding_changed([this](uint16_t const index) {
        persist_pending_ = true;
        if (listener_ != nullptr) {
            auto const* sink = host_.components().acmp_listener.milan_sinks().sink(index);
            // An unbound sink's started is the default, true.
            listener_->set_stream_stopped(index, sink != nullptr && !sink->binding.started);
            // Milan v1.2 Section 5.3.8.10: bound from unbound zeroes the
            // input's counters; an unbind is no interruption.
            bool const bound = sink != nullptr && sink->bound();
            if (index < input_bound_.size() && bound != input_bound_[index]) {
                input_bound_[index] = bound;
                if (bound) {
                    listener_->reset_input_counters(index);
                } else {
                    listener_->note_input_unbound(index);
                }
                (void)host_.components().aem_handler.notify_counters_changed(DESCRIPTOR_STREAM_INPUT, index);
            }
        }
    });
    sinks.set_on_status_changed([this](uint16_t const index) {
        auto const* sink = host_.components().acmp_listener.milan_sinks().sink(index);
        if (sink == nullptr) {
            return;
        }
        if (!sink->bound()) {
            host_.ctl_log().status("acmp: listener stream {} unbound", index);
        } else {
            host_.ctl_log().status(
                "acmp: listener stream {} bound to {:016x}:{} {}{} (acmp status {}){}",
                index,
                sink->binding.talker_entity_id.to_uint64(),
                sink->binding.talker_unique_id,
                logging::static_str(atdecc::milan_sink_state_name(sink->state)),
                sink->registration == atdecc::MilanTalkerRegistration::failed ? logging::lit(" talker failed")
                                                                              : logging::lit(""),
                sink->acmp_status,
                sink->binding.started ? logging::lit("") : logging::lit(", stopped"));
        }
        (void)host_.components().aem_handler.notify_stream_info_changed(DESCRIPTOR_STREAM_INPUT, index);
    });
    // EVT_TK_REGISTERED / EVT_TK_UNREGISTERED: every change of a talker's
    // registration is matched against the settled sinks.
    components.msrp_handler.set_on_remote_talker([this](nanoavb::StreamId const& sid) {
        auto const& sinks = host_.components().acmp_listener.milan_sinks();
        for (size_t i = 0; i < sinks.sink_count(); ++i) {
            auto const index = static_cast<uint16_t>(i);
            auto const* sink = sinks.sink(index);
            if (sink->settled() && sink->stream.stream_id.to_uint64() == sid.to_uint64()) {
                refresh_sink_registration(index);
            }
        }
    });
}

void AvbEntityKit::refresh_sink_registration(uint16_t const index)
{
    auto& sinks = host_.components().acmp_listener.milan_sinks();
    auto const* sink = sinks.sink(index);
    if (sink == nullptr || !sink->settled()) {
        return;
    }
    // Milan v1.2 Section 5.5.3.3: a Talker attribute matching the stream ID,
    // destination address and VLAN ID the probe returned.
    statusbar::tsn::StreamId sid{};
    (void)statusbar::tsn::load_unchecked(sink->stream.stream_id.span(), &sid);
    auto const& msrp = host_.components().msrp_handler;
    auto const matches = [sink](srp::msrp::TalkerAdvertiseFirstValue const& fv) {
        return fv.destination_address == sink->stream.dest_mac && fv.vlan_identifier.get() == sink->stream.vlan_id;
    };
    auto registration = atdecc::MilanTalkerRegistration::none;
    if (auto const* failed = msrp.peer_talker_failed(sid); failed != nullptr && matches(failed->advertise)) {
        registration = atdecc::MilanTalkerRegistration::failed;
    } else if (auto const* advertise = msrp.peer_talker_advertise(sid); advertise != nullptr && matches(*advertise)) {
        registration = atdecc::MilanTalkerRegistration::advertise;
    }
    sinks.set_registration(index, registration, sm::Clock::now());
}

void AvbEntityKit::join_sink_vlan(uint16_t const vid, TimePoint const now)
{
    if (vid == 0 || vid > 4094) {
        return;
    }
    for (auto& [joined, count] : sink_vlans_) {
        if (joined == vid) {
            ++count;
            return;
        }
    }
    (void)sink_vlans_.try_push_back({vid, uint16_t{1}});
    // The Class A VID in use is the host's (always joined).
    if (vid != host_.components().msrp_handler.domain().sr_class_vid) {
        (void)host_.components().mvrp_handler.register_vlan(vid, now);
#if defined(__linux__)
        host_.ctl_log().warning(
            "listener: a stream on VLAN {}, not the Class A VLAN {}: joined with MVRP, but not on the NIC's VLAN filter",
            vid,
            host_.components().msrp_handler.domain().sr_class_vid);
#endif
    }
}

void AvbEntityKit::leave_sink_vlan(uint16_t const vid, TimePoint const now)
{
    for (auto* it = sink_vlans_.begin(); it != sink_vlans_.end(); ++it) {
        if (it->first != vid) {
            continue;
        }
        if (--it->second == 0) {
            sink_vlans_.erase(it);
            if (vid != host_.components().msrp_handler.domain().sr_class_vid) {
                (void)host_.components().mvrp_handler.withdraw_vlan(vid, now);
            }
        }
        return;
    }
}

auto AvbEntityKit::setup_maap_addresses(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        if (auto status = setup_maap_on(i, reactor, now); !status) {
            return status;
        }
    }
    maap_.set_on_ready_changed([this](bool) { notify_talker_gates(); });
    // On (re)defend: release the ENTITY_AVAILABLE the Link Up held back; the streams
    // declare against the addresses. A conflict withdraws them and a new block
    // waits out 2 x LeaveAll (Milan v1.2 Table 5.3).
    return maap_.setup(
        reactor,
        interface_name(avb_interface),
        stream_base_mac(avb_interface),
        host_.components(),
        *talker_,
        indices,
        host_.ctl_log(),
        [this](TimePoint const time) {
            host_.release_adp(time);
            note_talker_addresses(true, steady_ns_of(time));
        },
        [this]() { note_talker_addresses(false, steady_now_ns()); },
        now,
        maap_range_file(avb_interface),
        realtime_told_ns_);
}

auto AvbEntityKit::talker_indices_on(uint16_t const avb_interface) const -> sg14::inplace_vector<uint16_t, MAX_ENTITY_STREAMS>
{
    sg14::inplace_vector<uint16_t, MAX_ENTITY_STREAMS> indices{};
    for (auto const& spec : talker_specs_) {
        if (host_.components().talker_stream_interface(spec.index) == avb_interface) {
            (void)indices.try_push_back(spec.index);
        }
    }
    return indices;
}

auto AvbEntityKit::maap_range_file(uint16_t const avb_interface) -> std::string
{
    auto file = state_file(config_.stream_maap_range_file, entity_state_file::MAAP_RANGE, true);
    if (avb_interface == 0 || file.empty()) {
        return file;
    }
    return file + "." + std::to_string(avb_interface);
}

auto AvbEntityKit::interface_name(uint16_t const avb_interface) const noexcept -> std::string_view
{
    return avb_interface == 0 || avb_interface > config_.further_interfaces.size()
        ? std::string_view{config_.interface_name}
        : std::string_view{config_.further_interfaces[avb_interface - 1U].name};
}

void AvbEntityKit::settle_state_for_model()
{
    // Before any saved state is read: every kind of node on one interface has the same entity ID,
    // and what was saved for another model names other descriptors (avb_entity_state_dir.hpp).
    std::error_code error;
    auto const dir = entity_state_dir_path(config_.state_dir, host_.components().acmp_listener.entity_id());
    if (config_.state_dir.empty() || !std::filesystem::is_directory(dir, error)) {
        return;  // nothing saved yet: entity_state_dir() claims the directory when it makes it
    }
    note_state_model(settle_entity_state_for_model(dir, entity_model_id_of(config_)));
}

void AvbEntityKit::note_state_model(StatusValue<EntityStateModel> const& settled)
{
    if (!settled.has_value()) {
        host_.ctl_log().status(
            "state: the saved files could not be made this model's (error {}); another model's may be read",
            settled.error().value());
    } else if (settled->set_aside) {
        // The directory's name says whose files they are: the prefix and the model ID's sixteen hex digits.
        static constexpr size_t NAME_ROOM{ENTITY_STATE_OTHER_MODEL_PREFIX.size() + 16 + 1};
        std::string const aside = std::string{ENTITY_STATE_OTHER_MODEL_PREFIX} + settled->previous;
        host_.ctl_log().status("state: another model's saved files are set aside in {}", logging::embed<NAME_ROOM>(aside));
    }
}

auto AvbEntityKit::state_file(std::string const& named, std::string_view const name, bool const wanted) -> std::string
{
    if (!named.empty() || !wanted || entity_state_dir().empty()) {
        return named;
    }
    return entity_state_file_path(entity_state_dir(), name);
}

auto AvbEntityKit::entity_state_dir() -> std::string const&
{
    if (entity_state_dir_.has_value()) {
        return *entity_state_dir_;
    }
    entity_state_dir_.emplace();
    if (config_.state_dir.empty()) {
        return *entity_state_dir_;
    }
    auto made = ensure_entity_state_dir(config_.state_dir, host_.components().acmp_listener.entity_id());
    if (made.has_value()) {
        *entity_state_dir_ = std::move(*made);
        host_.ctl_log().status("state: saved in {}", logging::embed<56>(*entity_state_dir_));
        settle_state_for_model();  // a directory just made is this model's
    } else {
        host_.ctl_log().status(
            "state: no directory for this entity under {} (error {}); nothing is saved that no key names",
            logging::embed<48>(config_.state_dir),
            made.error().value());
    }
    return *entity_state_dir_;
}

auto AvbEntityKit::start(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    if (auto status = bring_up_control_plane(reactor, now); !status) {
        return status;
    }
    open_stream_port();
    if (auto status = claim_stream_addresses(reactor, now); !status) {
        return status;
    }
    if (auto status = open_streams(reactor); !status) {
        return status;
    }
    finish_start();
    return success();
}

auto AvbEntityKit::bring_up_control_plane(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    // Bring up the shared control plane (net handlers + generic SM wiring),
    // then attach the stream-specific callbacks (hooks + ACMP + AEM handlers).
    gate_.set_logger(host_.ctl_log());
    // A restarted kit reports its first admitted set afresh.
    admitted_.clear();
    if (listener_ != nullptr) {
        listener_->set_logger(host_.ctl_log());
    }
    host_.set_local_atdecc_socket(config_.atdecc_socket_path, config_.atdecc_socket_mode);
    // The saved settings, before the entity shows itself to the network.
    load_persistent_state();
    follow_configured_grandmaster();
    if (auto status = host_.start_control_plane(reactor, config_.interface_name); !status) {
        return status;
    }
    attach_control_plane(now);
    return success();
}

void AvbEntityKit::log_to_control_plane()
{
    gate_.set_logger(host_.ctl_log());
    if (listener_ != nullptr) {
        listener_->set_logger(host_.ctl_log());
    }
}

void AvbEntityKit::follow_configured_grandmaster()
{
    if (config_.gptp_grandmaster_source == "ptp4l") {
        // Each ptp4l is asked for its port on the interface too: its link delay and asCapable are what
        // GET_AVB_INFO reports (AvbEntityHost::on_ptp4l_state).
        host_.follow_ptp4l_grandmaster(ptpclient::PtpManagementConfig{
            .uds_address = config_.gptp_ptp4l_uds, .domain = config_.gptp_ptp4l_domain, .port_interface = config_.interface_name});
        follow_interface_1_ptp4l();
        return;
    }
    if (config_.gptp_grandmaster_source != "announces") {
        host_.ctl_log().warning("gptp.grandmaster_source: not ptp4l or announces; the Announces name the grandmaster");
    }
}

void AvbEntityKit::spread_stream_frames(bool const kicked_elsewhere)
{
    // Milan v1.3 4.3.4, under either profile: each stream, and the SR class, shaped. The frames wait
    // for their departures in a hold the kick sends from, so a kick off the media tick must run.
    bool const wanted = config_.stream_shaping != "none";
    if (wanted && config_.stream_shaping != "spread") {
        host_.ctl_log().warning("stream.shaping: not spread or none; the stream frames are spread");
    }
    if (wanted && !kicked_elsewhere) {
        host_.ctl_log().warning("stream.shaping: no TX kick off the media tick (stream_tx.kicker); frames go back to back");
    }
    auto const window_ns = TalkerStreams::CLASS_A_INTERVAL_NS * static_cast<int64_t>(std::max<size_t>(1, config_.packets_per_wake));
    talker_->set_tx_spreading(wanted && kicked_elsewhere ? window_ns : 0);
}

void AvbEntityKit::follow_interface_1_ptp4l()
{
    // Interface 1 is its own gPTP end station (Milan v1.3 8.3.4): its own ptp4l names its grandmaster.
    if (config_.further_interfaces.empty() || config_.gptp_ptp4l_uds_1.empty()) {
        return;
    }
    host_.follow_ptp4l_grandmaster(
        ptpclient::PtpManagementConfig{
            .uds_address = interface_1_ptp4l_uds(),
            .domain = config_.gptp_ptp4l_domain,
            .port_interface = config_.further_interfaces.front().name},
        1);
}

auto AvbEntityKit::interface_1_ptp4l_uds() const -> std::string
{
    return config_.gptp_ptp4l_uds_1 == "auto" ? "/var/run/ptp4l-" + config_.further_interfaces.front().name
                                              : config_.gptp_ptp4l_uds_1;
}

void AvbEntityKit::attach_control_plane(TimePoint const now)
{
    attach_transit_times();  // before the sinks restart: one that settles is asked for
    restore_control_state(now);
    follow_grandmaster();
}

void AvbEntityKit::attach_transit_times()
{
    auto* const handlers = host_.net_handlers();
    if (!on_upstream_transit_ || handlers == nullptr) {
        return;
    }
    transit_times_ = make_transit_times(*handlers);
    serve_transit_times(handlers->atdecc_handler());
    if (auto* const milan = host_.components().milan_acmp_listener.get(); milan != nullptr) {
        milan->set_on_talker_discovered([this](uint16_t const index, TimePoint) { ask_transit_time(index, false); });
    }
}

auto AvbEntityKit::make_transit_times(nanoavb::NanoAvbNetHandlers& handlers) -> std::unique_ptr<TalkerTransitTimes>
{
    auto& atdecc = handlers.atdecc_handler();
    auto const& discovery = handlers.adp_discovery();
    return std::make_unique<TalkerTransitTimes>(
        host_.components().adp_advertiser.adpdu().entity_id,
        [&discovery](ieee::Eui64 const& entity) { return discovery.mac_for_entity(entity); },
        [&atdecc](ieee::Eui48 const& dest, std::span<uint8_t const> const packet) { return atdecc.send(dest, packet).has_value(); },
        [this](uint16_t const index, std::optional<uint64_t> const ns) { on_upstream_transit_(index, ns); });
}

void AvbEntityKit::serve_transit_times(nanoavb::AtdeccNetHandler& atdecc)
{
    auto* const times = transit_times_.get();
    atdecc.set_controller_side({
        .on_aecp =
            [times](std::span<uint8_t const> const payload, TimePoint const now) { return times->receive_aecp(payload, now); },
        .on_tick = [times](TimePoint const now) { times->tick(now); },
    });
}

auto AvbEntityKit::settled_binding(uint16_t const stream_index, bool const settling) const -> atdecc::MilanBinding const*
{
    auto const* const milan = host_.components().milan_acmp_listener.get();
    auto const* const sink = milan != nullptr ? milan->sink(stream_index) : nullptr;
    bool const settled = sink != nullptr && (settling || sink->is_settled());  // settling: its state not moved yet
    return settled && sink->context().binding ? &*sink->context().binding : nullptr;
}

auto AvbEntityKit::ask_transit_time(uint16_t const stream_index, bool const settling) -> bool
{
    auto const* const binding = transit_times_ != nullptr ? settled_binding(stream_index, settling) : nullptr;
    if (binding == nullptr) {
        return false;
    }
    transit_times_->ask(stream_index, binding->talker_entity_id, binding->talker_unique_id);
    return true;
}

auto AvbEntityKit::read_upstream_max_transit_time(uint16_t const stream_index) -> bool
{
    return ask_transit_time(stream_index, false);
}

auto AvbEntityKit::upstream_transit_source_for(uint16_t const stream_index) const -> std::optional<TalkerTransitTimes::Source>
{
    return transit_times_ != nullptr ? transit_times_->source_for(stream_index) : std::nullopt;
}

void AvbEntityKit::follow_grandmaster()
{
    // AVTP tu (IEEE 1722-2016 Clause 4.4.4.7, Milan v1.3 Section 4.3.5.2) from the Announce
    // handler's own observer, which an integrator's GptpAnnounceCallbacks do not replace.
    auto& announces = host_.net_handlers()->gptp_handler();
    announces.set_on_grandmaster_changed([this, &announces](int64_t) {
        notify_talker_of_grandmaster(announces.has_grandmaster());
        count_grandmaster(announces.has_grandmaster());
    });
    notify_talker_of_grandmaster(announces.has_grandmaster());
}

void AvbEntityKit::notify_talker_of_grandmaster(bool const in_force) noexcept
{
    if (in_force) {
        talker_->notify_grandmaster_changed(gate_.told_time());  // the reactor cycle's instant, as the loop told it
        return;
    }
    talker_->notify_grandmaster_lost();
}

void AvbEntityKit::restore_control_state(TimePoint const now)
{
    restore_srp_state(now);
    wire_stream_callbacks();
    // The VID in force, registered on every start: stop() withdraws it with
    // the rest, but the Domain adopted from the wire outlives a stop, and
    // MVRP must say what the MSRP Domain declares.
    (void)host_.components().mvrp_handler.register_vlan(current_vlan_id(), now);
    // A restarted kit whose control plane stayed Ready gets no advertise hook
    // again (stop() withdrew everything): advertise now.
    if (host_.is_ready()) {
        advertise_talker_streams(now);
    }

void AvbEntityKit::restart_milan_sinks(TimePoint const now)
{
    // A start is a power cycle to a Milan sink (5.5.1.4): what it had
    // reserved went with the stop, and a bound one begins again by waiting
    // for its talker's ADP. Nothing to do on a first start.
    if (host_.components().acmp_is_milan()) {
        host_.components().milan_acmp_listener->restart(now);
    }
}

void AvbEntityKit::open_stream_port()
{
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        open_stream_port_on(i);
    }
}

void AvbEntityKit::open_stream_port_on(uint16_t const avb_interface)
{
    // The stream port, backend by name. Not fatal: an entity whose port
    // would not open keeps its control plane and has no streams there, which
    // is what it did before when the socket would not open.
    auto& port = stream_port(avb_interface);
    if (port.valid()) {  // the host opened it before the start (a test port): kept
        host_.ctl_log().status("stream port {}: {}, opened by the host", avb_interface, logging::embed<48>(port.describe()));
        return;
    }
    if (auto status = port.open(
            {.backend = config_.net_backend,
             .interface_name = interface_name(avb_interface),
             .stream_pcp = config_.stream_pcp,
             .xdp_queue = config_.net_xdp_queue});
        !status) {
        host_.ctl_log().error(
            "stream port {}: {} did not open: {}",
            avb_interface,
            logging::embed<8>(config_.net_backend),
            logging::embed<40>(status.error().message()));
    } else {
        host_.ctl_log().status(
            "stream port {}: {}{}",
            avb_interface,
            logging::embed<48>(port.describe()),
            port.serialized() ? logging::lit(", TX and RX serialised") : logging::lit(""));
    }
}

auto AvbEntityKit::claim_stream_addresses(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    // In "maap" mode, set up the claim of the talker stream destination
    // addresses via MAAP: the Link Up begins it (B.3.5.9), and the acquired
    // addresses then overwrite the static defaults the data plane reads below.
    // Non-fatal inside: on socket failure the entity keeps the static MACs.
    if (config_.stream_address_mode == "maap") {
        if (auto status = setup_maap_addresses(reactor, now); !status) {
            return status;
        }
    }
    // Static addresses are valid at once, MAAP's when the block is defended. Until
    // then the configured default must not reach a listener (TALKER_DEST_MAC_FAIL).
    for (auto const& spec : talker_specs_) {
        declarations_.note_address_valid(spec.index, maap_.ready());
        if (!maap_.ready()) {
            if (auto const* s = host_.components().acmp_talker.get_stream(spec.index); s != nullptr) {
                (void)host_.components().acmp_talker.configure_stream(spec.index, s->stream_id, ieee::Eui48{}, s->stream_vlan_id);
            }
        }
    }
    // The declarations' timer: a probe window closing, a hold ending. It
    // reaches the kit through a token stop() (or the kit's end) drops, and
    // then finishes: the reactor discards it and a restart adds a new one.
    class DeclarationTimer final : public net::Pollable
    {
      public:
        explicit DeclarationTimer(std::weak_ptr<AvbEntityKit* const> kit) noexcept
            : kit_{std::move(kit)}
        {}
        [[nodiscard]] auto fd() const noexcept -> int override { return -1; }
        void on_ready(int64_t /*now_ns*/) override {}
        void tick(int64_t /*now_ns*/) override
        {
            if (auto const kit = kit_.lock(); kit != nullptr) {
                (*kit)->on_declaration_timer(steady_now_ns());
            }
        }
        [[nodiscard]] auto finished() const noexcept -> bool override { return kit_.expired(); }

      private:
        std::weak_ptr<AvbEntityKit* const> kit_;
    };
    declaration_timer_token_ = std::make_shared<AvbEntityKit* const>(this);
    reactor.add(std::make_unique<DeclarationTimer>(declaration_timer_token_));

auto AvbEntityKit::open_streams(net::MessageReactor& reactor) -> Status
{
    if (auto status = open_talker_streams(); !status) {
        return status;
    }
    return open_listener_streams(reactor);
}

auto AvbEntityKit::open_talker_streams() -> Status
{
    // One TX slot per blob-declared stream, shaped by its format word, with
    // the stream identity (id + dest MAC) the ACMP model carries.
    for (auto const& spec : talker_specs_) {
        auto const stream = host_.components().talker_stream(spec.index).value_or(nanoavb::NanoAvbComponents::TalkerStream{});
        if (auto status = talker_->open_stream(spec, srp_stream_id(stream.stream_id), stream.stream_dest_mac); !status) {
            return status;
        }
    }
    return success();
}

    // RX slots per blob-declared stream input. CRF inputs feed the media-clock
    // recovery (kit phase 3c); the ACMP listener callbacks (wired above) drive
    // the MSRP attach + the multicast join per connection.
    if (listener_ != nullptr) {
        // Static RX groups: an audio input pre-joins the same-kind talker
        // output's group (the loopback topology listens on its own output
        // group); everything else joins dynamically on ACMP connect (a zero
        // MAC just opens the socket).
        sg14::inplace_vector<ieee::Eui48, MAX_ENTITY_STREAMS> rx_groups{};
        for (auto const& spec : listener_specs_) {
            if (auto status = listener_->open_stream(spec); !status) {
                return status;
            }
            if (spec.format.kind == StreamKind::crf) {
                listener_->set_crf(spec.index, crf_recovery_.make_consumer());
            }
            ieee::Eui48 group{};
            bool const is_audio = spec.format.kind == StreamKind::am824 || spec.format.kind == StreamKind::aaf;
            if (auto const* slot = is_audio ? talker_->slot_of(spec.format.kind) : nullptr; slot != nullptr) {
                group = slot->dest_mac;
            }
            (void)rx_groups.try_push_back(group);
        }
        // In RT-timer mode the returned handler is kept alive here; the tool's
        // SCHED_FIFO RX timer drains it via drain_stream_rx() with its wake gPTP
        // time, so RX can't be starved by the control plane. rx_to_reactor()
        // is the way back should that timer not start.
        if (auto rx = listener_->attach_rx(stream_port_, rx_groups, reactor, config_.stream_rx_rt_timer)) {
            rt_rx_handler_ = std::move(*rx);
        } else {
            stream_rx_error_ = rx.error();  // tolerated here; a host may refuse (stream_rx_error())
        }
#if defined(__linux__)
        // The VID's tagged stream frames must get past the NIC's VLAN filter.
        // Never fatal: without CAP_NET_ADMIN this only warns.
        // (A control bound before start() -- a test's -- is used as it is.)
        if (!listener_vlan_.bound()) {
            if (auto const ifindex = net::interface_index(config_.interface_name); !ifindex) {
                host_.ctl_log().warning(
                    "listener: no VLAN filter registration: no index for the interface: errno {}", ifindex.error().value());
            } else if (vlan_client_ == nullptr || !vlan_client_->is_open()) {
                auto client = std::make_unique<net::vlan::VlanLinkClient>();
                if (auto const opened = client->open(); !opened) {
                    host_.ctl_log().warning(
                        "listener: no VLAN filter registration: rtnetlink socket: errno {}", opened.error().value());
                } else {
                    vlan_client_ = std::move(client);
                    bind_listener_vlan(*vlan_client_, *ifindex);
                }
            } else {
                bind_listener_vlan(*vlan_client_, *ifindex);
            }
        }
#endif
        // Persisted fast-connect bindings (kit phase 5b): a restarted entity
        // re-connects its inputs without a controller (see AvbEntityHost),
        // kept in the persistent state when there is one.
        if (persistence_active_) {
            apply_saved_listener_bindings();
        } else {
            host_.enable_listener_binding_persistence(config_.listener_bindings_path);
        }
    }
    bind_crf_recovery(spec);
    bind_stream_recovery(spec);
    bool const is_audio = spec.format.kind == StreamKind::am824 || spec.format.kind == StreamKind::aaf;
    auto const* slot = is_audio ? talker_->slot_of(spec.format.kind) : nullptr;
    return success(slot != nullptr ? slot->dest_mac : ieee::Eui48{});
}

void AvbEntityKit::bind_crf_recovery(StreamSpec const& spec)
{
    auto const* slot = listener_->slot_for(spec.index);
    if (slot != nullptr && !slot->on_crf && crf_recovery_input() == spec.index) {
        listener_->set_crf(spec.index, crf_recovery_.make_consumer());
        (void)listener_->set_timestamp_hold(spec.index, crf_recovery_.make_hold());  // free-wheel on tu
    }
}

void AvbEntityKit::bind_stream_recovery(StreamSpec const& spec)
{
    auto const* slot = listener_->slot_for(spec.index);
    if (slot != nullptr && !slot->on_media_timestamp && am824_clock_source_ && am824_clock_source_->input == spec.index) {
        (void)listener_->set_media_timestamps(spec.index, stream_recovery_.make_counted_consumer());
        (void)listener_->set_timestamp_hold(spec.index, stream_recovery_.make_hold());  // free-wheel on tu
    }
}

auto AvbEntityKit::find_am824_clock_source() const -> std::optional<Am824ClockSource>
{
    auto const is_am824 = [this](uint16_t const input) {
        return std::ranges::any_of(listener_specs_, [input](StreamSpec const& spec) {
            return spec.index == input && spec.format.kind == StreamKind::am824;
        });
    };
    for (uint16_t source = 0; source < clock_source_kinds_.size(); ++source) {
        auto const input = clock_source_kinds_[source] == ClockSourceKind::InputStream
            ? located_stream_input(storage_handler_.storage(), source)
            : std::nullopt;
        if (input.has_value() && is_am824(*input)) {
            return Am824ClockSource{.source = source, .input = *input};
        }
    }
    return std::nullopt;
}

auto AvbEntityKit::crf_clock_source_input() const -> std::optional<uint16_t>
{
    bool const of_input = crf_clock_source_index_ && clock_source_kind(*crf_clock_source_index_) == ClockSourceKind::InputStream;
    return of_input ? located_stream_input(storage_handler_.storage(), *crf_clock_source_index_) : std::nullopt;
}

auto AvbEntityKit::crf_recovery_input() const -> std::optional<uint16_t>
{
    if (!crf_clock_source_index_) {
        auto const* const first =
            std::ranges::find(listener_specs_, StreamKind::crf, [](StreamSpec const& spec) { return spec.format.kind; });
        return first != listener_specs_.end() ? std::optional{first->index} : std::nullopt;
    }
    auto const input = crf_clock_source_input();
    bool const is_crf = std::ranges::any_of(
        listener_specs_, [input](StreamSpec const& spec) { return spec.index == input && spec.format.kind == StreamKind::crf; });
    return is_crf ? input : std::nullopt;
}

auto AvbEntityKit::open_listener_streams(net::MessageReactor& reactor) -> Status
{
    // RX slots per blob-declared stream input. One CRF input feeds the media-clock
    // recovery unless the host bound its own consumer there (kit phase 3c); the ACMP
    // listener callbacks (wired at start) drive the MSRP attach + the multicast join per connection.
    if (listener_ == nullptr) {
        restore_sampling_rates();  // with no stream input there is no saved input format to wait for it
        return success();
    }
    // Static RX groups: an audio input pre-joins the same-kind talker
    // output's group (the loopback topology listens on its own output
    // group); everything else joins dynamically on ACMP connect (a zero
    // MAC just opens the socket).
    sg14::inplace_vector<ieee::Eui48, MAX_ENTITY_STREAMS> rx_groups{};
    for (auto const& spec : listener_specs_) {
        auto const group = open_listener_stream(spec);
        if (!group.has_value()) {
            return failure(group.error());
        }
        (void)rx_groups.try_push_back(*group);
    }
    attach_listener_rx(rx_groups, reactor);
    return success();
}

void AvbEntityKit::attach_listener_rx(std::span<ieee::Eui48 const> const rx_groups, net::MessageReactor& reactor)
{
    // In RT-timer mode the returned handler is kept alive here; the tool's
    // SCHED_FIFO RX timer drains it via drain_stream_rx() with its wake gPTP
    // time, so RX can't be starved by the control plane. rx_to_reactor()
    // is the way back should that timer not start.
    attach_rx_ports(rx_groups, reactor);
    // Persisted listener bindings (kit phase 5b): a restarted entity takes
    // its inputs up again without a controller (see AvbEntityHost). With no
    // file named they are saved in the entity's state directory under
    // either profile: Milan wants them kept (Milan v1.3 5.3.8.3), and the
    // IEEE 1722.1 listener restores its connections from them as the Fast
    // Connect mode of IEEE 1722.1-2013 did (IEEE 1722.1-2021 keeps its
    // FAST_CONNECT and SAVED_STATE flags only as reserved bits, Table 8-4).
    // An empty state.dir still saves nothing that no key names.
    host_.enable_listener_binding_persistence(
        state_file(config_.listener_bindings_path, entity_state_file::LISTENER_BINDINGS, true));
    // The started/stopped state is restored with the binding (5.3.8.7),
    // and a restored binding is bound from here on.
    follow_milan_bindings();
    restore_input_state();
}

void AvbEntityKit::attach_rx_ports(std::span<ieee::Eui48 const> const rx_groups, net::MessageReactor& reactor)
{
    // Each AVB interface's inputs are received on its own port (Milan v1.3 8.3.5.1); the groups
    // joined up front are interface 0's.
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        auto const groups = i == 0 ? rx_groups : std::span<ieee::Eui48 const>{};
        if (auto rx = listener_->attach_rx(stream_port(i), groups, reactor, config_.stream_rx_rt_timer, i)) {
            rt_rx_handlers_.at(i) = std::move(*rx);
        }
    }
}

void AvbEntityKit::restore_input_state()
{
    // The unit's saved rate first (5.3.5.1), then each input's format, saved when a controller
    // last set it (5.3.8.1): a saved format is one of the rate saved with it.
    restore_sampling_rates();
    restore_input_formats();
    // And then the mappings (5.3.10.1): each names a channel of its stream's format.
    restore_audio_mappings();
}

void AvbEntityKit::finish_start()
{
    // TX on the stream port + optional pcap capture.
    // Tolerated here (the entity stays a control-plane-only node); recorded
    // for a host that needs the data plane (stream_tx_error()).
    if (auto tx = talker_->open_tx(
            stream_port_,
            TalkerStreams::TxPcapConfig{
                .path = config_.tx_pcap_path, .max_bytes = config_.tx_pcap_max_bytes, .seconds = config_.tx_pcap_seconds});
        !tx) {
        stream_tx_error_ = tx.error();
    }
    // The TX kick off the media thread (the tool's kicker timer, or its RX
    // timer's tick). The tool must then run that timer, or call
    // kick_from_media_tick() / rx_to_reactor() when it cannot.
    bool const kick_elsewhere = config_.stream_tx_kicker || (config_.stream_tx_kick_in_rx_timer && config_.stream_rx_rt_timer);
    bool const kicked_elsewhere = talker_->set_external_kick(kick_elsewhere) && kick_elsewhere;
    if (kick_elsewhere && !kicked_elsewhere) {
        host_.ctl_log().warning("stream_tx.kicker: no stream port to kick; kicking in the media tick");
    }
    spread_stream_frames(kicked_elsewhere);
}

    // Write what start() ended up with: an imported, fresh or pruned state
    // (nothing when the file already says it).
    persist();

    // Menu/selection diagnostics: registrations the model left inert. Status
    // level -- typo-finding, never an error.
    for (auto const& binding : control_bindings_) {
        if (!binding.resolved) {
            host_.ctl_log().status("control: registered symbol 0x{:08x} not a CONTROL in this model (inert)", binding.symbol);
        }
    }
}

void AvbEntityKit::rx_to_reactor(net::MessageReactor& reactor)
{
    for (auto& handler : rt_rx_handlers_) {
        if (handler != nullptr) {
            reactor.add(std::move(handler));
        }
    }
    if (config_.stream_tx_kick_in_rx_timer) {
        kick_from_media_tick();
    }
}
#if defined(__linux__)
void AvbEntityKit::bind_listener_vlan(net::vlan::VlanControl& control, int const ifindex)
{
    if (listener_ == nullptr) {
        return;
    }
    listener_vlan_.bind(control, config_.interface_name, ifindex);
    listener_vlan_.follow(current_vlan_id());
}
#endif

auto AvbEntityKit::stop(TimePoint const now) -> Status
{
#if defined(__linux__)
    listener_vlan_.release();
#endif
    declaration_timer_token_.reset();  // the timer finishes
    if (persist_pending_) {
        persist();  // a listener goal change of this pass
    }
    if (!host_.is_running()) {
        return failure(std::make_error_code(std::errc::not_connected));
    }
    // The data plane first, once the tool has stopped the timers that drive
    // it, then the MAAP range (Table B.7 Release!: no longer defended, its
    // port off the reactor), then the control plane. Stopping the control
    // plane runs no withdraw hook: withdraw here, so a restart starts
    // undeclared, inactive and with every gate closed. start() builds all
    // three again.
    close_streams();
    withdraw_talker_streams(now);
    maap_.stop(now);
    end_start();
    return host_.stop_control_plane(now);
}

void AvbEntityKit::stop_data_plane()
{
    // A control value that waited for its turn to be saved is saved now: a stop is not held back.
    if (control_values_pacer_.take_waiting()) {
        save_control_values();
    }
    close_streams();
    notify_talker_gates();  // no slot: every gate closes
}

void AvbEntityKit::end_start() noexcept
{
    // A stopped entity sees no link: counted as down, so that LINK_UP stays LINK_DOWN or one more
    // across the restart, whose Link Up counts it up again (Milan v1.3 5.3.6.3).
    count_link(false);
    link_up_.fill(false);    // the next start()'s Link Up is a first one again
    transit_times_.reset();  // its senders are the handler's, which the control plane's stop frees
}

void AvbEntityKit::count_link(bool const up) noexcept
{
    bool const counted = up ? interface_counters_.link_went_up() : interface_counters_.link_went_down();
    interface_counters_changed_ = interface_counters_changed_ || counted;
}

void AvbEntityKit::count_grandmaster(bool const in_force) noexcept
{
    // "Number of gPTP GM changes" (Milan v1.3 Table 5.1): a grandmaster that comes into force,
    // another or the first. Its loss alone changes no grandmaster.
    if (in_force) {
        interface_counters_.grandmaster_changed();
        interface_counters_changed_ = true;
    }
}

auto AvbEntityKit::followed_input() const -> std::optional<uint16_t>
{
    auto const active = active_clock_source();
    if (is_crf_clock_source(active)) {
        return crf_recovery_input();
    }
    return am824_clock_source_ && active == am824_clock_source_->source ? std::optional{am824_clock_source_->input} : std::nullopt;
}

auto AvbEntityKit::media_clock_locked() const -> bool
{
    bool const input_in_force =
        is_crf_clock_source(active_clock_source()) || (am824_clock_source_ && active_clock_source() == am824_clock_source_->source);
    if (input_in_force) {
        // Of a redundant pair, either stream locked holds the clock (Milan v1.3 8.3.2.1.3).
        auto const input = followed_input();
        return input_locked(input) || (input.has_value() && input_locked(redundant_peer_of(DESCRIPTOR_STREAM_INPUT, *input)));
    }
    auto const* const handlers = host_.net_handlers();
    return handlers != nullptr && handlers->gptp_handler().has_grandmaster();
}

auto AvbEntityKit::input_locked(std::optional<uint16_t> const input) const -> bool
{
    auto const* const slot = input.has_value() && listener_ != nullptr ? listener_->slot_for(*input) : nullptr;
    return slot != nullptr && slot->counters.is_locked.load(std::memory_order_acquire);
}

void AvbEntityKit::count_media_clock()
{
    domain_counters_changed_ = domain_counters_.follow(media_clock_locked()) || domain_counters_changed_;
}

auto AvbEntityKit::fill_entity_counters(
    uint16_t const descriptor_type, uint16_t const descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& counters) const
    -> bool
{
    // One AVB interface and one clock domain are counted: their index 0, when the model has it.
    bool const counted = descriptor_index == 0 && storage_handler_.storage().get_descriptor(0, descriptor_type, 0).has_value();
    if (counted && descriptor_type == atdecc::aem::DESCRIPTOR_AVB_INTERFACE) {
        interface_counters_.fill(valid, counters);
        return true;
    }
    if (counted && descriptor_type == atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN) {
        domain_counters_.fill(valid, counters);
        return true;
    }
    return false;
}

void AvbEntityKit::close_streams() noexcept
{
    for (auto& handler : rt_rx_handlers_) {
        handler.reset();
    }
    talker_->close_tx();
    if (listener_ != nullptr) {
        listener_->close_rx();
    }
    stream_port_.close();
    for (auto& port : further_ports_) {
        port.close();
    }
}

auto AvbEntityKit::poll_timeout_ms(int const max_ms, int64_t const now_ns, RawTimePoint const raw_now) const noexcept -> int
{
    int const control_ms = avtp::MaapHandler::poll_timeout_ms(next_control_deadline_ns(), now_ns, max_ms);
    if (!admission_deadline_) {
        return control_ms;
    }
    using RawClock = RawTimePoint::clock;
    return avtp::MaapHandler::poll_timeout_ms(RawClock::to_ns(*admission_deadline_), RawClock::to_ns(raw_now), control_ms);
}

auto AvbEntityKit::poll_timeout_ms(int const max_ms, int64_t const now_ns) const noexcept -> int
{
    return poll_timeout_ms(max_ms, now_ns, raw_at(now_ns));
}

auto AvbEntityKit::next_control_deadline_ns() const noexcept -> std::optional<int64_t>
{
    std::optional<int64_t> earliest{};
    auto const sooner = [&earliest](std::optional<int64_t> const next) {
        if (next && (!earliest || *next < *earliest)) {
            earliest = next;
        }
    };
    auto const& components = host_.components();
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        sooner(maaps_.at(i).next_deadline_ns());
        sooner(components.msrp(i).next_deadline_ns());
        sooner(components.mvrp(i).next_deadline_ns());
    }
    sooner(next_counters_fold_ns_);
    return earliest;
}

void AvbEntityKit::apply_mrp_timers(bool const milan)
{
    auto const timers = milan ? nanoavb::MILAN_MRP_TIMERS : srp::mrp::TimerConfig{};
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        bool const msrp_took = host_.components().msrp(i).set_mrp_timers(timers).has_value();
        bool const mvrp_took = host_.components().mvrp(i).set_mrp_timers(timers).has_value();
        if (!msrp_took || !mvrp_took) {
            host_.ctl_log().error("mrp: the profile's MRP timers were refused on AVB interface {}: the ones in force stay", i);
        }
    }
}

auto AvbEntityKit::milan_profile() const noexcept -> bool
{
    // The configuration decides; left empty, the model does: a Milan model
    // answers to Milan v1.3, any other to IEEE 1722.1-2021 as written.
    return is_milan_profile(config_);
}

namespace {

/// What a Milan PAAD-AE says of itself in its entity_capabilities (Milan v1.3
/// 5.3.3.1, 5.6.2): it answers the MVU commands, and the ADPDU's
/// interface_index names its AVB_INTERFACE.
constexpr uint32_t MILAN_ENTITY_CAPABILITIES =
    atdecc::entity_capabilities::VENDOR_UNIQUE_SUPPORTED | atdecc::entity_capabilities::AEM_INTERFACE_INDEX_VALID;

}  // namespace

void AvbEntityKit::advertise_milan_capabilities()
{
    // Both are what this entity does because it runs as a Milan device,
    // whatever its model authors, so they are added here: to the ENTITY
    // descriptor it serves, and to the copy of it that each AVB interface's
    // ADP advertises from (Milan v1.3 5.6.2 says it of every ADPDU).
    storage_handler_.add_entity_capabilities(MILAN_ENTITY_CAPABILITIES);
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        auto& adp = host_.components().adp(i);
        auto entity = adp.entity();
        entity.entity_capabilities.set_flag(MILAN_ENTITY_CAPABILITIES);
        adp.set_entity(entity);
        adp.notify_entity_changed();
    }
}

auto AvbEntityKit::milan_device() const noexcept -> bool
{
    return config_.milan || milan_profile();
}

void AvbEntityKit::install_milan_info()
{
    if (!milan_device()) {
        host_.components().aem_handler.set_milan_info(std::nullopt);
        return;
    }
    advertise_milan_capabilities();
    host_.components().aem_handler.set_milan_info(nanoavb::AemCommandHandler::MilanInfo{
        .features_flags = milan_features_flags(),
        .certification_version = milan_version_or(config_.milan_certification_version, 0, "milan.certification_version"),
        .specification_version =
            milan_version_or(config_.milan_specification_version, atdecc::mvu_version(1, 3), "milan.specification_version")});
}

auto AvbEntityKit::milan_features_flags() const noexcept -> uint32_t
{
    // MVU_BINDING says that BIND_STREAM and UNBIND_STREAM are implemented
    // (Milan v1.3 5.4.4.6, 5.4.4.7). They are whenever Milan connection
    // management runs and never otherwise, so the bit follows the profile
    // and not the configuration.
    // REDUNDANCY says the entity implements Milan v1.3 Section 8: it follows
    // the redundant pairs the entity runs (runs_redundant_streams).
    uint32_t const configured = config_.milan_features_flags & ~(atdecc::MVU_FEATURE_MVU_BINDING | atdecc::MVU_FEATURE_REDUNDANCY);
    return configured | (milan_profile() ? atdecc::MVU_FEATURE_MVU_BINDING : 0U) |
        (runs_redundant_streams() ? atdecc::MVU_FEATURE_REDUNDANCY : 0U);
}

auto AvbEntityKit::milan_version_or(std::string const& text, uint32_t const fallback, std::string_view const key) -> uint32_t
{
    auto const version = atdecc::mvu_version_from_dotted(text);
    if (!version) {
        host_.ctl_log().error(
            "{}: '{}' is not dotted numbers; using {}",
            logging::embed<32>(std::string{key}),
            logging::embed<16>(text),
            logging::embed<16>(atdecc::mvu_version_to_dotted(fallback)));
    }
    return version.value_or(fallback);
}

void AvbEntityKit::on_declaration_timer(int64_t const now_ns)
{
    // A rate change's stream format notifications, after its response.
    if (!format_notifications_.empty()) {
        flush_format_notifications();
    }
    // A listener goal change during this pass is saved now, after its ACMP
    // response.
    if (persist_pending_) {
        persist();
    }
    if (declaration_deadline_ns_ && host_.is_running() && now_ns >= *declaration_deadline_ns_) {
        update_talker_declarations(now_ns);
    }
}

auto AvbEntityKit::default_presentation_offset_ns() const noexcept -> uint32_t
{
    return static_cast<uint32_t>(std::min<uint64_t>(config_.presentation_offset_ns, atdecc::aem::MILAN_PRESENTATION_OFFSET_MAX_NS));
}

auto AvbEntityKit::served_entity_model_id() const -> uint64_t
{
    atdecc::aem::DescriptorEntity entity{};
    nanoavb::DescriptorId const id{
        .ref = {.configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_ENTITY, .descriptor_index = 0}, .symbol = 0};
    if (!storage_handler_.on_get_entity(id, entity)) {
        return config_.entity_model_id.to_uint64();
    }
    return entity.entity_model_id.to_uint64();
}

void AvbEntityKit::load_persistent_state()
{
    persistence_active_ = false;
    persistence_blocked_ = false;
    persist_pending_ = false;
    saved_bindings_.clear();
    if (config_.persistent_state_path.empty()) {
        return;
    }
    auto loaded = avb_entity::load_persistent_state(
        config_.persistent_state_path, served_entity_model_id(), listener_ != nullptr ? config_.listener_bindings_path : std::string{});
    auto log = host_.ctl_log();
    persistence_active_ = true;
    // Every later change is saved: AEM settings, the MVU values (the
    // listener bindings once the listener is up).
    host_.components().aem_handler.set_on_settings_changed([this](uint16_t) { persist(); });
    host_.components().mvu_handler.set_on_settings_changed([this] { persist(); });
    switch (loaded.outcome) {
        case PersistentStateOutcome::fresh:
            log.status("kit: no persistent state yet; starting from the model's defaults");
            break;
        case PersistentStateOutcome::loaded:
            // Unchanged by what follows, it needs no rewrite.
            persisted_text_ = serialize_persistent_state(loaded.state);
            break;
        case PersistentStateOutcome::imported:
            log.status(
                "kit: no persistent state yet; {} listener binding(s) imported from the listener bindings file, which is no "
                "longer written",
                loaded.state.listener_bindings.size());
            break;
        case PersistentStateOutcome::corrupt:
            log.warning(
                "kit: the persistent state file is corrupt (error {}); starting fresh, the old file kept as {}",
                loaded.error.value(),
                logging::embed<48>(loaded.bad_copy.empty() ? std::string_view{"(not kept)"} : std::string_view{loaded.bad_copy}));
            break;
        case PersistentStateOutcome::unreadable:
        case PersistentStateOutcome::newer_version:
            // Never overwrite what could not be read: run on the model's
            // defaults and write nothing this run.
            log.warning(
                "kit: the persistent state file {} (error {}); running on the model's defaults, saving nothing this run",
                logging::static_str(
                    loaded.outcome == PersistentStateOutcome::unreadable ? "cannot be read" : "is of a later version"),
                loaded.error.value());
            persistence_blocked_ = true;
            return;
        case PersistentStateOutcome::model_changed:
            log.warning(
                "kit: the persistent state belongs to entity model {:016x}, not this model {:016x}: discarded",
                loaded.discarded_model_id,
                loaded.state.entity_model_id);
            break;
    }
    apply_saved_settings(loaded.state);
    saved_bindings_ = std::move(loaded.state.listener_bindings);
}

void AvbEntityKit::apply_saved_settings(PersistentState const& saved)
{
    using atdecc::AEM_STATUS_SUCCESS;
    using atdecc::aem::DESCRIPTOR_AUDIO_UNIT;
    using atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN;
    auto log = host_.ctl_log();
    auto const id = [](uint16_t const type, uint16_t const index) {
        return nanoavb::DescriptorId{.ref = {.configuration_index = 0, .descriptor_type = type, .descriptor_index = index}, .symbol = 0};
    };
    // A refused value is dropped (the file is rewritten without it).
    auto const refused = [&log](std::string_view const what, uint16_t const type, uint16_t const index, uint8_t const status) {
        log.warning(
            "kit: saved {} of descriptor {}:{} refused (status {}): dropped", logging::embed<24>(what), type, index, status);
    };
    // Milan's restore order (lib_avb 70c93a1): rate, formats, clock source,
    // then the rest. Each goes through the handler's own validation.
    for (auto const& rate : saved.sampling_rates) {
        ieee::quadlet_t const value{rate.rate};
        if (auto const status = storage_handler_.on_set_descriptor_value(
                atdecc::AEM_COMMAND_SET_SAMPLING_RATE, id(DESCRIPTOR_AUDIO_UNIT, rate.audio_unit), make_const_span(value));
            status != AEM_STATUS_SUCCESS) {
            refused("sampling rate", DESCRIPTOR_AUDIO_UNIT, rate.audio_unit, status);
        }
    }
    // The mappings name channels of the formats: off while the saved formats
    // go in, then the saved ones (apply_saved_audio_maps).
    for (auto const port : dynamic_input_ports_) {
        (void)host_.components().aem_handler.set_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port, {}, false);
    }
    for (auto const& format : saved.stream_formats) {
        ieee::Eui64 value{};
        value.from_uint64(format.format);
        if (auto const status = storage_handler_.on_set_descriptor_value(
                atdecc::AEM_COMMAND_SET_STREAM_FORMAT, id(format.descriptor_type, format.descriptor_index), make_const_span(value));
            status != AEM_STATUS_SUCCESS) {
            refused("stream format", format.descriptor_type, format.descriptor_index, status);
        }
    }
    for (auto const& source : saved.clock_sources) {
        // clock_source_index and the reserved doublet (AemClockSourcePayload's tail)
        std::array<uint8_t, 4> const value{
            static_cast<uint8_t>(source.clock_source >> 8U), static_cast<uint8_t>(source.clock_source & 0xFFU), 0, 0};
        if (auto const status = storage_handler_.on_set_descriptor_value(
                atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, id(DESCRIPTOR_CLOCK_DOMAIN, source.clock_domain), value);
            status != AEM_STATUS_SUCCESS) {
            refused("clock source", DESCRIPTOR_CLOCK_DOMAIN, source.clock_domain, status);
        }
    }
    apply_saved_audio_maps(saved);
    bool const offsets_stand = saved.configured_presentation_offset_ns == default_presentation_offset_ns();
    if (!saved.presentation_offsets.empty() && !offsets_stand) {
        log.status("kit: the configured presentation offset changed: the saved ones are dropped");
    }
    for (auto const& offset : saved.presentation_offsets) {
        if (!offsets_stand) {
            break;
        }
        uint8_t status = atdecc::AEM_STATUS_NOT_SUPPORTED;
        if (is_talker_index(offset.stream_output) && offset.ns <= atdecc::aem::MILAN_PRESENTATION_OFFSET_MAX_NS &&
            on_presentation_offset_changed_) {
            status = on_presentation_offset_changed_(offset.stream_output, offset.ns);
        }
        if (status != AEM_STATUS_SUCCESS) {
            refused("presentation offset", DESCRIPTOR_STREAM_OUTPUT, offset.stream_output, status);
            continue;
        }
        presentation_offset_ns_[offset.stream_output].store(offset.ns, std::memory_order_relaxed);
    }
    for (auto const& name : saved.names) {
        // A saved entity name stands only while the configuration still
        // names the entity as it did when it was saved.
        if (name.descriptor_type == atdecc::aem::DESCRIPTOR_ENTITY && name.descriptor_index == 0 && name.name_index == 0 &&
            saved.configured_entity_name != configured_entity_name_) {
            log.status("kit: the configured entity name changed: the saved one is dropped");
            continue;
        }
        if (auto const status = storage_handler_.on_set_name(
                id(name.descriptor_type, name.descriptor_index), name.name_index, atdecc::aem::AtdeccString{name.value});
            status != AEM_STATUS_SUCCESS) {
            refused("name", name.descriptor_type, name.descriptor_index, status);
        }
    }
    auto& mvu = host_.components().mvu_handler;
    mvu.set_system_unique_id(saved.system_unique_id);
    for (auto const& mcr : saved.media_clock_references) {
        nanoavb::MvuCommandHandler::McrInfo const info{
            .user_mcr_prio = mcr.user_priority, .domain_name = nanoavb::mcr_domain_name(mcr.domain_name)};
        if (!mvu.set_mcr_info(mcr.clock_domain, info)) {
            log.warning("kit: saved media clock reference of CLOCK_DOMAIN {}: no such clock domain: dropped", mcr.clock_domain);
        }
    }
}

void AvbEntityKit::apply_saved_listener_bindings()
{
    auto& listener = host_.components().acmp_listener;
    size_t armed = 0;
    for (auto const& binding : saved_bindings_) {
        bool const known = std::ranges::any_of(
            listener_specs_, [&binding](StreamSpec const& spec) { return spec.index == binding.stream_input; });
        if (!known) {
            host_.ctl_log().warning("kit: saved listener binding of STREAM_INPUT {}: no such input: dropped", binding.stream_input);
            continue;
        }
        // An input whose format changed is not the input the binding was
        // made for.
        if (auto const format = storage_handler_.current_stream_format(
                {.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = binding.stream_input});
            binding.format != 0 && (!format || format->to_uint64() != binding.format)) {
            host_.ctl_log().warning(
                "kit: saved listener binding of STREAM_INPUT {}: the input's format changed: dropped", binding.stream_input);
            continue;
        }
        ieee::Eui64 talker{};
        talker.from_uint64(binding.talker_entity_id);
        if (milan) {
            // Milan v1.2 Section 5.5.3.5.2: bound, waiting in PRB_W_AVAIL to
            // discover the talker, then probing it again.
            ieee::Eui64 controller{};
            controller.from_uint64(binding.controller_entity_id);
            if (listener.milan_sinks().restore(
                    binding.stream_input,
                    atdecc::MilanSinkBinding{
                        .talker_entity_id = talker,
                        .talker_unique_id = binding.talker_unique_id,
                        .controller_entity_id = controller,
                        .started = binding.started})) {
                listener_->set_stream_stopped(binding.stream_input, !binding.started);
                // Bound from here on: an UNBIND_RX is a change of binding.
                input_bound_[binding.stream_input] = true;
                listener_->reset_input_counters(binding.stream_input);
                ++armed;
            }
            continue;
        }
        listener.set_fast_connect_goal(binding.stream_input, talker, binding.talker_unique_id);
        ++armed;
    }
    if (armed != 0) {
        host_.ctl_log().status("acmp: {} saved listener binding(s) loaded; fast-connect armed", armed);
    }
    saved_bindings_.clear();
    // Sticky from here on: every successful connect is remembered, every goal
    // change (connect, retarget, controller DISCONNECT) saved once the
    // reactor pass that made it is done (after the ACMP response).
    listener.enable_sticky_bindings();
    listener.set_on_goals_changed([this] { persist_pending_ = true; });
}

auto AvbEntityKit::collect_persistent_state() const -> PersistentState
{
    PersistentState state{};
    state.entity_model_id = served_entity_model_id();
    state.configured_entity_name = configured_entity_name_;
    state.configured_presentation_offset_ns = default_presentation_offset_ns();
    if (auto const name = storage_handler_.entity_name().as_string_view(); name != configured_entity_name_) {
        state.names.push_back(
            {.descriptor_type = atdecc::aem::DESCRIPTOR_ENTITY, .descriptor_index = 0, .name_index = 0, .value = std::string{name}});
    }
    if (auto const* group = storage_handler_.group_name_override()) {
        state.names.push_back(
            {.descriptor_type = atdecc::aem::DESCRIPTOR_ENTITY,
             .descriptor_index = 0,
             .name_index = 1,
             .value = std::string{group->as_string_view()}});
    }
    storage_handler_.for_each_object_name_override(
        [&state](uint16_t const type, uint16_t const index, atdecc::aem::AtdeccString const& name) {
            state.names.push_back(
                {.descriptor_type = type, .descriptor_index = index, .name_index = 0, .value = std::string{name.as_string_view()}});
        });
    storage_handler_.for_each_runtime_stream_format([this, &state](uint16_t const type, uint16_t const index, ieee::Eui64 const& format) {
        // A stream's own format is the model's: nothing to keep.
        auto const authored = storage_handler_.authored_stream_format(
            {.configuration_index = 0, .descriptor_type = type, .descriptor_index = index});
        if (!authored || *authored != format) {
            state.stream_formats.push_back({.descriptor_type = type, .descriptor_index = index, .format = format.to_uint64()});
        }
    });
    storage_handler_.for_each_runtime_sampling_rate([&state](uint16_t const unit, uint32_t const rate) {
        state.sampling_rates.push_back({.audio_unit = unit, .rate = rate});
    });
    storage_handler_.for_each_runtime_clock_source([&state](uint16_t const domain, uint16_t const source) {
        state.clock_sources.push_back({.clock_domain = domain, .clock_source = source});
    });
    for (auto const& spec : talker_specs_) {
        if (auto const ns = presentation_offset_ns(spec.index); ns != default_presentation_offset_ns()) {
            state.presentation_offsets.push_back({.stream_output = spec.index, .ns = ns});
        }
    }
    if (listener_ != nullptr) {
        // Before the listener is up (start() arms them then), the saved ones.
        if (!saved_bindings_.empty()) {
            state.listener_bindings = saved_bindings_;
        } else {
            for (auto const& goal : host_.components().acmp_listener.fast_connect_goals()) {
                auto const format = storage_handler_.current_stream_format(
                    {.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = goal.listener_unique_id});
                state.listener_bindings.push_back(
                    {.stream_input = goal.listener_unique_id,
                     .talker_entity_id = goal.talker_entity_id.to_uint64(),
                     .talker_unique_id = goal.talker_unique_id,
                     .format = format ? format->to_uint64() : 0});
            }
        }
    }
    for (auto const port : dynamic_input_ports_) {
        auto const mappings = input_mappings(port);
        if (std::ranges::equal(mappings, default_input_mappings(port))) {
            continue;  // the default: nothing to keep
        }
        PersistedAudioMap map{.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, .descriptor_index = port, .mappings = {}};
        for (auto const& m : mappings) {
            map.mappings.push_back(
                {.stream_index = m.stream_index,
                 .stream_channel = m.stream_channel,
                 .cluster_offset = m.cluster_offset,
                 .cluster_channel = m.cluster_channel});
        }
        state.audio_maps.push_back(std::move(map));
    }
    auto const& mvu = host_.components().mvu_handler;
    state.system_unique_id = mvu.system_unique_id();
    nanoavb::MvuCommandHandler::McrInfo const defaults{.user_mcr_prio = mvu.default_mcr_priority()};
    for (size_t index = 0; index < mvu.clock_domain_count(); ++index) {
        if (auto const* info = mvu.mcr_info(index); info != nullptr && !(*info == defaults)) {
            auto const& field = info->domain_name;
            auto const length = static_cast<size_t>(std::ranges::find(field, '\0') - field.begin());
            state.media_clock_references.push_back(
                {.clock_domain = static_cast<uint16_t>(index),
                 .user_priority = info->user_mcr_prio,
                 .domain_name = std::string{field.data(), length}});
        }
    }
    return state;
}

void AvbEntityKit::persist()
{
    persist_pending_ = false;
    if (!persistence_active_) {
        return;
    }
    if (persistence_blocked_) {
        return;  // the file did not read at start: it is never overwritten this run
    }
    auto const state = collect_persistent_state();
    auto text = serialize_persistent_state(state);
    if (text == persisted_text_) {
        return;
    }
    if (auto const saved = save_persistent_state(config_.persistent_state_path, state); !saved) {
        host_.ctl_log().warning("kit: could not save the persistent state: error {}", saved.error().value());
        return;
    }
    persisted_text_ = std::move(text);
}

auto AvbEntityKit::make_talker_srp_info(StreamSpec const& spec) const -> nanoavb::TalkerStreamSrpInfo
{
    nanoavb::TalkerStreamSrpInfo info{};
    fill_talker_srp_identity(spec.index, info);
    // TSpec from the format word (kit phase 1) — no per-entity byte math to
    // keep in step with the model; the hardware shaper sizes by the same one.
    // Milan v1.3 Table 4.4 sizes the frame exactly; classic keeps one sample of headroom.
    auto const tspec = talker_tspec(spec);
    info.max_interval_frames = tspec.max_interval_frames;
    info.max_frame_size = milan_profile() ? milan_srp_max_frame_size(spec.format) : tspec.max_frame_size;
    info.accumulated_latency = 0;
    return info;
}

void AvbEntityKit::fill_talker_srp_identity(uint16_t const index, nanoavb::TalkerStreamSrpInfo& info) const
{
    // VLAN and priority are the SR class domain's in force: the configured
    // one, or the one adopted from the wire (adopt_domain); never the
    // header's defaults, which know nothing of how the frames are tagged.
    // ACMP's picture of the stream, where there is one, has the identity.
    auto const& domain = talker_msrp(index).domain();
    info.vlan_id = domain.sr_class_vid;
    info.priority = domain.sr_class_priority;
    if (auto const stream = host_.components().talker_stream(index); stream.has_value()) {
        info.stream_id = srp_stream_id(stream->stream_id);
        info.dest_address = stream->stream_dest_mac;
        info.vlan_id = stream->stream_vlan_id;
    }
}

void AvbEntityKit::advertise_talker_streams(TimePoint const /*time*/)
{
    // The control plane advertises: each stream declares when TalkerDeclarations
    // says so, after its MAAP address and, under Milan, interest.
    declarations_.set_active(true);
    update_talker_declarations(steady_now_ns(), true);
}

void AvbEntityKit::end_cycle(int64_t const now_ns)
{
    follow_media_clock(now_ns);
    follow_talker_holds(raw_at(now_ns));
    on_admission_timer(raw_at(now_ns));
    tell_changed_stream_info();
    save_talker_advertises(now_ns);
    follow_controls(now_ns);
}

void AvbEntityKit::follow_controls(int64_t const now_ns)
{
    save_control_values_if_due(now_ns);
    poll_host_sensors(now_ns);
}

void AvbEntityKit::follow_media_clock(int64_t const now_ns)
{
    poll_counters(now_ns);
    follow_crf_media_clock();  // after the fold: an interruption it counted is followed in this cycle
    count_media_clock();       // after it too: a CRF input that lost its lock in the fold is unlocked here
}

void AvbEntityKit::poll_counters(int64_t const now_ns)
{
    if (next_counters_fold_ns_.has_value() && now_ns < *next_counters_fold_ns_) {
        return;
    }
    bool const first = !next_counters_fold_ns_.has_value();
    next_counters_fold_ns_ = now_ns + COUNTERS_INTERVAL_NS;
    if (!first) {  // else the first interval starts now
        fold_stream_counters();
    }
}

void AvbEntityKit::fold_stream_counters()
{
    fold_output_counters();
    fold_input_counters();
    if (++counters_folds_ < COUNTERS_NOTIFY_FOLDS) {
        return;
    }
    counters_folds_ = 0;
    notify_changed_counters();
}

void AvbEntityKit::fold_output_counters()
{
    for (auto const& spec : talker_specs_) {
        if (spec.index >= output_counters_.size()) {
            continue;
        }
        bool const presence_changed = fold_output_presence(spec);
        if (output_counters_[spec.index].fold(talker_stream_totals(*talker_, spec.index)) || presence_changed) {
            output_counters_changed_[spec.index] = true;
        }
    }
}

void AvbEntityKit::fold_input_counters()
{
    if (listener_ == nullptr) {
        return;
    }
    for (auto const& spec : listener_specs_) {
        if (listener_->fold_input_counters(spec.index) && spec.index < input_counters_changed_.size()) {
            input_counters_changed_[spec.index] = true;
        }
    }
}

auto AvbEntityKit::take_counters_change(std::array<bool, MAX_ENTITY_STREAMS>& changed, uint16_t const index) const noexcept -> bool
{
    return index < changed.size() && std::exchange(changed[index], false) && milan_profile();
}

void AvbEntityKit::notify_changed_counters()
{
    // Milan v1.3 Table 5.20: a notification when a counter changed, one a second per descriptor
    // at most. IEEE 1722.1 asks for none: there the changes are dropped untold.
    auto& aem = host_.components().aem_handler;
    for (auto const& spec : talker_specs_) {
        if (take_counters_change(output_counters_changed_, spec.index)) {
            (void)aem.notify_counters_changed(DESCRIPTOR_STREAM_OUTPUT, spec.index);
        }
    }
    for (auto const& spec : listener_specs_) {
        if (take_counters_change(input_counters_changed_, spec.index)) {
            (void)aem.notify_counters_changed(DESCRIPTOR_STREAM_INPUT, spec.index);
        }
    }
    notify_entity_counters();
}

void AvbEntityKit::notify_entity_counters()
{
    auto& aem = host_.components().aem_handler;
    if (std::exchange(interface_counters_changed_, false) && milan_profile()) {
        (void)aem.notify_counters_changed(atdecc::aem::DESCRIPTOR_AVB_INTERFACE, 0);
    }
    if (std::exchange(domain_counters_changed_, false) && milan_profile()) {
        (void)aem.notify_counters_changed(atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, 0);
    }
}

auto AvbEntityKit::fold_output_presence(StreamSpec const& spec) noexcept -> bool
{
    // For change detection alone: GET_COUNTERS reads the presence when it answers.
    auto const reported = talker_->signal_presence(spec.index).transform([&spec](uint64_t const channels) {
        return reported_signal_presence(channels, spec.format.channels);
    });
    return std::exchange(output_presence_[spec.index], reported) != reported;
}

auto AvbEntityKit::output_channels(uint16_t const index) const noexcept -> uint16_t
{
    auto const* const it = std::ranges::find(talker_specs_, index, &StreamSpec::index);
    return it == talker_specs_.end() ? uint16_t{0} : it->format.channels;
}

}  // namespace statusbar::avb_entity
