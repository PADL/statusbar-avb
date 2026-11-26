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
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/net/net_interface_info.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <algorithm>
#include <array>
#include <system_error>
#include <utility>

namespace statusbar::avb_entity {

using statusbar::atdecc::aem::DESCRIPTOR_AUDIO_UNIT;
using statusbar::atdecc::aem::DESCRIPTOR_STREAM_INPUT;
using statusbar::atdecc::aem::DESCRIPTOR_STREAM_OUTPUT;
using statusbar::atdecc::aem::DescriptorRef;
using statusbar::nanoavb::DomainInfo;

namespace {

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

/// A saved value the model refused is dropped (the file is rewritten without it).
void log_refused(logging::Logger log, std::string_view const what, uint16_t const type, uint16_t const index, uint8_t const status)
{
    log.warning("kit: saved {} of descriptor {}:{} refused (status {}): dropped", logging::embed<24>(what), type, index, status);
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
    , host_{handler, default_adp_advertiser_config(), talker_specs_.size(), 4, listener_specs_.size()}
    , unit_zero_{load_descriptor<atdecc::aem::DescriptorAudioUnit>(host_, atdecc::aem::DESCRIPTOR_AUDIO_UNIT, 0)}
    , unit_zero_shares_domain_{shares_clock_domain(host_, unit_zero_)}
    , gate_{config.gate_talker_on_listener, host_.components()}
    , declarations_{host_.components().profile.milan}
    , talker_{std::make_unique<TalkerStreams>(
          TalkerStreamsConfig{.sample_rate = sample_rate, .vlan_id = config.vlan_id, .stream_pcp = config.stream_pcp},
          media_clock,
          last_gptp_ns,
          memory_resource)}
    , active_clock_source_{initial_clock_source}
    , crf_clock_source_index_{crf_clock_source_index}
{  // NOLINT(statusbar-block-statements) the kit's construction phases, in order
    if (!listener_specs_.empty()) {
        listener_ = std::make_unique<ListenerStreams>(config_.lock_tolerance_ns, host_.components(), last_gptp_ns, audio_sink);
        listener_->set_presentation_offset_ns(effective_presentation_offset_ns(config_));
    }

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

void AvbEntityKit::configure_milan()
{
    // Advertised, so reported from the start: no signal until the application says otherwise.
    for (auto const& spec : talker_specs_) {
        output_counters_[spec.index].presence = reports_signal_presence() ? std::optional<uint64_t>{0} : std::nullopt;
    }
}

void AvbEntityKit::configure_talker_streams()
{
    // Base the talker stream_ids on the NIC MAC (globally unique per box), and
    // seed the static dest MACs by kind (MAAP mode reassigns after acquisition).
    ieee::Eui48 const stream_base_mac = stream_base_mac_for(config_.interface_mac, config_.interface_name, config_.entity_id);
    for (auto const& spec : talker_specs_) {
        (void)host_.components().acmp_talker.configure_stream(
            spec.index, stream_id_for(stream_base_mac, spec.index), talker_dest_mac(config_, spec.format.kind), config_.vlan_id);
        notify_talker_interface(spec.index);
        // Static destination addresses are valid from the start; MAAP's once
        // its block is defended (start() and the acquirer's callbacks).
        declarations_.notify_address_valid(spec.index, config_.stream_address_mode != "maap");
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
    host_.set_on_grandmaster_transition([this](GrandmasterTransition const transition) { follow_grandmaster(transition); });
}

void AvbEntityKit::follow_grandmaster(GrandmasterTransition const transition) noexcept
{
    switch (transition) {  // NOLINT(statusbar-block-statements) one case per transition
        case GrandmasterTransition::changed:
            talker_->notify_grandmaster_changed(net::monotonic_ns());  // Milan v1.3 Annex B.1.1's window
            return;
        case GrandmasterTransition::lost:
            talker_->notify_grandmaster_lost();
            return;
        case GrandmasterTransition::own:
            talker_->notify_own_grandmaster();
            return;
        case GrandmasterTransition::unchanged:
            return;
    }
}

void AvbEntityKit::lose_announced_grandmaster()
{
    if (host_.own_grandmaster_in_force()) {
        talker_->notify_own_grandmaster();  // a running window cut short
        return;
    }
    talker_->notify_grandmaster_lost();
}

void AvbEntityKit::notify_talker_interface(uint16_t const index)
{
    auto const stream = load_descriptor<atdecc::aem::DescriptorStream>(host_, DESCRIPTOR_STREAM_OUTPUT, index);
    if (index >= talker_interface_.size() || !stream) {
        return;
    }
    talker_interface_[index] = stream->avb_interface_index.get();
    if (talker_interface_[index] != 0) {
        // The entity runs on one AVB interface (0): probes for this
        // output will be refused INCOMPATIBLE_REQUEST.
        host_.ctl_log().warning(
            "kit: STREAM_OUTPUT {} names AVB_INTERFACE {}; the entity has only interface 0", index, talker_interface_[index]);
    }
}

void AvbEntityKit::configure_profile()
{  // NOLINT(statusbar-block-statements) one setting per difference between the profiles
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
}

void AvbEntityKit::configure_class_a_domain()
{
    // The VID itself is registered at start() (stop() withdraws it).
    host_.components().msrp_handler.set_domain(
        DomainInfo{.sr_class_id = 6, .sr_class_priority = 3, .sr_class_vid = config_.vlan_id});
    host_.components().msrp_handler.set_on_domain_adopted(
        [this](DomainInfo const& domain, TimePoint const now) { follow_domain(domain, now); });
    host_.components().msrp_handler.set_redeclare_registered_listeners(config_.redeclare_registered_listeners);
    host_.components().msrp_handler.set_suppress_leaveall(config_.suppress_leaveall);
}

void AvbEntityKit::wire_controller_hooks()
{
    wire_storage_hooks();
    wire_dynamic_mappings();
    // The Milan talker's and listener's hooks need no network.
    wire_milan_talker();
    wire_milan_listener();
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
    // Kit phase 5: a controller's STOP_STREAMING gates the talker slot
    // (the media thread treats it as a closed SRP gate); START reopens.
    // The change shows in GET_STREAM_INFO as STREAMING_WAIT (IEEE 1722.1-2021
    // Table 7-145), so every subscribed controller is told by an unsolicited
    // GET_STREAM_INFO response (7.5.2), beside the command's own echo.
    storage_handler_.set_on_streaming_changed([this](uint16_t type, uint16_t index, bool streaming) -> uint8_t {
        if (type == DESCRIPTOR_STREAM_OUTPUT) {
            talker_->set_stream_stopped(index, !streaming);
            notify_admission(net::rx_clock_now());  // STREAM_START / STREAM_STOP now
            (void)host_.components().aem_handler.notify_stream_info_changed(type, index);
        }
        // Milan v1.2 Sections 5.4.2.19-20: a bound input becomes started or
        // stopped (no effect on an unbound one); the AEM lock was checked.
        if (type == DESCRIPTOR_STREAM_INPUT && host_.components().profile.milan) {
            (void)host_.components().acmp_listener.milan_sinks().set_started(index, streaming);
        }
        return atdecc::AEM_STATUS_SUCCESS;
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
    // SET_CLOCK_SOURCE (IEEE 1722.1-2021 Clause 7.4.23) on any CLOCK_DOMAIN: the entity's hook
    // decides; domain 0's active source is what media_rate() reads per tick.
    storage_handler_.set_on_clock_source_changed([this](uint16_t const domain, uint16_t const source) -> uint8_t {
        if (on_clock_source_changed_ && !applying_local_clock_source_) {
            if (auto const status = on_clock_source_changed_(domain, source); status != atdecc::AEM_STATUS_SUCCESS) {
                return status;
            }
        }
        if (domain == 0) {
            active_clock_source_.store(source, std::memory_order_release);
        }
        return atdecc::AEM_STATUS_SUCCESS;
    });
}

void AvbEntityKit::wire_dynamic_mappings()
{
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
    // Dynamic output ports carry the kit's identity map while their stream is at the unit's rate.
    for (uint16_t port = 0; port < UINT16_MAX && host_.get_descriptor(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, port).has_value();
         ++port) {
        if (aem.has_dynamic_output_map(port)) {
            dynamic_output_ports_.push_back(port);
        }
    }
    refresh_output_mappings();
    aem.set_on_audio_mappings_changed(
        [this](uint16_t const port_type, uint16_t const port_index, std::span<nanoavb::DynamicAudioMapping const> const mappings)
            -> uint8_t {
            if (port_type != atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT || !on_input_mappings_changed_) {
                return atdecc::AEM_STATUS_NOT_SUPPORTED;
            }
            auto const status = on_input_mappings_changed_(port_index, mappings);
            if (status == atdecc::AEM_STATUS_SUCCESS) {
                host_.ctl_log().status("aem: STREAM_PORT_INPUT {}: {} dynamic mapping(s)", port_index, mappings.size());
            }
            return status;
        });
}

auto AvbEntityKit::input_mappings(uint16_t const port_index) const -> nanoavb::DynamicAudioMaps::Mappings
{
    return host_.components().aem_handler.dynamic_audio_maps().port(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index);
}

auto AvbEntityKit::output_mappings(uint16_t const port_index) const -> nanoavb::DynamicAudioMaps::Mappings
{
    return host_.components().aem_handler.output_audio_maps().port(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, port_index);
}

auto AvbEntityKit::default_input_mappings(uint16_t const port_index) const -> nanoavb::DynamicAudioMaps::Mappings
{
    return identity_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index);
}

auto AvbEntityKit::default_output_mappings(uint16_t const port_index) const -> nanoavb::DynamicAudioMaps::Mappings
{
    return identity_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, port_index);
}

auto AvbEntityKit::identity_mappings(uint16_t const port_type, uint16_t const port_index) const
    -> nanoavb::DynamicAudioMaps::Mappings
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
    // Section 5.3.3.7) or outputs opted out.
    bool const at_rate = spec != specs.end() &&
        (spec->format.sample_rate_hz == unit_rate_of(output, port_index) || port_converts(port_type, port_index) ||
         (output && output_mappings_across_rates_));
    return at_rate ? &*spec : nullptr;
}

auto AvbEntityKit::cluster_identity_mappings(
    uint16_t const port_index, atdecc::aem::DescriptorStreamPort const& port, uint16_t const channels) const
    -> nanoavb::DynamicAudioMaps::Mappings
{
    nanoavb::DynamicAudioMaps::Mappings out{};
    uint16_t stream_channel = 0;
    for (uint16_t offset = 0; offset < port.number_of_clusters.get() && stream_channel < channels; ++offset) {
        auto const cluster = audio_cluster(host_, port, offset);
        if (!cluster) {
            break;
        }
        for (uint16_t ch = 0; ch < cluster->channel_count.get() && stream_channel < channels &&
             out.size() < nanoavb::DynamicAudioMaps::Mappings::capacity();
             ++ch) {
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

auto AvbEntityKit::fall_back_to_default_mappings(uint16_t const port_index) -> nanoavb::DynamicAudioMaps::Mappings
{
    auto& aem = host_.components().aem_handler;
    auto mappings = default_input_mappings(port_index);
    if (aem.set_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port_index, mappings, false) !=
        atdecc::AEM_STATUS_SUCCESS) {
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

void AvbEntityKit::refresh_output_mappings()
{
    auto& aem = host_.components().aem_handler;
    for (auto const port : dynamic_output_ports_) {
        if (auto const status = aem.set_output_mappings(port, default_output_mappings(port));
            status != atdecc::AEM_STATUS_SUCCESS) {
            host_.ctl_log().warning(
                "kit: STREAM_PORT_OUTPUT {}: its identity mappings were refused (status {}): unmapped", port, status);
            (void)aem.set_output_mappings(port, {});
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
                if (mappings.size() < nanoavb::DynamicAudioMaps::Mappings::capacity()) {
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
            host_.ctl_log().warning(
                "kit: saved audio mappings of STREAM_PORT_INPUT {} refused (status {}): the default", port, status);
        }
        if (auto const status = aem.set_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, port, default_input_mappings(port), apply);
            status != atdecc::AEM_STATUS_SUCCESS) {
            // Unmapped (silent), and the data plane told so: never a map
            // the entity reports but does not route.
            host_.ctl_log().warning(
                "kit: STREAM_PORT_INPUT {}: its default mappings were refused (status {}): unmapped", port, status);
            (void)aem.set_audio_mappings(DESCRIPTOR_STREAM_PORT_INPUT, port, {}, apply);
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
        host_.components().aem_handler.dynamic_audio_maps().for_each(
            [this, &named, index](uint16_t const type, uint16_t const port_index, nanoavb::DynamicAudioMapping const& m) {
                named = named ||
                    (type == atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT && m.stream_index == index &&
                     !port_converts(type, port_index));
            });
    }
    return named;
}

auto AvbEntityKit::identity_installed(uint16_t const index) const -> bool
{
    bool named = false;
    host_.components().aem_handler.output_audio_maps().for_each(
        [this, &named, index](uint16_t const type, uint16_t const port_index, nanoavb::DynamicAudioMapping const& m) {
            named = named || (m.stream_index == index && !port_converts(type, port_index));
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

auto AvbEntityKit::output_streaming(uint16_t const idx, GateTimePoint const now) const noexcept -> bool
{
    return talker_should_transmit(idx, now) || (declarations_.declared(idx) && gate_.listener_admitted(idx, now));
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
    auto& specs = type == DESCRIPTOR_STREAM_OUTPUT ? talker_specs_ : listener_specs_;
    auto* const spec = std::ranges::find(specs, index, &StreamSpec::index);
    if (spec == specs.end()) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;  // a stream the kit does not run
    }
    if (spec->format_word == format) {
        return atdecc::AEM_STATUS_SUCCESS;
    }
    return reformat_stream(type, *spec, with_format(*spec, format));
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
    if (output ? output_streaming(spec.index, net::rx_clock_now()) : input_running(spec.index)) {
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
    host_.components().aem_handler.dynamic_audio_maps().for_each(
        [&](uint16_t const port_type, uint16_t /*port_index*/, nanoavb::DynamicAudioMapping const& m) {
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
    }
    host_.ctl_log().status(
        "aem: {} stream {} format {:016x} -> {:016x}",
        output ? logging::lit("talker") : logging::lit("listener"),
        updated.index,
        before,
        updated.format_word);
    if (output && declarations_.declared(updated.index)) {
        refresh_pending_.set(updated.index);  // its TSpec, re-declared at the next pass (this hook is told no time)
    }
    if (output && reports_signal_presence()) {
        output_counters_[updated.index].narrow_presence(updated.format.channels);  // its presence, at the next fold
    }
}

auto AvbEntityKit::static_rx_group(StreamSpec const& spec) const noexcept -> ieee::Eui48
{
    auto const* const slot = is_audio_kind(spec.format.kind) ? std::as_const(*talker_).slot_of(spec.format.kind) : nullptr;
    return slot != nullptr ? slot->dest_mac : ieee::Eui48{};
}

auto AvbEntityKit::crf_recovery_input() const -> std::optional<uint16_t>
{
    auto const is_crf_input = [this](uint16_t const index) {
        return std::ranges::any_of(listener_specs_, [index](StreamSpec const& spec) {
            return spec.index == index && spec.format.kind == StreamKind::crf;
        });
    };
    if (crf_clock_source_index_) {
        auto const source = load_descriptor<atdecc::aem::DescriptorClockSource>(
            host_, atdecc::aem::DESCRIPTOR_CLOCK_SOURCE, *crf_clock_source_index_);
        if (source && source->clock_source_location_type == atdecc::aem::DESCRIPTOR_STREAM_INPUT &&
            is_crf_input(source->clock_source_location_index.get())) {
            return source->clock_source_location_index.get();
        }
    }
    auto const* const first =
        std::ranges::find(listener_specs_, StreamKind::crf, [](StreamSpec const& spec) { return spec.format.kind; });
    return first == listener_specs_.end() ? std::nullopt : std::optional{first->index};
}

void AvbEntityKit::rejoin_static_rx_groups()
{
    if (listener_ == nullptr || !stream_port_.valid()) {
        return;
    }
    // Under the guard where it is held. The port counts memberships: one per input, a changed group swapped.
    StreamPort::Guard const guard{stream_port_};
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
        (void)stream_port_.port().leave_multicast(held);
    }
    if (group.is_set()) {
        (void)stream_port_.port().join_multicast(group);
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

auto AvbEntityKit::retimed_formats(uint32_t const from, uint32_t const rate) const -> std::expected<RetimedFormats, uint8_t>
{
    RetimedFormats out{};
    for (bool const output : {true, false}) {
        for (auto const& spec : output ? talker_specs_ : listener_specs_) {
            if (auto const status = add_retimed(output, spec, from, rate, out); status != atdecc::AEM_STATUS_SUCCESS) {
                return std::unexpected(status);
            }
        }
    }
    // IEEE 802.1Q-2022 Clause 34.3.1, checked before the data plane moves (as each SET_STREAM_FORMAT would be).
    return talkers_fit(out) ? std::expected<RetimedFormats, uint8_t>{out} : std::unexpected(atdecc::AEM_STATUS_NO_RESOURCES);
}

auto AvbEntityKit::add_retimed(
    bool const output, StreamSpec const& spec, uint32_t const from, uint32_t const rate, RetimedFormats& out) const -> uint8_t
{
    if (!is_audio_kind(spec.format.kind) || spec.format.sample_rate_hz != from || !in_unit_zero(output, spec.index)) {
        return atdecc::AEM_STATUS_SUCCESS;  // a CRF's format stays, as does one at another rate or of another unit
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
    if (output ? output_streaming(spec.index, net::rx_clock_now()) : input_running(spec.index)) {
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
    uint32_t const before = std::exchange(sample_rate_, rate);
    auto const status = retime_all(before, retimed);
    refresh_output_mappings();
    return status;
}

auto AvbEntityKit::retime_all(uint32_t const before, RetimedFormats const& retimed) -> uint8_t
{
    retiming_ = true;  // the output mappings are refreshed once, after
    for (size_t k = 0; k < retimed.size(); ++k) {
        if (auto const status = set_stream_word(retimed[k].type, retimed[k].index, retimed[k].to);
            status != atdecc::AEM_STATUS_SUCCESS) {
            retiming_ = false;
            sample_rate_ = before;  // before the undo: the streams go back to the unit's rate
            undo_retimed(before, retimed, k);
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
    if (!lock_refuses_local_changes_) {
        return std::nullopt;
    }
    return host_.components().aem_handler.exclusive_access_status(ieee::Eui64{});  // as no controller's command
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
    auto const status = aem.apply_local_descriptor_value(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, body);
    applying_local_clock_source_ = false;
    return status;
}

auto AvbEntityKit::request_audio_mappings(
    uint16_t const port_index,
    std::span<nanoavb::DynamicAudioMapping const> const add,
    std::span<nanoavb::DynamicAudioMapping const> const remove) -> uint8_t
{
    return host_.components().aem_handler.apply_local_audio_mappings(port_index, add, remove);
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

void AvbEntityKit::follow_domain(DomainInfo const& domain, TimePoint const now)
{  // NOLINT(statusbar-block-statements) MVRP, the streams, the VLAN filter and the controllers follow the Domain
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
    // Past the NIC's receive VLAN filter; the new VID held before the old is dropped, so a
    // link an input also holds stays as it is.
    vlan_filters_.hold(domain.sr_class_vid);
    vlan_filters_.drop(std::exchange(class_a_filtered_, domain.sr_class_vid));
#endif
    host_.refresh_avb_info();  // the msrp_mappings moved: notified once, as the host's last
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

auto AvbEntityKit::admitted_talker_streams(GateTimePoint const now) const noexcept -> AdmittedStreams
{
    AdmittedStreams admitted{};
    for (auto const& spec : talker_specs_) {
        if (gate_.admitted(spec.index, now)) {
            (void)admitted.try_push_back(spec.index);
        }
    }
    return admitted;
}

void AvbEntityKit::notify_admission(GateTimePoint const now)
{
    update_output_streaming(now);
    auto admitted = admitted_talker_streams(now);
    if (std::ranges::equal(admitted, admitted_)) {
        return;
    }
    admitted_ = admitted;
    if (on_admission_changed_) {
        on_admission_changed_(std::span<uint16_t const>{admitted_.data(), admitted_.size()});
    }
}

void AvbEntityKit::arm_admission_deadline(GateTimePoint const now) noexcept
{
    admission_deadline_.reset();
    for (auto const& spec : talker_specs_) {
        // A grace running out: one not yet past, its listener no longer registered (admitted at its end).
        if (auto const ends = gate_.grace_ends(spec.index); ends && now < *ends && !gate_.listener_admitted(spec.index, *ends)) {
            admission_deadline_ = std::min(admission_deadline_.value_or(*ends), *ends);
        }
    }
}

void AvbEntityKit::on_admission_timer(GateTimePoint const now)
{
    if (admission_deadline_ && now >= *admission_deadline_) {
        notify_admission(now);
    }
}

void AvbEntityKit::update_output_streaming(GateTimePoint const now)
{
    if (talker_ == nullptr) {
        return;
    }
    for (auto const& spec : talker_specs_) {
        bool const on = talker_should_transmit(spec.index, now);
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
    if (!first) {  // else the first interval starts now
        fold_stream_counters();
    }
}

void AvbEntityKit::set_output_signal_presence(uint16_t const idx, uint64_t const channels) noexcept
{
    if (reports_signal_presence() && is_talker_index(idx)) {
        output_counters_[idx].set_presence(presence_of(channels, talker_channels(idx)));
    }
}

auto AvbEntityKit::talker_channels(uint16_t const idx) const noexcept -> uint16_t
{
    auto const* const spec = std::ranges::find(talker_specs_, idx, &StreamSpec::index);
    return spec == talker_specs_.end() ? uint16_t{0} : spec->format.channels;
}

void AvbEntityKit::fold_stream_counters()
{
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

void AvbEntityKit::notify_listener_ready(
    nanoavb::StreamId const& stream_id, bool const ready, int64_t const now_ns, GateTimePoint const gate_now)
{
    auto const idx = talker_index_of(stream_id);
    // Only a declared stream streams (Milan v1.2 Section 5.3.7.3): a Listener
    // registered for a withdrawn stream opens nothing; re-declaring re-learns it.
    if (!idx || declarations_.declared(*idx)) {
        gate_.note_listener_ready(stream_id, ready, gate_now);
    }
    // Any Listener registration keeps the stream declared (Section 4.3.3.1),
    // and GET_STREAM_INFO reports REGISTERING / REGISTERING_FAILED.
    if (!idx || !refresh_talker_listener(*idx)) {
        notify_admission(gate_now);
        return;
    }
    bool const was_declared = declarations_.declared(*idx);
    update_talker_declarations(now_ns, gate_now, RefreshSet{});  // ends with the admission
    if (declarations_.declared(*idx) == was_declared) {
        notify_talker_stream_info(*idx);  // else the (un)declaration notified
    }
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

auto AvbEntityKit::refresh_talker_listener(uint16_t const idx) -> bool
{
    auto const listener = registered_listener_of(idx);
    if (!listener) {
        return false;
    }
    bool const changed = *listener != talker_listener_[idx];
    talker_listener_[idx] = *listener;
    return changed;
}

auto AvbEntityKit::registered_listener_of(uint16_t const idx) const -> std::optional<srp::msrp::ListenerDeclaration>
{
    auto const* s = idx < talker_listener_.size() ? host_.components().acmp_talker.get_stream(idx) : nullptr;
    if (s == nullptr) {
        return std::nullopt;
    }
    statusbar::tsn::StreamId sid{};
    (void)statusbar::tsn::load_unchecked(s->stream_id.span(), &sid);
    return host_.components().msrp_handler.registered_listener(sid);
}

void AvbEntityKit::notify_talker_stream_info(uint16_t const idx)
{
    (void)host_.components().aem_handler.notify_stream_info_changed(DESCRIPTOR_STREAM_OUTPUT, idx);
}

void AvbEntityKit::notify_talker_probe(uint16_t const idx, int64_t const now_ns)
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
    declarations_.notify_probe(idx, now_ns);
    update_talker_declarations(now_ns);
}

void AvbEntityKit::notify_talker_addresses(bool const valid, int64_t const now_ns)
{
    std::array<bool, MAX_ENTITY_STREAMS> was_declared{};
    for (auto const& spec : talker_specs_) {
        declarations_.notify_address_valid(spec.index, valid);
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

void AvbEntityKit::update_talker_declarations(int64_t const now_ns, GateTimePoint const gate_now, RefreshSet const refresh)
{
    // MSRP calls back on the reactor; a nested evaluation would act on the
    // table the outer one is walking: it is noted, and the outer one runs
    // again once its pass is done, at the outer one's times.
    if (updating_declarations_) {
        declarations_pending_ = true;
        declarations_pending_refresh_ |= refresh;
        return;
    }
    declarations_gate_now_ = gate_now;  // stashed for the gate stamps the passes make
    run_declaration_passes(now_ns, refresh);
    declaration_deadline_ns_ = declarations_.next_deadline(now_ns);
    notify_admission(gate_now);
}

void AvbEntityKit::run_declaration_passes(int64_t const now_ns, RefreshSet const refresh)
{
    updating_declarations_ = true;
    run_talker_declarations(now_ns, refresh);
    for (int pass = 0; declarations_pending_ && pass < 4; ++pass) {
        RefreshSet const again_refresh = declarations_pending_refresh_;
        declarations_pending_ = false;
        declarations_pending_refresh_.reset();
        run_talker_declarations(now_ns, again_refresh);
    }
    declarations_pending_ = false;
    declarations_pending_refresh_.reset();
    updating_declarations_ = false;
}

void AvbEntityKit::run_talker_declarations(int64_t const now_ns, RefreshSet const refresh)
{
    for (auto const& spec : talker_specs_) {
        // Milan v1.3 Section 4.3.3.1 condition 2 reads the registration as it is now: a pass can run
        // on an MSRP event before the kit's Listener hook has been told of it.
        auto const listener = registered_listener_of(spec.index).value_or(srp::msrp::ListenerDeclaration::Ignore);
        declarations_.notify_listener_registered(spec.index, listener != srp::msrp::ListenerDeclaration::Ignore);
        run_talker_declaration(spec, now_ns, refresh.test(spec.index));
    }
}

void AvbEntityKit::run_talker_declaration(StreamSpec const& spec, int64_t const now_ns, bool const refresh)
{
    using Action = TalkerDeclarations::Action;
    auto const info = make_talker_srp_info(spec);
    TalkerDeclarations::Params params{.dest_mac = info.dest_address, .vlan_id = info.vlan_id};
    if (auto const* s = host_.components().acmp_talker.get_stream(spec.index); s != nullptr) {
        params.stream_id = s->stream_id;
    }
    bool const was_declared = declarations_.declared(spec.index);
    switch (declarations_.evaluate(spec.index, now_ns, params, refresh)) {
        case Action::declare:
            declare_talker(spec, info, params, was_declared, now_ns);
            break;
        case Action::withdraw:
            withdraw_talker(spec, info, now_ns);
            break;
        case Action::none:
        default:
            break;
    }
}

void AvbEntityKit::declare_talker(
    StreamSpec const& spec,
    nanoavb::TalkerStreamSrpInfo const& info,
    TalkerDeclarations::Params const& params,
    bool const was_declared,
    int64_t const now_ns)
{
    auto& msrp = host_.components().msrp_handler;
    if (auto result = msrp.talker_advertise(info, TimePoint{std::chrono::nanoseconds{now_ns}}); !result) {
        host_.ctl_log().warning("msrp: talker_advertise (stream {}) failed: errno {}", spec.index, result.error().value());
        return;
    }
    declarations_.notify_declared(spec.index, params);
    // Re-learn the gate from the live registration: a withdraw forgot it,
    // and a registration that stayed raises no fresh MSRP event.
    gate_.note_listener_ready(info.stream_id, msrp.listener_permit_debug(info.stream_id).permits, declarations_gate_now_);
    // A Listener registered or gone changes REGISTERING (Milan v1.2 Table 5.12).
    announce_talker_declared(spec, was_declared, refresh_talker_listener(spec.index));
}

void AvbEntityKit::announce_talker_declared(StreamSpec const& spec, bool const was_declared, bool const listener_changed)
{
    if (!was_declared) {
        host_.ctl_log().status(
            "msrp: talker stream {} ({}) Talker Advertise declared",
            spec.index,
            logging::static_str(stream_kind_name(spec.format.kind)));
    }
    if (!was_declared || listener_changed) {
        notify_talker_stream_info(spec.index);
    }
}

void AvbEntityKit::withdraw_talker(StreamSpec const& spec, nanoavb::TalkerStreamSrpInfo const& info, int64_t const now_ns)
{
    (void)host_.components().msrp_handler.talker_withdraw(info.stream_id, TimePoint{std::chrono::nanoseconds{now_ns}});
    declarations_.notify_withdrawn(spec.index, now_ns);
    // No Talker Advertise, no streaming (Milan v1.2 5.3.7.3).
    gate_.notify_talker_withdrawn(spec.index);
    host_.ctl_log().status(
        "msrp: talker stream {} ({}) Talker Advertise withdrawn",
        spec.index,
        logging::static_str(stream_kind_name(spec.format.kind)));
    notify_talker_stream_info(spec.index);
}

void AvbEntityKit::withdraw_talker_streams(TimePoint const time)
{
    for (auto const& spec : talker_specs_) {
        (void)host_.components().msrp_handler.talker_withdraw(make_talker_srp_info(spec).stream_id, time);
    }
    int64_t const now_ns = steady_ns_of(time);
    bool const any =
        std::ranges::any_of(talker_specs_, [this](StreamSpec const& spec) { return declarations_.declared(spec.index); });
    notify_all_talkers_withdrawn(now_ns);
    if (any) {
        for (auto const& spec : talker_specs_) {
            notify_talker_stream_info(spec.index);
        }
    }
}

void AvbEntityKit::notify_all_talkers_withdrawn(int64_t const now_ns)
{
    declarations_.set_active(false);
    declarations_.notify_all_withdrawn(now_ns);
    declaration_deadline_ns_ = declarations_.next_deadline(now_ns);
    // No Talker Advertise, no streaming (Milan 1.2 5.3.7.3): close every
    // stream now, without the grace window.
    gate_.notify_talker_withdrawn();
    notify_admission(net::rx_clock_now());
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
    host_.set_on_listener_ready([this](nanoavb::StreamId const& stream_id, bool const ready, TimePoint const time) {
        notify_listener_ready(stream_id, ready, steady_ns_of(time), net::rx_clock_now());
    });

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
                    refresh_sink_registration(stream_index, now);  // the input's VID joined there
                }
            },
            [this](uint16_t stream_index, TimePoint now) {
                if (stream_index < input_vid_.size()) {
                    leave_sink_vlan(std::exchange(input_vid_[stream_index], uint16_t{0}), now);
                }
                // A classic disconnect is the controller's: no interruption.
                // (A Milan input unsettles for other reasons too; its unbind is
                // the sink's binding change.)
                listener_->on_listener_disconnected(stream_index, now);
                if (!host_.components().profile.milan) {
                    listener_->notify_input_unbound(stream_index);
                }
            });
    }
    wire_aecp_queries();
}

void AvbEntityKit::wire_aecp_queries()
{
    // GET_COUNTERS: the streams' (ENTITY, AVB_INTERFACE, CLOCK_DOMAIN from the host); GET_STREAM_INFO:
    // a talker stream's identity (a Milan listener checks it), a listener sink's binding.
    host_.components().aem_handler.set_get_counters(
        [this](uint16_t descriptor_type, uint16_t descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& counters) -> bool {
            bool const milan = milan_profile();
            if (descriptor_type == DESCRIPTOR_STREAM_OUTPUT) {
                return is_talker_index(descriptor_index) &&
                    fill_talker_stream_counters(
                           *talker_, descriptor_index, output_counters_[descriptor_index], milan, valid, counters);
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
            bool const milan = milan_profile();
            bool filled = false;
            if (descriptor_type == DESCRIPTOR_STREAM_OUTPUT) {
                if (!is_talker_index(descriptor_index)) {
                    return false;
                }
                TalkerStreamStatus const status{
                    .milan = milan,
                    .layout = host_.components().aem_handler.stream_info_layout(),
                    .declaring = declarations_.declared(descriptor_index),
                    .listener = talker_listener_[descriptor_index],
                    .presentation_offset_ns = presentation_offset_ns(descriptor_index),
                    .accumulated_latency_ns = talker_accumulated_latency_ns(descriptor_index),
                    .stopped = talker_->stream_stopped(descriptor_index)};
                filled = fill_talker_stream_info(host_, descriptor_index, status, out, ext);
            } else if (descriptor_type == DESCRIPTOR_STREAM_INPUT && listener_ != nullptr) {
                auto const layout = host_.components().aem_handler.stream_info_layout();
                filled = milan ? fill_milan_listener_stream_info(host_, descriptor_index, layout, out, ext)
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
        [this](uint16_t const idx, TimePoint const time) { notify_talker_probe(idx, steady_ns_of(time)); });

    // The presentation time offset (Milan v1.2 Sections 5.4.2.9-10): refused
    // while the output is streaming and when the entity cannot apply it.
    components.aem_handler.set_presentation_offset_hooks(
        [this](uint16_t const idx) -> std::optional<uint32_t> {
            return is_talker_index(idx) ? std::optional<uint32_t>{presentation_offset_ns(idx)} : std::nullopt;
        },
        [this](uint16_t const idx, uint32_t const offset_ns) -> uint8_t { return change_presentation_offset(idx, offset_ns); });
}

auto AvbEntityKit::change_presentation_offset(uint16_t const idx, uint32_t const offset_ns) -> uint8_t
{
    if (!on_presentation_offset_changed_) {
        return atdecc::AEM_STATUS_NOT_SUPPORTED;
    }
    // Streaming as Milan v1.2 Section 5.3.7.3 has it: declaring and a Listener Ready / Ready
    // Failed registered (the grace window included), even with the transmit gate disabled.
    if (declarations_.declared(idx) && gate_.listener_admitted(idx, net::rx_clock_now())) {
        return atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    }
    uint32_t const before = presentation_offset_ns(idx);
    return offset_ns == before ? atdecc::AEM_STATUS_SUCCESS : commit_presentation_offset(idx, before, offset_ns);
}

auto AvbEntityKit::commit_presentation_offset(uint16_t const idx, uint32_t const before, uint32_t const offset_ns) -> uint8_t
{
    if (auto const status = on_presentation_offset_changed_(idx, offset_ns); status != atdecc::AEM_STATUS_SUCCESS) {
        return status;
    }
    presentation_offset_ns_[idx].store(offset_ns, std::memory_order_relaxed);
    host_.ctl_log().status("aem: talker stream {} presentation offset {} -> {} ns", idx, before, offset_ns);
    return atdecc::AEM_STATUS_SUCCESS;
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
                    listener_->notify_input_unbound(index);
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
                sink->registration == atdecc::MilanTalkerRegistration::failed ? logging::lit(" talker failed") : logging::lit(""),
                sink->acmp_status,
                sink->binding.started ? logging::lit("") : logging::lit(", stopped"));
        }
        (void)host_.components().aem_handler.notify_stream_info_changed(DESCRIPTOR_STREAM_INPUT, index);
    });
    // EVT_TK_REGISTERED / EVT_TK_UNREGISTERED: every change of a talker's
    // registration is matched against the settled sinks.
    components.msrp_handler.set_on_remote_talker([this](nanoavb::StreamId const& sid, TimePoint const now) {
        auto const& sinks = host_.components().acmp_listener.milan_sinks();
        for (size_t i = 0; i < sinks.sink_count(); ++i) {
            auto const index = static_cast<uint16_t>(i);
            auto const* sink = sinks.sink(index);
            if (sink->settled() && sink->stream.stream_id.to_uint64() == sid.to_uint64()) {
                refresh_sink_registration(index, now);
            }
        }
    });
}

void AvbEntityKit::refresh_sink_registration(uint16_t const index, TimePoint const now)
{
    auto& sinks = host_.components().acmp_listener.milan_sinks();
    auto const* sink = sinks.sink(index);
    if (sink == nullptr || !sink->settled()) {
        return;
    }
    join_input_vlan(index, *sink, now);
    sinks.set_registration(index, talker_registration(*sink), now);
}

void AvbEntityKit::join_input_vlan(uint16_t const index, atdecc::MilanSink const& sink, TimePoint const now)
{
    // Once per settle; a probe answer naming no VID (0) uses the matched Talker attribute's, when registered.
    uint16_t const vid = sink.stream.vlan_id != 0 ? sink.stream.vlan_id : matched_talker_vid(sink);
    if (index < input_vid_.size() && input_vid_[index] == 0 && vid != 0) {
        input_vid_[index] = vid;
        join_sink_vlan(vid, now);
    }
}

auto AvbEntityKit::matched_talker_vid(atdecc::MilanSink const& sink) const -> uint16_t
{
    statusbar::tsn::StreamId sid{};
    (void)statusbar::tsn::load_unchecked(sink.stream.stream_id.span(), &sid);
    auto const& msrp = host_.components().msrp_handler;
    auto const* const failed = msrp.peer_talker_failed(sid);
    auto const* const fv = failed != nullptr ? &failed->advertise : msrp.peer_talker_advertise(sid);
    return fv != nullptr && fv->destination_address == sink.stream.dest_mac ? fv->vlan_identifier.get() : uint16_t{0};
}

auto AvbEntityKit::talker_registration(atdecc::MilanSink const& sink) const -> atdecc::MilanTalkerRegistration
{
    // Milan v1.2 Section 5.5.3.3: a Talker attribute matching the stream ID,
    // destination address and VLAN ID the probe returned.
    statusbar::tsn::StreamId sid{};
    (void)statusbar::tsn::load_unchecked(sink.stream.stream_id.span(), &sid);
    auto const matches = [&sink](srp::msrp::TalkerAdvertiseFirstValue const& fv) {
        return fv.destination_address == sink.stream.dest_mac && fv.vlan_identifier.get() == sink.stream.vlan_id;
    };
    if (auto const* failed = host_.components().msrp_handler.peer_talker_failed(sid);
        failed != nullptr && matches(failed->advertise)) {
        return atdecc::MilanTalkerRegistration::failed;
    }
    auto const* advertise = host_.components().msrp_handler.peer_talker_advertise(sid);
    return advertise != nullptr && matches(*advertise) ? atdecc::MilanTalkerRegistration::advertise
                                                       : atdecc::MilanTalkerRegistration::none;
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
        (void)host_.components().mvrp_handler.register_vlan(vid, now);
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
            notify_talker_addresses(true, steady_ns_of(time));
        },
        [this](TimePoint const time) { notify_talker_addresses(false, steady_ns_of(time)); },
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
    if (auto status = start_control(reactor, now); !status) {
        return status;
    }
    if (auto status = start_data_plane(reactor); !status) {
        return status;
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
    return success();
}

auto AvbEntityKit::stream_port_config(std::string_view const backend) const -> StreamPortConfig
{
    return StreamPortConfig{
        .backend = backend,
        .interface_name = config_.interface_name,
        .stream_pcp = config_.stream_pcp,
        .xdp_queue = config_.net_xdp_queue,
        .xdp_bind_mode = config_.net_xdp_bind_mode,
        .xdp_attach_mode = config_.net_xdp_attach_mode,
        .xdp_pin_path = config_.net_xdp_pin_path,
        .tx_launch_time = config_.stream_launch_time,
    };
}

auto AvbEntityKit::start_control(net::MessageReactor& reactor, TimePoint const now) -> Status
{  // NOLINT(statusbar-block-statements) the control plane's start, one step after another
    prepare_control_plane();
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
    return start_declarations(reactor, now);
}

void AvbEntityKit::prepare_control_plane()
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
    // The vendor's defaults, then the saved settings, before the entity shows itself to the network.
    apply_default_mcr_priorities();
    load_persistent_state();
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
    for (auto const& spec : maap_.ready() ? std::span<StreamSpec const>{} : std::span{talker_specs_}) {
        if (auto const s = host_.components().talker_stream(spec.index); s.has_value()) {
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
                (*kit)->on_declaration_timer(now_ns);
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
    if (listener_ != nullptr) {
        if (auto status = start_listener_streams(reactor); !status) {
            return status;
        }
    }
    open_stream_tx();
    return success();
}

void AvbEntityKit::open_stream_tx()
{
    // TX on the port + optional pcap capture. Tolerated here (the entity stays
    // a control-plane-only node); recorded for a host that needs the data plane.
    if (!stream_tx_error_) {
        auto const pcap = TalkerStreams::TxPcapConfig{
            .path = config_.tx_pcap_path, .max_bytes = config_.tx_pcap_max_bytes, .seconds = config_.tx_pcap_seconds};
        if (auto tx = talker_->open_tx(stream_port_, pcap); !tx) {
            stream_tx_error_ = tx.error();
        }
    }
    // The TX kick off the media thread (the tool's kicker timer, or its RX
    // timer's tick). The tool must then run that timer, or call
    // kick_from_media_tick() / rx_to_reactor() when it cannot.
    bool const kick_elsewhere = config_.stream_tx_kicker || (config_.stream_tx_kick_in_rx_timer && config_.stream_rx_rt_timer);
    if (!talker_->set_external_kick(kick_elsewhere)) {
        host_.ctl_log().warning("stream_tx.kicker: no stream port to kick; kicking in the media tick");
    }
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

void AvbEntityKit::open_stream_port()
{
    stream_tx_error_ = stream_rx_error_ = stream_xdp_error_ = stream_launch_time_error_ = std::error_code{};
    if (stream_port_.valid()) {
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

auto AvbEntityKit::open_configured_stream_port() -> Status
{
    auto opened = stream_port_.open_resolved(stream_port_config(config_.net_backend));
    stream_xdp_error_ = stream_port_.xdp_error();
    stream_launch_time_error_ = stream_port_.launch_time_error();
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
        logging::embed<48>(stream_port_.describe()),
        stream_port_.serialized() ? logging::lit(", TX and RX serialised") : logging::lit(""),
        stream_port_.tx_launch_time() ? logging::lit(", TX metadata for launch times") : logging::lit(""));
}

auto AvbEntityKit::start_listener_streams(net::MessageReactor& reactor) -> Status
{
    if (auto status = open_listener_streams(); !status) {
        return status;
    }
    // In RT-timer mode the handler is kept here for the tool's SCHED_FIFO RX timer (drain_stream_rx(),
    // its wake's gPTP time), so the control plane cannot starve RX; rx_to_reactor() is the way back
    // should that timer not start.
    if (!stream_rx_error_) {
        if (auto rx = listener_->attach_rx(stream_port_, rx_static_groups_, reactor, config_.stream_rx_rt_timer)) {
            rt_rx_handler_ = std::move(*rx);
        } else {
            stream_rx_error_ = rx.error();  // tolerated here; a host may refuse (stream_rx_error())
        }
    }
#if defined(__linux__)
    // The VID's tagged stream frames must get past the NIC's VLAN filter.
    // Never fatal: without CAP_NET_ADMIN this only warns.
    // (A control bound before start() -- a test's -- is used as it is.)
    if (!vlan_filters_.bound()) {
        open_listener_vlan_filter();
    }
#endif
    // Persisted fast-connect bindings (kit phase 5b): a restarted entity
    // re-connects its inputs without a controller (see AvbEntityHost),
    // kept in the persistent state when there is one.
    if (persistence_active_) {
        apply_saved_listener_bindings();
    } else if (!host_.components().profile.milan) {
        host_.enable_listener_binding_persistence(config_.listener_bindings_path);
    } else if (!config_.listener_bindings_path.empty()) {
        host_.ctl_log().warning("kit: the Milan listener keeps its bindings in the persistent state file only: none is configured, "
                                "the listener bindings file is not used");
    }
    return success();
}

auto AvbEntityKit::open_listener_streams() -> Status
{
    // RX slots per blob-declared stream input. One CRF input feeds the media-clock
    // recovery unless the host bound it (set_crf before start); the ACMP listener
    // callbacks (wired above) drive the MSRP attach + the multicast join per connection.
    auto const recovery_input = crf_recovery_input();
    // Static RX groups: an audio input pre-joins the same-kind talker output's group (the loopback
    // topology listens on its own); everything else joins on ACMP connect (a zero MAC opens the socket).
    rx_static_groups_.clear();
    for (auto const& spec : listener_specs_) {
        if (auto status = listener_->open_stream(spec); !status) {
            return status;
        }
        if (auto const* slot = listener_->slot_for(spec.index); spec.index == recovery_input && slot != nullptr && !slot->on_crf) {
            listener_->set_crf(spec.index, crf_recovery_.make_consumer());
        }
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
    close_data_plane();
    if (!host_.is_running()) {
        return failure(std::make_error_code(std::errc::not_connected));
    }
    // Stopping the control plane runs no withdraw hook: withdraw here, so a
    // restart starts undeclared, inactive, unconnected and with every gate closed. Then the
    // MAAP range (Table B.7 Release!: no longer defended, its port off the
    // reactor), then the control plane; start() builds all three again.
    withdraw_talker_streams(now);
    drop_listener_connections(now);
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

void AvbEntityKit::install_milan_info()
{
    if (!config_.milan) {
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
    auto& adp = host_.components().adp_advertiser;
    auto entity = adp.entity();
    entity.entity_capabilities.set_flag(MILAN_ENTITY_CAPABILITIES);
    adp.set_entity(entity);
    adp.update_adpdu_from_model();  // before the entity is advertised
}

auto AvbEntityKit::milan_features_flags() const noexcept -> uint32_t
{
    // MVU_BINDING says that BIND_STREAM and UNBIND_STREAM are implemented (Milan v1.3 5.4.4.6,
    // 5.4.4.7): whenever Milan connection management runs and never otherwise. Signal presence
    // when the application reports it (Section 5.3.7.7.1).
    uint32_t const configured = config_.milan_features_flags & ~atdecc::MVU_FEATURE_MVU_BINDING;
    uint32_t const presence = config_.signal_presence ? atdecc::MVU_FEATURE_TALKER_SIGNAL_PRESENCE : 0U;
    return configured | presence | (milan_profile() ? atdecc::MVU_FEATURE_MVU_BINDING : 0U);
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
    if (stream_port_.single_threaded()) {
        // Its host drains RX on the transmitting thread (drain_stream_rx()), which runs whatever timer
        // failed: RX stays there. On the reactor it would race that thread's unlocked TX.
        host_.ctl_log().warning("stream RX: a single-threaded stream port is drained by its host, not the reactor");
        return;
    }
    if (rt_rx_handler_ != nullptr) {
        reactor.add(std::move(rt_rx_handler_));
    }
}

void AvbEntityKit::close_data_plane()
{
#if defined(__linux__)
    vlan_filters_.release();
#endif
    close_streams();                   // the port's memberships close with it
    rx_static_groups_.clear();         // held on that port only: the next start joins them afresh
    refresh_pending_.reset();          // a re-declaration asked for in this run: the next run declares afresh
    declaration_timer_token_.reset();  // the timer finishes
    if (persist_pending_) {
        persist();  // a listener goal change of this pass
    }
}

void AvbEntityKit::on_declaration_timer(int64_t const now_ns)
{
    if (!format_notifications_.empty()) {
        flush_format_notifications();  // a rate change's, after its response
    }
    // A listener goal change during this pass is saved now, after its ACMP
    // response.
    if (persist_pending_) {
        persist();
    }
    if (!host_.is_running()) {
        return;
    }
    // One pass, told its time, for a refresh an AEM hook asked for (told no time) or a deadline reached.
    bool const due = declaration_deadline_ns_ && now_ns >= *declaration_deadline_ns_;
    if (due || refresh_pending_.any()) {
        update_talker_declarations(now_ns, net::rx_clock_now(), std::exchange(refresh_pending_, RefreshSet{}));
    }
}

auto AvbEntityKit::default_presentation_offset_ns() const noexcept -> uint32_t
{
    return static_cast<uint32_t>(
        std::min<uint64_t>(effective_presentation_offset_ns(config_), atdecc::aem::MILAN_PRESENTATION_OFFSET_MAX_NS));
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
    if (!config_.persistent_state_path.empty()) {
        restore_persistent_state();
    }
}

void AvbEntityKit::restore_persistent_state()
{
    auto loaded = avb_entity::load_persistent_state(
        config_.persistent_state_path,
        served_entity_model_id(),
        listener_ != nullptr ? config_.listener_bindings_path : std::string{});
    save_settings_changes();
    if (!notify_persistent_state_outcome(loaded)) {
        return;
    }
    apply_saved_settings(loaded.state);
    saved_bindings_ = std::move(loaded.state.listener_bindings);
}

void AvbEntityKit::save_settings_changes()
{
    persistence_active_ = true;
    // Every later change is saved: AEM settings, the MVU values (the
    // listener bindings once the listener is up).
    host_.components().aem_handler.set_on_settings_changed([this](uint16_t) { persist(); });
    host_.components().mvu_handler.set_on_settings_changed([this] { persist(); });
}

auto AvbEntityKit::notify_persistent_state_outcome(LoadedPersistentState const& loaded) -> bool
{
    auto log = host_.ctl_log();
    switch (loaded.outcome) {
        case PersistentStateOutcome::fresh:
            log.status("kit: no persistent state yet; starting from the model's defaults");
            if (loaded.error) {
                log.warning("kit: the listener bindings file was not imported: {}", logging::embed<40>(loaded.error.message()));
            }
            break;
        case PersistentStateOutcome::loaded:
            if (loaded.state.system_unique_id_ignored) {
                log.warning("kit: the persistent state's system_unique_id is not a hex string: left out, the rest loaded");
            }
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
            return false;
        case PersistentStateOutcome::model_changed:
            log.warning(
                "kit: the persistent state belongs to entity model {:016x}, not this model {:016x}: discarded",
                loaded.discarded_model_id,
                loaded.state.entity_model_id);
            break;
    }
    return true;
}

void AvbEntityKit::apply_saved_settings(PersistentState const& saved)
{
    // Each value through the handler's validation: the rate (it re-times the streams), then the formats (the
    // mappings, which name their channels, off meanwhile, then apply_saved_audio_maps), clock source, then the rest.
    apply_saved_descriptor_values(saved);
    apply_saved_audio_maps(saved);
    apply_saved_mvu_settings(saved);
}

void AvbEntityKit::apply_saved_descriptor_values(PersistentState const& saved)
{
    for (auto const port : dynamic_input_ports_) {
        (void)host_.components().aem_handler.set_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, port, {}, false);
    }
    apply_saved_sampling_rates(saved);
    for (auto const& format : saved.stream_formats) {
        ieee::Eui64 value{};
        value.from_uint64(format.format);
        if (auto const status = storage_handler_.on_set_descriptor_value(
                atdecc::AEM_COMMAND_SET_STREAM_FORMAT,
                descriptor_id(format.descriptor_type, format.descriptor_index),
                make_const_span(value));
            status != atdecc::AEM_STATUS_SUCCESS) {
            log_refused(host_.ctl_log(), "stream format", format.descriptor_type, format.descriptor_index, status);
        }
    }
    for (auto const& source : saved.clock_sources) {
        // clock_source_index and the reserved doublet (AemClockSourcePayload's tail)
        std::array<uint8_t, 4> const value{
            static_cast<uint8_t>(source.clock_source >> 8U), static_cast<uint8_t>(source.clock_source & 0xFFU), 0, 0};
        if (auto const status = storage_handler_.on_set_descriptor_value(
                atdecc::AEM_COMMAND_SET_CLOCK_SOURCE,
                descriptor_id(atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, source.clock_domain),
                value);
            status != atdecc::AEM_STATUS_SUCCESS) {
            log_refused(host_.ctl_log(), "clock source", atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, source.clock_domain, status);
        }
    }
}

void AvbEntityKit::apply_saved_sampling_rates(PersistentState const& saved)
{
    for (auto const& rate : saved.sampling_rates) {
        ieee::quadlet_t const value{rate.rate};
        if (auto const status = storage_handler_.on_set_descriptor_value(
                atdecc::AEM_COMMAND_SET_SAMPLING_RATE,
                descriptor_id(atdecc::aem::DESCRIPTOR_AUDIO_UNIT, rate.audio_unit),
                make_const_span(value));
            status != atdecc::AEM_STATUS_SUCCESS) {
            log_refused(host_.ctl_log(), "sampling rate", atdecc::aem::DESCRIPTOR_AUDIO_UNIT, rate.audio_unit, status);
        }
    }
    format_notifications_.clear();  // before any controller registers
}

void AvbEntityKit::apply_saved_mvu_settings(PersistentState const& saved)
{
    auto& aem = host_.components().aem_handler;
    aem.set_system_unique_id(saved.system_unique_id, atdecc::aem::AtdeccString{saved.system_unique_name});
    for (auto const& mcr : saved.media_clock_references) {
        if (mcr.clock_domain >= clock_domain_count() ||
            !aem.restore_media_clock_reference_info(
                mcr.clock_domain, mcr.user_priority, atdecc::aem::AtdeccString{mcr.domain_name})) {
            host_.ctl_log().warning(
                "kit: saved media clock reference of CLOCK_DOMAIN {}: no such clock domain: dropped", mcr.clock_domain);
        }
    }
}

void AvbEntityKit::apply_saved_listener_bindings()
{
    bool const milan = host_.components().profile.milan;
    auto const armed = restore_saved_bindings(milan);
    if (armed != 0 && milan) {
        host_.ctl_log().status("acmp: {} saved listener binding(s) restored; probing their talkers once discovered", armed);
    } else if (armed != 0) {
        host_.ctl_log().status("acmp: {} saved listener binding(s) loaded; fast-connect armed", armed);
    }
    if (milan) {
        return;  // the sinks report their binding changes (wire_milan_listener)
    }
    // Sticky from here on: every successful connect is remembered, every goal
    // change (connect, retarget, controller DISCONNECT) saved once the
    // reactor pass that made it is done (after the ACMP response).
    host_.components().acmp_listener.enable_sticky_bindings();
    host_.components().acmp_listener.set_on_goals_changed([this] { persist_pending_ = true; });
}

auto AvbEntityKit::restore_saved_bindings(bool const milan) -> size_t
{
    size_t armed = 0;
    for (auto const& binding : saved_bindings_) {
        if (restore_listener_binding(binding, milan)) {
            ++armed;
        }
    }
    saved_bindings_.clear();
    return armed;
}

auto AvbEntityKit::restore_listener_binding(PersistedListenerBinding const& binding, bool const milan) -> bool
{
    if (!saved_binding_applies(binding)) {
        return false;
    }
    if (milan) {
        return restore_milan_binding(binding);
    }
    host_.components().acmp_listener.set_fast_connect_goal(
        binding.stream_input, ieee::Eui64{}.from_uint64(binding.talker_entity_id), binding.talker_unique_id);
    return true;
}

auto AvbEntityKit::saved_binding_applies(PersistedListenerBinding const& binding) -> bool
{
    bool const known =
        std::ranges::any_of(listener_specs_, [&binding](StreamSpec const& spec) { return spec.index == binding.stream_input; });
    if (!known) {
        host_.ctl_log().warning("kit: saved listener binding of STREAM_INPUT {}: no such input: dropped", binding.stream_input);
        return false;
    }
    // An input whose format changed is not the input the binding was
    // made for.
    if (auto const format = storage_handler_.current_stream_format(
            {.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = binding.stream_input});
        binding.format != 0 && (!format || format->to_uint64() != binding.format)) {
        host_.ctl_log().warning(
            "kit: saved listener binding of STREAM_INPUT {}: the input's format changed: dropped", binding.stream_input);
        return false;
    }
    return true;
}

auto AvbEntityKit::restore_milan_binding(PersistedListenerBinding const& binding) -> bool
{
    // Milan v1.2 Section 5.5.3.5.2: bound, waiting in PRB_W_AVAIL to
    // discover the talker, then probing it again.
    if (!host_.components().acmp_listener.milan_sinks().restore(
            binding.stream_input,
            atdecc::MilanSinkBinding{
                .talker_entity_id = ieee::Eui64{}.from_uint64(binding.talker_entity_id),
                .talker_unique_id = binding.talker_unique_id,
                .controller_entity_id = ieee::Eui64{}.from_uint64(binding.controller_entity_id),
                .started = binding.started})) {
        return false;
    }
    listener_->set_stream_stopped(binding.stream_input, !binding.started);
    // Bound from here on: an UNBIND_RX is a change of binding.
    input_bound_[binding.stream_input] = true;
    listener_->reset_input_counters(binding.stream_input);
    return true;
}

auto AvbEntityKit::collect_persistent_state() const -> PersistentState
{
    PersistentState state{};
    collect_entity_settings(state);
    collect_stream_settings(state);
    collect_listener_bindings(state);
    collect_mvu_settings(state);
    return state;
}

void AvbEntityKit::collect_entity_settings(PersistentState& state) const
{
    // The names and the presentation offsets are in files of their own (save_user_names,
    // save_entity_name, save_presentation_offsets).
    state.entity_model_id = served_entity_model_id();
}

void AvbEntityKit::collect_stream_settings(PersistentState& state) const
{
    if (config_.kit_data_plane) {
        collect_stream_formats(state);  // else the inputs' formats are in the stream-formats file
    }
    if (config_.kit_data_plane) {  // else in the sampling-rates and clock-sources files
        storage_handler_.for_each_runtime_sampling_rate([&state](uint16_t const unit, uint32_t const rate) {
            state.sampling_rates.push_back({.audio_unit = unit, .rate = rate});
        });
        storage_handler_.for_each_runtime_clock_source([&state](uint16_t const domain, uint16_t const source) {
            state.clock_sources.push_back({.clock_domain = domain, .clock_source = source});
        });
    }
    for (auto const port : dynamic_input_ports_) {
        auto const mappings = input_mappings(port);
        if (std::ranges::equal(mappings, default_input_mappings(port))) {
            continue;  // the default: nothing to keep
        }
        PersistedAudioMap map{
            .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, .descriptor_index = port, .mappings = {}};
        for (auto const& m : mappings) {
            map.mappings.push_back(
                {.stream_index = m.stream_index,
                 .stream_channel = m.stream_channel,
                 .cluster_offset = m.cluster_offset,
                 .cluster_channel = m.cluster_channel});
        }
        state.audio_maps.push_back(std::move(map));
    }
}

void AvbEntityKit::collect_unit_formats(PersistentState& state) const
{
    // The rate is restored first and its streams follow it: while it is not the authored one, every stream of
    // the unit keeps its own format too, so one that stayed (running, on a converting port) stays.
    if (sample_rate_ == initial_rate_) {
        return;
    }
    for (bool const output : {true, false}) {
        for (auto const& spec : output ? talker_specs_ : listener_specs_) {
            uint16_t const type = output ? DESCRIPTOR_STREAM_OUTPUT : DESCRIPTOR_STREAM_INPUT;
            bool const kept = std::ranges::any_of(state.stream_formats, [&](PersistedStreamFormat const& f) {
                return f.descriptor_type == type && f.descriptor_index == spec.index;
            });
            if (!kept && is_audio_kind(spec.format.kind) && in_unit_zero(output, spec.index)) {
                state.stream_formats.push_back(
                    {.descriptor_type = type, .descriptor_index = spec.index, .format = spec.format_word});
            }
        }
    }
}

void AvbEntityKit::collect_listener_bindings(PersistentState& state) const
{
    if (listener_ == nullptr) {
        return;
    }
    // Before the listener is up (start() arms them then), the saved ones.
    if (!saved_bindings_.empty()) {
        state.listener_bindings = saved_bindings_;
    } else if (host_.components().profile.milan) {
        // Milan v1.2 Sections 5.3.8.2-3, 5.3.8.7: every bound input.
        auto const& sinks = host_.components().acmp_listener.milan_sinks();
        for (size_t i = 0; i < sinks.sink_count(); ++i) {
            auto const index = static_cast<uint16_t>(i);
            auto const* sink = sinks.sink(index);
            if (!sink->bound()) {
                continue;
            }
            auto const format = storage_handler_.current_stream_format(
                {.configuration_index = 0, .descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = index});
            state.listener_bindings.push_back(
                {.stream_input = index,
                 .talker_entity_id = sink->binding.talker_entity_id.to_uint64(),
                 .talker_unique_id = sink->binding.talker_unique_id,
                 .format = format ? format->to_uint64() : 0,
                 .controller_entity_id = sink->binding.controller_entity_id.to_uint64(),
                 .started = sink->binding.started});
        }
    } else {
        for (auto const& goal : host_.components().acmp_listener.fast_connect_goals()) {
            auto const format = storage_handler_.current_stream_format(
                {.configuration_index = 0,
                 .descriptor_type = DESCRIPTOR_STREAM_INPUT,
                 .descriptor_index = goal.listener_unique_id});
            state.listener_bindings.push_back(
                {.stream_input = goal.listener_unique_id,
                 .talker_entity_id = goal.talker_entity_id.to_uint64(),
                 .talker_unique_id = goal.talker_unique_id,
                 .format = format ? format->to_uint64() : 0});
        }
    }
}

void AvbEntityKit::collect_mvu_settings(PersistentState& state) const
{
    auto const& mvu = host_.components().mvu_handler;
    state.system_unique_id = mvu.system_unique_id();
    auto const& name = mvu.system_unique_name();
    state.system_unique_name.assign(name.data(), static_cast<size_t>(std::ranges::find(name, '\0') - name.begin()));
    for (size_t index = 0; index < mvu.clock_domain_count(); ++index) {
        nanoavb::MvuCommandHandler::McrInfo const defaults{.user_mcr_prio = mvu.default_mcr_priority(index)};
        if (auto const* info = mvu.mcr_info(index); info != nullptr && !(*info == defaults)) {
            auto const& field = info->domain_name;
            auto const length = static_cast<size_t>(std::ranges::find(field, '\0') - field.begin());
            state.media_clock_references.push_back(
                {.clock_domain = static_cast<uint16_t>(index),
                 .user_priority = info->user_mcr_prio,
                 .domain_name = std::string{field.data(), length}});
        }
    }
}

void AvbEntityKit::persist()
{
    persist_pending_ = false;
    if (!persistence_active_ || persistence_blocked_) {
        return;  // off, or the file did not read at start: never overwritten this run
    }
    auto text = serialize_persistent_state(collect_persistent_state());
    if (text != persisted_text_) {
        save_persisted(std::move(text));
    }
}

void AvbEntityKit::save_persisted(std::string text)
{
    if (auto const saved = save_persistent_state(config_.persistent_state_path, text); !saved) {
        host_.ctl_log().warning("kit: could not save the persistent state: error {}", saved.error().value());
        return;
    }
    persisted_text_ = std::move(text);
}

auto AvbEntityKit::make_talker_srp_info(StreamSpec const& spec) const -> nanoavb::TalkerStreamSrpInfo
{
    // TSpec from the format word — no per-entity byte math to keep in step
    // with the model; the hardware shaper sizes by the same one.
    auto const tspec = talker_tspec(spec);
    nanoavb::TalkerStreamSrpInfo info{
        .max_frame_size = tspec.max_frame_size,
        .max_interval_frames = tspec.max_interval_frames,
        .accumulated_latency = talker_port_latency(spec)};
    fill_talker_srp_identity(spec.index, info);
    return info;
}

auto AvbEntityKit::talker_port_latency(StreamSpec const& spec) const noexcept -> uint32_t
{
    uint64_t octets = 0;
    for (auto const& talker : talker_specs_) {
        octets += interval_wire_octets(talker_tspec(talker));
    }
    TalkerPort const port{.link_mbps = link_mbps_, .mtu = mtu_, .cbs = class_a_cbs_};
    return talker_port_latency_ns(port, octets, interval_wire_octets(talker_tspec(spec)));
}

auto AvbEntityKit::declared_talker_latency_ns(uint16_t const idx) const noexcept -> std::optional<uint32_t>
{
    auto const* const stream = host_.components().acmp_talker.get_stream(idx);
    if (stream == nullptr || !declarations_.declared(idx)) {
        return std::nullopt;
    }
    nanoavb::StreamId stream_id{};
    (void)statusbar::tsn::load_unchecked(stream->stream_id.span(), &stream_id);
    auto const* const declared = host_.components().msrp_handler.get_talker_stream(stream_id);
    return declared != nullptr ? std::optional{declared->accumulated_latency} : std::nullopt;
}

auto AvbEntityKit::talker_accumulated_latency_ns(uint16_t const idx) const noexcept -> uint32_t
{
    if (auto const declared = declared_talker_latency_ns(idx)) {
        return *declared;
    }
    auto const* const spec = std::ranges::find(talker_specs_, idx, &StreamSpec::index);
    return spec == talker_specs_.end() ? 0U : talker_port_latency(*spec);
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

void AvbEntityKit::advertise_talker_streams(TimePoint const time)
{
    // The control plane advertises: each stream declares when TalkerDeclarations
    // says so, after its MAAP address and, under Milan, interest.
    declarations_.set_active(true);
    update_talker_declarations(steady_ns_of(time), true);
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
