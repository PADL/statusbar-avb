// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// ControllerSimple implementation

#include "statusbar/atdecc_tools/atdecc_controller_simple.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_acmp.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc_tools/atdecc_audio_map_text.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/ieee/ieee.hpp"

#include <algorithm>
#include <array>
#include <bit>
#include <cstdint>
#include <cstdlib>
#include <format>
#include <initializer_list>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <utility>
#include <vector>

namespace statusbar::atdecc_tools {

using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::ieee;
using namespace statusbar::net;

ControllerSimple::ControllerSimple(RawnetContext context, Eui64 controller_id, ControllerLimits limits)
    : ControllerSimple{make_rawnet_controller_service(std::move(context), controller_id), limits}
{}

ControllerSimple::ControllerSimple(std::unique_ptr<ControllerService> service, ControllerLimits limits)
    : service_{std::move(service)}
    , limits_{limits}
{
    wire_service();
    service_->start();
    service_->discover_all();
}

auto ControllerSimple::fd() const noexcept -> int
{
    auto* const p = service_->pollable();
    return (p != nullptr) ? p->fd() : -1;
}

void ControllerSimple::on_ready(int64_t now_ns)
{
    if (auto* const p = service_->pollable(); p != nullptr) {
        p->on_ready(now_ns);
    }
}

void ControllerSimple::tick(int64_t now_ns)
{
    service_->tick(now_ns);
    // Drain one pending READ_DESCRIPTOR per tick (unified queue for ENTITY,
    // CONFIGURATION, STREAM_INPUT/OUTPUT, STRINGS, and any other descriptor
    // type — populated by per-descriptor reference following).
    send_next_descriptor_read(now_ns);
    // Drain one pending GET_RX_STATE query per tick to avoid flooding
    if (!rx_state_query_queue_.empty()) {
        auto const& [listener_id, uid] = rx_state_query_queue_.back();
        service_->get_rx_state(listener_id, uid);
        rx_state_query_queue_.pop_back();
    }
    // Send one pending GET_STREAM_FORMAT query per tick
    send_next_stream_format_query(now_ns);
}

auto ControllerSimple::finished() const noexcept -> bool
{
    return false;
}

auto ControllerSimple::advertises_identify_control(ieee::Eui64 const& id) const -> bool
{
    auto const* entity = service_->find_entity(id);
    return (entity != nullptr) && entity->adpdu.has_entity_capability(entity_capabilities::AEM_IDENTIFY_CONTROL_INDEX_VALID);
}

auto ControllerSimple::name_or_id(ieee::Eui64 const& id) const -> std::string
{
    auto const* const rec = find_entity(id);
    return ((rec != nullptr) && (!rec->name.empty())) ? rec->name : std::string{ieee::to_string(id).view()};
}

void ControllerSimple::fill_from_record(EntityDisplayInfo& info, EntityRecord const* const rec, atdecc::AdpDu const& adp)
{
    info.name = ((rec != nullptr) && (!rec->name.empty())) ? rec->name : std::string{ieee::to_string(info.entity_id).view()};
    // Prefer the actual counts from the entity's CONFIGURATION descriptor
    // (descriptor_counts table). Fall back to the ADPDU's upper bounds
    // until that has been read.
    if ((rec != nullptr) && rec->descriptor_counts.has_value()) {
        info.talker_stream_sources = rec->descriptor_counts->stream_outputs;
        info.listener_stream_sinks = rec->descriptor_counts->stream_inputs;
    } else {
        info.talker_stream_sources = adp.talker_stream_sources.get();
        info.listener_stream_sinks = adp.listener_stream_sinks.get();
    }

    // Populate per-stream format/name strings from the cache.
    if (rec != nullptr) {
        info.talker_stream_formats = rec->talker_formats;
        info.listener_stream_formats = rec->listener_formats;
        info.talker_stream_names = rec->talker_stream_names;
        info.listener_stream_names = rec->listener_stream_names;
    }
}

namespace {

/// @p count, or @p limit when that is less.
auto count_within(uint16_t const count, size_t const limit) -> uint16_t
{
    return static_cast<uint16_t>(std::min<size_t>(count, limit));
}

}  // namespace

auto ControllerSimple::display_info_of(ieee::Eui64 const& id, atdecc::AdpDu const& adp) const -> EntityDisplayInfo
{
    EntityDisplayInfo info{
        .entity_id = id,
        .has_talker = adp.has_talker_capability(talker_capabilities::IMPLEMENTED),
        .has_listener = adp.has_listener_capability(listener_capabilities::IMPLEMENTED)};
    fill_from_record(info, find_entity(id), adp);
    info.talker_stream_sources = count_within(info.talker_stream_sources, limits_.streams_per_entity);
    info.listener_stream_sinks = count_within(info.listener_stream_sinks, limits_.streams_per_entity);
    return info;
}

auto ControllerSimple::get_display_entities() -> std::vector<EntityDisplayInfo>
{
    std::vector<EntityDisplayInfo> result;
    result.reserve(known_entity_ids_.size());
    for (auto const& id : known_entity_ids_) {
        auto const* entity = service_->find_entity(id);
        if (entity != nullptr) {
            result.push_back(display_info_of(id, entity->adpdu));
        }
    }
    return result;
}

void ControllerSimple::emit_status(std::string_view msg)
{
    pending_events_.emplace_back(StatusChangedEvent{std::string{msg}});
}

auto ControllerSimple::drain_events() -> std::vector<ControllerEvent>
{
    std::vector<ControllerEvent> out;
    out.swap(pending_events_);
    return out;
}

namespace {

/// Adds the first @p streams descriptors of stream type @p type to @p keys, up to @p max_streams.
void add_stream_keys(
    std::set<std::pair<uint16_t, uint16_t>>& keys, uint16_t const type, uint16_t const streams, size_t const max_streams)
{
    uint16_t const shown = count_within(streams, max_streams);
    for (uint16_t i = 0; i < shown; ++i) {
        keys.emplace(type, i);
    }
}

/// The descriptors an EntityDetail is built from: ENTITY, CONFIGURATION,
/// AVB_INTERFACE, CLOCK_SOURCE and CLOCK_DOMAIN, plus one STREAM_OUTPUT per
/// advertised talker source and one STREAM_INPUT per listener sink, up to
/// @p max_streams of each.
auto detail_descriptor_keys(DiscoveredEntity const* entity, size_t const max_streams) -> std::set<std::pair<uint16_t, uint16_t>>
{
    std::set<std::pair<uint16_t, uint16_t>> keys{
        {DESCRIPTOR_ENTITY, 0},
        {DESCRIPTOR_CONFIGURATION, 0},
        {DESCRIPTOR_AVB_INTERFACE, 0},
        {DESCRIPTOR_CLOCK_SOURCE, 0},
        {DESCRIPTOR_CLOCK_DOMAIN, 0}};
    if (entity != nullptr) {
        add_stream_keys(keys, DESCRIPTOR_STREAM_OUTPUT, entity->adpdu.talker_stream_sources.get(), max_streams);
        add_stream_keys(keys, DESCRIPTOR_STREAM_INPUT, entity->adpdu.listener_stream_sinks.get(), max_streams);
    }
    return keys;
}

}  // namespace

void ControllerSimple::fetch_entity_descriptors(Eui64 entity_id, int64_t /*now_ns*/)
{
    EntityDetailBuilder builder{};
    builder.entity_id = entity_id;
    builder.expected = detail_descriptor_keys(service_->find_entity(entity_id), limits_.streams_per_entity);

    // Seed from cache for descriptors the background discovery has already
    // fetched; enqueue the rest through the unified queue, which respects
    // the AEM inflight cap and retries. Sending them all directly here used
    // to overflow the 8-slot inflight tracker and silently drop responses.
    auto& rec = record_of(entity_id);
    for (auto const& [type, index] : builder.expected) {
        auto const data_it = rec.descriptor_cache.find({type, index});
        if (data_it != rec.descriptor_cache.end()) {
            builder.receive(type, index, data_it->second.success, make_const_span(data_it->second.data));
        } else {
            enqueue_descriptor_read(entity_id, type, index);
        }
    }

    if (builder.is_complete()) {
        pending_events_.emplace_back(EntityDetailReadyEvent{builder.build()});
        rec.detail_builder.reset();
    } else {
        rec.detail_builder = std::move(builder);
    }
}

auto ControllerSimple::cached_descriptors(ieee::Eui64 const& id) const -> std::vector<RawDescriptor>
{
    std::vector<RawDescriptor> out;
    auto const* const rec = find_entity(id);
    if (rec == nullptr) {
        return out;
    }
    for (auto const& [key, cached] : rec->descriptor_cache) {
        if (!cached.success) {
            continue;
        }
        out.push_back({.type = key.first, .index = key.second, .data = cached.data});
    }
    return out;
}

auto ControllerSimple::queued_descriptor_reads(ieee::Eui64 const& id) const noexcept -> size_t
{
    return static_cast<size_t>(
        std::ranges::count_if(descriptor_read_queue_, [&id](PendingDescriptorRead const& read) { return read.target == id; }));
}

void ControllerSimple::dispatch(ControllerAction const& action, int64_t now_ns)
{
    switch (action.kind) {
        case ControllerActionKind::DiscoverAll:
            service_->discover_all();
            queue_rx_state_for_all();
            break;
        case ControllerActionKind::ConnectStream:
            service_->connect_stream(
                action.request.talker_entity_id,
                action.request.talker_unique_id,
                action.request.listener_entity_id,
                action.request.listener_unique_id);
            break;
        case ControllerActionKind::DisconnectStream:
            service_->disconnect_stream(
                action.request.talker_entity_id,
                action.request.talker_unique_id,
                action.request.listener_entity_id,
                action.request.listener_unique_id);
            break;
        case ControllerActionKind::ReadEntityDescriptors:
            fetch_entity_descriptors(action.request.talker_entity_id, now_ns);
            break;
        case ControllerActionKind::IdentifyEntity: {
            // identify_state 0/1 sets an explicit state (scriptable callers need
            // determinism); -1 toggles the per-entity state (the TUI's 'i' key).
            auto const target = action.request.talker_entity_id;
            // find(), not operator[]: an unknown target must not default-insert
            // a phantom EntityRecord that find_entity() would then serve.
            auto const rec_it = entities_.find(target);
            bool const current_on = (rec_it != entities_.end()) && rec_it->second.identify_on;
            bool const new_on = (action.request.identify_state < 0) ? !current_on : (action.request.identify_state != 0);
            if (service_->set_identify(target, new_on, make_command_completion())) {
                if (rec_it != entities_.end()) {
                    rec_it->second.identify_on = new_on;
                }
                emit_status(new_on ? "Identify on" : "Identify off");
            } else {
                emit_status("Identify failed: entity unknown, no identify control advertised, or queue full");
                emit_command_send_failure(target, AEM_COMMAND_SET_CONTROL);
            }
            break;
        }
        case ControllerActionKind::StartStreaming:
            if (!service_->start_streaming(action.request.talker_entity_id, action.request.desc_type, action.request.desc_index)) {
                emit_status("Start streaming failed: entity not found or queue full");
            }
            break;
        case ControllerActionKind::StopStreaming:
            if (!service_->stop_streaming(action.request.talker_entity_id, action.request.desc_type, action.request.desc_index)) {
                emit_status("Stop streaming failed: entity not found or queue full");
            }
            break;
        case ControllerActionKind::SetStreamFormat:
            if (!service_->set_stream_format(
                    action.request.talker_entity_id,
                    action.request.desc_type,
                    action.request.desc_index,
                    action.request.stream_format)) {
                emit_status("Set stream format failed: entity not found or queue full");
            }
            break;
        case ControllerActionKind::SetClockSource:
            // desc_index = CLOCK_DOMAIN index; clock_source_index = which source.
            if (!service_->set_clock_source(
                    action.request.talker_entity_id,
                    action.request.desc_index,
                    action.request.clock_source_index,
                    make_command_completion())) {
                emit_status("Set clock source failed: entity not found or queue full");
                emit_command_send_failure(action.request.talker_entity_id, AEM_COMMAND_SET_CLOCK_SOURCE);
            }
            break;
        case ControllerActionKind::GetClockSource:
            if (!service_->get_clock_source(
                    action.request.talker_entity_id, action.request.desc_index, make_command_completion())) {
                emit_status("Get clock source failed: entity not found or queue full");
                emit_command_send_failure(action.request.talker_entity_id, AEM_COMMAND_GET_CLOCK_SOURCE);
            }
            break;
        case ControllerActionKind::ConnectTxStream:
            service_->connect_tx_stream(
                action.request.talker_entity_id,
                action.request.talker_unique_id,
                action.request.listener_entity_id,
                action.request.listener_unique_id);
            break;
        case ControllerActionKind::DisconnectTxStream:
            service_->disconnect_tx_stream(
                action.request.talker_entity_id,
                action.request.talker_unique_id,
                action.request.listener_entity_id,
                action.request.listener_unique_id);
            break;
        case ControllerActionKind::GetCounters:
            if (!service_->get_counters(action.request.talker_entity_id, action.request.desc_type, action.request.desc_index)) {
                emit_status("Get counters failed: entity not found or queue full");
            }
            break;
        case ControllerActionKind::GetAvbInfo: {
            // GET_AVB_INFO (7.4.40): the live gPTP/MSRP state of one AVB_INTERFACE.
            // The response (and any unsolicited one) reaches the driver as a
            // CommandCompletedEvent / UnsolicitedEvent carrying the payload.
            AemGetAvbInfoCommandPayload const payload{
                .descriptor_type = DESCRIPTOR_AVB_INTERFACE, .descriptor_index = action.request.desc_index};
            std::array<uint8_t, AemGetAvbInfoCommandPayload::LENGTH> buf{};
            span_store(buf, payload);
            if (!service_->send_aem_command(
                    action.request.talker_entity_id, AEM_COMMAND_GET_AVB_INFO, buf, make_command_completion())) {
                emit_status("Get AVB info failed: entity not found or queue full");
            }
            break;
        }
        case ControllerActionKind::ReadDescriptor: {
            // One READ_DESCRIPTOR (7.4.5) outside the crawl, for a driver that
            // wants a descriptor re-read after the entity's runtime state
            // settled (an AVB_INTERFACE whose gPTP fields a proxy fills in
            // later, say). The response reaches the driver as a
            // CommandCompletedEvent carrying the response payload; the
            // descriptor cache is refreshed on the way through.
            AemReadDescriptorCommandPayload const payload{
                .configuration_index = 0,
                .descriptor_type = action.request.desc_type,
                .descriptor_index = action.request.desc_index};
            std::array<uint8_t, AemReadDescriptorCommandPayload::LENGTH> buf{};
            span_store(buf, payload);
            if (!service_->send_aem_command(
                    action.request.talker_entity_id, AEM_COMMAND_READ_DESCRIPTOR, buf, make_command_completion())) {
                emit_status("Read descriptor failed: entity not found or queue full");
            }
            break;
        }
        case ControllerActionKind::SetSignalSelector:
            // desc_index = SIGNAL_SELECTOR index; signal_* = the source to select.
            if (!service_->set_signal_selector(
                    action.request.talker_entity_id,
                    action.request.desc_index,
                    action.request.signal_type,
                    action.request.signal_index,
                    action.request.signal_output,
                    make_command_completion())) {
                emit_status("Set signal selector failed: entity not found or queue full");
                emit_command_send_failure(action.request.talker_entity_id, AEM_COMMAND_SET_SIGNAL_SELECTOR);
            }
            break;
        case ControllerActionKind::GetSignalSelector:
            if (!service_->get_signal_selector(
                    action.request.talker_entity_id, action.request.desc_index, make_command_completion())) {
                emit_status("Get signal selector failed: entity not found or queue full");
                emit_command_send_failure(action.request.talker_entity_id, AEM_COMMAND_GET_SIGNAL_SELECTOR);
            }
            break;
        case ControllerActionKind::GetControl: {
            std::array<uint8_t, AemControlPayloadHeader::LENGTH> buf{};
            AemControlPayloadHeader const hdr{.descriptor_type = DESCRIPTOR_CONTROL, .descriptor_index = action.request.desc_index};
            span_store(buf, hdr);
            if (!service_->send_aem_command(
                    action.request.talker_entity_id, AEM_COMMAND_GET_CONTROL, buf, make_command_completion())) {
                emit_status("Get control failed: entity not found or queue full");
                emit_command_send_failure(action.request.talker_entity_id, AEM_COMMAND_GET_CONTROL);
            }
            break;
        }
        case ControllerActionKind::SetControl: {
            // 4-byte control header + the caller's pre-encoded values (the
            // caller knows the CONTROL's value type from its descriptor).
            // control_values caps at 508, so header + values fit MAX_PAYLOAD.
            std::array<uint8_t, atdecc::AemInflightCommand::MAX_PAYLOAD> buf{};
            AemControlPayloadHeader const hdr{.descriptor_type = DESCRIPTOR_CONTROL, .descriptor_index = action.request.desc_index};
            span_store(buf, hdr);
            std::copy(
                action.request.control_values.begin(),
                action.request.control_values.end(),
                buf.begin() + AemControlPayloadHeader::LENGTH);
            auto const payload =
                std::span<uint8_t const>{buf.data(), AemControlPayloadHeader::LENGTH + action.request.control_values.size()};
            if (!service_->send_aem_command(
                    action.request.talker_entity_id, AEM_COMMAND_SET_CONTROL, payload, make_command_completion())) {
                emit_status("Set control failed: entity not found or queue full");
                emit_command_send_failure(action.request.talker_entity_id, AEM_COMMAND_SET_CONTROL);
            }
            break;
        }
        case ControllerActionKind::SetName: {
            // control_values carries the raw UTF-8 name bytes; the service
            // cuts them at 64 and pads the 64-byte AtdeccString with zeros.
            auto const& req = action.request;
            std::string_view const name{reinterpret_cast<char const*>(req.control_values.data()), req.control_values.size()};
            if (!service_->set_name(
                    req.talker_entity_id, req.desc_type, req.desc_index, req.name_index, name, make_command_completion())) {
                emit_status("Set name failed: entity not found or queue full");
                emit_command_send_failure(req.talker_entity_id, AEM_COMMAND_SET_NAME);
            }
            break;
        }
        case ControllerActionKind::GetName: {
            auto const& req = action.request;
            if (!service_->get_name(
                    req.talker_entity_id, req.desc_type, req.desc_index, req.name_index, make_command_completion())) {
                emit_status("Get name failed: entity not found or queue full");
                emit_command_send_failure(req.talker_entity_id, AEM_COMMAND_GET_NAME);
            }
            break;
        }
        case ControllerActionKind::SetMaxTransitTime: {
            auto const& req = action.request;
            if (!service_->set_max_transit_time(
                    req.talker_entity_id, req.desc_index, req.max_transit_time_ns, make_command_completion())) {
                emit_status("Set max transit time failed: entity not found or queue full");
                emit_command_send_failure(req.talker_entity_id, AEM_COMMAND_SET_MAX_TRANSIT_TIME);
            }
            break;
        }
        case ControllerActionKind::GetMaxTransitTime:
            if (!service_->get_max_transit_time(
                    action.request.talker_entity_id, action.request.desc_index, make_command_completion())) {
                emit_status("Get max transit time failed: entity not found or queue full");
                emit_command_send_failure(action.request.talker_entity_id, AEM_COMMAND_GET_MAX_TRANSIT_TIME);
            }
            break;
        case ControllerActionKind::GetAudioMap:
            if (!service_->get_audio_map(
                    action.request.talker_entity_id,
                    action.request.desc_type,
                    action.request.desc_index,
                    action.request.map_index,
                    make_command_completion())) {
                emit_status("Get audio map failed: entity not found or queue full");
                emit_command_send_failure(action.request.talker_entity_id, AEM_COMMAND_GET_AUDIO_MAP);
            }
            break;
        case ControllerActionKind::AddAudioMappings:
        case ControllerActionKind::RemoveAudioMappings:
            send_audio_mappings(action);
            break;
        case ControllerActionKind::RegisterUnsolicited:
            if (!service_->register_unsolicited(action.request.talker_entity_id, make_command_completion())) {
                emit_status("Register unsolicited failed: unsupported backend, entity not found, or queue full");
                emit_command_send_failure(action.request.talker_entity_id, AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION);
            }
            break;
        case ControllerActionKind::GetMatrix:
        case ControllerActionKind::SetMatrix: {
            // 4-byte descriptor header + the caller's pre-encoded region
            // payload (Clause 7.4.33/7.4.34: a 12-byte region header, plus
            // values for SET). The facade passes the region through raw,
            // like SetControl's values.
            auto const command = action.kind == ControllerActionKind::GetMatrix ? AEM_COMMAND_GET_MATRIX : AEM_COMMAND_SET_MATRIX;
            std::array<uint8_t, atdecc::AemInflightCommand::MAX_PAYLOAD> buf{};
            AemControlPayloadHeader const hdr{.descriptor_type = DESCRIPTOR_MATRIX, .descriptor_index = action.request.desc_index};
            span_store(buf, hdr);
            std::copy(
                action.request.control_values.begin(),
                action.request.control_values.end(),
                buf.begin() + AemControlPayloadHeader::LENGTH);
            auto const payload =
                std::span<uint8_t const>{buf.data(), AemControlPayloadHeader::LENGTH + action.request.control_values.size()};
            if (!service_->send_aem_command(action.request.talker_entity_id, command, payload, make_command_completion())) {
                emit_status("Matrix command failed: entity not found or queue full");
                emit_command_send_failure(action.request.talker_entity_id, command);
            }
            break;
        }
    }
}

auto ControllerSimple::make_command_completion() -> atdecc::AemCommandCompletion
{
    return [this](atdecc::AemCommandResult const& r) {
        CommandCompletedEvent ev{};
        ev.entity_id = r.target_entity_id;
        ev.command_type = r.command_type;
        ev.delivery = r.delivery;
        ev.aem_status = r.status;
        auto const n = std::min(r.response.size(), ev.response.capacity());
        ev.response.assign(r.response.begin(), r.response.begin() + static_cast<ptrdiff_t>(n));
        pending_events_.emplace_back(std::move(ev));
    };
}

void ControllerSimple::emit_command_send_failure(ieee::Eui64 const& target, uint16_t const command_type)
{
    CommandCompletedEvent ev{};
    ev.entity_id = target;
    ev.command_type = command_type;
    ev.delivery = atdecc::AemCommandDelivery::SendFailed;
    pending_events_.emplace_back(std::move(ev));
}

void ControllerSimple::EntityDetailBuilder::receive(
    uint16_t desc_type, uint16_t desc_index, bool success, std::span<uint8_t const> data)
{
    // Only the descriptors this detail asked for count toward completion: the
    // background crawl's responses (STRINGS, CONTROLs, every other type) flow
    // through here too and used to complete the detail early with empty
    // sections. Each (type, index) counts once, so a duplicate from the stream
    // query path cannot either.
    auto const key = std::make_pair(desc_type, desc_index);
    if ((!expected.contains(key)) || seen.contains(key)) {
        return;
    }
    seen.insert(key);
    if (!success) {
        return;  // counted (to unblock is_complete) but nothing to store
    }
    switch (desc_type) {
        case DESCRIPTOR_ENTITY:
            entity_desc_data.assign(data.begin(), data.end());
            break;
        case DESCRIPTOR_AVB_INTERFACE:
            avb_iface_data.assign(data.begin(), data.end());
            break;
        case DESCRIPTOR_CLOCK_DOMAIN:
            clock_domain_data.assign(data.begin(), data.end());
            break;
        case DESCRIPTOR_CLOCK_SOURCE:
            clock_source_descs.emplace_back(desc_index, std::vector<uint8_t>(data.begin(), data.end()));
            break;
        case DESCRIPTOR_STREAM_OUTPUT:
            stream_output_descs.emplace_back(desc_index, std::vector<uint8_t>(data.begin(), data.end()));
            break;
        case DESCRIPTOR_STREAM_INPUT:
            stream_input_descs.emplace_back(desc_index, std::vector<uint8_t>(data.begin(), data.end()));
            break;
        default:
            break;
    }
}

namespace {

/// The descriptors of one type an EntityDetail is built from, each with its index.
using IndexedDescriptors = std::vector<std::pair<uint16_t, std::vector<uint8_t>>>;

/// The lines that say who an entity is: its name, its entity ID and its model
/// ID. The detail takes its name from the descriptor.
void append_entity_identity(EntityDetail& detail, DescriptorEntity const& desc)
{
    detail.name = std::string{desc.entity_name.as_string_view()};
    detail.lines.push_back({.text = std::format("  Name: {}", desc.entity_name.as_string_view()), .bold = false});
    detail.lines.push_back({.text = std::format("  Entity ID: {}", ieee::to_string(desc.entity_id).view()), .bold = false});
    detail.lines.push_back({.text = std::format("  Model ID: {}", ieee::to_string(desc.entity_model_id).view()), .bold = false});
}

/// The lines that say what an entity runs and carries: its firmware, its
/// serial number and its stream counts.
void append_entity_product(EntityDetail& detail, DescriptorEntity const& desc)
{
    detail.lines.push_back({.text = std::format("  Firmware: {}", desc.firmware_version.as_string_view()), .bold = false});
    detail.lines.push_back({.text = std::format("  Serial: {}", desc.serial_number.as_string_view()), .bold = false});
    detail.lines.push_back(
        {.text = std::format("  Streams: {} out, {} in", desc.talker_stream_sources.get(), desc.listener_stream_sinks.get()),
         .bold = false});
}

/// The Entity section, which starts a detail: its entity ID, its name and the
/// ENTITY descriptor's lines, or the ID alone when the descriptor was not received.
void append_entity_section(EntityDetail& detail, ieee::Eui64 const& entity_id, std::vector<uint8_t> const& entity_desc_data)
{
    detail.entity_id = entity_id;
    detail.lines.push_back({.text = "Entity", .bold = true});
    if (entity_desc_data.size() >= DescriptorEntity::LENGTH) {
        DescriptorEntity desc{};
        span_load(desc, make_const_span(entity_desc_data));
        append_entity_identity(detail, desc);
        append_entity_product(detail, desc);
    } else {
        detail.name = std::string{ieee::to_string(entity_id).view()};
        detail.lines.push_back({.text = std::format("  Entity ID: {}", ieee::to_string(entity_id).view()), .bold = false});
        detail.lines.push_back({.text = "  (descriptor not received)", .bold = false});
    }
}

/// The AVB Interface section's lines for one decoded descriptor.
void append_avb_interface_lines(EntityDetail& detail, DescriptorAvbInterface const& avb)
{
    detail.lines.push_back({.text = "AVB Interface", .bold = true});
    detail.lines.push_back({.text = std::format("  Name: {}", avb.object_name.as_string_view()), .bold = false});
    detail.lines.push_back({.text = std::format("  MAC: {}", ieee::to_string(avb.mac_address).view()), .bold = false});
    detail.lines.push_back(
        {.text = std::format("  Clock Identity: {}", ieee::to_string(avb.clock_identity).view()), .bold = false});
    detail.lines.push_back({.text = std::format("  gPTP Domain: {}", static_cast<int>(avb.domain_number)), .bold = false});
}

/// The AVB Interface section; nothing when the descriptor was not received.
void append_avb_interface_section(EntityDetail& detail, std::vector<uint8_t> const& avb_iface_data)
{
    if (avb_iface_data.size() < DescriptorAvbInterface::MINIMUM_LENGTH) {
        return;
    }
    // span_load_padded is safe for both 2013 (98 byte) and 2016+
    // (102 byte) payloads; plain span_load would memcpy sizeof(T)
    // and read past a shorter wire payload.
    DescriptorAvbInterface avb{};
    span_load_padded(avb, make_const_span(avb_iface_data));
    append_avb_interface_lines(detail, avb);
}

/// The Clock section's lines for the CLOCK_DOMAIN descriptor; nothing when it
/// was not received.
void append_clock_domain_lines(EntityDetail& detail, std::vector<uint8_t> const& clock_domain_data)
{
    if (clock_domain_data.size() < DescriptorClockDomain::LENGTH) {
        return;
    }
    // DescriptorClockDomain now has an inline clock_sources trailer,
    // so sizeof() is much larger than the on-wire payload. Use
    // span_load_padded to safely ingest the fixed header plus any
    // populated trailer entries without reading past the wire bytes.
    DescriptorClockDomain cd{};
    span_load_padded(cd, make_const_span(clock_domain_data));
    detail.lines.push_back({.text = std::format("  Domain: {}", cd.object_name.as_string_view()), .bold = false});
    detail.lines.push_back({.text = std::format("  Active Source Index: {}", cd.clock_source_index.get()), .bold = false});
}

/// The Clock section's line for one CLOCK_SOURCE descriptor; nothing when its
/// payload is short.
void append_clock_source_line(EntityDetail& detail, uint16_t const idx, std::vector<uint8_t> const& cs_data)
{
    if (cs_data.size() < DescriptorClockSource::LENGTH) {
        return;
    }
    DescriptorClockSource cs{};
    span_load(cs, make_const_span(cs_data));
    auto const cs_type = cs.clock_source_type.get();
    char const* type_name = (cs_type == 0) ? "Internal" : (cs_type == 1) ? "External" : (cs_type == 2) ? "Input Stream" : "Unknown";
    detail.lines.push_back(
        {.text = std::format("  Source {}: {} ({})", idx, cs.object_name.as_string_view(), type_name), .bold = false});
}

/// The Clock section: its title when there is a domain or a source, the
/// domain's lines, then one line per source in index order.
void append_clock_section(
    EntityDetail& detail, std::vector<uint8_t> const& clock_domain_data, IndexedDescriptors const& clock_source_descs)
{
    if ((!clock_domain_data.empty()) || (!clock_source_descs.empty())) {
        detail.lines.push_back({.text = "Clock", .bold = true});
    }
    append_clock_domain_lines(detail, clock_domain_data);
    auto sorted_cs = clock_source_descs;
    std::sort(sorted_cs.begin(), sorted_cs.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
    for (auto const& [idx, cs_data] : sorted_cs) {
        append_clock_source_line(detail, idx, cs_data);
    }
}

/// A stream section's line for one STREAM descriptor: its index, its name when
/// it has one, and its current format. Nothing when its payload is short.
void append_stream_line(EntityDetail& detail, uint16_t const idx, std::vector<uint8_t> const& s_data)
{
    if (s_data.size() < DescriptorStream::MINIMUM_LENGTH) {
        return;
    }
    DescriptorStream sd{};
    // 2013-format frames are 132 bytes (vs. 138 for 2021), so
    // zero-pad the trailing redundant_offset / number_of_redundant_streams /
    // timing fields when loading.
    span_load_padded(sd, make_const_span(s_data));
    auto const name = sd.object_name.as_string_view();
    // One decoder for every view (avtp_stream_format.hpp): a
    // hand-rolled copy here once misread the AAF channel field
    // (8ch displayed as 770ch).
    std::string fmt_str = avtp::stream_format_to_string(sd.current_format.get());
    if (name.empty()) {
        detail.lines.push_back({.text = std::format("  [{}] {}", idx, fmt_str), .bold = false});
    } else {
        detail.lines.push_back({.text = std::format("  [{}] {} — {}", idx, name, fmt_str), .bold = false});
    }
}

/// A stream section under @p title, one line per stream in index order;
/// nothing when there is no stream.
void append_stream_section(EntityDetail& detail, char const* title, IndexedDescriptors const& streams)
{
    if (streams.empty()) {
        return;
    }
    detail.lines.push_back({.text = title, .bold = true});
    auto sorted = streams;
    std::sort(sorted.begin(), sorted.end(), [](auto const& a, auto const& b) { return a.first < b.first; });
    for (auto const& [idx, s_data] : sorted) {
        append_stream_line(detail, idx, s_data);
    }
}

/// The two stream sections: the outputs, then the inputs.
void append_stream_sections(EntityDetail& detail, IndexedDescriptors const& outputs, IndexedDescriptors const& inputs)
{
    append_stream_section(detail, "Stream Outputs", outputs);
    append_stream_section(detail, "Stream Inputs", inputs);
}

}  // namespace

auto ControllerSimple::EntityDetailBuilder::build() const -> EntityDetail
{
    EntityDetail detail{};
    append_entity_section(detail, entity_id, entity_desc_data);
    append_avb_interface_section(detail, avb_iface_data);
    append_clock_section(detail, clock_domain_data, clock_source_descs);
    append_stream_sections(detail, stream_output_descs, stream_input_descs);
    return detail;
}

void ControllerSimple::queue_rx_state_for_all()
{
    for (auto const& id : known_entity_ids_) {
        auto const* entity = service_->find_entity(id);
        if (entity != nullptr) {
            queue_rx_state_for_entity(entity->adpdu);
        }
    }
}

//
// Private implementation
//

namespace {

/// The typed outcome of one of our ACMP commands, from the matched response or
/// from the command that timed out.
auto acmp_command_completed(AcmpCommandResponse const& pdu, bool const timed_out) -> AcmpCommandCompletedEvent
{
    return AcmpCommandCompletedEvent{
        .message_type = pdu.message_type(),
        .status = pdu.status(),
        .timed_out = timed_out,
        .talker_entity_id = pdu.talker_entity_id,
        .talker_unique_id = pdu.talker_unique_id.get(),
        .listener_entity_id = pdu.listener_entity_id,
        .listener_unique_id = pdu.listener_unique_id.get()};
}

}  // namespace

auto ControllerSimple::note_available_index(ieee::Eui64 const& id, uint32_t const new_index) -> bool
{
    // Reboot detection: available_index strictly decreased.
    // The entity restarted its sequence (typically resetting to 0).
    auto const cached_it = last_available_index_.find(id);
    bool const rebooted = (cached_it != last_available_index_.end()) && (new_index < cached_it->second);
    last_available_index_[id] = new_index;
    return rebooted;
}

void ControllerSimple::reread_rebooted_entity(DiscoveredEntity const& e)
{
    auto const& id = e.adpdu.entity_id;
    std::string const name = name_or_id(id);
    forget_entity_metadata(id);
    enqueue_descriptor_read(id, DESCRIPTOR_ENTITY, 0);
    queue_rx_state_for_entity(e.adpdu);
    emit_status(std::format("{} rebooted, re-reading descriptors", name));
}

void ControllerSimple::entity_updated(DiscoveredEntity const& e)
{
    auto const& id = e.adpdu.entity_id;
    if (note_available_index(id, e.adpdu.available_index.get())) {
        // Forget cached metadata and re-read from scratch.
        reread_rebooted_entity(e);
        return;
    }

    // Normal heartbeat: skip re-read if we already have the entity's
    // name (and therefore already queued and processed its stream
    // metadata).
    if (auto const* const rec = find_entity(id); (rec != nullptr) && (!rec->name.empty())) {
        return;
    }
    enqueue_descriptor_read(id, DESCRIPTOR_ENTITY, 0);
}

void ControllerSimple::entity_added(DiscoveredEntity const& e)
{
    auto const& id = e.adpdu.entity_id;
    forget_replaced_entities();
    if (std::find(known_entity_ids_.begin(), known_entity_ids_.end(), id) == known_entity_ids_.end()) {
        known_entity_ids_.push_back(id);
    }
    last_available_index_[id] = e.adpdu.available_index.get();
    // Route the initial ENTITY descriptor read through the unified queue. This
    // is the seed of the descriptor crawl.
    enqueue_descriptor_read(id, DESCRIPTOR_ENTITY, 0);
    queue_rx_state_for_entity(e.adpdu);
}

void ControllerSimple::entity_gone(Eui64 const& id)
{
    std::erase(known_entity_ids_, id);
    last_available_index_.erase(id);
    std::erase_if(rx_state_query_queue_, [&id](auto const& query) { return query.first == id; });
    forget_entity_metadata(id);
}

void ControllerSimple::forget_replaced_entities()
{
    auto replaced = known_entity_ids_;
    std::erase_if(replaced, [this](Eui64 const& id) { return service_->find_entity(id) != nullptr; });
    for (auto const& id : replaced) {
        entity_gone(id);
    }
}

auto ControllerSimple::maximum_of(ControllerLimit const limit) const noexcept -> size_t
{
    switch (limit) {
        case ControllerLimit::DescriptorsPerType:
            return limits_.descriptors_per_type;
        case ControllerLimit::DescriptorsPerConfiguration:
            return limits_.descriptors_per_configuration;
        case ControllerLimit::StreamsPerEntity:
            return limits_.streams_per_entity;
    }
    return 0;
}

auto ControllerSimple::record_of(Eui64 const& id) -> EntityRecord&
{
    auto const [it, begun] = entities_.try_emplace(id);
    if (begun) {
        it->second.owned = DescriptorChildWalk::for_reads(limits_.descriptors_per_configuration, limits_.descriptors_per_type);
    }
    return it->second;
}

void ControllerSimple::refuse(Eui64 const& id, ControllerLimit const limit, size_t const count)
{
    auto const which = static_cast<size_t>(limit);
    refused_[which] += count;
    if (!std::exchange(record_of(id).told_limit[which], true)) {
        pending_events_.emplace_back(LimitReachedEvent{.entity_id = id, .limit = limit, .maximum = maximum_of(limit)});
    }
}

auto ControllerSimple::descriptors_cut_short(Eui64 const& id) const -> bool
{
    auto const* const rec = find_entity(id);
    return (rec != nullptr) &&
        (rec->told_limit[static_cast<size_t>(ControllerLimit::DescriptorsPerType)] ||
         rec->told_limit[static_cast<size_t>(ControllerLimit::DescriptorsPerConfiguration)]);
}

auto ControllerSimple::streams_kept(Eui64 const& id, uint16_t const count) -> uint16_t
{
    uint16_t const kept = count_within(count, limits_.streams_per_entity);
    if (kept < count) {
        refuse(id, ControllerLimit::StreamsPerEntity, static_cast<size_t>(count) - kept);
    }
    return kept;
}

void ControllerSimple::wire_service()
{
    service_->set_sink({
        .on_entity_added = [this](DiscoveredEntity const& e) { entity_added(e); },
        .on_entity_updated = [this](DiscoveredEntity const& e) { entity_updated(e); },
        .on_entity_departed = [this](Eui64 id) { entity_gone(id); },
        .on_aem_response =
            [this](
                Eui64 target, uint16_t cmd, uint8_t status, std::span<uint8_t const> sent_payload, std::span<uint8_t const> data) {
                handle_aem_response(target, cmd, status, sent_payload, data);
            },
        .on_aem_timeout = [](Eui64, uint16_t) {},
        .on_unsolicited =
            [this](Eui64 target, uint16_t cmd, uint8_t status, std::span<uint8_t const> data) {
                UnsolicitedEvent ev{};
                ev.entity_id = target;
                ev.command_type = cmd;
                ev.aem_status = status;
                auto const n = std::min(data.size(), ev.response.capacity());
                ev.response.assign(data.begin(), data.begin() + static_cast<ptrdiff_t>(n));
                pending_events_.emplace_back(std::move(ev));
            },
        .on_acmp_response =
            [this](AcmpCommandResponse const& resp) {
                pending_events_.emplace_back(acmp_command_completed(resp, /*timed_out=*/false));
                auto const mt = resp.message_type();
                auto const st = resp.status();
                if (st == ACMP_STATUS_SUCCESS) {
                    if (mt == ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE) {
                        emit_status(std::format(
                            "Connected: {}:{} -> {}:{}",
                            name_or_id(resp.talker_entity_id),
                            resp.talker_unique_id.get(),
                            name_or_id(resp.listener_entity_id),
                            resp.listener_unique_id.get()));
                    } else if (mt == ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE) {
                        emit_status(std::format(
                            "Disconnected: {}:{} -> {}:{}",
                            name_or_id(resp.talker_entity_id),
                            resp.talker_unique_id.get(),
                            name_or_id(resp.listener_entity_id),
                            resp.listener_unique_id.get()));
                    }
                } else {
                    emit_status(std::format("ACMP {}: {}", acmp_message_type_name(mt), acmp_status_name(st)));
                }
            },
        .on_acmp_timeout =
            [this](AcmpCommandResponse const& cmd) {
                pending_events_.emplace_back(acmp_command_completed(cmd, /*timed_out=*/true));
                emit_status("ACMP timeout");
            },
        .on_acmp_observed = [this](AcmpDu const& acmp) { handle_acmp_observed(acmp); },
    });
}

void ControllerSimple::forget_entity_metadata(Eui64 const& id)
{
    // All per-entity metadata lives in one EntityRecord, so this is a single erase
    // (was 10 parallel map erases that had to stay in lockstep). last_available_index_
    // is intentionally NOT cleared here -- see its declaration.
    entities_.erase(id);
    std::erase_if(strings_waiters_, [&](auto const& kv) { return kv.first.first == id; });
    std::erase_if(strings_cache_, [&](auto const& kv) { return kv.first.first == id; });
    std::erase_if(stream_format_queries_, [&](auto const& q) { return q.target == id; });
    std::erase_if(descriptor_read_queue_, [&](auto const& q) { return q.target == id; });
}

void ControllerSimple::query_rx_state(Eui64 listener_id, uint16_t unique_id, int64_t now_ns)
{
    service_->tick(now_ns);
    service_->get_rx_state(listener_id, unique_id);
}

void ControllerSimple::query_tx_state(Eui64 talker_id, uint16_t unique_id, int64_t now_ns)
{
    service_->tick(now_ns);
    service_->get_tx_state(talker_id, unique_id);
}

namespace {

/// The stream inputs @p adp says a listener has; none where it says it is no listener.
auto sinks_announced(AdpDu const& adp) -> uint16_t
{
    bool const has_listener = (adp.listener_capabilities.get() & listener_capabilities::IMPLEMENTED) != 0;
    return has_listener ? adp.listener_stream_sinks.get() : uint16_t{0};
}

}  // namespace

void ControllerSimple::queue_rx_state_for_entity(AdpDu const& adp)
{
    // Auto-probing is opt-in (set_auto_probe_rx_state). When off, discovery and
    // DiscoverAll never fan GET_RX_STATE at an entity's sinks -- so a one-shot
    // connect/list can't have its ACMP in-flight window starved by an
    // unresponsive multi-sink entity. The explicit get-rx-state command uses
    // query_rx_state() and is unaffected.
    if (!auto_probe_rx_state_) {
        return;
    }
    // What is still queued of the entity from before is asked for again here,
    // so that the queue holds each of its sinks once.
    std::erase_if(rx_state_query_queue_, [&adp](auto const& query) { return query.first == adp.entity_id; });
    uint16_t const kept = streams_kept(adp.entity_id, sinks_announced(adp));
    for (uint16_t i = 0; i < kept; ++i) {
        rx_state_query_queue_.push_back({adp.entity_id, i});
    }
}

auto ControllerSimple::make_active_connection(AcmpDu const& acmp) -> ActiveConnection
{
    auto name_or_empty = [this](Eui64 const& id) -> std::string {
        auto const* const rec = find_entity(id);
        return (rec != nullptr) ? rec->name : std::string{};
    };
    ActiveConnection conn{};
    conn.talker_entity_id = acmp.talker_entity_id;
    conn.talker_unique_id = acmp.talker_unique_id.get();
    conn.listener_entity_id = acmp.listener_entity_id;
    conn.listener_unique_id = acmp.listener_unique_id.get();
    conn.talker_name = name_or_empty(acmp.talker_entity_id);
    conn.listener_name = name_or_empty(acmp.listener_entity_id);
    return conn;
}

void ControllerSimple::handle_acmp_observed(AcmpDu const& acmp)
{
    if (std::getenv("ACMP_TRACE") != nullptr) {
        std::print(
            stderr,
            "[acmp-trace] mt={} status={} L={}:{} T={}:{}\n",
            acmp.message_type(),
            acmp.status(),
            ieee::to_string(acmp.listener_entity_id).view(),
            acmp.listener_unique_id.get(),
            ieee::to_string(acmp.talker_entity_id).view(),
            acmp.talker_unique_id.get());
    }
    // Raw trace: surface EVERY ACMP PDU (commands included) so a diagnostic
    // caller can reconstruct a handshake leg by leg -- in particular the
    // listener's relayed CONNECT_TX_COMMAND, which is a command and would
    // otherwise be dropped by the is_response() gate below.
    if (acmp_trace_) {
        pending_events_.emplace_back(AcmpTraceEvent{
            .message_type = acmp.message_type(),
            .status = acmp.status(),
            .talker_entity_id = acmp.talker_entity_id,
            .talker_unique_id = acmp.talker_unique_id.get(),
            .listener_entity_id = acmp.listener_entity_id,
            .listener_unique_id = acmp.listener_unique_id.get()});
    }

    if (!acmp.is_response()) {
        return;
    }
    track_acmp_response(acmp);
}

void ControllerSimple::track_acmp_response(AcmpDu const& acmp)
{
    // Passively monitor all ACMP responses for connection tracking
    auto const mt = acmp.message_type();
    auto const st = acmp.status();
    // Surface every GET_RX_STATE_RESPONSE (any status), so a diagnostic caller
    // can tell "entity answered" from "no reply" even for an unconnected sink.
    if (mt == ACMP_MESSAGE_TYPE_GET_RX_STATE_RESPONSE) {
        pending_events_.emplace_back(RxStateEvent{
            .listener_entity_id = acmp.listener_entity_id,
            .listener_unique_id = acmp.listener_unique_id.get(),
            .status = st,
            .connected = (st == ACMP_STATUS_SUCCESS) && (acmp.talker_entity_id != Eui64{}),
            .talker_entity_id = acmp.talker_entity_id,
            .talker_unique_id = acmp.talker_unique_id.get()});
    }
    if (st == ACMP_STATUS_SUCCESS) {
        if ((mt == ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE) || (mt == ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE)) {
            pending_events_.emplace_back(ConnectionAddedEvent{make_active_connection(acmp)});
        } else if (mt == ACMP_MESSAGE_TYPE_GET_RX_STATE_RESPONSE) {
            if (acmp.talker_entity_id != Eui64{}) {
                pending_events_.emplace_back(ConnectionAddedEvent{make_active_connection(acmp)});
            }
        } else if ((mt == ACMP_MESSAGE_TYPE_DISCONNECT_TX_RESPONSE) || (mt == ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE)) {
            pending_events_.emplace_back(ConnectionRemovedEvent{
                .listener_entity_id = acmp.listener_entity_id, .listener_unique_id = acmp.listener_unique_id.get()});
        }
    }
}

void ControllerSimple::handle_aem_response(
    Eui64 target, uint16_t cmd, uint8_t status, std::span<uint8_t const> sent_payload, std::span<uint8_t const> data)
{
    if (cmd == AEM_COMMAND_READ_DESCRIPTOR) {
        handle_read_descriptor_response(target, status, sent_payload, data);
        return;
    }
    if (cmd == AEM_COMMAND_GET_STREAM_FORMAT) {
        handle_get_stream_format_response(target, status, sent_payload, data);
        return;
    }
    if ((cmd == AEM_COMMAND_GET_COUNTERS) && handle_get_counters_response(target, status, data)) {
        return;
    }
    report_command_status(target, cmd, status, data);
}

auto ControllerSimple::handle_get_counters_response(Eui64 const& target, uint8_t const status, std::span<uint8_t const> data)
    -> bool
{  // NOLINT(statusbar-block-statements) a flat sequence of field assignments from the payload into the event, no logic
    // GET_COUNTERS: parse the 136-byte AemCountersPayload and surface a
    // CountersReadyEvent so a supervise/diagnostic caller can sample a
    // specific counter (FRAMES_RX / FRAMES_TX) across two passes.
    if ((status != AEM_STATUS_SUCCESS) || (data.size() < sizeof(AemCountersPayload))) {
        return false;
    }
    AemCountersPayload cp{};
    span_load(cp, data.subspan(0, sizeof(AemCountersPayload)));
    CountersReadyEvent ev{};
    ev.entity_id = target;
    ev.descriptor_type = cp.descriptor_type.get();
    ev.descriptor_index = cp.descriptor_index.get();
    ev.counters_valid = cp.counters_valid.get();
    for (size_t i = 0; i < ev.counters.size(); ++i) {
        ev.counters[i] = cp.counters[i].get();
    }
    pending_events_.emplace_back(ev);
    return true;
}

void ControllerSimple::report_command_status(
    Eui64 const& target, uint16_t const cmd, uint8_t const status, std::span<uint8_t const> data)
{
    auto const* const name_rec = find_entity(target);
    std::string name =
        ((name_rec != nullptr) && (!name_rec->name.empty())) ? name_rec->name : std::string{ieee::to_string(target).view()};
    // GET/SET_CLOCK_SOURCE: also report the (current) clock source index from the
    // 8-byte AemClockSourcePayload the entity echoes back, so a scriptable caller
    // can read back which source the device is now locked to.
    if (((cmd == AEM_COMMAND_GET_CLOCK_SOURCE) || (cmd == AEM_COMMAND_SET_CLOCK_SOURCE)) && (status == AEM_STATUS_SUCCESS) &&
        (data.size() >= AemClockSourcePayload::LENGTH)) {
        AemClockSourcePayload csp{};
        span_load(csp, data.subspan(0, AemClockSourcePayload::LENGTH));
        emit_status(std::format(
            "{} {}: {} clock_domain={} clock_source={}",
            aem_command_name(cmd),
            name,
            aem_status_name(status),
            csp.descriptor_index.get(),
            csp.clock_source_index.get()));
        return;
    }
    // GET/SET_SIGNAL_SELECTOR: report the (current) source triple the entity
    // echoes back so a scriptable caller can read the active selection.
    if (((cmd == AEM_COMMAND_GET_SIGNAL_SELECTOR) || (cmd == AEM_COMMAND_SET_SIGNAL_SELECTOR)) && (status == AEM_STATUS_SUCCESS) &&
        (data.size() >= (AemSignalSelectorPayload::LENGTH - 2))) {  // reserved doublet may be absent
        AemSignalSelectorPayload ssp{};
        span_load_padded(ssp, data);
        emit_status(std::format(
            "{} {}: {} signal_selector={} signal_type={} signal_index={} signal_output={}",
            aem_command_name(cmd),
            name,
            aem_status_name(status),
            ssp.descriptor_index.get(),
            descriptor_type_name(ssp.source.signal_type.get()),
            ssp.source.signal_index.get(),
            ssp.source.signal_output.get()));
        return;
    }
    if (report_name_or_transit_time(cmd, name, status, data) || report_audio_map(cmd, name, status, data)) {
        return;
    }
    // Show status for other commands (identify, start/stop streaming, etc.)
    emit_status(std::format("{} {}: {}", aem_command_name(cmd), name, aem_status_name(status)));
}

void ControllerSimple::send_audio_mappings(ControllerAction const& action)
{
    auto const& req = action.request;
    bool const add = action.kind == ControllerActionKind::AddAudioMappings;
    std::span<uint8_t const> const mappings{req.control_values.data(), req.control_values.size()};
    if (!service_->change_audio_mappings(
            req.talker_entity_id, add, req.desc_type, req.desc_index, mappings, make_command_completion())) {
        emit_status("Audio mappings not sent: entity not found, queue full, or the mappings are not whole");
        emit_command_send_failure(req.talker_entity_id, add ? AEM_COMMAND_ADD_AUDIO_MAPPINGS : AEM_COMMAND_REMOVE_AUDIO_MAPPINGS);
    }
}

auto ControllerSimple::report_audio_map(
    uint16_t const cmd, std::string_view const name, uint8_t const status, std::span<uint8_t const> const data) -> bool
{
    // GET_AUDIO_MAP: the mappings of the map asked for. ADD and REMOVE_AUDIO_MAPPINGS: the
    // response echoes the command, so it says which mappings the status is about.
    bool const changes = (cmd == AEM_COMMAND_ADD_AUDIO_MAPPINGS) || (cmd == AEM_COMMAND_REMOVE_AUDIO_MAPPINGS);
    bool const reads = (cmd == AEM_COMMAND_GET_AUDIO_MAP) && (status == AEM_STATUS_SUCCESS);
    auto const said = reads ? audio_map_answer_text(data) : changes ? audio_mappings_answer_text(data) : std::string{};
    if (said.empty()) {
        return false;
    }
    emit_status(std::format("{} {}: {}{}", aem_command_name(cmd), name, aem_status_name(status), said));
    return true;
}

auto ControllerSimple::report_name_or_transit_time(
    uint16_t const cmd, std::string_view const name, uint8_t const status, std::span<uint8_t const> const data) -> bool
{
    // GET/SET_MAX_TRANSIT_TIME: the time the entity answers with, which is the one in force
    // when it refuses a SET as well (IEEE 1722.1-2021 Clause 7.4.77).
    bool const transit = (cmd == AEM_COMMAND_GET_MAX_TRANSIT_TIME) || (cmd == AEM_COMMAND_SET_MAX_TRANSIT_TIME);
    if (transit && (data.size() >= AemSetMaxTransitTimePayload::LENGTH)) {
        report_transit_time(cmd, name, status, data);
        return true;
    }
    // GET/SET_NAME: the name the entity answers with, after the 8 octets that name the descriptor.
    bool const named = (cmd == AEM_COMMAND_GET_NAME) || (cmd == AEM_COMMAND_SET_NAME);
    if (named && (data.size() >= AemNamePayload::LENGTH)) {
        report_name(cmd, name, status, data);
        return true;
    }
    return false;
}

void ControllerSimple::report_transit_time(
    uint16_t const cmd, std::string_view const name, uint8_t const status, std::span<uint8_t const> const data)
{
    AemSetMaxTransitTimePayload body{};
    span_load(body, data.first(AemSetMaxTransitTimePayload::LENGTH));
    emit_status(std::format(
        "{} {}: {} stream_output={} max_transit_time={} ns",
        aem_command_name(cmd),
        name,
        aem_status_name(status),
        body.descriptor_index.get(),
        body.max_transit_time.get()));
}

void ControllerSimple::report_name(
    uint16_t const cmd, std::string_view const name, uint8_t const status, std::span<uint8_t const> const data)
{
    AemNameCommandPayload of{};
    span_load(of, data.first(AemNameCommandPayload::LENGTH));
    AtdeccString answered{};
    std::copy_n(data.begin() + AemNameCommandPayload::LENGTH, AtdeccString::LENGTH, answered.value.begin());
    emit_status(std::format(
        "{} {}: {} {} {} name_index={} name='{}'",
        aem_command_name(cmd),
        name,
        aem_status_name(status),
        descriptor_type_name(of.descriptor_type.get()),
        of.descriptor_index.get(),
        of.name_index.get(),
        answered.as_string_view()));
}

void ControllerSimple::handle_read_descriptor_response(
    Eui64 target, uint8_t status, std::span<uint8_t const> sent_payload, std::span<uint8_t const> data)
{
    // Parse descriptor_type/index from the ORIGINAL request payload, not from
    // the response. Some entities (e.g. the audio interface) zero out the
    // response's echoed descriptor_type/index when returning NO_SUCH_DESCRIPTOR,
    // which would otherwise prevent us from clearing the pending query and
    // cause an infinite retry loop.
    // An answer that arrives after its entity was forgotten starts no new record.
    if ((sent_payload.size() < AemReadDescriptorCommandPayload::LENGTH) || (find_entity(target) == nullptr)) {
        return;
    }
    AemReadDescriptorCommandPayload sent_cmd{};
    span_load(sent_cmd, sent_payload.subspan(0, AemReadDescriptorCommandPayload::LENGTH));
    ReadDescriptorAnswer const answer{
        .type = sent_cmd.descriptor_type.get(),
        .index = sent_cmd.descriptor_index.get(),
        .status = status,
        .payload = (data.size() >= AemReadDescriptorResponsePayload::LENGTH)
            ? data.subspan(AemReadDescriptorResponsePayload::LENGTH)
            : std::span<uint8_t const>{}};
    record_descriptor_answer(target, answer);
    follow_descriptor_answer(target, answer);
}

void ControllerSimple::record_descriptor_answer(Eui64 const& target, ReadDescriptorAnswer const& answer)
{
    // Every READ_DESCRIPTOR response clears its entry from the unified queue.
    // (The per-entity dedup set (EntityRecord::requested_descriptors) keeps the (type, index) pair
    // so we don't re-enqueue.)
    clear_descriptor_read(target, answer.type, answer.index);

    // Cache the response so a later detail fetch can seed its builder
    // without re-issuing reads that the dedup set would skip.
    auto& rec = entities_[target];
    auto& entry = rec.descriptor_cache[{answer.type, answer.index}];
    entry.success = answer.succeeded();
    entry.data.assign(answer.payload.begin(), answer.payload.end());
    feed_detail_builder(rec, answer);
}

void ControllerSimple::feed_detail_builder(EntityRecord& rec, ReadDescriptorAnswer const& answer)
{
    // Feed the detail builder if one is in progress for this entity.
    // When complete, emit an EntityDetailReadyEvent and remove the builder.
    if (!rec.detail_builder.has_value()) {
        return;
    }
    rec.detail_builder->receive(answer.type, answer.index, answer.succeeded(), answer.payload);
    if (rec.detail_builder->is_complete()) {
        pending_events_.emplace_back(EntityDetailReadyEvent{rec.detail_builder->build()});
        rec.detail_builder.reset();
    }
}

void ControllerSimple::follow_descriptor_answer(Eui64 const& target, ReadDescriptorAnswer const& answer)
{
    if ((answer.type == DESCRIPTOR_STREAM_INPUT) || (answer.type == DESCRIPTOR_STREAM_OUTPUT)) {
        if (answer.index < limits_.streams_per_entity) {
            handle_stream_descriptor_response(target, answer.status, answer.type, answer.index, answer.payload);
        }
        return;
    }
    if (answer.type == DESCRIPTOR_STRINGS) {
        handle_strings_descriptor_response(target, answer.status, answer.index, answer.payload);
        return;
    }
    if (!answer.succeeded()) {
        return;
    }
    if (answer.type == DESCRIPTOR_ENTITY) {
        follow_entity_descriptor(target, answer.payload);
        return;
    }
    if (answer.type == DESCRIPTOR_CONFIGURATION) {
        handle_configuration_descriptor_response(target, answer.payload);
        return;
    }
    enqueue_owned_descriptor_reads(target, answer.payload);
}

void ControllerSimple::follow_entity_descriptor(Eui64 const& target, std::span<uint8_t const> const desc_payload)
{
    if (desc_payload.size() < DescriptorEntity::LENGTH) {
        return;
    }
    DescriptorEntity desc{};
    span_load(desc, desc_payload);
    entities_[target].name = std::string{desc.entity_name.as_string_view()};
    // Enqueue the CONFIGURATION descriptor read at the entity's
    // current_configuration index. The unified queue defers it to the
    // next tick so we don't re-enter the AEM state machine.
    enqueue_descriptor_read(target, DESCRIPTOR_CONFIGURATION, desc.current_configuration.get());
}

void ControllerSimple::enqueue_owned_descriptor_reads(Eui64 const& target, std::span<uint8_t const> const desc_payload)
{
    // Every descriptor chases what it owns. IEEE 1722.1-2021 7.2.2 has
    // descriptor_counts list the top level descriptors only, and real devices
    // (the GALAXY, JOYNED interfaces) do just that: LOCALE is counted but not
    // the STRINGS behind it, a unit but not its stream ports, nor their
    // clusters and maps. Those are reached through the base index and count
    // their owner gives, so a counts-driven crawl alone never sees the string
    // table that carries most of such a device's naming, nor its channels.
    // The unified queue dedupes against models that count them as well, and
    // only a read that is new is taken from the configuration's budget.
    auto& rec = entities_[target];
    rec.owned.descriptor(desc_payload, [this, &target, &rec](uint16_t const type, uint16_t const index) {
        if (rec.requested_descriptors.contains({type, index})) {
            return;
        }
        if (rec.read_budget == 0) {
            refuse(target, ControllerLimit::DescriptorsPerConfiguration, 1);
            return;
        }
        enqueue_descriptor_read(target, type, index);
        --rec.read_budget;
    });
    if (rec.owned.exhausted()) {
        refuse(target, ControllerLimit::DescriptorsPerConfiguration, 0);
    }
}

auto ControllerSimple::reads_kept(Eui64 const& target, uint16_t const entry_type, uint16_t const entry_count) -> uint16_t
{
    bool const is_stream = (entry_type == DESCRIPTOR_STREAM_INPUT) || (entry_type == DESCRIPTOR_STREAM_OUTPUT);
    uint16_t const wanted = is_stream ? streams_kept(target, entry_count) : entry_count;
    size_t const of_type = std::min<size_t>(wanted, limits_.descriptors_per_type);
    if (of_type < wanted) {
        refuse(target, ControllerLimit::DescriptorsPerType, wanted - of_type);
    }
    return static_cast<uint16_t>(taken_from_budget(target, of_type));
}

auto ControllerSimple::taken_from_budget(Eui64 const& target, size_t const wanted) -> size_t
{
    size_t& budget = entities_[target].read_budget;
    size_t const taken = std::min(wanted, budget);
    budget -= taken;
    if (taken < wanted) {
        refuse(target, ControllerLimit::DescriptorsPerConfiguration, wanted - taken);
    }
    return taken;
}

void ControllerSimple::note_stream_counts(EntityDescriptorCounts& counts, uint16_t const entry_type, uint16_t const entry_count)
{
    if (entry_type == DESCRIPTOR_STREAM_INPUT) {
        counts.stream_inputs = entry_count;
    } else if (entry_type == DESCRIPTOR_STREAM_OUTPUT) {
        counts.stream_outputs = entry_count;
    }
}

auto ControllerSimple::enqueue_configuration_reads(Eui64 const& target, DescriptorConfiguration const& cfg)
    -> EntityDescriptorCounts
{
    EntityDescriptorCounts counts{};
    // One budget for the whole configuration: the per-type limit alone let
    // one CONFIGURATION enqueue 108 x 60000 reads (and as many set inserts)
    // synchronously inside a single response callback. What the counts leave
    // of it is for the descriptors their owners name
    // (enqueue_owned_descriptor_reads).
    entities_[target].read_budget = limits_.descriptors_per_configuration;
    // Walk the descriptor_counts table in declaration order, enqueueing
    // a READ_DESCRIPTOR for every (type, index) the entity advertises.
    // The unified queue dedupes against EntityRecord::requested_descriptors.
    for (auto const& entry : cfg.used_descriptor_counts()) {
        auto const entry_type = entry.descriptor_type.get();
        note_stream_counts(counts, entry_type, entry.count.get());
        auto const read_count = reads_kept(target, entry_type, entry.count.get());
        for (uint16_t idx = 0; idx < read_count; ++idx) {
            enqueue_descriptor_read(target, entry_type, idx);
            if ((entry_type == DESCRIPTOR_STREAM_INPUT) || (entry_type == DESCRIPTOR_STREAM_OUTPUT)) {
                enqueue_stream_format_query(target, entry_type, idx);
            }
        }
    }
    return counts;
}

void ControllerSimple::handle_configuration_descriptor_response(Eui64 const& target, std::span<uint8_t const> desc_payload)
{
    if (desc_payload.size() < DescriptorConfiguration::LENGTH) {
        return;
    }
    // Use span_load_padded (not span_load) because DescriptorConfiguration
    // contains a max-sized inline descriptor_counts array and sizeof is
    // larger than the wire payload. span_load_padded copies up to
    // min(src.size(), sizeof(T)) and zero-fills the rest, so both the
    // fixed header and the populated trailer entries land in the struct.
    DescriptorConfiguration cfg{};
    span_load_padded(cfg, desc_payload);
    entities_[target].descriptor_counts = enqueue_configuration_reads(target, cfg);
}

/// Resolve a stream name from cached STRINGS payload data.
static void resolve_stream_name_from_cache(
    std::vector<std::string>& vec, uint16_t desc_index, std::vector<uint8_t> const& cached_payload, uint8_t string_offset)
{
    if (cached_payload.size() < DescriptorStrings::LENGTH) {
        return;
    }
    DescriptorStrings sd{};
    span_load(sd, make_const_span(cached_payload).first<DescriptorStrings::LENGTH>());
    auto const sa = sd.as_string_array();
    if (string_offset >= sa.size()) {  // parity with handle_strings_descriptor_response
        return;
    }
    std::string resolved{sa[string_offset]->as_string_view()};
    if (!resolved.empty()) {
        if (vec.size() <= desc_index) {
            vec.resize(static_cast<size_t>(desc_index) + 1);
        }
        vec[desc_index] = std::move(resolved);
    }
}

auto ControllerSimple::stream_names_grown(EntityRecord& rec, uint16_t const desc_type, uint16_t const idx)
    -> std::vector<std::string>&
{
    auto& vec = (desc_type == DESCRIPTOR_STREAM_OUTPUT) ? rec.talker_stream_names : rec.listener_stream_names;
    if (vec.size() <= idx) {
        vec.resize(static_cast<size_t>(idx) + 1);
    }
    return vec;
}

namespace {

/// Add @p waiter to the streams waiting for one STRINGS descriptor, unless
/// that stream is waiting already.
void add_strings_waiter(std::vector<ControllerSimple::StringsWaiter>& waiters, ControllerSimple::StringsWaiter const& waiter)
{
    bool const already_waiting = std::any_of(waiters.begin(), waiters.end(), [&](auto const& w) {
        return (w.stream_desc_type == waiter.stream_desc_type) && (w.stream_index == waiter.stream_index);
    });
    if (!already_waiting) {
        waiters.push_back(waiter);
    }
}

/// The string at @p offset of a STRINGS descriptor's array; empty when the
/// array has no such string.
template <typename StringArray>
auto string_at(StringArray const& strings, size_t const offset) -> std::string
{
    if (offset >= strings.size()) {
        return {};
    }
    return std::string{strings[offset]->as_string_view()};
}

}  // namespace

void ControllerSimple::name_stream_from_localized(
    Eui64 const& target, uint16_t const desc_type, uint16_t const desc_index, uint16_t const localized_description)
{
    auto const loc_ref = parse_localized_description(localized_description);
    if (!loc_ref) {
        return;
    }

    auto const key = std::make_pair(target, loc_ref->strings_descriptor_index);

    // Try the cache first — STRINGS may have been read already by the
    // CONFIGURATION-driven full crawl, in which case the response handler
    // would have nothing to fire and the data would be stranded.
    if (auto cit = strings_cache_.find(key); cit != strings_cache_.end()) {
        auto& vec = stream_names_grown(entities_[target], desc_type, desc_index);
        resolve_stream_name_from_cache(vec, desc_index, cit->second, loc_ref->string_offset);
        return;
    }

    add_strings_waiter(
        strings_waiters_[key],
        StringsWaiter{.stream_desc_type = desc_type, .stream_index = desc_index, .string_offset = loc_ref->string_offset});

    // Enqueue the STRINGS descriptor read on the unified queue.
    enqueue_descriptor_read(target, DESCRIPTOR_STRINGS, loc_ref->strings_descriptor_index);
}

void ControllerSimple::handle_stream_descriptor_response(
    Eui64 target, uint8_t status, uint16_t desc_type, uint16_t desc_index, std::span<uint8_t const> desc_payload)
{
    auto& vec = stream_names_grown(entities_[target], desc_type, desc_index);

    if ((status != AEM_STATUS_SUCCESS) || (desc_payload.size() < DescriptorStream::MINIMUM_LENGTH)) {
        if (status != AEM_STATUS_SUCCESS) {
            vec[desc_index] = std::format("({})", aem_status_name(status));
        }
        return;
    }

    // DescriptorStream now has an inline stream_formats trailer, so
    // sizeof() is much larger than the on-wire payload. span_load_padded
    // copies up to sizeof(T) and zero-fills the rest — safe regardless
    // of whether the wire carries a 132 (2013) or 138 (2016+) header or
    // any number of trailing format entries.
    DescriptorStream desc{};
    span_load_padded(desc, desc_payload);

    if (std::string name{desc.object_name.as_string_view()}; !name.empty()) {
        vec[desc_index] = std::move(name);
        return;
    }

    // object_name is empty — try the localized_description fallback.
    name_stream_from_localized(target, desc_type, desc_index, desc.localized_description.get());
}

auto ControllerSimple::take_strings_waiters(std::pair<ieee::Eui64, uint16_t> const& key) -> std::vector<StringsWaiter>
{
    std::vector<StringsWaiter> waiters;
    if (auto it = strings_waiters_.find(key); it != strings_waiters_.end()) {
        waiters = std::move(it->second);
        strings_waiters_.erase(it);
    }
    return waiters;
}

void ControllerSimple::name_waiting_streams(
    Eui64 const& target, std::vector<StringsWaiter> const& waiters, DescriptorStrings const& strings_desc)
{
    auto const string_array = strings_desc.as_string_array();

    for (auto const& w : waiters) {
        std::string resolved = string_at(string_array, w.string_offset);
        if (!resolved.empty()) {
            stream_names_grown(entities_[target], w.stream_desc_type, w.stream_index)[w.stream_index] = std::move(resolved);
        }
    }
}

void ControllerSimple::handle_strings_descriptor_response(
    Eui64 target, uint8_t status, uint16_t strings_desc_idx, std::span<uint8_t const> desc_payload)
{
    if ((status != AEM_STATUS_SUCCESS) || (desc_payload.size() < DescriptorStrings::LENGTH)) {
        return;
    }

    DescriptorStrings strings_desc{};
    span_load(strings_desc, desc_payload);

    // Cache the parsed payload first so any stream descriptor that arrives
    // LATER (the new normal under the unified crawl) can resolve from it.
    auto const key = std::make_pair(target, strings_desc_idx);
    strings_cache_[key].assign(desc_payload.begin(), desc_payload.begin() + DescriptorStrings::LENGTH);

    name_waiting_streams(target, take_strings_waiters(key), strings_desc);
}

namespace {

/// The (descriptor_type, descriptor_index) a GET_STREAM_FORMAT command asked
/// about, from the request payload, or nullopt if it is too short to say.
auto requested_stream_key(std::span<uint8_t const> sent_payload) -> std::optional<std::pair<uint16_t, uint16_t>>
{
    if (sent_payload.size() < AemGetStreamFormatCommandPayload::LENGTH) {
        return std::nullopt;
    }
    AemGetStreamFormatCommandPayload sent_cmd{};
    span_load(sent_cmd, sent_payload.subspan(0, AemGetStreamFormatCommandPayload::LENGTH));
    return std::pair{sent_cmd.descriptor_type.get(), sent_cmd.descriptor_index.get()};
}

/// The text shown for a stream's format: the format on success, the status
/// name in parentheses on an error, nothing if a SUCCESS response is short.
auto stream_format_text(uint8_t status, std::span<uint8_t const> data) -> std::string
{
    if (status != AEM_STATUS_SUCCESS) {
        return std::format("({})", aem_status_name(status));
    }
    if (data.size() < AemStreamFormatPayload::LENGTH) {
        return {};
    }
    AemStreamFormatPayload resp{};
    span_load(resp, data.subspan(0, AemStreamFormatPayload::LENGTH));
    return avtp::stream_format_to_string(std::bit_cast<ieee::octlet_t>(resp.stream_format).get());
}

}  // namespace

void ControllerSimple::handle_get_stream_format_response(
    Eui64 target, uint8_t status, std::span<uint8_t const> sent_payload, std::span<uint8_t const> data)
{
    // Keyed on the REQUEST's descriptor_type/index, not the response's echo:
    // entities zero the echoed fields on an error, which left the pending
    // query uncleared (re-sent every retry period for ever) and put the
    // error text in slot 0 of the wrong list.
    auto const requested = requested_stream_key(sent_payload);
    if (!requested) {
        return;
    }
    auto const [desc_type, idx] = *requested;
    // A text is kept for the streams within the limit, and for an entity that
    // has a record.
    if ((idx < limits_.streams_per_entity) && (find_entity(target) != nullptr)) {
        stream_format_slot(entities_[target], desc_type, idx) = stream_format_text(status, data);
    }
    clear_pending_format_query(target, desc_type, idx);
}

auto ControllerSimple::stream_format_slot(EntityRecord& rec, uint16_t const desc_type, uint16_t const idx) -> std::string&
{
    auto& vec = (desc_type == DESCRIPTOR_STREAM_OUTPUT) ? rec.talker_formats : rec.listener_formats;
    if (vec.size() <= idx) {
        vec.resize(static_cast<size_t>(idx) + 1);
    }
    return vec[idx];
}

void ControllerSimple::clear_pending_format_query(Eui64 const& target, uint16_t desc_type, uint16_t idx)
{
    auto it = std::remove_if(stream_format_queries_.begin(), stream_format_queries_.end(), [&](auto const& q) {
        return (q.target == target) && (q.desc_type == desc_type) && (q.desc_index == idx);
    });
    stream_format_queries_.erase(it, stream_format_queries_.end());
}

void ControllerSimple::enqueue_stream_format_query(Eui64 const& target, uint16_t desc_type, uint16_t desc_index)
{
    bool const already = std::any_of(stream_format_queries_.begin(), stream_format_queries_.end(), [&](auto const& r) {
        return (r.target == target) && (r.desc_type == desc_type) && (r.desc_index == desc_index);
    });
    if (!already) {
        stream_format_queries_.push_back(
            PendingStreamFormatQuery{.target = target, .desc_type = desc_type, .desc_index = desc_index, .last_sent_ns = 0});
    }
}

auto ControllerSimple::enqueue_descriptor_read(Eui64 const& target, uint16_t desc_type, uint16_t desc_index) -> bool
{
    // Dedupe against the per-entity already-requested set.
    auto& seen = record_of(target).requested_descriptors;
    if (!seen.insert(std::make_pair(desc_type, desc_index)).second) {
        return false;  // already requested (in queue, in flight, or already received)
    }
    descriptor_read_queue_.push_back(
        PendingDescriptorRead{.target = target, .descriptor_type = desc_type, .descriptor_index = desc_index, .last_sent_ns = 0});
    return true;
}

void ControllerSimple::clear_descriptor_read(Eui64 const& target, uint16_t desc_type, uint16_t desc_index)
{
    auto it = std::remove_if(descriptor_read_queue_.begin(), descriptor_read_queue_.end(), [&](auto const& q) {
        return (q.target == target) && (q.descriptor_type == desc_type) && (q.descriptor_index == desc_index);
    });
    descriptor_read_queue_.erase(it, descriptor_read_queue_.end());
}

namespace {

/// The first request at or after @p cursor, going round the queue, that was
/// never sent or was last sent @p retry_ns or longer ago. Nothing when the
/// queue is empty or every request is inside its retry window.
template <typename Queue>
auto next_due(Queue const& queue, size_t const cursor, int64_t const now_ns, int64_t const retry_ns) -> std::optional<size_t>
{
    size_t const n = queue.size();
    for (size_t step = 0; step < n; ++step) {
        size_t const i = (cursor + step) % n;
        bool const inside_retry_window = (queue[i].last_sent_ns != 0) && ((now_ns - queue[i].last_sent_ns) < retry_ns);
        if (!inside_retry_window) {
            return i;
        }
    }
    return std::nullopt;
}

/// The payload of a GET_STREAM_FORMAT command for one stream descriptor.
auto get_stream_format_payload(uint16_t const desc_type, uint16_t const desc_index)
    -> std::array<uint8_t, AemGetStreamFormatCommandPayload::LENGTH>
{
    AemGetStreamFormatCommandPayload cmd_payload{};
    cmd_payload.descriptor_type = ieee::doublet_t{desc_type};
    cmd_payload.descriptor_index = ieee::doublet_t{desc_index};
    std::array<uint8_t, AemGetStreamFormatCommandPayload::LENGTH> payload_bytes{};
    span_store(std::span{payload_bytes}, cmd_payload);
    return payload_bytes;
}

}  // namespace

void ControllerSimple::send_descriptor_read_at(size_t const i, int64_t const now_ns)
{
    auto& req = descriptor_read_queue_[i];
    service_->read_descriptor(req.target, req.descriptor_type, req.descriptor_index);
    req.last_sent_ns = now_ns;
    descriptor_read_cursor_ = i + 1;
}

void ControllerSimple::send_next_descriptor_read(int64_t now_ns)
{
    // Fill the AEM inflight window each tick, up to the slots kept for a
    // user's commands (COMMAND_HEADROOM). The controller's
    // inflight table is bounded by AemControllerContext::MAX_INFLIGHT (8);
    // issuing a command with no slot free would put an untracked packet on
    // the wire whose response is silently dropped, stranding the queued
    // read — so each send is gated on a free slot. One send per tick was
    // fine at GALAXY scale (~1k descriptors) but makes a jumbo entity
    // (55k+ CONTROLs on the nadia-CP proxy) take tens of minutes; keeping
    // the window full turns that into a couple of minutes.
    while (service_->aem_inflight_count() < BACKGROUND_INFLIGHT) {
        auto const due = next_due(descriptor_read_queue_, descriptor_read_cursor_, now_ns, STREAM_QUERY_RETRY_NS);
        if (!due) {
            return;  // nothing is pending, or everything pending is inside its retry window
        }
        send_descriptor_read_at(*due, now_ns);
    }
}

void ControllerSimple::send_stream_format_query_at(size_t const i, int64_t const now_ns)
{
    auto& req = stream_format_queries_[i];
    service_->send_aem_command(req.target, AEM_COMMAND_GET_STREAM_FORMAT, get_stream_format_payload(req.desc_type, req.desc_index));
    req.last_sent_ns = now_ns;
    stream_format_cursor_ = i + 1;
}

void ControllerSimple::send_next_stream_format_query(int64_t now_ns)
{
    // Throttle against AEM inflight tracker — see send_next_descriptor_read.
    if (service_->aem_inflight_count() >= BACKGROUND_INFLIGHT) {
        return;
    }
    auto const due = next_due(stream_format_queries_, stream_format_cursor_, now_ns, STREAM_QUERY_RETRY_NS);
    if (!due) {
        return;
    }
    send_stream_format_query_at(*due, now_ns);
}

}  // namespace statusbar::atdecc_tools
