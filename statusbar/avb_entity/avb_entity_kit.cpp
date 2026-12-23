// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// AvbEntityKit methods — the Entity Construction Kit facade (refactor phase D;
// the wiring bodies come verbatim from AvbEntityToneGenerator/AvbEntityAudioIO,
// which each carried a copy).

#include "statusbar/avb_entity/avb_entity_kit.hpp"

#include "statusbar/atdecc/atdecc_aecp_mvu.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_shaper.hpp"
#include "statusbar/avb_entity/avb_entity_stream_info.hpp"
#include "statusbar/buffer/file_write.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/net/net_interface_info.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <algorithm>
#include <array>
#include <system_error>
#include <utility>

namespace statusbar::avb_entity {

using statusbar::atdecc::aem::DESCRIPTOR_STREAM_INPUT;
using statusbar::atdecc::aem::DESCRIPTOR_STREAM_OUTPUT;
using statusbar::nanoavb::DomainInfo;

namespace {

/// Whether a Milan sink's binding, when it has one, is in the stopped state (Milan v1.3 Section 5.3.8.7).
[[nodiscard]] auto binding_waits(std::optional<atdecc::MilanBinding> const& binding) noexcept -> bool
{
    return binding.has_value() && binding->streaming_wait;
}

/// An ACMP stream_id as the StreamID SRP knows the stream by.
[[nodiscard]] auto srp_stream_id(ieee::Eui64 const& acmp_stream_id) noexcept -> nanoavb::StreamId
{
    nanoavb::StreamId stream_id{};
    (void)statusbar::tsn::load_unchecked(acmp_stream_id.span(), &stream_id);
    return stream_id;
}

/// The static destination MAC @p config gives a talker stream of @p kind (none for "other").
auto talker_dest_mac(AvbEntityAudioIOConfig const& config, StreamKind const kind) noexcept -> ieee::Eui48
{
    switch (kind) {
        case StreamKind::am824:
            return config.am824_talker_dest_mac;
        case StreamKind::aaf:
            return config.aaf_talker_dest_mac;
        case StreamKind::crf:
            return config.crf_talker_dest_mac;
        case StreamKind::other:
        default:
            return ieee::Eui48{};
    }
}

/// Descriptor (@p type, @p index) of @p host's model as a @p T; nullopt when there is none.
template <typename T>
[[nodiscard]] auto load_descriptor(AvbEntityHost const& host, uint16_t const type, uint16_t const index) -> std::optional<T>
{
    auto const blob = host.get_descriptor(type, index);
    if (!blob.has_value()) {
        return std::nullopt;
    }
    T desc{};
    span_load_padded(desc, *blob);
    return desc;
}

/// The AUDIO_CLUSTER at @p offset from @p port's base cluster; nullopt when there is none.
[[nodiscard]] auto audio_cluster(AvbEntityHost const& host, atdecc::aem::DescriptorStreamPort const& port, uint16_t const offset)
    -> std::optional<atdecc::aem::DescriptorAudioCluster>
{
    return load_descriptor<atdecc::aem::DescriptorAudioCluster>(
        host, atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER, static_cast<uint16_t>(port.base_cluster.get() + offset));
}

/// STREAM_PORT port_flags ASYNC_ and SYNC_SAMPLE_RATE_CONV (IEEE 1722.1-2021 Clause 7.2.13.1).
constexpr uint16_t PORT_FLAGS_SAMPLE_RATE_CONV = 0x0002 | 0x0004;

/// Whether @p port converts sample rates between its audio unit and its streams (Milan v1.3 Section 5.3.3.7).
[[nodiscard]] auto converts_rates(atdecc::aem::DescriptorStreamPort const& port) noexcept -> bool
{
    return (port.port_flags.get() & PORT_FLAGS_SAMPLE_RATE_CONV) != 0;
}

/// SET_CLOCK_SOURCE's body (IEEE 1722.1-2021 Clause 7.4.23.1): CLOCK_DOMAIN, its index, the source, reserved.
auto clock_source_command(uint16_t const clock_domain_index, uint16_t const clock_source_index) -> std::array<uint8_t, 8>
{
    std::array<uint8_t, 8> body{};
    span_store(std::span{body}.subspan(0, 2), atdecc::doublet_t{atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN});
    span_store(std::span{body}.subspan(2, 2), atdecc::doublet_t{clock_domain_index});
    span_store(std::span{body}.subspan(4, 2), atdecc::doublet_t{clock_source_index});
    return body;
}

/// Descriptor (@p type, @p index) of configuration 0.
auto descriptor_id(uint16_t const type, uint16_t const index) -> nanoavb::DescriptorId
{
    return nanoavb::DescriptorId{
        .ref = {.configuration_index = 0, .descriptor_type = type, .descriptor_index = index}, .symbol = 0};
}

/// A saved value of descriptor (@p type, @p index) the model refused with @p status: the model's stands.
void log_refused(logging::Logger log, uint16_t const type, uint16_t const index, uint8_t const status)
{
    log.warning("state: the saved value of descriptor {}:{} refused (status {}): the model's stands", type, index, status);
}

/// Whether another AUDIO_UNIT is in @p unit_zero's clock domain (then the domain's streams belong to neither alone).
auto shares_clock_domain(AvbEntityHost const& host, std::optional<atdecc::aem::DescriptorAudioUnit> const& unit_zero) -> bool
{
    for (uint16_t k = 1; unit_zero && k < UINT16_MAX; ++k) {
        auto const unit = load_descriptor<atdecc::aem::DescriptorAudioUnit>(host, atdecc::aem::DESCRIPTOR_AUDIO_UNIT, k);
        if (!unit) {
            return false;
        }
        if (unit->clock_domain_index == unit_zero->clock_domain_index) {
            return true;
        }
    }
    return false;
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
    , initial_rate_{sample_rate}
    , storage_handler_{handler}
    , audio_maps_{memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource()}
    , host_{handler, default_adp_advertiser_config(), talker_specs_.size(), 4, listener_specs_.size()}
    , unit_zero_{load_descriptor<atdecc::aem::DescriptorAudioUnit>(host_, atdecc::aem::DESCRIPTOR_AUDIO_UNIT, 0)}
    , unit_zero_shares_domain_{shares_clock_domain(host_, unit_zero_)}
    , gate_{config.gate_talker_on_listener, host_.components()}
    , talker_{nanoavb::make_model_ptr<TalkerStreams>(
          memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource(),
          TalkerStreamsConfig{
              .sample_rate = sample_rate,
              .vlan_id = config.vlan_id,
              .stream_pcp = config.stream_pcp,
              .held_frame_octets = largest_talker_frames(talker_specs_, handler.storage(), 0),
              .frame_octets = std::ranges::max(largest_talker_frames(talker_specs_, handler.storage(), 0))},
          media_clock,
          last_gptp_ns,
          memory_resource)}
    , crf_recovery_{CrfClockRecovery::Config{.event_rate_hz = sample_rate}}
    , first_am824_clock_{sample_rate}
    , further_am824_clocks_{memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource()}
    , media_clock_{media_clock}
    , media_gptp_ns_{last_gptp_ns}
    , active_clock_source_{initial_clock_source}
    , crf_clock_source_index_{crf_clock_source_index}
    , clock_source_kinds_{clock_source_kinds(handler.storage())}
{  // NOLINT(statusbar-block-statements) the kit's construction phases, in order
    add_further_interfaces(memory_resource);
    settle_state_for_model();  // before any saved state is read
    adopt_crf_pair_clock_source();
    adopt_am824_clock_sources();
    make_listener_streams(last_gptp_ns, audio_sink, memory_resource);

    admitted_ = admitted_talker_streams(RawTimePoint{});  // a new gate has no stamp: any instant will do
    configure_milan();
    // ATDECC descriptor wire version: "2016" emits descriptors at their 1722.1-2013/2016 lengths
    // for controllers that reject the 2021 ones; "2021" the full forms; empty, the profile's
    // (effective_atdecc_version).
    host_.components().aem_handler.set_legacy_2016(effective_atdecc_version(config_) != "2021");

    configure_profile();
    configure_talker_streams();
    configure_class_a_domain();
    wire_controller_hooks();
}

void AvbEntityKit::adopt_crf_pair_clock_source()
{
    auto const crf_input = crf_clock_source_input();
    auto const peer = crf_input ? redundant_peer_of(DESCRIPTOR_STREAM_INPUT, *crf_input) : std::nullopt;
    crf_pair_clock_source_ = peer ? find_input_stream_clock_source(storage_handler_.storage(), *peer) : std::nullopt;
}

void AvbEntityKit::make_listener_streams(
    std::atomic<int64_t>& last_gptp_ns, StreamRxAudioSink* const audio_sink, std::pmr::memory_resource* const memory_resource)
{
    if (listener_specs_.empty()) {
        return;
    }
    auto* const resource = memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource();
    listener_ = nanoavb::make_model_ptr<ListenerStreams>(
        resource, config_.lock_tolerance_ns, host_.components(), last_gptp_ns, audio_sink, listener_specs_.size(), resource);
    listener_->set_presentation_offset_ns(effective_presentation_offset_ns(config_));
}

void AvbEntityKit::add_further_interfaces(std::pmr::memory_resource* const memory_resource)
{
    // What the components make for the profile and the further interfaces comes from the entity's room.
    host_.components().set_memory_resource(memory_resource);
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
    keep_stream_records();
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

void AvbEntityKit::keep_stream_records()
{
    // Each interface's MSRP keeps a Talker Advertise record for every talker stream it will be handed,
    // and records for the talker of every input: the streams the network declares arrive from link-up
    // on, before the hand-over and before an input is bound, and would otherwise take them all on a
    // network with as many streams as the table has records.
    auto& components = host_.components();
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        auto const talks = [&components, i](StreamSpec const& spec) { return components.talker_stream_interface(spec.index) == i; };
        auto const hears = [&components, i](StreamSpec const& spec) {
            return components.listener_stream_interface(spec.index) == i;
        };
        components.msrp(i).keep_talker_records(static_cast<size_t>(std::ranges::count_if(talker_specs_, talks)));
        components.msrp(i).keep_input_records(static_cast<size_t>(std::ranges::count_if(listener_specs_, hears)));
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

auto AvbEntityKit::further_interface(uint16_t const avb_interface) const noexcept -> AvbEntityAudioIOConfig::FurtherInterface const*
{
    bool const further = avb_interface != 0 && avb_interface <= config_.further_interfaces.size();
    return further ? &config_.further_interfaces[avb_interface - 1U] : nullptr;
}

auto AvbEntityKit::known_interface_mac(uint16_t const avb_interface) const -> std::optional<ieee::Eui48>
{
    auto const* const further = further_interface(avb_interface);
    auto const& told = further == nullptr ? config_.interface_mac : further->mac;
    return told.has_value() ? told : net::interface_hardware_address(interface_name(avb_interface));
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
        if (same_port || (mac.has_value() && (mac == known_interface_mac(0)))) {
            host_.ctl_log().error(
                "interfaces: AVB_INTERFACE {} is on the same {} as AVB_INTERFACE 0",
                i,
                same_port ? logging::lit("network interface") : logging::lit("MAC address"));
            return failure(std::make_error_code(std::errc::invalid_argument));
        }
        if (auto const shared = interface_sharing_pin_path(i)) {
            host_.ctl_log().error("interfaces: AVB_INTERFACE {} pins its XDP program where AVB_INTERFACE {} does", i, *shared);
            return failure(std::make_error_code(std::errc::invalid_argument));
        }
    }
    return success();
}

auto AvbEntityKit::interface_sharing_pin_path(uint16_t const avb_interface) const -> std::optional<uint16_t>
{
    // One pin directory is one NIC's program: a second interface opening there would replace the first's.
    auto const pin_path = interface_xdp_pin_path(avb_interface);
    for (uint16_t i = 0; i < avb_interface && !pin_path.empty(); ++i) {
        if (interface_xdp_pin_path(i) == pin_path) {
            return i;
        }
    }
    return std::nullopt;
}

auto AvbEntityKit::talker_msrp(uint16_t const index) noexcept -> nanoavb::MsrpHandler<>&
{
    return host_.components().msrp(host_.components().talker_stream_interface(index));
}

auto AvbEntityKit::talker_msrp(uint16_t const index) const noexcept -> nanoavb::MsrpHandler<> const&
{
    return host_.components().msrp(host_.components().talker_stream_interface(index));
}

auto AvbEntityKit::talker_declarable(uint16_t const idx) const noexcept -> bool
{
    auto const avb_interface = host_.components().talker_stream_interface(idx);
    return host_.streams_up(avb_interface) && maaps_.at(avb_interface).ready();
}

auto AvbEntityKit::msrp_of_stream_id(nanoavb::StreamId const& stream_id) noexcept -> nanoavb::MsrpHandler<>&
{
    auto const* const spec =
        std::ranges::find_if(talker_specs_, [&](StreamSpec const& s) { return make_talker_srp_info(s).stream_id == stream_id; });
    return talker_msrp(spec != talker_specs_.end() ? spec->index : uint16_t{0xFFFF});
}

auto AvbEntityKit::stream_base_mac(uint16_t const avb_interface) const -> ieee::Eui48
{
    auto const* const further = further_interface(avb_interface);
    if (further == nullptr) {
        return stream_base_mac_for(config_.interface_mac, config_.interface_name, config_.entity_id);
    }
    return stream_base_mac_for(further->mac, further->name, config_.entity_id);
}

auto AvbEntityKit::runs_redundant_streams() const noexcept -> bool
{
    auto const paired = [](StreamSpec const& spec) { return spec.redundant_peer.has_value(); };
    return (host_.avb_interface_count() > 1) &&
        (std::ranges::any_of(talker_specs_, paired) || std::ranges::any_of(listener_specs_, paired));
}

void AvbEntityKit::on_link_up(uint16_t const avb_interface, TimePoint const time)
{
    // MAAP first, the host after; each interface has its own acquirer, on its own link. A repeat Link Up
    // would restart the probe sequence. The first ENTITY_AVAILABLE goes once the block is defended (the acquirer's ready).
    auto& maap = maaps_.at(avb_interface);
    stream_ports_.at(avb_interface).set_carrier(true);
    if (!std::exchange(link_up_.at(avb_interface), true)) {
        maap.port_operational(time);
        host_.hold_adp(avb_interface, !maap.ready());
    }
    if (avb_interface == 0) {
        count_link(true);
    }
    host_.on_link_up(avb_interface, time);
}

void AvbEntityKit::on_link_down(uint16_t const avb_interface, TimePoint const time)
{
    link_up_.at(avb_interface) = false;
    stream_ports_.at(avb_interface).set_carrier(false);  // its frames' lateness is not counted until the link is back
    if (avb_interface == 0) {
        count_link(false);
    }
    host_.on_link_down(avb_interface, time);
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

void AvbEntityKit::configure_milan()
{
    // Advertised, so reported from the start: no signal until the application says otherwise.
    for (auto const& spec : reports_signal_presence() ? std::span{talker_specs_} : std::span<StreamSpec const>{}) {
        // A talker spec's index is below MAX_ENTITY_STREAMS, and an index past it is all this refuses.
        (void)talker_->set_signal_presence(spec.index, 0);
    }
}

void AvbEntityKit::configure_talker_streams()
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
            spec.index, stream_id_for(bases.at(i), spec.index, i), talker_dest_mac(config_, spec.format.kind), config_.vlan_id);
    }
    // Milan v1.2 Section 5.3.7.6: every stream output starts at the
    // configured presentation offset (2 ms by default), within the range a
    // controller may set (0..0x7FFFFFFF ns).
    for (auto& offset : presentation_offset_ns_) {
        offset.store(default_presentation_offset_ns(), std::memory_order_relaxed);
    }
    host_.set_on_grandmaster_transition(
        [this](GrandmasterTransition const transition) { notify_talker_of_transition(transition); });
}

void AvbEntityKit::notify_talker_of_transition(GrandmasterTransition const transition) noexcept
{
    count_grandmaster(transition == GrandmasterTransition::changed || transition == GrandmasterTransition::own);
    switch (transition) {  // NOLINT(statusbar-block-statements) one case per transition
        case GrandmasterTransition::changed:
            talker_->notify_grandmaster_changed(0, gate_.told_time());  // the reactor cycle's instant, as the loop told it
            return;
        case GrandmasterTransition::lost:
            talker_->notify_grandmaster_lost(0);
            return;
        case GrandmasterTransition::own:
            talker_->notify_own_grandmaster(0);
            return;
        case GrandmasterTransition::unchanged:
            return;
    }
}

void AvbEntityKit::follow_grandmaster()
{
    for (size_t i = 0; i < host_.avb_interface_count(); ++i) {
        follow_grandmaster_of(static_cast<uint16_t>(i));
        host_.net_handlers(i)->atdecc_handler().set_recheck_adp_on_grandmaster_change(
            config_.milan_recheck_adp_on_grandmaster_change);
    }
}

void AvbEntityKit::follow_grandmaster_of(uint16_t const avb_interface)
{
    // AVTP tu (IEEE 1722-2016 Clause 4.4.4.7, Milan v1.3 Section 4.3.5.2) from each interface's
    // Announce handler's own observer, which an integrator's GptpAnnounceCallbacks do not replace.
    // Milan v1.3 8.3.4: each AVB interface is its own gPTP end station.
    auto& announces = host_.net_handlers(avb_interface)->gptp_handler();
    announces.set_on_grandmaster_changed([this, &announces, avb_interface](int64_t) {
        notify_talker_of_grandmaster(avb_interface, announces.has_grandmaster());
        if (avb_interface == 0) {
            count_grandmaster(announces.has_grandmaster() && !host_.follows_parent_grandmaster());
        }
    });
    notify_talker_of_grandmaster(avb_interface, announces.has_grandmaster());
}

void AvbEntityKit::notify_talker_of_grandmaster(uint16_t const avb_interface, bool const in_force) noexcept
{
    if (avb_interface == 0 && host_.follows_parent_grandmaster()) {
        return;  // the gPTP stack's transitions drive interface 0's tu (notify_talker_of_transition)
    }
    if (in_force) {
        // the reactor cycle's instant, as the loop told it
        talker_->notify_grandmaster_changed(avb_interface, gate_.told_time());
        return;
    }
    lose_announced_grandmaster(avb_interface);
}

void AvbEntityKit::lose_announced_grandmaster(uint16_t const avb_interface)
{
    if (avb_interface == 0 && host_.own_grandmaster_in_force()) {
        talker_->notify_own_grandmaster(0);  // a running window cut short
        return;
    }
    talker_->notify_grandmaster_lost(avb_interface);
}

void AvbEntityKit::configure_profile()
{  // NOLINT(statusbar-block-statements) one setting per difference between the profiles
    // IDENTIFY honours acquire and lock unless the configuration says otherwise.
    host_.components().aem_handler.set_identify_bypasses_exclusive_access(config_.identify_bypasses_lock);
    show_identify_on_led();
    // Where 1722.1 and Milan differ, the profile decides: the AEM handler's answers and, for SRP, the MRP
    // timers (Table 4.3), Domain adoption (4.2.7.2.1) and instant leave (4.2.7.2.2). A Milan model also
    // answers GET_MILAN_INFO, whichever profile it is held to.
    bool const milan = milan_profile();
    host_.components().aem_handler.set_profile(
        milan ? nanoavb::AemCommandHandler::Profile::milan13 : nanoavb::AemCommandHandler::Profile::classic);
    install_milan_info();
    apply_acmp_profile(milan);
    // Milan v1.3 4.3.3.1: a Talker attribute is declared only while a listener wants the stream. Each AVB
    // interface adopts its own network's Domain (8.3.5).
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        auto& msrp = host_.components().msrp(i);
        msrp.set_adopt_domain(milan);
        msrp.set_instant_leave(milan);
        msrp.set_talker_waits_for_listener(milan);
    }
    apply_mrp_timers(milan);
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
    if (!milan) {
        return;
    }
    host_.components().use_milan_acmp();
    // 5.5.4.1: a Milan talker streams "as long as bandwidth is reserved for its stream": no connection
    // for the gate to wait for, and it closes with the Listener's registration (held through a LeaveAll).
    gate_.set_needs_acmp_connection(false);
    gate_.set_listener_grace(std::chrono::seconds{0});
}

void AvbEntityKit::configure_class_a_domain()
{
    // The VID itself is registered at start() (stop() withdraws it). Each AVB interface has its own SRP.
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        auto& msrp = host_.components().msrp(i);
        msrp.set_domain(DomainInfo{.sr_class_id = 6, .sr_class_priority = 3, .sr_class_vid = config_.vlan_id});
        msrp.set_redeclare_registered_listeners(config_.redeclare_registered_listeners);
        msrp.set_suppress_leaveall(config_.suppress_leaveall);
    }
    // Each AVB interface adopts its network's Domain, and its streams move with it (follow_domain): the two
    // networks of a redundant entity need not agree (Milan v1.3 8.3.5).
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        host_.components().msrp(i).set_on_domain_adopted(
            [this, i](DomainInfo const& domain, TimePoint const now) { follow_domain(i, domain, now); });
    }
}

void AvbEntityKit::wire_controller_hooks()
{
    wire_storage_hooks();
    wire_dynamic_mappings();
    wire_presentation_offsets();
    host_.components().aem_handler.set_redundant_peer_of(
        [this](uint16_t const type, uint16_t const index) { return redundant_peer_of(type, index); });
    host_.components().aem_handler.set_stream_running(
        [this](uint16_t const type, uint16_t const index) { return stream_running(type, index); });
    // A Milan sink's binding changed (saved by the host): counters, stopped states, the kit's save.
    host_.set_on_milan_bindings_changed([this]() { follow_milan_bindings(); });
}

void AvbEntityKit::wire_storage_hooks()
{
    // Storage-handler built-in hooks (all reactor thread):
    // Per-control dispatch (kit phase 4): the generic CONTROL built-in calls
    // back with each accepted SET_CONTROL; bound symbols get their handler's
    // verdict, everything else is accepted (store/serve only).
    storage_handler_.set_on_control_changed([this](uint16_t control_index, std::span<uint8_t const> value) -> uint8_t {
        return control_changed(control_index, value);
    });
    // A controller's STOP_STREAMING gates the talker slot and START reopens it. It shows in GET_STREAM_INFO
    // as STREAMING_WAIT (IEEE 1722.1-2021 Table 7-145), notified unsolicited to every subscribed controller
    // (Clause 7.5.2) beside the command's own echo.
    storage_handler_.set_on_streaming_changed([this](uint16_t const type, uint16_t const index, bool const streaming) -> uint8_t {
        return on_streaming_changed(type, index, streaming);
    });
    // SET_STREAM_FORMAT: the kit's checks, then the entity's data plane (see the
    // header), so no descriptor reports a format the streams are not using (and
    // none is saved). SET_SAMPLING_RATE re-times AUDIO_UNIT 0's streams through it.
    storage_handler_.set_on_stream_format_changed(
        [this](uint16_t const type, uint16_t const index, uint64_t const format) -> uint8_t {
            return change_stream_format(type, index, format);
        });
    storage_handler_.set_on_sampling_rate_changed(
        [this](uint16_t const unit, uint32_t const rate) -> uint8_t { return change_sampling_rate(unit, rate); });
    // SET_CLOCK_SOURCE (IEEE 1722.1-2021 Clause 7.4.23) on any CLOCK_DOMAIN: a source the entity
    // runs, then the entity's hook; domain 0's active source is what media_rate() reads per tick.
    storage_handler_.set_on_clock_source_changed(
        [this](uint16_t const domain, uint16_t const source) -> uint8_t { return change_clock_source(domain, source); });
}

auto AvbEntityKit::change_clock_source(uint16_t const domain, uint16_t const source) -> uint8_t
{
    // IEEE 1722.1-2021 Table 7-126: "the target of the command is not supported".
    if ((domain == 0) && (!clock_source_runs(source))) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    if (auto const status = ask_clock_source_hook(domain, source); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    // The two clock sources of a CRF pair are one clock (Milan v1.3 8.3.2.3.3): from one to the other
    // restarts nothing.
    if (auto const before = domain == 0 ? active_clock_source_.exchange(source, std::memory_order_acq_rel) : source;
        (before != source) && (!(is_crf_clock_source(before) && is_crf_clock_source(source)))) {
        restart_media_clock(domain);
    }
    save_clock_sources(domain, source);
    return atdecc::AEM_STATUS_SUCCESS;
}

auto AvbEntityKit::ask_clock_source_hook(uint16_t const domain, uint16_t const source) -> uint8_t
{
    if (!on_clock_source_changed_ || applying_local_clock_source_) {
        return atdecc::AEM_STATUS_SUCCESS;
    }
    return on_clock_source_changed_(domain, source);
}

void AvbEntityKit::run_clock_source(std::string_view const symbol)
{
    auto const entry = host_.descriptor_for_symbol(symbol_code(symbol));
    if (entry.has_value() && (entry->descriptor_type == atdecc::aem::DESCRIPTOR_CLOCK_SOURCE) &&
        (entry->descriptor_index < MAX_CLOCK_SOURCES)) {
        external_clock_sources_run_.set(entry->descriptor_index);
    }
}

auto AvbEntityKit::clock_sources_file(bool const make) -> std::string
{
    if (make) {
        return state_file(std::string{}, entity_state_file::CLOCK_SOURCES, true);
    }
    if (config_.state_dir.empty()) {
        return {};
    }
    auto const dir = entity_state_dir_path(config_.state_dir, host_.components().acmp_listener.entity_id());
    return entity_state_file_path(dir, entity_state_file::CLOCK_SOURCES);
}

namespace {

[[nodiscard]] auto clock_domain_ref(uint16_t const index) noexcept -> nanoavb::DescriptorRef
{
    return {.configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, .descriptor_index = index};
}

}  // namespace

void AvbEntityKit::save_clock_sources(uint16_t const domain, uint16_t const source)
{
    // Milan v1.3 5.3.11.1: "The current clock source shall be saved in a
    // non-volatile memory and restored after a power cycle."
    auto const path = left_unread(entity_state_file::CLOCK_SOURCES) ? std::string{} : clock_sources_file(true);
    if (path.empty()) {
        return;
    }
    SavedClockSources sources{};
    for (uint16_t index = 0; index < MAX_SAVED_CLOCK_SOURCES; ++index) {
        auto const in_force =
            index == domain ? std::optional{source} : storage_handler_.current_clock_source(clock_domain_ref(index));
        if (in_force.has_value()) {
            sources.push_back(SavedClockSource{.clock_domain = index, .clock_source = *in_force});
        }
    }
    if (auto const saved = avb_entity::save_clock_sources(path, sources); !saved) {
        host_.ctl_log().error("state: the clock sources were not saved (error {})", saved.error().value());
    }
}

void AvbEntityKit::restore_clock_sources()
{
    auto const path = config_.kit_data_plane ? std::string{} : clock_sources_file(false);
    if (path.empty()) {
        return;  // kit_data_plane: they go back through SET_CLOCK_SOURCE (restore_data_plane_settings)
    }
    auto const saved = load_clock_sources(path);
    if (!saved.has_value()) {
        host_.ctl_log().error(
            "state: the saved clock sources cannot be read (error {}); the clock domains keep their authored sources",
            saved.error().value());
        return;
    }
    for (auto const& one : *saved) {
        restore_clock_source(one);
    }
}

void AvbEntityKit::restore_clock_source(SavedClockSource const& saved)
{
    // Asked in this order, so that nothing is taken unless both take it: the
    // entity can run it, the model still lists it.
    bool const taken = ((saved.clock_domain != 0) || clock_source_runs(saved.clock_source)) &&
        storage_handler_.set_runtime_clock_source(clock_domain_ref(saved.clock_domain), saved.clock_source);
    if (!taken) {
        host_.ctl_log().status(
            "state: the saved clock source {} of clock domain {} is not one it has now; it keeps its authored source",
            saved.clock_source,
            saved.clock_domain);
        return;
    }
    if (saved.clock_domain == 0) {
        active_clock_source_.store(saved.clock_source, std::memory_order_release);
    }
}

void AvbEntityKit::restore_saved_state(TimePoint const now)
{
    restore_entity_name();
    restore_user_names();
    restore_presentation_offsets();
    restore_milan_settings();
    restore_clock_sources();
    restore_talker_holds(now);
}

void AvbEntityKit::restore_milan_settings()
{
    // Milan v1.3 5.4.4.2 and 5.4.4.4: the system unique id, its name, and each clock domain's user
    // priority and domain name "shall be preserved through power cycles".
    watch_milan_settings();
    auto const path = state_kind_file(entity_state_file::MILAN_SETTINGS, false);
    auto const saved = path.empty() ? success(SavedMilanSettings{}) : load_milan_settings(path);
    if (!saved) {
        host_.ctl_log().error(
            "state: the saved Milan settings could not be read (error {}); the defaults are used", saved.error().value());
        return;
    }
    apply_milan_settings(*saved);
}

void AvbEntityKit::watch_milan_settings()
{
    auto& aem = host_.components().aem_handler;
    aem.set_on_system_unique_id_changed([this](atdecc::MvuSystemUniqueIdPayload const&) { save_milan_settings(); });
    aem.set_on_mcr_info_changed([this](uint16_t) { save_milan_settings(); });
}

void AvbEntityKit::apply_milan_settings(SavedMilanSettings const& saved)
{
    auto& aem = host_.components().aem_handler;
    size_t left = saved.system.has_value() && !aem.restore_system_unique_id(saved.system->id, saved.system->name) ? 1U : 0U;
    for (auto const& domain : saved.domains) {
        left += aem.restore_mcr_info(domain.clock_domain, domain.user_priority, domain.domain_name) ? 0U : 1U;
    }
    if (left != 0) {
        host_.ctl_log().status("state: {} saved Milan settings were not taken", left);
    }
}

auto AvbEntityKit::milan_settings_to_keep() const -> SavedMilanSettings
{
    auto const& aem = host_.components().aem_handler;
    SavedMilanSettings keep{};
    auto const system = aem.system_unique_id();
    if (system.system_unique_id.get() != 0 || system.system_name.length() != 0) {
        keep.system = SavedSystemUniqueId{.id = system.system_unique_id.get(), .name = system.system_name};
    }
    for (uint16_t index = 0; index < nanoavb::AemCommandHandler::MAX_CLOCK_DOMAINS; ++index) {
        auto const info = aem.media_clock_reference_info(index);
        bool const named = info.media_clock_domain_name.as_string_view() != atdecc::MVU_DEFAULT_MEDIA_CLOCK_DOMAIN_NAME;
        if (named || aem.user_mcr_priority(index).has_value()) {
            (void)keep.domains.try_push_back(
                {.clock_domain = index,
                 .user_priority = aem.user_mcr_priority(index),
                 .domain_name = info.media_clock_domain_name});
        }
    }
    return keep;
}

void AvbEntityKit::save_milan_settings()
{
    auto const path = state_kind_file(entity_state_file::MILAN_SETTINGS, true);
    if (path.empty()) {
        return;
    }
    if (auto const saved = avb_entity::save_milan_settings(path, milan_settings_to_keep()); !saved) {
        host_.ctl_log().error("state: the Milan settings were not saved (error {})", saved.error().value());
    }
}

auto AvbEntityKit::entity_name_file(bool const make) -> std::string
{
    return state_kind_file(entity_state_file::ENTITY_NAME, make);
}

auto AvbEntityKit::state_kind_file(std::string_view const kind, bool const make) -> std::string
{
    if (make) {
        return state_file(std::string{}, kind, true);
    }
    if (config_.state_dir.empty()) {
        return {};
    }
    auto const dir = entity_state_dir_path(config_.state_dir, host_.components().acmp_listener.entity_id());
    return entity_state_file_path(dir, kind);
}

void AvbEntityKit::restore_user_names()
{
    // Milan v1.3 5.3.13: the names "shall be modifiable by the user", and "the PAAD-AE shall save
    // them in a non-volatile memory and restore them after a power cycle".
    storage_handler_.manage_user_names();
    storage_handler_.set_on_names_changed([this] { save_user_names(); });
    auto const path = state_kind_file(entity_state_file::USER_NAMES, false);
    auto const saved = path.empty() ? success(SavedUserNames{}) : load_user_names(path);
    if (!saved) {
        host_.ctl_log().error("state: the saved names could not be read (error {}); the model's are used", saved.error().value());
        return;
    }
    apply_user_names(*saved);
}

void AvbEntityKit::apply_user_names(SavedUserNames const& saved)
{
    if (saved.group.has_value()) {
        storage_handler_.restore_group_name(*saved.group);
    }
    size_t gone = 0;
    for (auto const& object : saved.objects) {
        gone += storage_handler_.restore_object_name(object.descriptor_type, object.descriptor_index, object.name) ? 0U : 1U;
    }
    if (gone != 0) {
        host_.ctl_log().status("state: {} saved names are of objects the model no longer has", gone);
    }
}

void AvbEntityKit::save_user_names()
{
    auto const path = state_kind_file(entity_state_file::USER_NAMES, true);
    if (path.empty()) {
        return;
    }
    SavedUserNames names{.group = storage_handler_.group_name_override()};
    for (auto const& object : storage_handler_.object_name_overrides()) {
        names.objects.push_back(
            {.descriptor_type = object.descriptor_type, .descriptor_index = object.descriptor_index, .name = object.name});
    }
    if (auto const saved = avb_entity::save_user_names(path, names); !saved) {
        host_.ctl_log().error("state: the names were not saved (error {})", saved.error().value());
    }
}

auto AvbEntityKit::save_entity_name(atdecc::aem::AtdeccString const& name) -> uint8_t
{
    // Milan v1.3 5.3.13: "The PAAD-AE shall save them in a non-volatile memory and restore them
    // after a power cycle." A name that cannot be saved is the entity's all the same until it stops.
    auto const path = entity_name_file(true);
    if (auto const saved = path.empty() ? success() : avb_entity::save_entity_name(path, name); !saved) {
        host_.ctl_log().error("state: the entity name was not saved (error {})", saved.error().value());
    }
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::restore_entity_name()
{
    storage_handler_.set_on_entity_name_changed(
        [this](atdecc::aem::AtdeccString const& name) -> uint8_t { return save_entity_name(name); });
    auto const path = entity_name_file(false);
    auto const saved = path.empty() ? success(std::optional<atdecc::aem::AtdeccString>{}) : load_entity_name(path);
    if (!saved) {
        host_.ctl_log().error(
            "state: the saved entity name could not be read (error {}); the configured one is used", saved.error().value());
        return;
    }
    if (saved->has_value()) {
        storage_handler_.manage_entity_name(**saved);
        host_.ctl_log().status("state: the entity name a controller set is back in force");
    }
}

auto AvbEntityKit::talker_advertises_file(bool const make) -> std::string
{
    if (make || !config_.talker_advertises_file.empty()) {
        return state_file(config_.talker_advertises_file, entity_state_file::TALKER_ADVERTISES, make);
    }
    if (config_.state_dir.empty()) {
        return {};
    }
    auto const dir = entity_state_dir_path(config_.state_dir, host_.components().acmp_listener.entity_id());
    return entity_state_file_path(dir, entity_state_file::TALKER_ADVERTISES);
}

void AvbEntityKit::restore_talker_holds(TimePoint const now)
{
    // IEEE 802.1Q 35.2.2.8: a stream that comes back with another FirstValue
    // under its StreamID waits two LeaveAll periods. Only what the last run
    // left in the state directory can say that the value changed.
    talker_streams_handed_ = false;
    auto const path = talker_advertises_file(false);
    auto const saved = path.empty() ? success(SavedTalkerAdvertises{}) : load_talker_advertises(path);
    if (!saved.has_value()) {
        host_.ctl_log().error(
            "state: the saved Talker Advertises cannot be read (error {}); no stream is held back", saved.error().value());
        return;
    }
    kept_talker_advertises_ = *saved;
    for (auto const& one : kept_talker_advertises_) {
        auto const info = talker_srp_info(one);
        if (auto const held = msrp_of_stream_id(info.stream_id).talker_hold_after_restart(info, now); !held) {
            // No Talker Advertise record for it: more streams saved than this entity has (the port keeps
            // one for each of its own). The stream, handed over with other parameters, is not held back.
            host_.ctl_log().warning(
                "msrp: a saved Talker Advertise could not be held (error {}); its stream is not held back", held.error().value());
        }
    }
}

void AvbEntityKit::follow_talker_holds(RawTimePoint const now)
{
    bool changed = false;
    for (auto const& spec : talker_specs_) {
        changed = follow_talker_hold(spec) || changed;
    }
    if (changed) {
        notify_admission(now);
    }
}

auto AvbEntityKit::follow_talker_hold(StreamSpec const& spec) -> bool
{
    auto const stream_id = make_talker_srp_info(spec).stream_id;
    bool const held = talker_msrp(spec.index).talker_held(stream_id);
    if (!gate_.note_advertise_held(spec.index, held)) {
        return false;
    }
    host_.ctl_log().status("srp: talker stream {} Talker Advertise {}", spec.index, talker_hold_words(spec.index, stream_id, held));
    return true;
}

auto AvbEntityKit::talker_hold_words(uint16_t const index, nanoavb::StreamId const& stream_id, bool const held) const
    -> logging::StrLit
{
    auto const* const stream = talker_msrp(index).get_talker_stream(stream_id);
    if (held) {
        // Failed: the stream was declared and handed a greater latency (35.2.2.8.6).
        bool const failed = stream != nullptr && stream->state == nanoavb::TalkerReservationState::Failed;
        return failed
            ? logging::lit("held back two LeaveAll periods: its latency grew (IEEE 802.1Q 35.2.2.8.6)")
            : logging::lit("held back two LeaveAll periods: its parameters are not those of the last run (IEEE 802.1Q 35.2.2.8)");
    }
    // A hold ends with the value declared, or, where the handler waits for a
    // listener, with nobody wanting the stream any more: then nothing went out.
    return talker_msrp(index).talker_declared(stream_id) ? logging::lit("no longer held back: declared")
                                                         : logging::lit("no longer held back: no listener wants the stream now");
}

void AvbEntityKit::save_talker_advertises(int64_t const now_ns)
{
    static constexpr int64_t LOOK_EVERY_NS = 1'000'000'000;
    if (!talker_streams_handed_ || now_ns < talker_advertises_look_ns_) {
        return;
    }
    talker_advertises_look_ns_ = now_ns + LOOK_EVERY_NS;
    auto const kept = talker_advertises_to_keep();
    if (!std::ranges::equal(kept, kept_talker_advertises_)) {
        write_talker_advertises(kept);
    }
}

auto AvbEntityKit::talker_advertises_to_keep() const -> SavedTalkerAdvertises
{
    SavedTalkerAdvertises kept{};
    for (auto const& spec : talker_specs_) {
        if (auto const one = talker_advertise_to_keep(spec); one.has_value()) {
            (void)kept.try_push_back(*one);
        }
    }
    return kept;
}

auto AvbEntityKit::talker_advertise_to_keep(StreamSpec const& spec) const -> std::optional<SavedTalkerAdvertise>
{
    auto const info = make_talker_srp_info(spec);
    // While a wait runs for the stream, the bridges last had the value of
    // before: the file keeps that line, so a restart inside the wait holds
    // the stream back again.
    if (!talker_msrp(spec.index).talker_hold_running(info.stream_id)) {
        return saved_talker_advertise(info);
    }
    auto const* const before =
        std::ranges::find(kept_talker_advertises_, info.stream_id.to_uint64(), &SavedTalkerAdvertise::stream_id);
    return before != kept_talker_advertises_.end() ? std::optional{*before} : std::nullopt;
}

void AvbEntityKit::write_talker_advertises(SavedTalkerAdvertises const& kept)
{
    kept_talker_advertises_ = kept;
    auto const path = talker_advertises_file(true);
    if (path.empty()) {
        return;
    }
    if (auto const saved = avb_entity::save_talker_advertises(path, kept); !saved) {
        host_.ctl_log().error("state: the Talker Advertises were not saved (error {})", saved.error().value());
    }
}

namespace {

/// Whether @p spec's media clock restart is asked through its redundant peer, which @p asked asks too: a pair's legs
/// count restarts on one counter (TalkerStreams::toggle_media_clock_restart), so the pair is asked once, at its lower
/// index, and a send between two asks cannot toggle it twice.
template <class Asked>
auto restart_asked_through_peer(StreamSpec const& spec, Asked const& asked) -> bool
{
    return spec.redundant_peer && *spec.redundant_peer < spec.index && asked(*spec.redundant_peer);
}

}  // namespace

void AvbEntityKit::restart_media_clock(uint16_t const domain)
{
    // IEEE 1722-2016 Clause 4.4.4.3: each stream the domain's media clock times toggles mr.
    auto const timed = [this, domain](uint16_t const index) {
        auto const* const spec = std::ranges::find(talker_specs_, index, &StreamSpec::index);
        return spec != talker_specs_.end() && spec->clock_domain_index == domain;
    };
    for (auto const& spec : talker_specs_) {
        if (spec.clock_domain_index == domain && !restart_asked_through_peer(spec, timed)) {
            ask_media_clock_restart(spec);
        }
    }
}

void AvbEntityKit::ask_media_clock_restart(StreamSpec const& spec)
{
    if (talker_->toggle_media_clock_restart(spec.index) || !spec.redundant_peer) {
        return;  // refused only for a stream not open: no AVTPDU to tell, and its next run starts clear
    }
    // A pair asked through a leg that is not open: through its other leg, which counts on the same counter.
    (void)talker_->toggle_media_clock_restart(*spec.redundant_peer);  // refused: neither leg is open
}

void AvbEntityKit::restart_retimed_outputs(RetimedFormats const& retimed)
{
    auto const retimed_output = [&retimed](uint16_t const index) {
        return std::ranges::any_of(
            retimed, [index](RetimedFormat const& r) { return r.type == DESCRIPTOR_STREAM_OUTPUT && r.index == index; });
    };
    for (auto const& spec : talker_specs_) {
        if (retimed_output(spec.index) && !restart_asked_through_peer(spec, retimed_output)) {
            ask_media_clock_restart(spec);  // its media clock restarts (IEEE 1722-2016 Clause 4.4.4.3)
        }
    }
}

void AvbEntityKit::wire_dynamic_mappings()
{
    // Dynamic mappings (Milan v1.3 5.3.10.1): the kit's store, each change through change_audio_mappings();
    // a dynamic output port carries the kit's identity while at the unit's rate.
    watch_audio_mappings();
    install_dynamic_maps();
    // Each dynamic port has its first mappings from here on, before a start() restores the saved ones.
    for_each_dynamic_port([this](uint16_t const type, uint16_t const index) { seed_port_mappings(type, index, nullptr); });
    refresh_output_mappings();
}

void AvbEntityKit::install_dynamic_maps()
{
    auto& aem = host_.components().aem_handler;
    aem.set_output_mappings_follow_streams(config_.kit_data_plane);  // the kit's output identity is its own to drop
    dynamic_input_ports_ = dynamic_ports(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT);
    dynamic_output_ports_ = dynamic_ports(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT);
}

auto AvbEntityKit::dynamic_ports(uint16_t const port_type) const -> std::vector<uint16_t>
{
    std::vector<uint16_t> ports;
    auto const& aem = host_.components().aem_handler;
    for (uint16_t port = 0; port < UINT16_MAX && host_.get_descriptor(port_type, port).has_value(); ++port) {
        if (aem.has_dynamic_map(port_type, port)) {
            ports.push_back(port);
        }
    }
    return ports;
}

//
// Audio mappings (Milan v1.3 5.3.9.1, 5.3.10.1)
//

void AvbEntityKit::watch_audio_mappings()
{
    auto& aem = host_.components().aem_handler;
    // The room the model's ports with dynamic mappings can hold, taken now and never again.
    audio_maps_.make_room(aem.dynamic_mapping_room());
    aem.set_dynamic_audio_maps(&audio_maps_);
    aem.set_on_audio_mappings_changed(
        [this](uint16_t const type, uint16_t const index, std::span<nanoavb::DynamicAudioMapping const> const mappings) {
            return change_audio_mappings(type, index, mappings);
        });
}

auto AvbEntityKit::change_audio_mappings(
    uint16_t const port_type, uint16_t const port_index, std::span<nanoavb::DynamicAudioMapping const> const mappings) -> uint8_t
{
    uint8_t const status = on_audio_mappings_changed_ ? on_audio_mappings_changed_(port_type, port_index, mappings)
                                                      : route_port_mappings(port_type, port_index, mappings);
    if (status == atdecc::AEM_STATUS_SUCCESS) {
        // Milan v1.3 5.3.10.1: "This list shall be saved in a non-volatile memory and restored
        // after a power cycle."
        save_audio_mappings(port_type, port_index, mappings);
    }
    return status;
}

auto AvbEntityKit::route_port_mappings(
    uint16_t const port_type, uint16_t const port_index, std::span<nanoavb::DynamicAudioMapping const> const mappings) -> uint8_t
{
    // The kit transmits what its talker engines make: it has no path from a cluster to a stream
    // output's channel to change.
    if ((port_type != DESCRIPTOR_STREAM_PORT_INPUT) || (listener_ == nullptr)) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    // Stream port input p is fed by stream input p: each stream is received on its own, at its
    // own times, and nothing here brings two of them together. The port holds the mirrors of its
    // stream's redundant peer too (Milan v1.3 8.3.2.1.4), routed through stream p (it renders the pair).
    if (!all_of_stream(mappings, port_index, redundant_peer_of(DESCRIPTOR_STREAM_INPUT, port_index))) {
        return atdecc::AEM_STATUS_BAD_ARGUMENTS;
    }
    follow_input_mappings(port_index, mappings);
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::follow_input_mappings(uint16_t const port_index, std::span<nanoavb::DynamicAudioMapping const> const mappings)
{
    auto const clusters = host_.components().aem_handler.port_cluster_channels(DESCRIPTOR_STREAM_PORT_INPUT, port_index);
    if (clusters.has_value()) {
        listener_->set_channel_sources(port_index, input_channel_sources(*clusters, port_index, mappings));
    }
}

template <typename Fn>
void AvbEntityKit::for_each_dynamic_port(Fn const& fn) const
{
    auto const& aem = host_.components().aem_handler;
    for (uint16_t const type : {DESCRIPTOR_STREAM_PORT_INPUT, DESCRIPTOR_STREAM_PORT_OUTPUT}) {
        for (uint16_t index = 0; aem.port_cluster_channels(type, index).has_value(); ++index) {
            if (aem.has_dynamic_map(type, index)) {
                fn(type, index);
            }
        }
    }
}

auto AvbEntityKit::first_port_mappings(uint16_t const port_type, uint16_t const port_index) const -> PortMappings
{
    auto const clusters = host_.components().aem_handler.port_cluster_channels(port_type, port_index);
    if (port_type == DESCRIPTOR_STREAM_PORT_OUTPUT) {
        auto const identity = default_output_mappings(port_index);
        return PortMappings{identity.begin(), identity.end()};
    }
    if (!clusters.has_value()) {
        return {};
    }
    auto const format =
        storage_handler_
            .current_stream_format(
                {.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = port_index})
            .value_or(ieee::Eui64{})
            .to_uint64();
    return mappings_in_order(*clusters, port_index, decode_stream_format(format).channels);
}

auto AvbEntityKit::keeps_audio_mappings() const noexcept -> bool
{
    return host_.components().aem_handler.dynamic_audio_maps() == &audio_maps_;
}

void AvbEntityKit::restore_audio_mappings()
{
    // An entity that gave the AEM handler a store of its own keeps its mappings itself: the kit
    // seeds none into it and saves none.
    if (!keeps_audio_mappings()) {
        return;
    }
    restore_kept_audio_mappings();
}

void AvbEntityKit::restore_kept_audio_mappings()
{
    auto const path = state_kind_file(entity_state_file::AUDIO_MAPPINGS, false);
    auto saved = path.empty() ? success(SavedAudioMappings{}) : load_audio_mappings(path);
    if (!saved) {
        host_.ctl_log().error(
            "state: the saved audio mappings cannot be read (error {}); the ports have their first mappings",
            saved.error().value());
        saved = success(SavedAudioMappings{});
    }
    for_each_dynamic_port(
        [this, &saved](uint16_t const type, uint16_t const index) { restore_port_mappings(type, index, *saved); });
    first_mappings_given_ = true;
    refresh_output_mappings();  // an output's identity follows the formats restored, not the file
}

void AvbEntityKit::restore_port_mappings(uint16_t const port_type, uint16_t const port_index, SavedAudioMappings const& saved)
{
    auto const kept = std::ranges::find_if(saved, [port_type, port_index](SavedPortMappings const& port) {
        return (port.port_type == port_type) && (port.port_index == port_index);
    });
    seed_port_mappings(port_type, port_index, kept != saved.end() ? &kept->mappings : nullptr);
    if ((port_type == DESCRIPTOR_STREAM_PORT_INPUT) && (listener_ != nullptr) && (!on_audio_mappings_changed_)) {
        follow_input_mappings(port_index, audio_maps_.port(port_type, port_index));
    }
}

void AvbEntityKit::seed_port_mappings(
    uint16_t const port_type, uint16_t const port_index, std::vector<nanoavb::DynamicAudioMapping> const* const kept)
{
    auto& aem = host_.components().aem_handler;
    bool const took = (kept != nullptr) && (aem.seed_audio_mappings(port_type, port_index, *kept) == atdecc::AEM_STATUS_SUCCESS);
    // A port no file names keeps, at a later start of the same kit, what it had at its stop.
    if (took || ((kept == nullptr) && first_mappings_given_)) {
        return;
    }
    if (kept != nullptr) {
        host_.ctl_log().status(
            "state: the saved audio mappings of stream port {} hold no longer; it has its first ones", port_index);
    }
    if (aem.seed_audio_mappings(port_type, port_index, first_port_mappings(port_type, port_index)) != atdecc::AEM_STATUS_SUCCESS) {
        host_.ctl_log().status("state: stream port {} of type {:#06x} starts with no audio mapping", port_index, port_type);
    }
}

void AvbEntityKit::save_audio_mappings(
    uint16_t const port_type, uint16_t const port_index, std::span<nanoavb::DynamicAudioMapping const> const mappings)
{
    auto const path = keeps_audio_mappings() ? state_kind_file(entity_state_file::AUDIO_MAPPINGS, true) : std::string{};
    if (path.empty()) {
        return;
    }
    SavedAudioMappings keep{};
    for_each_dynamic_port([&](uint16_t const type, uint16_t const index) {
        auto const held = (type == port_type) && (index == port_index) ? mappings : audio_maps_.port(type, index);
        keep.push_back({.port_type = type, .port_index = index, .mappings = {held.begin(), held.end()}});
    });
    if (auto const saved = avb_entity::save_audio_mappings(path, keep); !saved) {
        host_.ctl_log().error("state: the audio mappings were not saved (error {})", saved.error().value());
    }
}

auto AvbEntityKit::default_input_mappings(uint16_t const port_index) const -> std::vector<nanoavb::DynamicAudioMapping>
{
    return identity_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index);
}

auto AvbEntityKit::default_output_mappings(uint16_t const port_index) const -> std::vector<nanoavb::DynamicAudioMapping>
{
    return identity_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, port_index);
}

auto AvbEntityKit::identity_mappings(uint16_t const port_type, uint16_t const port_index) const
    -> std::vector<nanoavb::DynamicAudioMapping>
{
    auto const* const spec = identity_spec(port_type, port_index);
    auto const port = load_descriptor<atdecc::aem::DescriptorStreamPort>(host_, port_type, port_index);
    if (spec == nullptr || !port) {
        return {};
    }
    return cluster_identity_mappings(port_index, *port, spec->format.channels);
}

auto AvbEntityKit::identity_spec(uint16_t const port_type, uint16_t const port_index) const -> StreamSpec const*
{
    bool const output = port_type == atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;
    auto const& specs = output ? talker_specs_ : listener_specs_;
    auto const* const spec = std::ranges::find(specs, port_index, &StreamSpec::index);
    // Milan v1.2 Section 5.4.2.27: none at another rate than the unit's, unless the port converts rates (Milan v1.3
    // Section 5.3.3.7) or outputs opted out; none unless the kit's engines route the port.
    bool const at_rate = config_.kit_data_plane && spec != specs.end() &&
        (spec->format.sample_rate_hz == unit_rate_of(output, port_index) || port_converts(port_type, port_index) ||
         (output && output_mappings_across_rates_));
    return at_rate ? &*spec : nullptr;
}

auto AvbEntityKit::cluster_identity_mappings(
    uint16_t const port_index, atdecc::aem::DescriptorStreamPort const& port, uint16_t const channels) const
    -> std::vector<nanoavb::DynamicAudioMapping>
{
    std::vector<nanoavb::DynamicAudioMapping> out{};
    uint16_t stream_channel = 0;
    for (uint16_t offset = 0; offset < port.number_of_clusters.get() && stream_channel < channels; ++offset) {
        auto const cluster = audio_cluster(host_, port, offset);
        if (!cluster) {
            break;
        }
        for (uint16_t ch = 0; ch < cluster->channel_count.get() && stream_channel < channels; ++ch) {
            out.push_back(
                {.stream_index = port_index, .stream_channel = stream_channel++, .cluster_offset = offset, .cluster_channel = ch});
        }
    }
    return out;
}

auto AvbEntityKit::input_cluster_channel(uint16_t const port_index, nanoavb::DynamicAudioMapping const& mapping) const
    -> std::optional<uint16_t>
{
    auto const port =
        load_descriptor<atdecc::aem::DescriptorStreamPort>(host_, atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index);
    if (!port || mapping.cluster_offset >= port->number_of_clusters.get()) {
        return std::nullopt;
    }
    uint32_t ordinal = 0;
    for (uint16_t offset = 0; offset <= mapping.cluster_offset; ++offset) {
        auto const cluster = audio_cluster(host_, *port, offset);
        if (!cluster) {
            return std::nullopt;
        }
        uint16_t const channels = cluster->channel_count.get();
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

auto AvbEntityKit::fall_back_to_default_mappings(uint16_t const port_index) -> std::vector<nanoavb::DynamicAudioMapping>
{
    auto mappings = default_input_mappings(port_index);
    if (put_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index, mappings) != atdecc::AEM_STATUS_SUCCESS) {
        mappings.clear();
        (void)put_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index, {});
    }
    host_.ctl_log().warning(
        "kit: STREAM_PORT_INPUT {}: the entity cannot route its mappings: {} default mapping(s) instead",
        port_index,
        mappings.size());
    if (first_mappings_given_) {  // before the restore the store holds no saved mapping to write over the file
        save_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index, mappings);
    }
    return mappings;
}

auto AvbEntityKit::put_mappings(
    uint16_t const port_type, uint16_t const port_index, std::span<nanoavb::DynamicAudioMapping const> const mappings) -> uint8_t
{
    auto const held = held_mappings(port_type, port_index);
    (void)audio_maps_.replace(port_type, port_index, {});  // the handler seeds an empty port
    auto const status = host_.components().aem_handler.seed_audio_mappings(port_type, port_index, mappings);
    if (status != atdecc::AEM_STATUS_SUCCESS) {
        (void)audio_maps_.replace(port_type, port_index, held);  // as it was
    }
    return status;
}

auto AvbEntityKit::held_mappings(uint16_t const port_type, uint16_t const port_index) const
    -> std::vector<nanoavb::DynamicAudioMapping>
{
    auto const held = audio_maps_.port(port_type, port_index);
    std::vector<nanoavb::DynamicAudioMapping> out{};
    out.assign(held.begin(), held.end());
    return out;
}

void AvbEntityKit::refresh_output_mappings()
{
    if (config_.controller_output_mappings) {
        return;  // changed by a controller's ADD and REMOVE only
    }
    auto& aem = host_.components().aem_handler;
    for (auto const port : dynamic_output_ports_) {
        if (auto const status =
                aem.follow_local_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, port, default_output_mappings(port));
            status != atdecc::AEM_STATUS_SUCCESS) {
            host_.ctl_log().warning(
                "kit: STREAM_PORT_OUTPUT {}: its identity mappings were refused (status {}): unmapped", port, status);
            (void)aem.follow_local_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, port, {});
        }
    }
}

auto AvbEntityKit::output_static_map_channels(uint16_t const stream_index) const -> uint16_t
{
    return static_map_channels(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, stream_index, /*unconverted_only=*/false);
}

auto AvbEntityKit::static_map_channels(uint16_t const port_type, uint16_t const stream_index, bool const unconverted_only) const
    -> uint16_t
{
    // Every such port's static AUDIO_MAPs (the model's), or only those of ports that convert no
    // rates: the channels of stream @p stream_index of the port's direction they name.
    uint16_t needed = 0;
    for (uint16_t p = 0; p < UINT16_MAX; ++p) {
        auto const port = load_descriptor<atdecc::aem::DescriptorStreamPort>(host_, port_type, p);
        if (!port) {
            break;
        }
        uint16_t const maps = unconverted_only && converts_rates(*port) ? uint16_t{0} : port->number_of_maps.get();
        for (uint16_t i = 0; i < maps; ++i) {
            auto map = load_descriptor<atdecc::aem::DescriptorAudioMap>(
                host_, atdecc::aem::DESCRIPTOR_AUDIO_MAP, static_cast<uint16_t>(port->base_map.get() + i));
            if (!map) {
                continue;
            }
            map->clamp_trailer_count();
            for (auto const& m : map->used_mappings()) {
                if (m.mapping_stream_index.get() == stream_index) {
                    needed = std::max<uint16_t>(needed, static_cast<uint16_t>(m.mapping_stream_channel.get() + 1));
                }
            }
        }
    }
    return needed;
}

auto AvbEntityKit::stream_mapped(bool const output, uint16_t const index) const -> bool
{
    uint16_t const port_type = output ? atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT : atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT;
    if (static_map_channels(port_type, index, /*unconverted_only=*/true) != 0) {
        return true;
    }
    bool named = false;
    if (!output) {
        audio_maps_.for_each([this, &named, index](
                                 uint16_t const type, uint16_t const port_index, nanoavb::DynamicAudioMapping const& m) {
            named = named ||
                (type == atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT && m.stream_index == index && !port_converts(type, port_index));
        });
    }
    return named;
}

auto AvbEntityKit::identity_installed(uint16_t const index) const -> bool
{
    bool named = false;
    audio_maps_.for_each(
        [this, &named, index](uint16_t const type, uint16_t const port_index, nanoavb::DynamicAudioMapping const& m) {
            named = named ||
                (type == atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT && m.stream_index == index && !port_converts(type, port_index));
        });
    return named;
}

auto AvbEntityKit::port_converts(uint16_t const port_type, uint16_t const port_index) const -> bool
{
    auto const port = load_descriptor<atdecc::aem::DescriptorStreamPort>(host_, port_type, port_index);
    return port.has_value() && converts_rates(*port);
}

auto AvbEntityKit::held_at_unit_rate(bool const output, uint16_t const index) const -> bool
{
    // Milan v1.2 Sections 5.4.2.7, 5.4.2.27: a stream mapped through a port that converts no rates keeps the unit's
    // rate. That rule is a should, not part of Section 5.3.3.4's validity, so an entity may opt its outputs out of it.
    return !(output && output_mappings_across_rates_) && stream_mapped(output, index);
}

auto AvbEntityKit::stream_running(uint16_t const type, uint16_t const index) const noexcept -> bool
{
    if (type == DESCRIPTOR_STREAM_INPUT) {
        return input_running(index);
    }
    // A stopped output (STOP_STREAMING) streams nothing, admitted or not (IEEE 1722.1-2021 7.4.36).
    return std::ranges::contains(admitted_talker_streams(), index) && !talker_->stream_stopped(index);
}

auto AvbEntityKit::input_running(uint16_t const idx) const noexcept -> bool
{
    auto const& components = host_.components();
    if (components.acmp_is_milan()) {
        return components.milan_acmp_listener->is_bound(idx);
    }
    return components.acmp_listener.is_connected(idx);
}

auto AvbEntityKit::output_streaming(uint16_t const idx, RawTimePoint const now) const noexcept -> bool
{
    bool const transmits = maap_of_talker(idx).ready() && !talker_->stream_stopped(idx) && gate_.should_transmit(idx, now);
    return transmits || (talker_declared(idx) && gate_.listener_admitted(idx, now));
}

auto AvbEntityKit::talker_declared(uint16_t const idx) const noexcept -> bool
{
    auto const* const spec = std::ranges::find(talker_specs_, idx, &StreamSpec::index);
    return spec != talker_specs_.end() && talker_msrp(idx).talker_declared(make_talker_srp_info(*spec).stream_id);
}

auto AvbEntityKit::reshape_stream(bool const output, StreamSpec const& spec) -> Status
{
    if (output) {
        return talker_->reformat_stream(spec);
    }
    return listener_ != nullptr ? listener_->reformat_stream(spec) : Status{};
}

auto AvbEntityKit::engines_follow_format(uint16_t const type) const noexcept -> bool
{
    // Without kit_data_plane, or for an input the entity has no hook for, the listener alone follows.
    return config_.kit_data_plane && (type == DESCRIPTOR_STREAM_OUTPUT || static_cast<bool>(on_stream_format_changed_));
}

auto AvbEntityKit::change_stream_format(uint16_t const type, uint16_t const index, uint64_t const format) -> uint8_t
{
    if (!engines_follow_format(type)) {
        return on_stream_format_changed(type, index, format);
    }
    auto* const spec = kit_stream_spec(type, index);
    if (spec == nullptr) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;  // a stream the kit does not run
    }
    // A re-time names each stream of the unit itself, both of a pair among them.
    auto* const peer = retiming_ || !spec->redundant_peer ? nullptr : kit_stream_spec(type, *spec->redundant_peer);
    if (spec->format_word == format) {  // a pair left split by a refused put-back (restore_commanded_format) joins again
        return peer != nullptr && peer->format_word != format ? reformat_peer(type, *peer, format) : atdecc::AEM_STATUS_SUCCESS;
    }
    return peer != nullptr ? reformat_pair(type, *spec, *peer, format) : reformat_stream(type, *spec, with_format(*spec, format));
}

auto AvbEntityKit::kit_stream_spec(uint16_t const type, uint16_t const index) noexcept -> StreamSpec*
{
    auto& specs = type == DESCRIPTOR_STREAM_OUTPUT ? talker_specs_ : listener_specs_;
    auto* const spec = std::ranges::find(specs, index, &StreamSpec::index);
    return spec != specs.end() ? &*spec : nullptr;
}

auto AvbEntityKit::reformat_pair(uint16_t const type, StreamSpec& spec, StreamSpec& peer, uint64_t const format) -> uint8_t
{
    // Milan v1.3 Section 8.3.2.3.1: both streams of a redundant pair change to the format, or neither does.
    if (auto const status = pair_format_refusal(type, spec, peer, format); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    auto const before = std::pair{spec.format_word, peer.format_word};
    if (auto const status = install_pair_format(type, spec, peer, format); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    announce_pair_format(type, before, spec, peer);
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::announce_pair_format(
    uint16_t const type, std::pair<uint64_t, uint64_t> const before, StreamSpec const& spec, StreamSpec const& peer)
{
    announce_stream_format(type, before.first, spec);
    announce_stream_format(type, before.second, peer);
    follow_peer_descriptor(type, peer.index, peer.format_word);
}

auto AvbEntityKit::reformat_peer(uint16_t const type, StreamSpec& peer, uint64_t const format) -> uint8_t
{
    auto const status = reformat_stream(type, peer, with_format(peer, format));
    if (status == atdecc::AEM_STATUS_SUCCESS) {
        follow_peer_descriptor(type, peer.index, format);
    }
    return status;
}

void AvbEntityKit::follow_peer_descriptor(uint16_t const type, uint16_t const index, uint64_t const format)
{
    // An output's descriptor follows its announcement (announce_stream_format); an input's is set here. The handler
    // records only the commanded stream's, so this one's change is notified after the response (Milan v1.3 8.3.2.3.1).
    if (type == DESCRIPTOR_STREAM_INPUT) {
        (void)storage_handler_.set_runtime_stream_format(
            {.configuration_index = 0, .descriptor_type = type, .descriptor_index = index}, ieee::Eui64{}.from_uint64(format));
    }
    (void)format_notifications_.try_push_back({type, index});
    notify_after_response();
}

auto AvbEntityKit::pair_format_refusal(
    uint16_t const type, StreamSpec const& spec, StreamSpec const& peer, uint64_t const format) const -> uint8_t
{
    nanoavb::DescriptorRef const peer_ref{.configuration_index = 0, .descriptor_type = type, .descriptor_index = peer.index};
    if (!storage_handler_.stream_format_listed(peer_ref, ieee::Eui64{}.from_uint64(format))) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    bool const output = type == DESCRIPTOR_STREAM_OUTPUT;
    if (auto const status = stream_format_refusal(output, spec, with_format(spec, format)); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    return stream_format_refusal(output, peer, with_format(peer, format));
}

auto AvbEntityKit::install_pair_format(uint16_t const type, StreamSpec& spec, StreamSpec& peer, uint64_t const format) -> uint8_t
{
    bool const output = type == DESCRIPTOR_STREAM_OUTPUT;
    auto const original = spec;
    if (auto const status = install_stream_format(type, output, spec, with_format(spec, format));
        status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    auto const status = install_stream_format(type, output, peer, with_format(peer, format));
    if (status != atdecc::AEM_STATUS_SUCCESS) {
        restore_commanded_format(type, spec, original);  // the first put back: neither changes
    }
    return status;
}

void AvbEntityKit::restore_commanded_format(uint16_t const type, StreamSpec& spec, StreamSpec const& original)
{
    bool const output = type == DESCRIPTOR_STREAM_OUTPUT;
    if (install_stream_format(type, output, spec, original) == atdecc::AEM_STATUS_SUCCESS) {
        return;
    }
    host_.ctl_log().error(
        "aem: {} stream {}: left at format {:016x}, its redundant peer refused it and {:016x} could not be put back",
        output ? logging::lit("talker") : logging::lit("listener"),
        spec.index,
        spec.format_word,
        original.format_word);
    // Its descriptor says what it runs: the handler records nothing for a refused command.
    announce_stream_format(type, original.format_word, spec);
    follow_peer_descriptor(type, spec.index, spec.format_word);
}

auto AvbEntityKit::reformat_stream(uint16_t const type, StreamSpec& spec, StreamSpec const& updated) -> uint8_t
{
    bool const output = type == DESCRIPTOR_STREAM_OUTPUT;
    if (auto const status = stream_format_refusal(output, spec, updated); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    uint64_t const before = spec.format_word;
    if (auto const status = install_stream_format(type, output, spec, updated); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    announce_stream_format(type, before, updated);
    return atdecc::AEM_STATUS_SUCCESS;
}

auto AvbEntityKit::stream_format_refusal(bool const output, StreamSpec const& spec, StreamSpec const& updated) const -> uint8_t
{
    // An audio stream's format changes at any rate and between AAF and AM824; a CRF's never.
    if (!kind_change_allowed(spec.format.kind, updated.format.kind)) {
        return atdecc::AEM_STATUS_BAD_ARGUMENTS;  // a listed format this stream cannot carry (IEEE 1722.1-2021 Clause 7.4.9)
    }
    if (!is_audio_kind(updated.format.kind)) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    // Milan v1.2 Section 5.4.2.7.
    if (output ? output_streaming(spec.index, gate_.told_time()) : input_running(spec.index)) {
        return atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    }
    if (!mappings_allow_format(output, updated)) {
        return atdecc::AEM_STATUS_BAD_ARGUMENTS;
    }
    if (!on_stream_format_changed_) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    // IEEE 802.1Q-2022 Clause 34.3.1: class A's share of the link. Milan v1.2 Section
    // 5.4.2.7 names no status for it; NO_RESOURCES says what is short.
    return output && !talkers_fit(spec.index, updated.format_word) ? atdecc::AEM_STATUS_NO_RESOURCES : atdecc::AEM_STATUS_SUCCESS;
}

auto AvbEntityKit::mappings_allow_format(bool const output, StreamSpec const& updated) const -> bool
{
    if (updated.format.sample_rate_hz != unit_rate_of(output, updated.index) && held_at_unit_rate(output, updated.index)) {
        return false;
    }
    // ... and no mapped channel of the stream may go: an output's static
    // map is the model's (the generator lists no narrower format; this is
    // the backstop), an input's dynamic ones the controller removes first.
    if (output) {
        return updated.format.channels >= output_static_map_channels(updated.index);
    }
    bool lost = false;
    audio_maps_.for_each([&](uint16_t const port_type, uint16_t /*port_index*/, nanoavb::DynamicAudioMapping const& m) {
        lost = lost ||
            (port_type == atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT && m.stream_index == updated.index &&
             m.stream_channel >= updated.format.channels);
    });
    return !lost;
}

auto AvbEntityKit::install_stream_format(uint16_t const type, bool const output, StreamSpec& spec, StreamSpec const& updated)
    -> uint8_t
{
    // The stream path first (it may refuse the format; no slot before
    // start(), which opens it with the spec), then the entity's data plane;
    // either refusing leaves both as they were.
    auto const original = spec;
    if (auto const reshaped = reshape_stream(output, updated); !reshaped && reshaped.error() != std::errc::no_such_device) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    if (auto const status = on_stream_format_changed_(type, spec.index, updated.format); status != atdecc::AEM_STATUS_SUCCESS) {
        // Back to the format it had a moment ago: refused only where the first reshape was (no stream open).
        (void)reshape_stream(output, original);
        return status;
    }
    spec = updated;
    if (updated.format.kind != original.format.kind) {
        rejoin_static_rx_groups();
    }
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::announce_stream_format(uint16_t const type, uint64_t const before, StreamSpec const& updated)
{
    bool const output = type == DESCRIPTOR_STREAM_OUTPUT;
    if (output) {
        // The handler records the format after this hook; the identity it maps is checked against it.
        (void)storage_handler_.set_runtime_stream_format(
            {.configuration_index = 0, .descriptor_type = type, .descriptor_index = updated.index},
            ieee::Eui64{}.from_uint64(updated.format_word));
        if (!retiming_) {
            refresh_output_mappings();  // a re-time refreshes them once, at its end
        }
        if (talker_->slot_for(updated.index) != nullptr) {
            talker_->notify_frames_changed(updated.index);  // the entity's hook accepted it: the frames are the new format's
        }
    }
    host_.ctl_log().status(
        "aem: {} stream {} format {:016x} -> {:016x}",
        output ? logging::lit("talker") : logging::lit("listener"),
        updated.index,
        before,
        updated.format_word);
    if (output) {
        readvertise_pending_.set(updated.index);  // its TSpec, handed to MSRP at the next pass (this hook is told no time)
    }
}

auto AvbEntityKit::static_rx_group(StreamSpec const& spec) const noexcept -> ieee::Eui48
{
    auto const* const slot = is_audio_kind(spec.format.kind) ? std::as_const(*talker_).slot_of(spec.format.kind) : nullptr;
    return slot != nullptr ? slot->dest_mac : ieee::Eui48{};
}

void AvbEntityKit::bind_crf_recovery(StreamSpec const& spec)
{
    auto const* slot = listener_->slot_for(spec.index);
    if (slot != nullptr && !slot->on_crf && !slot->on_clock && crf_recovery_input() == spec.index) {
        (void)listener_->set_clock_timestamps(spec.index, crf_recovery_.make_clock_consumer());  // an open CRF input takes it
        (void)listener_->set_timestamp_hold(spec.index, crf_recovery_.make_hold());              // free-wheel on tu
    }
}

void AvbEntityKit::bind_stream_recovery(StreamSpec const& spec)
{
    auto const* slot = listener_->slot_for(spec.index);
    auto* const clock = am824_clock_at(spec.index);
    if (slot != nullptr && !slot->on_media_timestamp && !slot->on_clock && clock != nullptr) {
        // The input is open and AM824: it takes the consumer.
        (void)listener_->set_clock_timestamps(spec.index, clock->recovery.make_counted_clock_consumer());
        (void)listener_->set_timestamp_hold(spec.index, clock->recovery.make_hold());  // free-wheel on tu
    }
}

void AvbEntityKit::adopt_am824_clock_sources()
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
        if (!input.has_value() || !is_am824(*input)) {
            continue;
        }
        Am824ClockSource const at{.source = source, .input = *input};
        if (!first_am824_clock_.located) {
            first_am824_clock_.located = at;
        } else {
            further_am824_clocks_.emplace_back(sample_rate_, at);
        }
    }
}

auto AvbEntityKit::am824_clock_input(uint16_t const source) const noexcept -> std::optional<uint16_t>
{
    auto const is_it = [source](Am824Clock const& clock) { return clock.located && clock.located->source == source; };
    if (is_it(first_am824_clock_)) {
        return first_am824_clock_.located->input;
    }
    auto const further = std::ranges::find_if(further_am824_clocks_, is_it);
    return further != further_am824_clocks_.end() ? std::optional{further->located->input} : std::nullopt;
}

auto AvbEntityKit::am824_clock_at(uint16_t const input) noexcept -> Am824Clock*
{
    auto const is_at = [input](Am824Clock const& clock) { return clock.located && clock.located->input == input; };
    if (is_at(first_am824_clock_)) {
        return &first_am824_clock_;
    }
    auto const further = std::ranges::find_if(further_am824_clocks_, is_at);
    return further != further_am824_clocks_.end() ? &*further : nullptr;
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

void AvbEntityKit::rejoin_static_rx_groups()
{
    if (listener_ == nullptr || !stream_ports_[0].valid()) {
        return;
    }
    // Under the guard where it is held. The port counts memberships: one per input, a changed group swapped.
    StreamPort::Guard const guard{stream_ports_[0]};
    for (size_t i = 0; i < rx_static_groups_.size() && i < listener_specs_.size(); ++i) {
        auto const group = static_rx_group(listener_specs_[i]);
        if (group != rx_static_groups_[i]) {
            swap_static_rx_group(rx_static_groups_[i], group);
        }
    }
}

void AvbEntityKit::swap_static_rx_group(ieee::Eui48& held, ieee::Eui48 const& group)
{
    if (held.is_set()) {
        // A group the port did not hold is left as it is: nothing to undo.
        (void)stream_ports_[0].port().leave_multicast(held);
    }
    if (group.is_set()) {
        // Best effort, as the RX handler's joins at the start: a group not joined only keeps its frames away.
        (void)stream_ports_[0].port().join_multicast(group);
    }
    held = group;
}

auto AvbEntityKit::talkers_fit(uint16_t const index, uint64_t const word) const noexcept -> bool
{
    std::array const changed{RetimedFormat{.type = DESCRIPTOR_STREAM_OUTPUT, .index = index, .to = word}};
    return talkers_fit(changed);
}

auto AvbEntityKit::talkers_fit(std::span<RetimedFormat const> const changed) const noexcept -> bool
{
    auto const kbps = [this, changed](StreamSpec const& s) {
        auto const it = std::ranges::find_if(
            changed, [&s](RetimedFormat const& r) { return r.type == DESCRIPTOR_STREAM_OUTPUT && r.index == s.index; });
        return uint64_t{
            stream_bandwidth_kbps(talker_tspec(it == changed.end() ? s : with_format(s, it->to)), CLASS_A_INTERVALS_PER_SEC)};
    };
    uint64_t before = 0;
    uint64_t after = 0;
    for (auto const& spec : talker_specs_) {
        before += uint64_t{stream_bandwidth_kbps(talker_tspec(spec), CLASS_A_INTERVALS_PER_SEC)};
        after += kbps(spec);
    }
    return after <= before || after <= static_cast<uint64_t>(sr_budget_kbps(link_mbps_ * 1000U));
}

auto AvbEntityKit::on_stream_format_changed(uint16_t const type, uint16_t const index, uint64_t const format) -> uint8_t
{
    // The format in force named again changes nothing. A stream that runs was refused before this
    // hook (stream_running()), whatever format was named.
    if (current_stream_format(type, index) == format) {
        return atdecc::AEM_STATUS_SUCCESS;
    }
    auto const peer = redundant_peer_of(type, index);
    return peer.has_value() ? change_pair_format(type, index, *peer, format) : change_one_format(type, index, format);
}

auto AvbEntityKit::change_one_format(uint16_t const type, uint16_t const index, uint64_t const format) -> uint8_t
{
    if (current_stream_format(type, index) == format) {
        return atdecc::AEM_STATUS_SUCCESS;
    }
    // A stream output's serializer is made once, for the format its model authors (Milan v1.3 Section 5.3.3.4).
    return type == DESCRIPTOR_STREAM_INPUT ? change_input_format(index, format) : atdecc::AEM_STATUS_NOT_SUPPORTED;
}

auto AvbEntityKit::change_pair_format(uint16_t const type, uint16_t const index, uint16_t const peer, uint64_t const format)
    -> uint8_t
{
    // Milan v1.3 8.3.2.3.1: both streams of a redundant pair take the format, or neither does.
    nanoavb::DescriptorRef const peer_ref{.configuration_index = 0, .descriptor_type = type, .descriptor_index = peer};
    if (!storage_handler_.stream_format_listed(peer_ref, ieee::Eui64{}.from_uint64(format))) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    if (auto const status = change_both_formats(type, index, peer, format); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    finish_pair_format(type, index, peer, format);
    return atdecc::AEM_STATUS_SUCCESS;
}

auto AvbEntityKit::change_both_formats(uint16_t const type, uint16_t const index, uint16_t const peer, uint64_t const format)
    -> uint8_t
{
    auto const before = current_stream_format(type, index);
    if (auto const status = change_one_format(type, index, format); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    if (auto const status = change_one_format(type, peer, format); status != atdecc::AEM_STATUS_SUCCESS) {
        // The first put back, no change to either: straight to the input, whose descriptor never took the format
        // (an output's format does not change).
        if (type == DESCRIPTOR_STREAM_INPUT) {
            (void)change_input_format(index, before);
        }
        return status;
    }
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::finish_pair_format(uint16_t const type, uint16_t const index, uint16_t const peer, uint64_t const format)
{
    // The peer's descriptor takes the format here, the commanded one's when this hook returns; the peer's
    // change is notified after the response (8.3.2.3.1), and the saved formats are both new ones.
    (void)storage_handler_.set_runtime_stream_format(
        {.configuration_index = 0, .descriptor_type = type, .descriptor_index = peer}, ieee::Eui64{}.from_uint64(format));
    (void)format_notifications_.try_push_back({type, peer});
    notify_after_response();
    if (type == DESCRIPTOR_STREAM_INPUT) {
        save_input_formats(index, format);
    }
}

auto AvbEntityKit::redundant_peer_of(uint16_t const type, uint16_t const index) const noexcept -> std::optional<uint16_t>
{
    auto const& specs = type == DESCRIPTOR_STREAM_INPUT ? listener_specs_ : talker_specs_;
    auto const* const spec = std::ranges::find(specs, index, &StreamSpec::index);
    return spec != specs.end() ? spec->redundant_peer : std::nullopt;
}

auto AvbEntityKit::change_input_format(uint16_t const index, uint64_t const format) -> uint8_t
{
    // Milan v1.3 Section 5.4.2.7, IEEE 1722.1-2021 Clause 7.4.9.2: not while the input is bound or streaming.
    if (input_running(index)) {
        return atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    }
    if (listener_ == nullptr || !listener_->set_stream_format(index, format)) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    host_.ctl_log().status(
        "aem: stream input {} now receives {} channels (format {:016x})", index, decode_stream_format(format).channels, format);
    save_input_formats(index, format);
    return atdecc::AEM_STATUS_SUCCESS;
}

auto AvbEntityKit::current_stream_format(uint16_t const type, uint16_t const index) const -> uint64_t
{
    return storage_handler_.current_stream_format({.configuration_index = 0, .descriptor_type = type, .descriptor_index = index})
        .value_or(ieee::Eui64{})
        .to_uint64();
}

auto AvbEntityKit::stream_formats_file(bool const make) -> std::string
{
    if (make) {
        return state_file(std::string{}, entity_state_file::STREAM_FORMATS, true);
    }
    if (config_.state_dir.empty()) {
        return {};
    }
    auto const dir = entity_state_dir_path(config_.state_dir, host_.components().acmp_listener.entity_id());
    return entity_state_file_path(dir, entity_state_file::STREAM_FORMATS);
}

void AvbEntityKit::save_input_formats(uint16_t const index, uint64_t const format)
{
    // Milan v1.3 Section 5.3.8.1: "The current format shall be saved in a non-volatile memory". With
    // kit_data_plane every stream's is saved after the command instead (save_data_plane_formats).
    auto const path = config_.kit_data_plane ? std::string{} : stream_formats_file(true);
    if (path.empty()) {
        return;
    }
    SavedStreamFormats formats{};
    for (auto const& spec : listener_specs_) {
        uint64_t const word = spec.index == index ? format : current_stream_format(DESCRIPTOR_STREAM_INPUT, spec.index);
        (void)formats.try_push_back(
            SavedStreamFormat{.descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = spec.index, .format = word});
    }
    if (auto const saved = save_stream_formats(path, formats); !saved) {
        host_.ctl_log().error("state: the stream formats were not saved (error {})", saved.error().value());
    }
}

void AvbEntityKit::restore_input_formats()
{
    auto const path = stream_formats_file(false);
    if (listener_ == nullptr || path.empty()) {
        return;
    }
    auto const saved = load_stream_formats(path);
    if (!saved.has_value()) {
        host_.ctl_log().error(
            "state: the saved stream formats cannot be read (error {}); the inputs keep their authored formats",
            saved.error().value());
        return;
    }
    for (auto const& one : *saved) {
        restore_input_format(one);
    }
}

void AvbEntityKit::restore_input_format(SavedStreamFormat const& saved)
{
    // The file holds a line for every input, and most of them name the format the input has: there
    // is nothing to restore then, and nothing to say. An input opened from fields alone has no
    // format word to know its own format by, and was said not to have it.
    if (current_stream_format(saved.descriptor_type, saved.descriptor_index) == saved.format) {
        return;
    }
    nanoavb::DescriptorRef const ref{
        .configuration_index = 0, .descriptor_type = saved.descriptor_type, .descriptor_index = saved.descriptor_index};
    // In this order, so that nothing changes unless both accept it: the listener can, the model still
    // describes it, the listener does.
    bool const kept = saved.descriptor_type == DESCRIPTOR_STREAM_INPUT &&
        listener_->can_take_stream_format(saved.descriptor_index, saved.format) &&
        storage_handler_.set_runtime_stream_format(ref, ieee::Eui64{}.from_uint64(saved.format)) &&
        listener_->set_stream_format(saved.descriptor_index, saved.format);
    if (!kept) {
        host_.ctl_log().status(
            "state: the saved format {:016x} of stream {} is not one it has now; it keeps its authored format",
            saved.format,
            saved.descriptor_index);
    }
}

auto AvbEntityKit::change_sampling_rate(uint16_t const audio_unit, uint32_t const rate) -> uint8_t
{
    // IEEE 1722.1-2021 Clause 7.4.21: the rate in force is a no-op; the kit re-times AUDIO_UNIT 0 alone.
    auto const in_force = storage_handler_.current_sampling_rate(
        {.configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_AUDIO_UNIT, .descriptor_index = audio_unit});
    if (in_force == rate) {
        return atdecc::AEM_STATUS_SUCCESS;
    }
    if (audio_unit != 0 || !in_force || !on_unit_rate_changed_ || unit_zero_shares_domain_) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    auto const retimed = retimed_formats(*in_force, rate);
    return retimed ? retime_streams(rate, *retimed) : retimed.error();
}

void AvbEntityKit::follow_unit_rate(uint32_t const rate)
{
    crf_recovery_.set_event_rate(rate);                // a CRF stream followed is counted in events of the new rate
    first_am824_clock_.recovery.set_event_rate(rate);  // and an AM824 stream's samples are at the new rate
    for (auto& clock : further_am824_clocks_) {
        clock.recovery.set_event_rate(rate);
    }
    // Milan v1.3 5.3.5.1: "The current sampling rate shall be saved in a non-volatile memory".
    save_sampling_rate(rate);
}

void AvbEntityKit::save_sampling_rate(uint32_t const rate)
{
    auto const path =
        left_unread(entity_state_file::SAMPLING_RATES) ? std::string{} : state_kind_file(entity_state_file::SAMPLING_RATES, true);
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
    // kit_data_plane: it goes back through SET_SAMPLING_RATE, with the formats that follow it (restore_data_plane_settings).
    auto const path = config_.kit_data_plane ? std::string{} : state_kind_file(entity_state_file::SAMPLING_RATES, false);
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

auto AvbEntityKit::retimed_formats(uint32_t const from, uint32_t const rate) const -> std::expected<RetimedFormats, uint8_t>
{
    RetimedFormats out{};
    for (bool const output : {true, false}) {
        for (auto const& spec : output ? talker_specs_ : listener_specs_) {
            auto const status = config_.kit_data_plane ? add_own_retimed(output, spec, from, rate, out)
                                                       : add_retimed(output, spec.index, from, rate, out);
            if (status != atdecc::AEM_STATUS_SUCCESS) {
                return std::unexpected(status);
            }
        }
    }
    // IEEE 802.1Q-2022 Clause 34.3.1, checked before the kit's engines move (as each SET_STREAM_FORMAT would be).
    bool const fits = !config_.kit_data_plane || talkers_fit(out);
    return fits ? std::expected<RetimedFormats, uint8_t>{out} : std::unexpected(atdecc::AEM_STATUS_NO_RESOURCES);
}

auto AvbEntityKit::add_retimed(
    bool const output, uint16_t const index, uint32_t const from, uint32_t const rate, RetimedFormats& out) const -> uint8_t
{
    auto const word = retimed_from(output, index, from);
    if (!word) {
        return atdecc::AEM_STATUS_SUCCESS;  // a CRF's format stays, as does one at another rate or in another domain
    }
    auto const to = retimed_to(output, index, *word, rate);
    if (!to) {
        return to.error();
    }
    (void)out.try_push_back(
        {.type = output ? DESCRIPTOR_STREAM_OUTPUT : DESCRIPTOR_STREAM_INPUT, .index = index, .from = *word, .to = *to});
    return atdecc::AEM_STATUS_SUCCESS;
}

auto AvbEntityKit::retimed_from(bool const output, uint16_t const index, uint32_t const from) const -> std::optional<uint64_t>
{
    auto const in_force = storage_handler_.current_stream_format(
        {.configuration_index = 0,
         .descriptor_type = output ? DESCRIPTOR_STREAM_OUTPUT : DESCRIPTOR_STREAM_INPUT,
         .descriptor_index = index});
    uint64_t const word = in_force.value_or(ieee::Eui64{}).to_uint64();
    auto const format = decode_stream_format(word);
    bool const moves = is_audio_kind(format.kind) && format.sample_rate_hz == from && in_unit_zero(output, index);
    return moves ? std::optional<uint64_t>{word} : std::nullopt;
}

auto AvbEntityKit::retimed_to(bool const output, uint16_t const index, uint64_t const word, uint32_t const rate) const
    -> std::expected<uint64_t, uint8_t>
{
    auto const to = aaf_format_at_rate(word, rate);
    nanoavb::DescriptorRef const ref{
        .configuration_index = 0,
        .descriptor_type = output ? DESCRIPTOR_STREAM_OUTPUT : DESCRIPTOR_STREAM_INPUT,
        .descriptor_index = index};
    if (!to || !storage_handler_.stream_format_listed(ref, ieee::Eui64{}.from_uint64(*to))) {
        return std::unexpected(atdecc::AEM_STATUS_NOT_SUPPORTED);  // AM824, or a stream that lists no such format
    }
    // Milan v1.3 Section 5.4.2.7: refused as the input's own SET_STREAM_FORMAT would be; an output is the hook's.
    if (!output && input_running(index)) {
        return std::unexpected(atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    }
    return *to;
}

auto AvbEntityKit::add_own_retimed(
    bool const output, StreamSpec const& spec, uint32_t const from, uint32_t const rate, RetimedFormats& out) const -> uint8_t
{
    if (!is_audio_kind(spec.format.kind) || spec.format.sample_rate_hz != from || !in_unit_zero(output, spec.index)) {
        return atdecc::AEM_STATUS_SUCCESS;  // a CRF's format stays, as does one at another rate or of another unit
    }
    // Milan v1.3 Section 5.4.2.7: a stream input's format does not change while it runs.
    if (!output && input_running(spec.index)) {
        return atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    }
    // Milan v1.3 Section 5.4.2.13: one that cannot follow (running, or listing no such format) stays, unless a
    // port that converts no rates maps it, the identity the kit installed on an output port included.
    auto const word = following_format(output, spec, rate);
    if (!word) {
        bool const mapped = stream_mapped(output, spec.index) || (output && identity_installed(spec.index));
        return mapped ? atdecc::AEM_STATUS_NOT_SUPPORTED : atdecc::AEM_STATUS_SUCCESS;
    }
    (void)out.try_push_back(
        {.type = output ? DESCRIPTOR_STREAM_OUTPUT : DESCRIPTOR_STREAM_INPUT,
         .index = spec.index,
         .from = spec.format_word,
         .to = *word});
    return atdecc::AEM_STATUS_SUCCESS;
}

auto AvbEntityKit::following_format(bool const output, StreamSpec const& spec, uint32_t const rate) const -> std::optional<uint64_t>
{
    // Milan v1.2 Section 5.4.2.7: a bound input or a streaming output keeps its format.
    if (output ? output_streaming(spec.index, gate_.told_time()) : input_running(spec.index)) {
        return std::nullopt;
    }
    uint16_t const type = output ? DESCRIPTOR_STREAM_OUTPUT : DESCRIPTOR_STREAM_INPUT;
    auto const word = aaf_format_at_rate(spec.format_word, rate);
    bool const listed = word.has_value() &&
        storage_handler_.stream_format_listed(
            {.configuration_index = 0, .descriptor_type = type, .descriptor_index = spec.index}, ieee::Eui64{}.from_uint64(*word));
    return listed ? word : std::nullopt;
}

auto AvbEntityKit::in_unit_zero(bool const output, uint16_t const index) const noexcept -> bool
{
    // IEEE 1722.1-2021 Clauses 7.2.3, 7.2.6: a stream runs at the rate of the unit in its clock domain.
    auto const& specs = output ? talker_specs_ : listener_specs_;
    auto const* const spec = std::ranges::find(specs, index, &StreamSpec::index);
    return unit_zero_ && spec != specs.end() && spec->clock_domain_index == unit_zero_->clock_domain_index.get();
}

auto AvbEntityKit::unit_rate_of(bool const output, uint16_t const index) const noexcept -> uint32_t
{
    return in_unit_zero(output, index) ? sample_rate_ : initial_rate_;  // only AUDIO_UNIT 0's rate changes
}

auto AvbEntityKit::retime_streams(uint32_t const rate, RetimedFormats const& retimed) -> uint8_t
{
    // The data plane first, all or none; then each stream through its SET_STREAM_FORMAT path (each logged)
    // with the unit at its new rate (the mapping rules read it); then the output mappings once.
    if (auto const status = on_unit_rate_changed_(rate, retimed); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    // Without kit_data_plane the entity's own data plane moved: the kit's engines keep their rate.
    auto const status = config_.kit_data_plane ? retime_engines(rate, retimed) : retime_descriptors(rate, retimed);
    if (status == atdecc::AEM_STATUS_SUCCESS) {
        follow_unit_rate(rate);
    }
    return status;
}

auto AvbEntityKit::retime_engines(uint32_t const rate, RetimedFormats const& retimed) -> uint8_t
{
    uint32_t const before = std::exchange(sample_rate_, rate);
    auto const status = retime_all(before, retimed);
    if (status == atdecc::AEM_STATUS_SUCCESS) {
        restart_retimed_outputs(retimed);
    }
    refresh_output_mappings();
    notify_after_response();
    return status;
}

auto AvbEntityKit::retime_descriptors(uint32_t const rate, RetimedFormats const& retimed) -> uint8_t
{
    // The descriptors, reactor-side state, follow the data plane; the kit's specs and engines are not
    // touched (the media thread reads them unguarded).
    for (auto const& r : retimed) {
        (void)storage_handler_.set_runtime_stream_format(
            {.configuration_index = 0, .descriptor_type = r.type, .descriptor_index = r.index}, ieee::Eui64{}.from_uint64(r.to));
        (void)format_notifications_.try_push_back({r.type, r.index});
    }
    restart_retimed_outputs(retimed);
    notify_after_response();
    host_.ctl_log().status("aem: AUDIO_UNIT 0 at {} Hz, {} streams re-timed", rate, retimed.size());
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::notify_after_response()
{
    if (!format_notifications_.empty()) {
        host_.components().aem_handler.call_after_response([this] { flush_format_notifications(); });
    }
}

auto AvbEntityKit::retime_all(uint32_t const before, RetimedFormats const& retimed) -> uint8_t
{
    retiming_ = true;  // the output mappings are refreshed once, after
    for (size_t k = 0; k < retimed.size(); ++k) {
        if (auto const status = set_stream_word(retimed[k].type, retimed[k].index, retimed[k].to);
            status != atdecc::AEM_STATUS_SUCCESS) {
            sample_rate_ = before;  // before the undo: the streams go back to the unit's rate
            undo_retimed(before, retimed, k);
            retiming_ = false;  // after it: each stream goes back alone, as it was re-timed, not through its pair
            return status;
        }
    }
    retiming_ = false;
    for (auto const& r : retimed) {
        (void)format_notifications_.try_push_back({r.type, r.index});
    }
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::undo_retimed(uint32_t const before, RetimedFormats const& retimed, size_t const changed)
{
    for (auto const& r : std::span{retimed}.first(changed)) {
        if (auto const status = set_stream_word(r.type, r.index, r.from); status != atdecc::AEM_STATUS_SUCCESS) {
            host_.ctl_log().warning("aem: stream {}:{} not restored to {:016x} (status {})", r.type, r.index, r.from, status);
        }
    }
    RetimedFormats back{};
    for (auto const& r : retimed) {
        (void)back.try_push_back({.type = r.type, .index = r.index, .from = r.to, .to = r.from});
    }
    if (auto const status = on_unit_rate_changed_(before, back); status != atdecc::AEM_STATUS_SUCCESS) {
        host_.ctl_log().warning("aem: the data plane not restored to {} Hz (status {})", before, status);
    }
}

auto AvbEntityKit::set_stream_word(uint16_t const type, uint16_t const index, uint64_t const word) -> uint8_t
{
    // As a SET_STREAM_FORMAT's: listed, the kit's hook (and the entity's), then the runtime format.
    ieee::Eui64 const value = ieee::Eui64{}.from_uint64(word);
    return storage_handler_.on_set_descriptor_value(
        atdecc::AEM_COMMAND_SET_STREAM_FORMAT, descriptor_id(type, index), make_const_span(value));
}

void AvbEntityKit::flush_format_notifications()
{
    // After the SET_SAMPLING_RATE's response, as if each stream's SET_STREAM_FORMAT had been sent
    // (Milan v1.2 Section 5.4.5.2): the descriptor type and index, then the format.
    for (auto const& [type, index] : std::exchange(format_notifications_, {})) {
        auto const format =
            storage_handler_.current_stream_format({.configuration_index = 0, .descriptor_type = type, .descriptor_index = index});
        std::array<uint8_t, atdecc::aem::AemStreamFormatPayload::LENGTH> body{};
        span_store(std::span{body}, atdecc::aem::AemStreamFormatPayload{.descriptor_type = type, .descriptor_index = index});
        span_store(
            std::span{body}.subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format)), format.value_or(ieee::Eui64{}));
        host_.components().aem_handler.emit_unsolicited(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, body);
    }
}

auto AvbEntityKit::local_change_refusal() const noexcept -> std::optional<uint8_t>
{
    return host_.components().aem_handler.local_change_refusal();
}

auto AvbEntityKit::request_entity_name(std::string_view const name) -> uint8_t
{
    auto& aem = host_.components().aem_handler;
    if (name.size() > atdecc::aem::AtdeccString::LENGTH) {
        return atdecc::AEM_STATUS_BAD_ARGUMENTS;
    }
    // SET_NAME of the ENTITY's entity_name: ENTITY 0, name_index 0, configuration 0, the name.
    std::array<uint8_t, 8 + atdecc::aem::AtdeccString::LENGTH> body{};
    std::ranges::copy(name, body.begin() + 8);
    return aem.apply_local_name(body);
}

auto AvbEntityKit::request_clock_source(uint16_t const clock_domain_index, uint16_t const clock_source_index) -> uint8_t
{
    auto& aem = host_.components().aem_handler;
    auto const body = clock_source_command(clock_domain_index, clock_source_index);
    applying_local_clock_source_ = true;
    auto const status = aem.follow_local_descriptor_value(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, body);  // never refused
    applying_local_clock_source_ = false;
    return status;
}

auto AvbEntityKit::request_audio_mappings(
    uint16_t const port_index,
    std::span<nanoavb::DynamicAudioMapping const> const add,
    std::span<nanoavb::DynamicAudioMapping const> const remove) -> uint8_t
{
    auto const status = host_.components().aem_handler.apply_local_audio_mappings(
        atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index, add, remove);
    return status;
}

auto AvbEntityKit::control_changed(uint16_t const control_index, std::span<uint8_t const> const value) -> uint8_t
{
    auto const bound = std::ranges::find_if(control_bindings_, [control_index](ControlBinding const& binding) {
        return binding.resolved && (binding.control_index == control_index) && binding.fn;
    });
    uint8_t const status = bound != control_bindings_.end() ? bound->fn(value) : atdecc::AEM_STATUS_SUCCESS;
    // The value is the control's once this returns SUCCESS: a kept control's is saved at the pacer's next turn.
    if ((status == atdecc::AEM_STATUS_SUCCESS) && std::ranges::contains(kept_controls_, control_index)) {
        control_values_pacer_.note_change();
    }
    return status;
}

void AvbEntityKit::keep_control_value(uint32_t const symbol_code)
{
    auto const entry = host_.descriptor_for_symbol(symbol_code);
    bool const a_control = entry.has_value() && (entry->descriptor_type == atdecc::aem::DESCRIPTOR_CONTROL);
    if (a_control && (!std::ranges::contains(kept_controls_, entry->descriptor_index.get()))) {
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
    bool const a_control = entry.has_value() && (entry->descriptor_type == atdecc::aem::DESCRIPTOR_CONTROL);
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

auto AvbEntityKit::reading_control(std::string_view const symbol) const -> std::optional<ReadingControl>
{
    auto const control = control_of_symbol(symbol_code(symbol));
    auto const type = control.has_value() ? storage_handler_.control_value_type(*control) : std::nullopt;
    if ((!type.has_value()) || (!shows_readings(*type))) {
        return std::nullopt;
    }
    // The scale is the control's own: a model whose items are tenths says so in their units, and one
    // that says nothing of a power of ten holds whole kelvin or whole percent.
    auto const units = storage_handler_.control_value_units(*control, 0);
    return ReadingControl{.index = *control, .multiplier = units.has_value() ? units->signed_multiplier() : int8_t{0}};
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
        entry.has_value() && (entry->descriptor_type == atdecc::aem::DESCRIPTOR_CONTROL)) {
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
{  // NOLINT(statusbar-block-statements) MVRP, the streams, the VLAN filter and the controllers follow the Domain
    // Milan v1.3 4.2.7.2.1: the Class A Domain registered from the wire has
    // replaced ours, or a startup or Link Up has brought the configured one
    // back, and the SRP handler has re-declared it. MVRP follows the VLAN,
    // the streams move (move_talker_streams_to), and the registered
    // controllers hear the new mapping (GET_AVB_INFO, Table 5.20). All of it
    // on the interface whose Domain it is.
    if (uint16_t const old_vlan = current_vlan_id(avb_interface); domain.sr_class_vid != old_vlan) {
        move_vlan_registrations(avb_interface, old_vlan, domain.sr_class_vid, now);
    }
    move_talker_streams_to(avb_interface, domain, now);
    if (avb_interface == 0) {
        follow_class_a_filter(domain.sr_class_vid);
        host_.refresh_avb_info();  // the msrp_mappings moved: notified once, as the host's last
    } else {
        (void)host_.components().aem_handler.notify_avb_info_changed(avb_interface);
    }
    host_.ctl_log().status(
        "msrp: the Class A domain in force on interface {}: priority {} vlan {} ({})",
        avb_interface,
        domain.sr_class_priority,
        domain.sr_class_vid,
        (active_vlan_ids_.at(avb_interface) == 0) && (domain.sr_class_priority == 3) ? logging::lit("configured")
                                                                                     : logging::lit("adopted from the wire"));
}

void AvbEntityKit::follow_class_a_filter([[maybe_unused]] uint16_t const vid)
{
#if defined(__linux__)
    // Past the NIC's receive VLAN filter; the new VID held before the old is dropped, so a
    // link an input also holds stays as it is.
    vlan_filters_.hold(vid);
    vlan_filters_.drop(std::exchange(class_a_filtered_, vid));
#endif
}

void AvbEntityKit::move_vlan_registrations(
    uint16_t const avb_interface, uint16_t const old_vlan, uint16_t const new_vlan, TimePoint const now)
{
    host_.components().mvrp(avb_interface).withdraw_vlan(old_vlan, now);
    host_.register_vlan(avb_interface, new_vlan, now);
    // Keep the VIDs settled listener streams still use (the inputs' VLANs are interface 0's).
    for (auto const& [vid, count] :
         avb_interface == 0 ? std::span{sink_vlans_} : std::span<std::pair<uint16_t, uint16_t> const>{}) {
        host_.register_vlan(0, vid, now);
    }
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
            stream.has_value() && (spec.avb_interface_index == avb_interface)) {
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

auto AvbEntityKit::admitted_talker_streams() const noexcept -> AdmittedStreams
{
    return admitted_talker_streams(gate_.told_time());
}

auto AvbEntityKit::admitted_talker_streams(RawTimePoint const now) const noexcept -> AdmittedStreams
{
    AdmittedStreams admitted{};
    for (auto const& spec : talker_specs_) {
        if (gate_.admitted(spec.index, now)) {
            (void)admitted.try_push_back(spec.index);
        }
    }
    return admitted;
}

void AvbEntityKit::notify_admission(RawTimePoint const now)
{
    arm_admission_deadline(now);
    auto const admitted = admitted_talker_streams(now);
    if (!std::ranges::equal(admitted, admitted_)) {
        admitted_ = admitted;
        if (on_admission_changed_) {
            on_admission_changed_(std::span<uint16_t const>{admitted_.data(), admitted_.size()});
        }
    }
    notify_talker_gates();
}

auto AvbEntityKit::evaluate_talker_gate(uint16_t const idx) const noexcept -> bool
{
    bool const admitted = std::ranges::find(admitted_, idx) != admitted_.end();
    return admitted && maap_of_talker(idx).ready() && (talker_->slot_for(idx) != nullptr) && (!talker_->stream_stopped(idx));
}

void AvbEntityKit::notify_talker_gates() noexcept
{
    for (auto const& spec : talker_specs_) {
        bool const open = evaluate_talker_gate(spec.index);
        if ((spec.index >= talker_gates_.size()) || (std::exchange(talker_gates_[spec.index], open) == open)) {
            continue;
        }
        if (on_talker_gate_changed_) {
            on_talker_gate_changed_(spec.index, open);
        }
    }
}

void AvbEntityKit::arm_admission_deadline(RawTimePoint const now) noexcept
{
    admission_deadline_.reset();
    for (auto const& spec : talker_specs_) {
        if (auto const ends = gate_.grace_ends(spec.index); ends && (now < *ends) && gate_.admitted(spec.index, now)) {
            admission_deadline_ = std::min(admission_deadline_.value_or(*ends), *ends);
        }
    }
}

void AvbEntityKit::on_admission_timer(RawTimePoint const now)
{
    if (admission_deadline_ && (now >= *admission_deadline_)) {
        notify_admission(now);
    }
}

void AvbEntityKit::tell_cycle_time(int64_t const now_ns, RawTimePoint const raw_now) noexcept
{
    cycle_ns_ = now_ns;
    gate_.tell_time(raw_now);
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
    return am824_clock_input(active);
}

auto AvbEntityKit::media_clock_locked() const -> bool
{
    bool const input_in_force = is_crf_clock_source(active_clock_source()) || is_am824_clock_source(active_clock_source());
    if (input_in_force) {
        // Of a redundant pair, either stream locked holds the clock (Milan v1.3 8.3.2.1.3).
        auto const input = followed_input();
        return input_locked(input) || (input.has_value() && input_locked(redundant_peer_of(DESCRIPTOR_STREAM_INPUT, *input)));
    }
    auto const* const handlers = host_.net_handlers();
    return (handlers != nullptr) && handlers->gptp_handler().has_grandmaster();
}

auto AvbEntityKit::input_locked(std::optional<uint16_t> const input) const -> bool
{
    auto const* const slot = input.has_value() && (listener_ != nullptr) ? listener_->slot_for(*input) : nullptr;
    return (slot != nullptr) && slot->counters.is_locked.load(std::memory_order_acquire);
}

void AvbEntityKit::count_media_clock()
{
    if (!domain_lock_reported_[0]) {
        count_clock_domain(0, media_clock_locked());
    }
}

void AvbEntityKit::count_clock_domain(uint16_t const index, bool const locked) noexcept
{
    domain_counters_changed_[index] = domain_counters_[index].follow(locked) || domain_counters_changed_[index];
}

auto AvbEntityKit::has_counted_clock_domain(uint16_t const index) const -> bool
{
    return index < AvbEntityHost::MAX_CLOCK_DOMAINS &&
        storage_handler_.storage().get_descriptor(0, atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, index).has_value();
}

auto AvbEntityKit::notify_clock_domain_locked(uint16_t const index, bool const locked) -> bool
{
    if (!has_counted_clock_domain(index)) {
        return false;
    }
    domain_lock_reported_[index] = true;
    count_clock_domain(index, locked);
    return true;
}

auto AvbEntityKit::release_clock_domain_lock(uint16_t const index) -> bool
{
    if (!has_counted_clock_domain(index)) {
        return false;
    }
    // Domain 0 follows the media clock again from the next cycle's end; another is unlocked, its next lock counted.
    if (std::exchange(domain_lock_reported_[index], false) && index != 0) {
        count_clock_domain(index, false);
        domain_counters_changed_[index] = true;  // its counters leave the answer
    }
    return true;
}

auto AvbEntityKit::fill_entity_counters(
    uint16_t const descriptor_type, uint16_t const descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& counters) const
    -> bool
{
    // AVB_INTERFACE 0 is counted, and the clock domains: 0, and another while the entity reports its lock.
    if (descriptor_type == atdecc::aem::DESCRIPTOR_ENTITY) {
        return descriptor_index == 0;  // only ENTITY_SPECIFIC_1..8 are defined: none valid
    }
    if (!storage_handler_.storage().get_descriptor(0, descriptor_type, descriptor_index).has_value()) {
        return false;
    }
    if (descriptor_type == atdecc::aem::DESCRIPTOR_AVB_INTERFACE && descriptor_index == 0) {
        interface_counters_.fill(valid, counters);
    }
    bool const domain =
        descriptor_type == atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN && descriptor_index < AvbEntityHost::MAX_CLOCK_DOMAINS;
    if (domain && (descriptor_index == 0 || domain_lock_reported_[descriptor_index])) {
        domain_counters_[descriptor_index].fill(valid, counters);
    }
    return descriptor_type == atdecc::aem::DESCRIPTOR_AVB_INTERFACE || descriptor_type == atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN;
}

auto AvbEntityKit::raw_at(int64_t const now_ns) const noexcept -> RawTimePoint
{
    auto const told = gate_.told_time();
    if (told == RawTimePoint{}) {
        return told;
    }
    using RawClock = RawTimePoint::clock;
    return RawClock::from_ns(RawClock::to_ns(told) + (now_ns - cycle_ns_));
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

void AvbEntityKit::end_cycle(int64_t const now_ns)
{  // NOLINT(statusbar-block-statements) the cycle's end, one step after another
    follow_media_clock(now_ns);
    run_held_work(now_ns);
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
    if (next_counters_fold_ns_.has_value() && (now_ns < *next_counters_fold_ns_)) {
        return;
    }
    bool const first = !next_counters_fold_ns_.has_value();
    next_counters_fold_ns_ = now_ns + COUNTERS_INTERVAL_NS;
    if (!first) {  // else the first interval starts now
        fold_stream_counters();
    }
}

auto AvbEntityKit::talker_channels(uint16_t const idx) const noexcept -> uint16_t
{
    auto const* const spec = std::ranges::find(talker_specs_, idx, &StreamSpec::index);
    return spec == talker_specs_.end() ? uint16_t{0} : spec->format.channels;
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
        if (listener_->fold_input_counters(spec.index) && (spec.index < input_counters_changed_.size())) {
            input_counters_changed_[spec.index] = true;
        }
    }
}

auto AvbEntityKit::take_counters_change(std::array<bool, MAX_ENTITY_STREAMS>& changed, uint16_t const index) const noexcept -> bool
{
    return (index < changed.size()) && std::exchange(changed[index], false) && milan_profile();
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
    for (uint16_t index = 0; index < AvbEntityHost::MAX_CLOCK_DOMAINS; ++index) {
        if (std::exchange(domain_counters_changed_[index], false) && milan_profile()) {
            (void)aem.notify_counters_changed(atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, index);
        }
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

void AvbEntityKit::notify_listener_ready(nanoavb::StreamId const& stream_id, bool const ready, RawTimePoint const now)
{
    gate_.note_listener_ready(stream_id, ready, now);
    notify_admission(now);
}

void AvbEntityKit::publish_talker_connections(uint16_t const idx)
{
    gate_.note_acmp_connections(idx, static_cast<uint32_t>(host_.components().acmp_talker.connection_count(idx)));
    notify_admission(gate_.told_time());
}

auto AvbEntityKit::is_talker_index(uint16_t const idx) const noexcept -> bool
{
    return std::ranges::any_of(talker_specs_, [idx](StreamSpec const& spec) { return spec.index == idx; });
}

auto AvbEntityKit::talker_index_of(nanoavb::StreamId const& stream_id) const noexcept -> std::optional<uint16_t>
{
    uint64_t const sid = stream_id.to_uint64();
    for (auto const& spec : talker_specs_) {
        if (auto const s = host_.components().talker_stream(spec.index); s.has_value() && s->stream_id.to_uint64() == sid) {
            return spec.index;
        }
    }
    return std::nullopt;
}

void AvbEntityKit::notify_talker_probe(uint16_t const idx, TimePoint const now)
{
    // Milan v1.3 4.3.3.1: a PROBE_TX_COMMAND for one of the stream outputs. The MSRP of the
    // stream's own interface declares its Talker attribute for the next 15 seconds; one that
    // does not wait for a listener ignores it.
    auto const stream = is_talker_index(idx) ? host_.components().talker_stream(idx) : std::nullopt;
    if (!stream.has_value()) {
        return;
    }
    host_.ctl_log().status(
        "acmp: talker stream {} ({}) probed (PROBE_TX)", idx, logging::static_str(stream_kind_name(talker_kind_of(idx))));
    refresh_waiting_talker(idx, now);
    talker_msrp(idx).note_talker_probe(srp_stream_id(stream->stream_id), now);
}

void AvbEntityKit::refresh_waiting_talker(uint16_t const idx, TimePoint const now)
{
    // IEEE 802.1Q-2022 Clause 35.2.2.8.6: a Talker about to be declared declares the port's latency as it is now.
    auto const* const spec = std::ranges::find(talker_specs_, idx, &StreamSpec::index);
    if (talker_declarable(idx) && spec != talker_specs_.end() && !talker_declared(idx)) {
        readvertise_talker(*spec, now);
    }
}

void AvbEntityKit::notify_talker_addresses(uint16_t const avb_interface, bool const valid)
{
    // Milan v1.3 4.3.3.1 condition 1: the SRP handler of the interface declares nothing while its
    // addresses are not valid, and withdraws what it had at its next tick.
    host_.components().msrp(avb_interface).set_talker_addresses_valid(valid);
}

void AvbEntityKit::readvertise_talker(StreamSpec const& spec, TimePoint const now)
{
    if (auto result = talker_msrp(spec.index).talker_advertise(make_talker_srp_info(spec), now); !result) {
        host_.ctl_log().warning("msrp: talker_advertise (stream {}) failed: errno {}", spec.index, result.error().value());
    }
}

void AvbEntityKit::withdraw_talker_streams(TimePoint const time)
{
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        withdraw_talker_streams(i, time);
    }
}

void AvbEntityKit::withdraw_talker_streams(uint16_t const avb_interface, TimePoint const time)
{
    for (auto const& spec : talker_specs_) {
        if (host_.components().talker_stream_interface(spec.index) == avb_interface) {
            // talker_withdraw() refuses only a stream that was never handed over,
            // and nothing is declared for that one: there is nothing to undo.
            (void)host_.components().msrp(avb_interface).talker_withdraw(make_talker_srp_info(spec).stream_id, time);
        }
    }
    notify_all_talkers_withdrawn();
}

void AvbEntityKit::notify_all_talkers_withdrawn()
{
    // No Talker Advertise, no streaming (Milan v1.3 5.3.7.3): close every
    // stream now, without the grace window.
    gate_.notify_talker_withdrawn();
    notify_admission(gate_.told_time());
}

void AvbEntityKit::wire_stream_callbacks()
{  // NOLINT(statusbar-block-statements) the stream callback wiring, one install per hook; pre-dates the gate
    // MSRP reservations for the talker streams. The host declares the SR class
    // domain before calling these, then advertises/withdraws on the MSRP cycle.
    host_.set_advertise_streams_on([this](uint16_t const i, TimePoint const time) { advertise_talker_streams(i, time); });
    host_.set_withdraw_streams_on([this](uint16_t const i, TimePoint const time) { withdraw_talker_streams(i, time); });
    // The transmit gate tracks the MSRP listener declarations against our talker
    // streams; that alone admits a stream (docs/AVB_ENTITY_KIT.md).
    // Stamped with the cycle's told instant: the MSRP handler's time is the reactor's, not the gate's.
    host_.set_on_listener_ready([this](nanoavb::StreamId const& stream_id, bool const ready, TimePoint /*time*/) {
        notify_listener_ready(stream_id, ready, gate_.told_time());
    });
    // A stream input's own declaration follows its talker's registration: each move gets its status line.
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        host_.components().msrp(i).set_on_listener_state_change(
            [this](nanoavb::StreamId const& stream_id, nanoavb::ListenerReservationState const state, TimePoint) {
                if (listener_ != nullptr) {
                    (void)listener_->on_listener_reservation_changed(stream_id, state);
                }
            });
    }

    wire_acmp_callbacks();
    wire_aecp_queries();
}

void AvbEntityKit::wire_aecp_queries()
{
    // GET_COUNTERS: the streams', the entity's, the AVB interface's and the clock domains'; GET_STREAM_INFO:
    // a talker stream's identity (a Milan listener checks it), a listener sink's binding.
    host_.components().aem_handler.set_get_counters(
        [this](uint16_t descriptor_type, uint16_t descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& counters) -> bool {
            if (descriptor_type == DESCRIPTOR_STREAM_OUTPUT) {
                // Milan v1.3 Table 5.14 by observation interval; IEEE 1722.1's running counts otherwise.
                bool const filled = milan_profile() && is_talker_index(descriptor_index)
                    ? fill_interval_talker_stream_counters(
                          *talker_,
                          descriptor_index,
                          output_counters_[descriptor_index],
                          talker_channels(descriptor_index),
                          valid,
                          counters)
                    : fill_talker_stream_counters(*talker_, descriptor_index, valid, counters);
                if (filled && config_.stream_interrupted_counter) {
                    mark_stream_interrupted(valid, counters);
                }
                return filled;
            }
            if (descriptor_type == DESCRIPTOR_STREAM_INPUT && listener_ != nullptr) {
                // Milan v1.3 Table 5.13 by observation interval; IEEE 1722.1's running counts otherwise.
                return milan_profile() ? listener_->fill_interval_stream_input_counters(descriptor_index, valid, counters)
                                       : listener_->fill_stream_input_counters(descriptor_index, valid, counters);
            }
            // Milan v1.3 5.4.2.25: "for each AVB Interface, Clock Domain, Stream Input and Stream Output".
            return fill_entity_counters(descriptor_type, descriptor_index, valid, counters);
        });
    host_.components().aem_handler.set_get_stream_info(
        [this](uint16_t descriptor_type, uint16_t descriptor_index, atdecc::aem::AemStreamInfoPayload& out) -> bool {
            return stream_info(descriptor_type, descriptor_index, out);
        });
}

auto AvbEntityKit::output_stream_info(uint16_t const index, atdecc::aem::AemStreamInfoPayload& out) -> bool
{
    // The latency field goes by the layout the response is sent in: the 48 octets of IEEE
    // 1722.1-2013 carry the presentation time offset, the 84 of IEEE 1722.1-2021 the latency the
    // Talker attribute declares (7.4.16.2; Milan v1.3 5.4.2.10.2: "the value the talker announces").
    auto const milan = milan_source_stream_info(index);
    uint64_t const latency = talker_latency_field(
        host_.components().aem_handler.stream_info_length(),
        talker_accumulated_latency_ns(host_.components().talker_stream_interface(index)),
        presentation_offset_ns(index));
    bool const filled = fill_talker_stream_info(host_, index, latency, talker_->stream_stopped(index), milan, out);
    // No address of its own: withheld as IEEE 1722.1-2021 7.4.16.2 or Milan v1.3 Table 5.9 has it.
    if (filled && !talker_addresses_valid(index)) {
        withhold_talker_address(milan, out);
    }
    return filled;
}

auto AvbEntityKit::stream_info(uint16_t const type, uint16_t const index, atdecc::aem::AemStreamInfoPayload& out) -> bool
{
    bool const ieee_2021 = host_.components().aem_handler.stream_info_length() == atdecc::aem::AEM_STREAM_INFO_2021_LENGTH;
    bool filled = false;
    if (type == DESCRIPTOR_STREAM_OUTPUT) {
        filled = is_talker_index(index) && output_stream_info(index, out);
    } else if (type == DESCRIPTOR_STREAM_INPUT && listener_ != nullptr) {
        filled = fill_listener_stream_info(host_, index, listener_->stream_stopped(index), milan_sink_stream_info(index), out);
        // NOT_REGISTERING_SRP is IEEE 1722.1-2021's bit (Table 7-145): clear in the older layout.
        uint32_t const keep = ieee_2021 ? ~0U : ~atdecc::aem::stream_info_flags::NOT_REGISTERING_SRP;
        out.flags = ieee::quadlet_t{out.flags.get() & keep};
    }
    // The fillers read the format the model authors; the one in force is the
    // descriptor's, which a SET_STREAM_FORMAT or a restored format changes.
    auto const format = filled
        ? storage_handler_.current_stream_format({.configuration_index = 0, .descriptor_type = type, .descriptor_index = index})
        : std::nullopt;
    if (format.has_value()) {
        span_copy(make_span(out.stream_format), format->span());
    }
    return filled;
}

void AvbEntityKit::wire_presentation_offsets()
{
    // The presentation time offset (Milan v1.2 Sections 5.4.2.9-10, v1.3 5.4.2.30-31): refused
    // while the output is streaming and when the entity cannot apply it.
    host_.components().aem_handler.set_presentation_offset_hooks(
        [this](uint16_t const idx) -> std::optional<uint32_t> {
            return is_talker_index(idx) ? std::optional<uint32_t>{presentation_offset_ns(idx)} : std::nullopt;
        },
        [this](uint16_t const idx, uint32_t const offset_ns) -> uint8_t { return change_presentation_offset(idx, offset_ns); });
}

void AvbEntityKit::wire_acmp_callbacks()
{
    if (host_.components().acmp_is_milan()) {
        wire_milan_talker_callbacks();
        wire_milan_listener_callbacks();
        return;
    }
    wire_ieee_acmp_callbacks();
}

void AvbEntityKit::wire_ieee_acmp_callbacks()
{  // NOLINT(statusbar-block-statements) one hook per ACMP event
    host_.components().acmp_talker.set_on_probe(
        [this](uint16_t const stream_index, TimePoint const now) { notify_talker_probe(stream_index, now); });
    // A CONNECT_TX for a stream whose MAAP address is not defended yet waits for it.
    host_.components().acmp_talker.set_address_ready(
        [this](uint16_t const stream_index) { return talker_addresses_valid(stream_index); });
    // ACMP: log talker connections and publish the fresh connection count for the media-timer gate.
    host_.components().acmp_talker.set_connection_callbacks(
        [this](uint16_t stream_index, ieee::Eui64 listener_entity_id, uint16_t listener_unique_id) {
            host_.ctl_log().status(
                "acmp: talker stream {} ({}) CONNECTED by listener {:012x} unique_id {}",
                stream_index,
                logging::static_str(stream_kind_name(talker_kind_of(stream_index))),
                listener_entity_id.to_uint64(),
                listener_unique_id);
            publish_talker_connections(stream_index);
        },
        [this](uint16_t stream_index, ieee::Eui64 listener_entity_id, uint16_t listener_unique_id) {
            host_.ctl_log().status(
                "acmp: talker stream {} ({}) DISCONNECTED by listener {:012x} unique_id {}",
                stream_index,
                logging::static_str(stream_kind_name(talker_kind_of(stream_index))),
                listener_entity_id.to_uint64(),
                listener_unique_id);
            publish_talker_connections(stream_index);
        });
    if (listener_ == nullptr) {
        return;
    }
    // A connected input: the MSRP Listener declaration and the multicast join; a disconnect is the
    // controller's: no interruption.
    host_.components().acmp_listener.set_connection_callbacks(
        [this](uint16_t stream_index, ieee::Eui64 const& stream_id, ieee::Eui48 dest_mac, TimePoint now) {
            listener_->on_listener_connected(stream_index, stream_id, dest_mac, now);
        },
        [this](uint16_t stream_index, TimePoint now) {
            listener_->on_listener_disconnected(stream_index, now, StreamInputLoss::released);
        });
}

auto AvbEntityKit::talker_addresses_valid(uint16_t const stream_index) const noexcept -> bool
{
    // Milan v1.3 4.3.3.1 (1): MAAP has the address and has reported no conflict on the stream's interface.
    return maap_of_talker(stream_index).ready() && talker_msrp(stream_index).talker_addresses_valid();
}

auto AvbEntityKit::talker_dest_mac_valid(uint16_t const stream_index) const -> bool
{
    // As talker_addresses_valid(), for a stream that has an address: a kind with no static one has none.
    auto const stream = host_.components().talker_stream(stream_index);
    return talker_addresses_valid(stream_index) && stream.has_value() && stream->stream_dest_mac != ieee::Eui48{};
}

auto AvbEntityKit::talker_registering_failed(uint16_t const stream_index) const -> bool
{
    auto const stream = host_.components().talker_stream(stream_index);
    return stream.has_value() && talker_msrp(stream_index).talker_listener_asking_failed(srp_stream_id(stream->stream_id));
}

void AvbEntityKit::wire_milan_talker_callbacks()
{
    // What the Milan talker asks of the rest of the entity (5.5.4): a probe
    // is told to SRP, the address comes from MAAP, REGISTERING_FAILED from SRP.
    auto& talker = *host_.components().milan_acmp_talker;
    talker.set_on_probe([this](uint16_t const stream_index, TimePoint const now) { notify_talker_probe(stream_index, now); });
    talker.set_dest_mac_valid([this](uint16_t const stream_index) { return talker_dest_mac_valid(stream_index); });
    talker.set_registering_failed([this](uint16_t const stream_index) { return talker_registering_failed(stream_index); });
}

auto AvbEntityKit::locked_out(ieee::Eui64 const& controller) const noexcept -> bool
{
    auto const& aem = host_.components().aem_handler;
    return aem.is_locked() && aem.locking_controller() != controller;
}

auto AvbEntityKit::own_gptp_state(uint16_t const avb_interface) const noexcept -> atdecc::MilanGptpState
{
    // What this entity's own ENTITY_AVAILABLE on that interface says, kept
    // current by its gPTP Announce handler (nanoavb::report_grandmaster).
    auto const& adpdu = host_.components().adp(avb_interface < host_.avb_interface_count() ? avb_interface : 0).adpdu();
    return atdecc::MilanGptpState{.grandmaster_id = adpdu.gptp_grandmaster_id, .domain_number = adpdu.gptp_domain_number.get()};
}

auto AvbEntityKit::talker_registration_for(atdecc::MilanSrpParameters const& srp) const -> atdecc::MilanTalkerRegistration
{
    // 5.3.8.8: the attribute counts only when its StreamID, destination
    // address and VLAN are the ones the PROBE_TX_RESPONSE gave. The sink's
    // Listener declaration follows the same match, so the two cannot disagree.
    // A redundant pair's two streams have their own StreamIDs (Milan v1.3 8.3.5.1), each registered
    // on its own network: the interface that registers this one is the sink's.
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        auto const registered = host_.components().msrp(i).registered_talker(srp_stream_id(srp.stream_id), probed_talker(srp));
        if (registered.has_value()) {
            return registered->failed ? atdecc::MilanTalkerRegistration::Failed : atdecc::MilanTalkerRegistration::Advertise;
        }
    }
    return atdecc::MilanTalkerRegistration::None;
}

auto AvbEntityKit::milan_input_loss(uint16_t const stream_index) const -> StreamInputLoss
{
    // Read as the sink stops SRP: why it does (Milan v1.3 Table 5.6 exempts only a controller's unbind).
    auto const* const sink = host_.components().milan_acmp_listener->sink(stream_index);
    bool const lost = sink != nullptr && sink->context().srp_stop == atdecc::MilanSrpStop::TalkerLost;
    return lost ? StreamInputLoss::talker_lost : StreamInputLoss::released;
}

auto AvbEntityKit::probed_talker(atdecc::MilanSrpParameters const& srp) noexcept -> nanoavb::TalkerMatch
{
    return nanoavb::TalkerMatch{.dest_address = srp.stream_dest_mac, .vlan_id = srp.stream_vlan_id};
}

void AvbEntityKit::attach_transit_times()
{
    if (!on_upstream_transit_) {
        return;
    }
    // A stream input's talker is asked on the network that input is on: its MAC is in that
    // interface's discovery database, and its answer comes back to that interface's handler.
    for (size_t i = 0; i < host_.avb_interface_count(); ++i) {
        attach_transit_times_on(static_cast<uint16_t>(i));
    }
    if (auto* const milan = host_.components().milan_acmp_listener.get(); milan != nullptr) {
        milan->set_on_talker_discovered([this](uint16_t const index, TimePoint) { ask_transit_time(index, false); });
    }
}

void AvbEntityKit::attach_transit_times_on(uint16_t const avb_interface)
{
    auto* const handlers = host_.net_handlers(avb_interface);
    if (handlers == nullptr) {
        return;
    }
    auto& times = transit_times_.at(avb_interface);
    times = make_transit_times(*handlers);
    serve_transit_times(handlers->atdecc_handler(), *times);
}

auto AvbEntityKit::transit_times_of(uint16_t const stream_index) const -> TalkerTransitTimes*
{
    return transit_times_.at(host_.components().listener_stream_interface(stream_index)).get();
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

void AvbEntityKit::serve_transit_times(nanoavb::AtdeccNetHandler& atdecc, TalkerTransitTimes& reader)
{
    auto* const times = &reader;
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
    auto* const times = transit_times_of(stream_index);
    auto const* const binding = (times != nullptr) ? settled_binding(stream_index, settling) : nullptr;
    if (binding == nullptr) {
        return false;
    }
    times->ask(stream_index, binding->talker_entity_id, binding->talker_unique_id);
    return true;
}

auto AvbEntityKit::read_upstream_max_transit_time(uint16_t const stream_index) -> bool
{
    return ask_transit_time(stream_index, false);
}

auto AvbEntityKit::upstream_transit_source_for(uint16_t const stream_index) const -> std::optional<TalkerTransitTimes::Source>
{
    auto const* const times = transit_times_of(stream_index);
    return (times != nullptr) ? times->source_for(stream_index) : std::nullopt;
}

void AvbEntityKit::wire_milan_listener_connections(nanoavb::NanoAvbMilanAcmpListener& listener)
{
    // A sink that settles reserves and listens (5.5.3.6.18 step 4), its VID joined (Milan v1.2
    // Section 4.4.1); one that gives its SRP parameters up stops. Its Listener declaration follows
    // the Talker attribute it probed and no other (5.3.8.5).
    if (listener_ == nullptr) {
        return;
    }
    listener.set_connection_callbacks(
        [this](uint16_t stream_index, ieee::Eui64 const& stream_id, ieee::Eui48 dest_mac, TimePoint now) {
            auto const* sink = host_.components().milan_acmp_listener->sink(stream_index);
            auto const only = sink != nullptr ? std::optional{probed_talker(sink->context().srp)} : std::nullopt;
            listener_->on_listener_connected(stream_index, stream_id, dest_mac, now, only);
            if (sink != nullptr) {
                join_input_vlan(stream_index, sink->context().srp, now);
            }
            ask_transit_time(stream_index, true);  // its talker's offset read (GET_MAX_TRANSIT_TIME)
        },
        [this](uint16_t stream_index, TimePoint now) {
            if (auto* const times = transit_times_of(stream_index); times != nullptr) {
                times->forget(stream_index);
            }
            if (stream_index < input_vid_.size()) {
                leave_sink_vlan(std::exchange(input_vid_[stream_index], uint16_t{0}), now);
            }
            listener_->on_listener_disconnected(stream_index, now, milan_input_loss(stream_index));
        });
}

void AvbEntityKit::wire_milan_listener_callbacks()
{
    // What the Milan listener asks of the rest of the entity (5.5.3, 5.6.4):
    // the lock from AEM, the grandmaster from gPTP, the Talker attribute from
    // SRP, which also says when to look again.
    auto& listener = *host_.components().milan_acmp_listener;
    listener.set_locked_out([this](ieee::Eui64 const& controller) { return locked_out(controller); });
    listener.set_gptp_state([this](uint16_t const avb_interface) { return own_gptp_state(avb_interface); });
    listener.set_talker_registration([this](atdecc::MilanSrpParameters const& srp) { return talker_registration_for(srp); });
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        host_.components().msrp(i).set_on_remote_talker([this](nanoavb::StreamId const& stream_id, TimePoint const now) {
            host_.components().milan_acmp_listener->on_srp_changed(now);
            join_settled_input_vlans(stream_id, now);
        });
    }
    wire_milan_listener_connections(listener);
}

void AvbEntityKit::follow_milan_bindings()
{
    // The bound and stopped states; the host saves the bindings.
    follow_inputs_bound();
    apply_input_stopped_states();
}

void AvbEntityKit::follow_inputs_bound()
{
    // Milan v1.3 Section 5.3.8.10: bound from unbound zeroes the input's counters; an unbind is
    // no interruption.
    for (auto const& spec : listener_ != nullptr ? std::span{listener_specs_} : std::span<StreamSpec const>{}) {
        follow_input_bound(spec.index);
    }
}

void AvbEntityKit::follow_input_bound(uint16_t const index)
{
    auto const* const listener = host_.components().milan_acmp_listener.get();
    bool const bound = listener != nullptr && listener->is_bound(index);
    if (index >= input_bound_.size() || bound == std::exchange(input_bound_[index], bound)) {
        return;
    }
    if (bound) {
        listener_->reset_input_counters(index);  // Milan v1.3 5.3.8.10: zeroed at a bind, told at the interval's end
    }
}

auto AvbEntityKit::on_streaming_changed(uint16_t const type, uint16_t const index, bool const streaming) -> uint8_t
{
    if (type == DESCRIPTOR_STREAM_INPUT) {
        start_or_stop_input(index, !streaming);
        return atdecc::AEM_STATUS_SUCCESS;
    }
    return type == DESCRIPTOR_STREAM_OUTPUT ? start_or_stop_output(index, !streaming) : atdecc::AEM_STATUS_SUCCESS;
}

auto AvbEntityKit::start_or_stop_output(uint16_t const index, bool const stopped) -> uint8_t
{
    // Milan v1.3 5.4.2.19 and 5.4.2.20: "The PAAD-AE shall not support the
    // START_STREAMING command for a Stream Output (NOT_SUPPORTED shall be
    // returned)", and the same of STOP_STREAMING.
    if (milan_profile()) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    // IEEE 1722.1: STOP_STREAMING gates the talker slot; START reopens. It shows in GET_STREAM_INFO
    // as STREAMING_WAIT (IEEE 1722.1-2021 Table 7-145), told to every subscribed controller (7.5.2).
    talker_->set_stream_stopped(index, stopped);
    notify_talker_gates();
    (void)host_.components().aem_handler.notify_stream_info_changed(DESCRIPTOR_STREAM_OUTPUT, index);
    return atdecc::AEM_STATUS_SUCCESS;
}

void AvbEntityKit::start_or_stop_input(uint16_t const index, bool const stopped)
{
    // Milan v1.3 5.3.8.7: the started/stopped state of a stream input is its sink's, a binding
    // parameter saved with the others; a command for an input that is not bound has no effect.
    // What the sink restored comes back through the bindings hook (apply_input_stopped_states).
    if (host_.components().acmp_is_milan()) {
        (void)host_.components().milan_acmp_listener->set_streaming_wait(index, stopped);
        return;
    }
    set_input_stopped(index, stopped);
}

auto AvbEntityKit::input_stopped(uint16_t const index) const noexcept -> bool
{
    if (host_.components().acmp_is_milan()) {
        auto const* const sink = host_.components().milan_acmp_listener->sink(index);
        return sink != nullptr && sink->is_bound() && binding_waits(sink->context().binding);
    }
    return !storage_handler_.is_streaming(DESCRIPTOR_STREAM_INPUT, index);
}

void AvbEntityKit::set_input_stopped(uint16_t const index, bool const stopped)
{
    if (listener_ == nullptr || listener_->stream_stopped(index) == stopped) {
        return;
    }
    listener_->set_stream_stopped(index, stopped);
    host_.ctl_log().status(
        "acmp: listener stream {} {}",
        index,
        stopped ? logging::lit("STOPPED: its frames are discarded") : logging::lit("no longer STOPPED"));
    // Table 5.20: the started/stopped state of a stream input is told.
    notify_input_info(index);
}

void AvbEntityKit::notify_input_info(uint16_t const index)
{
    if (index < input_info_told_.size() && input_info_told_[index].has_value()) {
        input_info_told_[index] = told_input_info(index);
    }
    (void)host_.components().aem_handler.notify_stream_info_changed(DESCRIPTOR_STREAM_INPUT, index);
}

auto AvbEntityKit::told_input_info(uint16_t const index) -> std::optional<atdecc::aem::AemStreamInfoPayload>
{
    return told_stream_info(DESCRIPTOR_STREAM_INPUT, index);
}

auto AvbEntityKit::told_stream_info(uint16_t const type, uint16_t const index) -> std::optional<atdecc::aem::AemStreamInfoPayload>
{
    atdecc::aem::AemStreamInfoPayload info{};
    if (!stream_info(type, index, info)) {
        return std::nullopt;
    }
    info.stream_format = {};
    return info;
}

void AvbEntityKit::tell_changed_stream_info()
{
    tell_changed_input_info();
    tell_changed_output_info();
}

void AvbEntityKit::tell_changed_input_info()
{
    // Milan v1.3 Table 5.20 names what of a stream input is told. IEEE 1722.1-2021 7.5.2 asks it of
    // any entity, as for the outputs below: a connection made or lost, or an input stopped, changes
    // what GET_STREAM_INFO answers, in the normal operation of the entity.
    if (listener_ == nullptr) {
        return;
    }
    for (auto const& spec : listener_specs_) {
        tell_input_info_if_changed(spec.index);
    }
}

void AvbEntityKit::tell_input_info_if_changed(uint16_t const index)
{
    if (index < input_info_told_.size()) {
        tell_stream_info_if_changed(DESCRIPTOR_STREAM_INPUT, index, input_info_told_[index]);
    }
}

void AvbEntityKit::tell_changed_output_info()
{
    // Milan v1.3 Table 5.20: a stream output's GET_STREAM_INFO is told when the declaration state
    // of its Talker attribute, the registration state of its Listener attribute, or the stream's
    // id, destination address or VLAN changes. IEEE 1722.1-2021 7.5.2 asks it of any entity: "An
    // unsolicited notification is generated when the ATDECC Entity internally, either through a
    // front panel interface or its normal operation, updates an object in a similar way to one
    // of the above commands", SET_STREAM_INFO among them. A new destination address from MAAP,
    // or a connection made or lost, is such an update.
    for (auto const& spec : talker_specs_) {
        if (spec.index < output_info_told_.size()) {
            tell_stream_info_if_changed(DESCRIPTOR_STREAM_OUTPUT, spec.index, output_info_told_[spec.index]);
        }
    }
}

void AvbEntityKit::tell_stream_info_if_changed(
    uint16_t const type, uint16_t const index, std::optional<atdecc::aem::AemStreamInfoPayload>& told)
{
    auto found = told_stream_info(type, index);
    if (!found.has_value()) {
        return;
    }
    auto const before = std::exchange(told, found);
    if (before.has_value() && *before != *found) {
        (void)host_.components().aem_handler.notify_stream_info_changed(type, index);
    }
}

auto AvbEntityKit::milan_source_stream_info(uint16_t const index) const -> std::optional<MilanSourceStreamInfo>
{
    auto const* const spec = std::ranges::find(talker_specs_, index, &StreamSpec::index);
    if (!host_.components().acmp_is_milan() || spec == talker_specs_.end()) {
        return std::nullopt;
    }
    auto const declared = make_talker_srp_info(*spec);
    auto const registration = talker_msrp(index).talker_registration(declared.stream_id);
    auto const* const stream = talker_msrp(index).get_talker_stream(declared.stream_id);
    return MilanSourceStreamInfo{
        .declared = registration.declared,
        .listener = registration.listener,
        .accumulated_latency = declared.accumulated_latency,
        .failure_code = stream != nullptr ? stream->failure_code : uint8_t{0}};
}

auto AvbEntityKit::milan_sink_stream_info(uint16_t const index) const -> std::optional<MilanSinkStreamInfo>
{
    auto const* const listener = host_.components().milan_acmp_listener.get();
    auto const* const sink = listener != nullptr ? listener->sink(index) : nullptr;
    if (sink == nullptr) {
        return std::nullopt;
    }
    auto const& srp = sink->context().srp;
    auto const& msrp = host_.components().msrp(host_.components().listener_stream_interface(index));
    return MilanSinkStreamInfo{
        .bound = sink->is_bound(),
        .settled = sink->is_settled(),
        .stopped = listener_->stream_stopped(index),
        .srp = srp,
        .talker = sink->is_settled() ? msrp.registered_talker(srp_stream_id(srp.stream_id), probed_talker(srp)) : std::nullopt};
}

void AvbEntityKit::apply_input_stopped_states()
{
    if (listener_ == nullptr) {
        return;
    }
    for (auto const& spec : listener_specs_) {
        set_input_stopped(spec.index, input_stopped(spec.index));
    }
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

auto AvbEntityKit::change_presentation_offset(uint16_t const idx, uint32_t const offset_ns) -> uint8_t
{
    uint32_t const before = presentation_offset_ns(idx);
    auto const status = apply_pair_presentation_offset(idx, offset_ns);
    if (status == atdecc::AEM_STATUS_SUCCESS) {
        host_.ctl_log().status("aem: talker stream {} presentation offset {} -> {} ns", idx, before, presentation_offset_ns(idx));
        warn_of_short_presentation_offset(idx);
        // Milan v1.3 5.3.7.6: "The Presentation time offset shall be saved in a non-volatile memory".
        save_presentation_offsets();
    }
    return status;
}

auto AvbEntityKit::declared_latency_of_stream_ns(uint16_t const idx) const noexcept -> uint32_t
{
    auto const* const spec = std::ranges::find_if(talker_specs_, [idx](StreamSpec const& s) { return s.index == idx; });
    return spec == talker_specs_.end() ? 0U : talker_accumulated_latency_ns(spec->avb_interface_index);
}

auto AvbEntityKit::presentation_offset_covers_latency(uint16_t const idx) const noexcept -> bool
{
    return (!is_talker_index(idx)) || (presentation_offset_ns(idx) >= declared_latency_of_stream_ns(idx));
}

void AvbEntityKit::warn_of_short_presentation_offset(uint16_t const idx)
{
    if (presentation_offset_covers_latency(idx)) {
        return;
    }
    host_.ctl_log().warning(
        "aem: talker stream {} presentation offset {} ns is less than the {} ns of latency the stream declares: its "
        "frames can reach a listener after their presentation time",
        idx,
        presentation_offset_ns(idx),
        declared_latency_of_stream_ns(idx));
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
    // Streaming as Milan v1.2 Section 5.3.7.3 has it: declaring and a Listener Ready / Ready
    // Failed registered (the grace window included), even with the transmit gate disabled.
    if (config_.kit_data_plane && talker_declared(idx) && gate_.listener_admitted(idx, gate_.told_time())) {
        return atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    }
    // IEEE 1722.1-2021 7.4.77.1: "Setting this field to zero (0) in the command causes the value
    // of the Max Transit Time to be returned to the default value."
    uint32_t const wanted = offset_ns == 0 ? default_presentation_offset_ns() : offset_ns;
    if (wanted == presentation_offset_ns(idx)) {
        return atdecc::AEM_STATUS_SUCCESS;
    }
    auto const status =
        on_presentation_offset_changed_ ? on_presentation_offset_changed_(idx, wanted) : shift_presentation(idx, wanted);
    if (status == atdecc::AEM_STATUS_SUCCESS) {
        presentation_offset_ns_[idx].store(wanted, std::memory_order_relaxed);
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
    auto const configured = static_cast<int64_t>(default_presentation_offset_ns());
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
        if (auto const ns = presentation_offset_ns(spec.index); ns != default_presentation_offset_ns()) {
            (void)times.try_push_back({.stream_index = spec.index, .offset_ns = ns});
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
        warn_of_short_presentation_offset(one.stream_index);
    }
}

void AvbEntityKit::join_input_vlan(uint16_t const index, atdecc::MilanSrpParameters const& srp, TimePoint const now)
{
    // A probe answer naming no VID (0) follows the matched Talker attribute's while one is registered.
    uint16_t const vid = srp.stream_vlan_id != 0 ? srp.stream_vlan_id : matched_talker_vid(srp);
    if (index >= input_vid_.size() || vid == 0 || input_vid_[index] == vid) {
        return;
    }
    join_sink_vlan(vid, now);  // the new VID held before the old one is left
    leave_sink_vlan(std::exchange(input_vid_[index], vid), now);
}

void AvbEntityKit::join_settled_input_vlans(nanoavb::StreamId const& stream_id, TimePoint const now)
{
    // A sink settled on a probe answer naming no VID joins its Talker attribute's VID once that
    // registers, as one naming it does at its settle (Milan v1.2 Section 4.4.1).
    auto const& listener = *host_.components().milan_acmp_listener;
    for (auto const& spec : listener_specs_) {
        auto const* sink = listener.sink(spec.index);
        if (sink != nullptr && sink->is_settled() && srp_stream_id(sink->context().srp.stream_id) == stream_id) {
            join_input_vlan(spec.index, sink->context().srp, now);
        }
    }
}

auto AvbEntityKit::matched_talker_vid(atdecc::MilanSrpParameters const& srp) const -> uint16_t
{
    auto const registered = host_.components().msrp_handler.registered_talker(srp_stream_id(srp.stream_id));
    return registered.has_value() && registered->dest_address == srp.stream_dest_mac ? registered->vlan_id : uint16_t{0};
}

void AvbEntityKit::join_sink_vlan(uint16_t const vid, TimePoint const now)
{
    if (vid == 0 || vid > 4094) {
        return;
    }
#if defined(__linux__)
    vlan_filters_.hold(vid);  // one hold per input, beside the Class A VID's own
#endif
    for (auto& [joined, count] : sink_vlans_) {
        if (joined == vid) {
            ++count;
            return;
        }
    }
    (void)sink_vlans_.try_push_back({vid, uint16_t{1}});
    // The Class A VID in use is the host's (always joined).
    if (vid != host_.components().msrp_handler.domain().sr_class_vid) {
        host_.register_vlan(0, vid, now);
    }
}

void AvbEntityKit::leave_sink_vlan(uint16_t const vid, TimePoint const now)
{
    for (auto* it = sink_vlans_.begin(); it != sink_vlans_.end(); ++it) {
        if (it->first != vid) {
            continue;
        }
#if defined(__linux__)
        vlan_filters_.drop(vid);
#endif
        if (--it->second == 0) {
            sink_vlans_.erase(it);
            if (vid != host_.components().msrp_handler.domain().sr_class_vid) {
                host_.components().mvrp_handler.withdraw_vlan(vid, now);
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
    return success();
}

auto AvbEntityKit::setup_maap_on(uint16_t const avb_interface, net::MessageReactor& reactor, TimePoint const now) -> Status
{
    auto const indices = talker_indices_on(avb_interface);
    if (indices.empty()) {
        return success();  // no stream to address on this interface
    }
    auto& maap = maaps_.at(avb_interface);
    maap.set_avb_interface(avb_interface);
    maap.set_on_ready_changed([this](bool) { notify_talker_gates(); });
    // On (re)defend: release the ENTITY_AVAILABLE the interface's Link Up held back; its streams
    // declare against the addresses. A conflict withdraws them and a new block waits out 2 x
    // LeaveAll (Milan v1.2 Table 5.3).
    return maap.setup(
        reactor,
        interface_name(avb_interface),
        stream_base_mac(avb_interface),
        host_.components(),
        *talker_,
        indices,
        host_.ctl_log(),
        [this, avb_interface](TimePoint const time) {
            host_.release_adp(avb_interface, time);
            notify_talker_addresses(avb_interface, true);
            if (host_.streams_up(avb_interface)) {
                advertise_talker_streams(avb_interface, time);  // at the addresses now theirs
            }
        },
        [this, avb_interface](TimePoint const /*time*/) { notify_talker_addresses(avb_interface, false); },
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
    auto const* const further = further_interface(avb_interface);
    return further == nullptr ? std::string_view{config_.interface_name} : std::string_view{further->name};
}

auto AvbEntityKit::start(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    if (auto status = start_control(reactor, now); !status) {
        return status;
    }
    if (auto status = start_data_plane(reactor); !status) {
        return status;
    }
    // The formats start() ended up with: a saved one the model refused is no longer kept.
    save_data_plane_formats();
    // Menu/selection diagnostics: registrations the model left inert. Status
    // level -- typo-finding, never an error.
    for (auto const& binding : control_bindings_) {
        if (!binding.resolved) {
            host_.ctl_log().status("control: registered symbol 0x{:08x} not a CONTROL in this model (inert)", binding.symbol);
        }
    }
    return success();
}

namespace {

/// The pin directory a further interface named @p name has by default: its own NIC's.
auto per_nic_pin_path(std::string_view const name) -> std::string
{
#if defined(__linux__) && defined(HAVE_XDP)
    return net::XdpProgram::pin_path_for(name);
#else
    (void)name;
    return {};
#endif
}

}  // namespace

auto AvbEntityKit::interface_xdp_pin_path(uint16_t const avb_interface) const -> std::string
{
    auto const* const further = further_interface(avb_interface);
    if (further == nullptr) {
        return avb_interface == 0 ? config_.net_xdp_pin_path : std::string{};
    }
    if (further->xdp_pin_path) {
        return *further->xdp_pin_path;
    }
    return config_.net_xdp_pin_path.empty() ? std::string{} : per_nic_pin_path(further->name);
}

auto AvbEntityKit::interface_stream_port_config(uint16_t const avb_interface, std::string_view const pin_path) const
    -> StreamPortConfig
{
    auto const* const further = further_interface(avb_interface);
    return StreamPortConfig{
        .backend = config_.net_backend,
        .interface_name = interface_name(avb_interface),
        .stream_pcp = config_.stream_pcp,
        .xdp_queue = further != nullptr ? further->xdp_queue.value_or(config_.net_xdp_queue) : config_.net_xdp_queue,
        .xdp_bind_mode = config_.net_xdp_bind_mode,
        .xdp_attach_mode = config_.net_xdp_attach_mode,
        .xdp_pin_path = pin_path,
        .tx_launch_time = launch_time_asked(avb_interface),
        .late_at_kick = config_.stream_late_at_kick,
    };
}

auto AvbEntityKit::launch_time_asked(uint16_t const avb_interface) const noexcept -> bool
{
    auto const* const further = further_interface(avb_interface);
    return further != nullptr ? further->stream_launch_time.value_or(config_.stream_launch_time) : config_.stream_launch_time;
}

auto AvbEntityKit::start_control(net::MessageReactor& reactor, TimePoint const now) -> Status
{  // NOLINT(statusbar-block-statements) the control plane's start, one step after another
    if (auto status = check_model(); !status) {
        return status;
    }
    prepare_control_plane();
    follow_configured_grandmaster();
    if (auto status = host_.start_control_plane(reactor, config_.interface_name, now); !status) {
        return status;
    }
    attach_control_plane(now);
    return start_declarations(reactor, now);
}

void AvbEntityKit::attach_control_plane(TimePoint const now)
{                            // NOLINT(statusbar-block-statements) what follows the control plane's start, one step after another
    attach_transit_times();  // before the sinks restart: one that settles is asked for
    restore_srp_state(now);
    wire_stream_callbacks();
    restart_milan_sinks(now);
    restore_saved_state(now);
    restore_control_values();
    follow_grandmaster();
}

void AvbEntityKit::restore_srp_state(TimePoint const now)
{
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        // Milan v1.3 4.2.7.2.1: after startup the Class A Domain is the
        // configured one again, whatever was adopted before the stop; the
        // streams, MVRP and GET_AVB_INFO follow (follow_domain). The Link Up
        // that follows a start declares it.
        (void)host_.components().msrp(i).return_to_configured_domain(now);
        // The stream addresses are valid until MAAP, where it runs, says they
        // are not: an earlier run's stop left them marked as given up.
        host_.components().msrp(i).set_talker_addresses_valid(true);
        // The VID in force, registered on every start: stop() withdraws it with
        // the rest, but the Domain adopted from the wire outlives a stop, and
        // MVRP must say what the MSRP Domain declares.
        host_.register_vlan(i, current_vlan_id(i), now);
    }
}

void AvbEntityKit::log_to_control_plane()
{
    gate_.set_logger(host_.ctl_log());
    if (listener_ != nullptr) {
        listener_->set_logger(host_.ctl_log());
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

void AvbEntityKit::prepare_control_plane()
{
    // Bring up the shared control plane (net handlers + generic SM wiring),
    // then attach the stream-specific callbacks (hooks + ACMP + AEM handlers).
    log_to_control_plane();
    host_.set_local_atdecc_socket(config_.atdecc_socket_path, config_.atdecc_socket_mode);
    // The vendor's defaults, then the saved settings, before the entity shows itself to the network.
    apply_default_mcr_priorities();
    restore_data_plane_settings();
}

void AvbEntityKit::apply_default_mcr_priorities()
{
    auto const& priorities = config_.default_mcr_priorities;
    size_t const domains = clock_domain_count();
    if (domains != 0 && priorities.size() > domains) {
        host_.ctl_log().warning(
            "kit: {} default media clock reference priorities for {} clock domain(s): the rest ignored",
            priorities.size(),
            domains);
    }
    for (size_t index = 0; !priorities.empty() && index < domains; ++index) {
        (void)host_.components().aem_handler.set_default_mcr_priority(
            static_cast<uint16_t>(index), priorities[std::min(index, priorities.size() - 1)]);
    }
}

auto AvbEntityKit::clock_domain_count() const -> size_t
{
    size_t count = 0;
    while (count < nanoavb::AemCommandHandler::MAX_CLOCK_DOMAINS &&
           host_.get_descriptor(atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, static_cast<uint16_t>(count)).has_value()) {
        ++count;
    }
    return count;
}

auto AvbEntityKit::start_declarations(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    // In "maap" mode, set up the claim of the talker stream destination
    // addresses via MAAP: the Link Up begins it (B.3.5.9), and the acquired
    // addresses then overwrite the static defaults the data plane reads below.
    // Non-fatal inside: on socket failure the entity keeps the static MACs.
    if (effective_stream_address_mode(config_) == "maap") {
        if (auto status = setup_maap_addresses(reactor, now); !status) {
            return status;
        }
    }
    // Static addresses are valid at once, MAAP's when the block is defended. Until
    // then the configured default must not reach a listener (TALKER_DEST_MAC_FAIL).
    for (auto const& spec : talker_specs_) {
        if (auto const s = host_.components().talker_stream(spec.index); s.has_value() && !maap_of_talker(spec.index).ready()) {
            // The stream was read from this index a line above, so it has its slot.
            (void)host_.components().configure_talker_stream(spec.index, s->stream_id, ieee::Eui48{}, s->stream_vlan_id);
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
        void tick(int64_t const now_ns) override
        {
            if (auto const kit = kit_.lock(); kit != nullptr) {
                (*kit)->run_held_work(now_ns);
            }
        }
        [[nodiscard]] auto finished() const noexcept -> bool override { return kit_.expired(); }

      private:
        std::weak_ptr<AvbEntityKit* const> kit_;
    };
    declaration_timer_token_ = std::make_shared<AvbEntityKit* const>(this);
    reactor.add(std::make_unique<DeclarationTimer>(declaration_timer_token_));
    return success();
}

auto AvbEntityKit::start_data_plane(net::MessageReactor& reactor) -> Status
{
    if (auto status = open_talker_streams(); !status) {
        return status;
    }
    open_stream_port();
    if (listener_ == nullptr) {
        restore_sampling_rates();  // with no stream input there is no saved input format to wait for it
    } else if (auto status = start_listener_streams(reactor); !status) {
        return status;
    }
    open_stream_tx();
    notify_talker_gates();  // the slots are open: each gate open now is told
    return success();
}

void AvbEntityKit::open_stream_tx()
{
    // TX on the port + optional pcap capture. Tolerated here (the entity stays
    // a control-plane-only node); recorded for a host that needs the data plane.
    if (!stream_tx_error_) {
        auto const pcap = TalkerStreams::TxPcapConfig{
            .path = config_.tx_pcap_path, .max_bytes = config_.tx_pcap_max_bytes, .seconds = config_.tx_pcap_seconds};
        if (auto tx = talker_->open_tx(stream_ports_[0], pcap); !tx) {
            stream_tx_error_ = tx.error();
        }
    }
    for (uint16_t i = 1; i < host_.avb_interface_count(); ++i) {
        // As for the first port: one that did not open was reported by open_stream_port_on(), and
        // the entity runs with no streams there (i is below the interface count, so in range).
        (void)talker_->open_tx_on(i, stream_port(i));
    }
    choose_tx_kick();
}

void AvbEntityKit::choose_tx_kick()
{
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

auto AvbEntityKit::open_talker_streams() -> Status
{
    // One TX slot per blob-declared stream, shaped by its format word, with
    // the stream identity (id + dest MAC) the ACMP model carries.
    for (auto const& spec : talker_specs_) {
        statusbar::tsn::StreamId sid{};
        ieee::Eui48 dest{};
        if (auto const s = host_.components().talker_stream(spec.index); s.has_value()) {
            (void)statusbar::tsn::load_unchecked(s->stream_id.span(), &sid);
            dest = s->stream_dest_mac;
        }
        if (auto status = talker_->open_stream(spec, sid, dest); !status) {
            return status;
        }
    }
    return success();
}

void AvbEntityKit::open_stream_port()
{
    for (uint16_t i = 1; i < host_.avb_interface_count(); ++i) {
        open_stream_port_on(i);
    }
    stream_tx_error_ = stream_rx_error_ = stream_xdp_error_ = stream_launch_time_error_ = std::error_code{};
    if (stream_ports_[0].valid()) {
        log_stream_port();  // the host opened it before start() (a test port): kept
        return;
    }
    auto const opened = open_configured_stream_port();
    if (!opened) {
        stream_tx_error_ = opened.error();
        stream_rx_error_ = opened.error();
    }
    log_stream_port();
}

void AvbEntityKit::open_stream_port_on(uint16_t const avb_interface)
{
    // A further AVB interface's stream port, backend by name. Not fatal: an entity whose port would not
    // open keeps its control plane and has no streams there.
    auto& port = stream_port(avb_interface);
    if (port.valid()) {  // the host opened it before the start (a test port): kept
        host_.ctl_log().status("stream port {}: {}, opened by the host", avb_interface, logging::embed<48>(port.describe()));
        return;
    }
    if (further_interface(avb_interface) == nullptr) {  // added by the host, not configured: no NIC of its own to open
        host_.ctl_log().error("stream port {}: no network interface configured for it; not opened", avb_interface);
        return;
    }
    open_interface_stream_port(avb_interface);
}

void AvbEntityKit::open_interface_stream_port(uint16_t const avb_interface)
{
    auto const pin_path = interface_xdp_pin_path(avb_interface);
    auto const config = interface_stream_port_config(avb_interface, pin_path);
    if (auto status = stream_port(avb_interface).open_resolved(config); !status) {
        host_.ctl_log().error(
            "stream port {}: {} on {} did not open: {}",
            avb_interface,
            logging::embed<8>(config_.net_backend),
            logging::embed<16>(config.interface_name),
            logging::embed<38>(status.error().message()));
        host_.ctl_log().error(
            "stream port {}: asked for queue {} pin '{}'{}",
            avb_interface,
            config.xdp_queue,
            logging::embed<48>(pin_path),
            config.tx_launch_time ? logging::lit(", launch times") : logging::lit(""));
        return;
    }
    if (auto const refused = stream_port(avb_interface).launch_time_error()) {
        host_.ctl_log().warning(
            "stream port {}: no launch time ({}); frames untimed", avb_interface, logging::embed<40>(refused.message()));
    }
    host_.ctl_log().status("stream port {}: {}", avb_interface, logging::embed<48>(stream_port(avb_interface).describe()));
    log_untimed_frames_reach(host_.ctl_log(), config.interface_name, stream_port(avb_interface).untimed_frames_reach());
}

auto AvbEntityKit::open_configured_stream_port() -> Status
{
    auto const pin_path = interface_xdp_pin_path(0);
    auto opened = stream_ports_[0].open_resolved(interface_stream_port_config(0, pin_path));
    stream_xdp_error_ = stream_ports_[0].xdp_error();
    stream_launch_time_error_ = stream_ports_[0].launch_time_error();
    return opened;
}

void AvbEntityKit::log_stream_port()
{
    if (stream_xdp_error_) {
        host_.ctl_log().warning(
            "stream port: xdp did not open ({}); rawnet instead", logging::embed<40>(stream_xdp_error_.message()));
    }
    if (stream_launch_time_error_) {
        host_.ctl_log().warning(
            "stream port: no launch time ({}); frames untimed", logging::embed<40>(stream_launch_time_error_.message()));
    }
    if (stream_tx_error_) {
        host_.ctl_log().error(
            "stream port: {} did not open: {}",
            logging::embed<8>(config_.net_backend),
            logging::embed<40>(stream_tx_error_.message()));
        return;
    }
    host_.ctl_log().status(
        "stream port: {}{}{}",
        logging::embed<48>(stream_ports_[0].describe()),
        stream_ports_[0].serialized() ? logging::lit(", TX and RX serialised") : logging::lit(""),
        stream_ports_[0].tx_launch_time() ? logging::lit(", TX metadata for launch times") : logging::lit(""));
    log_untimed_frames_reach(host_.ctl_log(), interface_name(0), stream_ports_[0].untimed_frames_reach());
}

auto AvbEntityKit::start_listener_streams(net::MessageReactor& reactor) -> Status
{
    if (auto status = open_listener_streams(); !status) {
        return status;
    }
    attach_listener_rx(reactor);
#if defined(__linux__)
    // The VID's tagged stream frames must get past the NIC's VLAN filter.
    // Never fatal: without CAP_NET_ADMIN this only warns.
    // (A control bound before start() -- a test's -- is used as it is.)
    if (!vlan_filters_.bound()) {
        open_listener_vlan_filter();
    }
#endif
    restore_listener_bindings();
    return success();
}

void AvbEntityKit::attach_listener_rx(net::MessageReactor& reactor)
{
    // In RT-timer mode the handler is kept here for the tool's SCHED_FIFO RX timer (drain_stream_rx(),
    // its wake's gPTP time), so the control plane cannot starve RX; rx_to_reactor() is the way back
    // should that timer not start.
    if (stream_rx_error_) {
        return;
    }
    if (auto rx = listener_->attach_rx(stream_ports_[0], rx_static_groups_, reactor, config_.stream_rx_rt_timer)) {
        rt_rx_handlers_.at(0) = std::move(*rx);
    } else {
        stream_rx_error_ = rx.error();  // tolerated here; a host may refuse (stream_rx_error())
    }
    // A further AVB interface's inputs are received on its own port (Milan v1.3 8.3.5.1).
    for (uint16_t i = 1; i < host_.avb_interface_count(); ++i) {
        if (auto rx = listener_->attach_rx(stream_port(i), {}, reactor, config_.stream_rx_rt_timer, i)) {
            rt_rx_handlers_.at(i) = std::move(*rx);
        }
    }
}

void AvbEntityKit::restore_listener_bindings()
{
    restore_bindings();
    // The unit's saved rate first (5.3.5.1), then each input's format, saved when a controller
    // last set it (5.3.8.1): a saved format is one of the rate saved with it.
    restore_sampling_rates();
    if (!config_.kit_data_plane) {
        restore_input_formats();
    }
    // And then the mappings (5.3.10.1): each names a channel of its stream's format.
    restore_audio_mappings();
}

void AvbEntityKit::restore_bindings()
{
    // The listener's bindings are saved and restored by the host, in the entity's state directory under
    // either profile (Milan v1.3 Section 5.3.8.3; the Fast Connect mode of IEEE 1722.1-2013). Another
    // model's that could not be discarded are neither restored nor written over (follow_model_...).
    host_.enable_listener_binding_persistence(
        state_file(config_.listener_bindings_path, entity_state_file::LISTENER_BINDINGS, true));
    // A restored binding is bound, and its started/stopped state restored with it (Milan v1.3
    // Sections 5.3.8.10, 5.3.8.7): its unbind is then no interruption.
    follow_inputs_bound();
    apply_input_stopped_states();
}

auto AvbEntityKit::open_listener_streams() -> Status
{
    // RX slots per blob-declared stream input. One CRF input feeds the media-clock
    // recovery unless the host bound it (set_crf before start); the ACMP listener
    // callbacks (wired above) drive the MSRP attach + the multicast join per connection.
    // Static RX groups: an audio input pre-joins the same-kind talker output's group (the loopback
    // topology listens on its own); everything else joins on ACMP connect (a zero MAC opens the socket).
    rx_static_groups_.clear();
    for (auto const& spec : listener_specs_) {
        if (auto status = listener_->open_stream(spec); !status) {
            return status;
        }
        bind_crf_recovery(spec);
        bind_stream_recovery(spec);
        (void)rx_static_groups_.try_push_back(static_rx_group(spec));
    }
    return success();
}

#if defined(__linux__)
void AvbEntityKit::open_listener_vlan_filter()
{
    auto const ifindex = net::interface_index(config_.interface_name);
    if (!ifindex) {
        host_.ctl_log().warning(
            "listener: no VLAN filter registration: no index for the interface: errno {}", ifindex.error().value());
        return;
    }
    if (vlan_client_ == nullptr || !vlan_client_->is_open()) {
        auto client = std::make_unique<net::vlan::VlanLinkClient>();
        if (auto const opened = client->open(); !opened) {
            host_.ctl_log().warning("listener: no VLAN filter registration: rtnetlink socket: errno {}", opened.error().value());
            return;
        }
        vlan_client_ = std::move(client);
    }
    bind_listener_vlan(*vlan_client_, *ifindex);
}
#endif

#if defined(__linux__)
void AvbEntityKit::bind_listener_vlan(net::vlan::VlanControl& control, int const ifindex)
{
    if (listener_ == nullptr) {
        return;
    }
    vlan_filters_.bind(control, config_.interface_name, ifindex);
    class_a_filtered_ = current_vlan_id();
    vlan_filters_.hold(class_a_filtered_);
    for (auto const vid : input_vid_) {
        vlan_filters_.hold(vid);  // the inputs settled before (0: none)
    }
}
#endif

auto AvbEntityKit::stop(TimePoint const now) -> Status
{  // NOLINT(statusbar-block-statements) the stop sequence, the reverse of start's phases
    if (listener_ != nullptr && host_.is_running()) {
        listener_->release_connections(now);  // a Waiting declaration outlives withdraw_all()
    }
    stop_data_plane();
    if (!host_.is_running()) {
        return failure(std::make_error_code(std::errc::not_connected));
    }
    // Stopping the control plane runs no withdraw hook: withdraw here, so a restart starts undeclared,
    // inactive, unconnected and gated; then the MAAP range (Table B.7 Release!, its port off the reactor),
    // then the control plane. start() builds all three again.
    withdraw_talker_streams(now);
    drop_listener_connections(now);
    for (auto& maap : maaps_) {
        maap.stop(now);
    }
    end_start();
    return host_.stop_control_plane(now);
}

void AvbEntityKit::stop_data_plane()
{
    // A control value that waited for its turn to be saved is saved now: a stop is not held back.
    if (control_values_pacer_.take_waiting()) {
        save_control_values();
    }
    close_data_plane();
    notify_talker_gates();  // no slot: every gate closes
}

void AvbEntityKit::end_start() noexcept
{
    // A stopped entity sees no link: counted as down, so that LINK_UP stays LINK_DOWN or one more
    // across the restart, whose Link Up counts it up again (Milan v1.3 5.3.6.3).
    count_link(false);
    link_up_.fill(false);  // the next start()'s Link Up is a first one again
    transit_times_ = {};   // their senders are the handlers', which the control plane's stop frees
}

void AvbEntityKit::drop_listener_connections(TimePoint const now)
{
    for (auto const& spec : listener_specs_) {
        drop_listener_connection(spec.index, now);
    }
}

void AvbEntityKit::drop_listener_connection(uint16_t const index, TimePoint const now)
{
    auto& acmp = host_.components().acmp_listener;
    if (host_.components().acmp_is_milan()) {
        return;  // a Milan sink keeps its binding; the next start restarts it (restart_milan_sinks)
    }
    // Every input of the talker; stop() drops them all. Its fast-connect goal stays.
    if (auto const* stream = acmp.get_stream(index); stream != nullptr && stream->connected) {
        (void)acmp.on_talker_departed(stream->talker_entity_id, now);
    }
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
    for (auto& port : stream_ports_) {
        port.close();
    }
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
        adp.update_adpdu_from_model();  // before the entity is advertised
    }
}

auto AvbEntityKit::milan_features_flags() const noexcept -> uint32_t
{
    // MVU_BINDING says that BIND_STREAM and UNBIND_STREAM are implemented (Milan v1.3 5.4.4.6,
    // 5.4.4.7): whenever Milan connection management runs and never otherwise. Signal presence
    // when the application reports it (Section 5.3.7.7.1).
    // REDUNDANCY says the entity implements Milan v1.3 Section 8: it follows the redundant pairs the
    // entity runs (runs_redundant_streams).
    uint32_t const configured = config_.milan_features_flags & ~(atdecc::MVU_FEATURE_MVU_BINDING | atdecc::MVU_FEATURE_REDUNDANCY);
    uint32_t const presence = config_.signal_presence ? atdecc::MVU_FEATURE_TALKER_SIGNAL_PRESENCE : 0U;
    return configured | presence | (milan_profile() ? atdecc::MVU_FEATURE_MVU_BINDING : 0U) |
        (runs_redundant_streams() ? atdecc::MVU_FEATURE_REDUNDANCY : 0U);
}

void AvbEntityKit::settle_state_for_model()
{
    // Before any saved state is read: every kind of node on one interface has the same entity ID,
    // and what was saved for another model names other descriptors (avb_entity_state_dir.hpp).
    auto const dir = entity_state_dir_path(config_.state_dir, host_.components().acmp_listener.entity_id());
    if (config_.state_dir.empty() || !entity_state_dir_exists(dir)) {
        return;  // nothing saved yet: entity_state_dir() claims the directory when it makes it
    }
    auto const earlier =
        earlier_derived_entity_model_ids(model_blob(config_), effective_atdecc_version(config_), is_milan_profile(config_));
    auto const descriptors =
        model_descriptors_of(model_blob(config_), effective_atdecc_version(config_), is_milan_profile(config_));
    note_state_model(settle_entity_state_for_model(
        dir, {.model_id = entity_model_id_of(config_), .earlier_model_ids = earlier, .descriptors = descriptors}));
}

/// Say how many of the files set aside the model took a copy of, when it took any.
void AvbEntityKit::note_carried_over(size_t const carried_over)
{
    if (carried_over > 0) {
        host_.ctl_log().status(
            "state: {} of them still fit this model and are carried over to it", static_cast<unsigned>(carried_over));
    }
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
        note_carried_over(settled->carried_over);
    } else if (settled->under_earlier_id) {
        host_.ctl_log().status(
            "state: the saved files are this model's, from when its ID was {}", logging::embed<17>(settled->previous));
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

void AvbEntityKit::rx_to_reactor(net::MessageReactor& reactor)
{
    if (config_.stream_tx_kick_in_rx_timer) {
        kick_from_media_tick();
    }
    if (stream_ports_[0].single_threaded()) {
        // Its host drains RX on the transmitting thread (drain_stream_rx()), which runs whatever timer
        // failed: RX stays there. On the reactor it would race that thread's unlocked TX.
        host_.ctl_log().warning("stream RX: a single-threaded stream port is drained by its host, not the reactor");
        return;
    }
    for (auto& handler : rt_rx_handlers_) {
        if (handler != nullptr) {
            reactor.add(std::move(handler));
        }
    }
}

void AvbEntityKit::close_data_plane()
{
#if defined(__linux__)
    vlan_filters_.release();
#endif
    close_streams();                   // the port's memberships close with it
    rx_static_groups_.clear();         // held on that port only: the next start joins them afresh
    readvertise_pending_.reset();      // a re-declaration asked for in this run: the next run declares afresh
    declaration_timer_token_.reset();  // the timer finishes
}

void AvbEntityKit::run_held_work(int64_t const now_ns)
{
    if (!host_.is_running()) {
        return;
    }
    auto const pending = std::exchange(readvertise_pending_, {});
    if (pending.none()) {
        return;
    }
    for (auto const& spec : talker_specs_) {
        if (pending.test(spec.index) && talker_declarable(spec.index)) {
            readvertise_talker(spec, TimePoint{std::chrono::nanoseconds{now_ns}});
        }
    }
}

auto AvbEntityKit::default_presentation_offset_ns() const noexcept -> uint32_t
{
    return static_cast<uint32_t>(
        std::min<uint64_t>(effective_presentation_offset_ns(config_), atdecc::aem::MILAN_PRESENTATION_OFFSET_MAX_NS));
}

//
// A kit data plane's settings - Milan v1.3 Sections 5.3.5.1, 5.3.7.1, 5.3.8.1, 5.3.11.1
//

void AvbEntityKit::restore_data_plane_settings()
{
    if (!config_.kit_data_plane) {
        return;  // restore_sampling_rates(), restore_input_formats() and restore_clock_sources() instead
    }
    unread_kinds_.clear();
    restore_data_plane_values();
    // Every later format change is saved: a SET_STREAM_FORMAT, and the streams a SET_SAMPLING_RATE re-timed.
    host_.components().aem_handler.set_on_settings_changed([this](uint16_t) { save_data_plane_formats(); });
}

void AvbEntityKit::restore_data_plane_values()
{
    // Each value through its command, so the kit's engines follow it: the rate first (it re-times the
    // streams), then the formats (the mappings, which name their channels, off until restore_audio_mappings()),
    // then the clock sources.
    auto const rates = load_saved(load_sampling_rates, entity_state_file::SAMPLING_RATES);
    saved_formats_ = load_saved(load_stream_formats, entity_state_file::STREAM_FORMATS);
    restore_formats_unmapped(!rates.empty() || !saved_formats_.empty());
    apply_saved_sampling_rates(rates);
    apply_saved_stream_formats(saved_formats_);
    apply_saved_clock_sources(load_saved(load_clock_sources, entity_state_file::CLOCK_SOURCES));
}

template <typename Saved>
auto AvbEntityKit::load_saved(StatusValue<Saved> (*const load)(std::string const&), std::string_view const kind) -> Saved
{
    auto const path = state_kind_file(kind, false);
    auto saved = path.empty() ? StatusValue<Saved>{} : load(path);
    if (!saved) {
        // Never written over this run: what could not be read stays for a later start to read.
        host_.ctl_log().error(
            "state: the saved {} cannot be read (error {}); the model's stand, and the file is left as it is",
            logging::embed<24>(kind),
            saved.error().value());
        (void)unread_kinds_.try_push_back(kind);  // three kinds at most: the vector holds them
        return {};
    }
    return std::move(*saved);
}

void AvbEntityKit::restore_formats_unmapped(bool const reshaped)
{
    if (!reshaped) {
        return;  // nothing re-shapes a stream: each port keeps what it had
    }
    for (auto const port : dynamic_input_ports_) {
        (void)put_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port, {});
    }
    first_mappings_given_ = false;  // a port the audio-mappings file does not name has its first ones again
}

void AvbEntityKit::apply_saved_value(
    uint16_t const command, uint16_t const type, uint16_t const index, std::span<uint8_t const> const value)
{
    if (auto const status = storage_handler_.on_set_descriptor_value(command, descriptor_id(type, index), value);
        status != atdecc::AEM_STATUS_SUCCESS) {
        log_refused(host_.ctl_log(), type, index, status);
    }
}

void AvbEntityKit::apply_saved_sampling_rates(std::span<SavedSamplingRate const> const rates)
{
    for (auto const& rate : rates) {
        ieee::quadlet_t const value{rate.rate_hz};
        apply_saved_value(
            atdecc::AEM_COMMAND_SET_SAMPLING_RATE, atdecc::aem::DESCRIPTOR_AUDIO_UNIT, rate.audio_unit, make_const_span(value));
    }
    format_notifications_.clear();  // before any controller registers
}

void AvbEntityKit::apply_saved_stream_formats(std::span<SavedStreamFormat const> const formats)
{
    for (auto const& format : formats) {
        ieee::Eui64 value{};
        value.from_uint64(format.format);
        apply_saved_value(
            atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format.descriptor_type, format.descriptor_index, make_const_span(value));
    }
}

void AvbEntityKit::apply_saved_clock_sources(std::span<SavedClockSource const> const sources)
{
    for (auto const& source : sources) {
        if (storage_handler_.current_clock_source(clock_domain_ref(source.clock_domain)) == source.clock_source) {
            continue;  // in force already: the entity's hook is not asked for it again
        }
        // clock_source_index and the reserved doublet (AemClockSourcePayload's tail)
        std::array<uint8_t, 4> const value{
            static_cast<uint8_t>(source.clock_source >> 8U), static_cast<uint8_t>(source.clock_source & 0xFFU), 0, 0};
        apply_saved_value(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, source.clock_domain, value);
    }
}

auto AvbEntityKit::left_unread(std::string_view const kind) const noexcept -> bool
{
    return std::ranges::find(unread_kinds_, kind) != unread_kinds_.end();
}

auto AvbEntityKit::data_plane_formats() const -> SavedStreamFormats
{
    SavedStreamFormats formats{};
    storage_handler_.for_each_runtime_stream_format([this, &formats](
                                                        uint16_t const type, uint16_t const index, ieee::Eui64 const& format) {
        // A stream's own format is the model's: nothing to keep.
        auto const authored =
            storage_handler_.authored_stream_format({.configuration_index = 0, .descriptor_type = type, .descriptor_index = index});
        if (!authored || *authored != format) {
            (void)formats.try_push_back({.descriptor_type = type, .descriptor_index = index, .format = format.to_uint64()});
        }
    });
    add_unit_formats(formats);
    return formats;
}

void AvbEntityKit::add_unit_formats(SavedStreamFormats& formats) const
{
    // The rate is restored first and its streams follow it: while it is not the authored one, every stream of
    // the unit keeps its own format too, so one that stayed (running, on a converting port) stays.
    if (sample_rate_ == initial_rate_) {
        return;
    }
    for (bool const output : {true, false}) {
        for (auto const& spec : output ? talker_specs_ : listener_specs_) {
            uint16_t const type = output ? DESCRIPTOR_STREAM_OUTPUT : DESCRIPTOR_STREAM_INPUT;
            bool const kept = std::ranges::any_of(
                formats, [&](SavedStreamFormat const& f) { return f.descriptor_type == type && f.descriptor_index == spec.index; });
            if (!kept && is_audio_kind(spec.format.kind) && in_unit_zero(output, spec.index)) {
                (void)formats.try_push_back({.descriptor_type = type, .descriptor_index = spec.index, .format = spec.format_word});
            }
        }
    }
}

void AvbEntityKit::save_data_plane_formats()
{
    auto const formats = data_plane_formats();
    if (!config_.kit_data_plane || formats == saved_formats_ || left_unread(entity_state_file::STREAM_FORMATS)) {
        return;  // without kit_data_plane save_input_formats() keeps the inputs'; unchanged or unread: no write
    }
    auto const path = stream_formats_file(true);
    if (auto const saved = path.empty() ? success() : save_stream_formats(path, formats); !saved) {
        host_.ctl_log().error("state: the stream formats were not saved (error {})", saved.error().value());
        return;
    }
    saved_formats_ = formats;
}

auto AvbEntityKit::make_talker_srp_info(StreamSpec const& spec) const -> nanoavb::TalkerStreamSrpInfo
{
    // TSpec from the format word — no per-entity byte math to keep in step
    // with the model; the hardware shaper sizes by the same one.
    auto const tspec = talker_tspec(spec);
    nanoavb::TalkerStreamSrpInfo info{
        .max_frame_size = tspec.max_frame_size,
        .max_interval_frames = tspec.max_interval_frames,
        .accumulated_latency = talker_accumulated_latency_ns(spec.avb_interface_index)};
    fill_talker_srp_identity(spec.index, info);
    return info;
}

auto AvbEntityKit::talker_accumulated_latency_ns(uint16_t const avb_interface) const noexcept -> uint32_t
{
    // IEEE 802.1Q-2022 35.2.2.8.6: the stream outputs on one AVB interface are of the one class, on the one
    // port, so each has the others' frames ahead of its own in the queue. Another interface's are in
    // another port's queue, on a link of its own speed.
    bool const run = avb_interface < link_mbps_told_.size();
    TalkerPortLatency port{
        .link_mbps = run ? link_mbps_told_[avb_interface].value_or(0U) : 0U, .internal_ns = config_.talker_internal_latency_ns};
    for (auto const& spec : talker_specs_) {
        if (spec.avb_interface_index == avb_interface) {
            auto const tspec = talker_tspec(spec);
            port.class_interval_octets += stream_interval_octets(tspec.max_frame_size, tspec.max_interval_frames);
        }
    }
    return port_tc_max_latency_ns(port);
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
        (void)statusbar::tsn::load_unchecked(stream->stream_id.span(), &info.stream_id);
        info.dest_address = stream->stream_dest_mac;
        info.vlan_id = stream->stream_vlan_id;
    }
}

void AvbEntityKit::tell_link_speed(uint16_t const avb_interface, uint32_t const mbps) noexcept
{
    if (avb_interface >= link_mbps_told_.size()) {
        return;
    }
    link_mbps_told_[avb_interface] = mbps;
    if (avb_interface == 0) {
        link_mbps_ = mbps;
    }
    host_.ctl_log().status(
        "link: AVB interface {} told {} Mbit/s; its stream outputs declare an accumulated latency of {} ns",
        avb_interface,
        mbps,
        talker_accumulated_latency_ns(avb_interface));
}

void AvbEntityKit::advertise_talker_streams(TimePoint const time)
{
    for (uint16_t i = 0; i < host_.avb_interface_count(); ++i) {
        if (host_.streams_up(i)) {
            advertise_talker_streams(i, time);
        }
    }
}

void AvbEntityKit::advertise_talker_streams(uint16_t const avb_interface, TimePoint const time)
{
    // The control plane advertises: the MSRP handler of the stream's interface declares each stream, under
    // the Milan profile once its address is valid and a listener wants it (Milan v1.3 4.3.3.1). Not before
    // the interface's MAAP block is defended: the acquirer hands them over then (setup_maap_on).
    if (!maaps_.at(avb_interface).ready()) {
        return;
    }
    for (auto const& spec : talker_specs_) {
        if (host_.components().talker_stream_interface(spec.index) == avb_interface) {
            readvertise_talker(spec, time);
        }
    }
    talker_streams_handed_ = true;  // what MSRP now has is what the state directory keeps for the next start
}

auto AvbEntityKit::crf_media_clock_events() const -> std::optional<uint32_t>
{
    // The stream outputs take their timestamps from the CRF stream while its clock source is the
    // one in force: the condition media_rate() takes the recovery's rate under.
    bool const followed = is_crf_clock_source(active_clock_source());
    auto const input = followed ? crf_recovery_input() : std::nullopt;
    return input.has_value() && listener_ != nullptr ? listener_->crf_media_clock_events(*input) : std::nullopt;
}

void AvbEntityKit::follow_crf_media_clock()
{
    // IEEE 1722-2025 4.7.4.4: "any streams deriving timestamps from the CRF stream shall toggle
    // the mr bit if a disruption of the CRF stream occurs or if the mr bit in the CRF stream has
    // been toggled." The first look after the CRF source came into force only takes the count:
    // the change of source has toggled mr already (change_clock_source).
    auto const events = crf_media_clock_events();
    bool const restarted =
        events.has_value() && crf_media_clock_events_seen_.has_value() && *events != *crf_media_clock_events_seen_;
    crf_media_clock_events_seen_ = events;
    if (restarted) {
        restart_media_clock(0);
    }
}

using MemoryKind = nanoavb::MemoryKind;

void AvbEntityKit::map_memory(nanoavb::MemoryMap& map, std::string_view const at) const
{
    host_.map_memory(map, map.member(at, "host", sizeof(host_), nanoavb::MemoryKind::fixed));
    map_stream_paths(map, at);
    map_per_stream(map, at);
    map_tables(map, at);
}

void AvbEntityKit::map_stream_paths(nanoavb::MemoryMap& map, std::string_view const at) const
{
    for (size_t i = 0; i < stream_ports_.size(); ++i) {
        stream_ports_.at(i).map_memory(
            map,
            map.member(
                at,
                "stream port " + std::to_string(i),
                sizeof(StreamPort),
                MemoryKind::platform,
                "one for each interface, STATUSBAR_MAX_AVB_INTERFACES"));
    }
    talker_->map_memory(
        map, map.block(at, "talker streams", sizeof(TalkerStreams), MemoryKind::fixed, "from the entity's resource"));
    if (listener_ != nullptr) {
        listener_->map_memory(
            map, map.block(at, "listener streams", sizeof(ListenerStreams), MemoryKind::fixed, "from the entity's resource"));
    }
    audio_maps_.map_memory(map, map.member(at, "dynamic audio maps", sizeof(audio_maps_), MemoryKind::fixed));
    for (auto const& times : transit_times_) {
        if (times != nullptr) {
            map.block(
                at, "talker transit times", sizeof(TalkerTransitTimes), MemoryKind::fixed, "made at start(), on the global heap");
        }
    }
}

void AvbEntityKit::map_per_stream(nanoavb::MemoryMap& map, std::string_view const at) const
{
    map.member(
        at, "stream specs", sizeof(talker_specs_) + sizeof(listener_specs_), MemoryKind::build, "STATUSBAR_MAX_ENTITY_STREAMS");
    map.member(
        at,
        "stream info told",
        sizeof(input_info_told_) + sizeof(output_info_told_),
        MemoryKind::build,
        "STATUSBAR_MAX_ENTITY_STREAMS");
    map.member(
        at,
        "stream counters",
        sizeof(output_counters_) + sizeof(output_presence_) + sizeof(input_counters_changed_) + sizeof(output_counters_changed_),
        MemoryKind::build,
        "STATUSBAR_MAX_ENTITY_STREAMS");
    map.member(
        at,
        "stream offsets and flags",
        sizeof(presentation_offset_ns_) + sizeof(talker_gates_) + sizeof(input_bound_),
        MemoryKind::build,
        "STATUSBAR_MAX_ENTITY_STREAMS");
    map.member(
        at,
        "admission, kept advertises",
        sizeof(admitted_) + sizeof(kept_talker_advertises_),
        MemoryKind::build,
        "STATUSBAR_MAX_ENTITY_STREAMS");
}

void AvbEntityKit::map_tables(nanoavb::MemoryMap& map, std::string_view const at) const
{
    map.member(
        at,
        "control bindings",
        sizeof(control_bindings_) + sizeof(kept_controls_),
        MemoryKind::build,
        "MAX_CONTROL_BINDINGS, MAX_SAVED_CONTROL_VALUES");
    map.member(at, "MAAP acquirers", sizeof(maaps_), MemoryKind::build, "STATUSBAR_MAX_AVB_INTERFACES");
    map.member(
        at,
        "CRF recovery",
        sizeof(crf_recovery_) + sizeof(crf_phase_) + sizeof(first_am824_clock_) + sizeof(further_am824_clocks_),
        MemoryKind::fixed);
    map.member(at, "host sensors", sizeof(host_sensors_), MemoryKind::fixed);
    map.member(at, "counters", sizeof(interface_counters_) + sizeof(domain_counters_), MemoryKind::fixed);
    map.member(
        at,
        "clock sources",
        sizeof(clock_source_kinds_) + sizeof(external_clock_sources_run_),
        MemoryKind::build,
        "MAX_CLOCK_SOURCES");
}

}  // namespace statusbar::avb_entity
