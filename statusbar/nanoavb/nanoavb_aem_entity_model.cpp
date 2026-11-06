// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/nanoavb/nanoavb_aem_entity_model.hpp"

#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_utf8.hpp"
#include "statusbar/buffer/span_utils.hpp"

#include <algorithm>
#include <array>
#include <cstring>
#include <optional>

namespace statusbar::nanoavb {

using atdecc::AEM_STATUS_BAD_ARGUMENTS;
using atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR;
using atdecc::AEM_STATUS_SUCCESS;
using atdecc::aem::doublet_t;
using namespace atdecc::aem;

namespace {

/// Per-type dispatch wrapper signature.
///
/// Each wrapper materializes a stack-local descriptor struct, optionally
/// preloads it from the DescriptorStorage blob via span_load_padded,
/// calls the handler, and writes wire_size() bytes to `out` via
/// span_store_wire. Returns the number of bytes written, 0 on any failure.
using GetWireFn = size_t (*)(
    AemEntityHandler& handler, DescriptorRef ref, uint32_t symbol, DescriptorStorage const* storage, std::span<uint8_t> out);

/// @p desc as READ_DESCRIPTOR serves it, into @p out: its trailer count clamped and the offsets into the trailer
/// placed first. Returns the octets written, 0 when @p out is too small.
template <typename T>
auto store_served_descriptor(T& desc, std::span<uint8_t> out) -> size_t
{
    // A variable-length descriptor's trailer count (formats, sampling rates,
    // descriptor_counts, ...) is loaded straight from the on-disk .aem blob and
    // may be corrupt, or larger than this (possibly older) build's struct can
    // hold because a future standard grew the descriptor. Clamp it to the struct
    // capacity so we serve a VALID, truncated descriptor (keep what fits, ignore
    // the excess) instead of over-reading the struct in span_store_wire below --
    // the same graceful clamping the receive/parse side already does via used_*().
    if constexpr (requires { desc.clamp_trailer_count(); }) {
        desc.clamp_trailer_count();
    }
    // An offset into the trailer follows the count served (a STREAM descriptor's redundant_offset).
    if constexpr (requires { desc.place_redundant_offset(); }) {
        desc.place_redundant_offset();
    }
    auto const n = desc.wire_size();
    if (out.size() < n) {
        return 0;
    }
    span_store_wire(out, desc);
    return n;
}

/// Template dispatch wrapper. The caller instantiates one specialization
/// per (descriptor C++ struct type, handler method) pair; the dispatch
/// table stores the resulting function pointer.
///
/// Notes on preloading: span_load_padded zero-fills any bytes beyond the
/// source blob's length and copies up to sizeof(T). For variable-length
/// descriptors whose inline trailer was built into the struct during
/// Phase 2, this correctly populates BOTH the fixed header and any
/// populated trailer entries. For fixed descriptors the preload
/// is just a plain sizeof(T) copy.
template <typename T, auto HandlerMethod>
auto dispatch_fixed(
    AemEntityHandler& handler, DescriptorRef ref, uint32_t symbol, DescriptorStorage const* storage, std::span<uint8_t> out)
    -> size_t
{
    T desc{};

    // Preload the static fields from the DescriptorStorage blob if one
    // is attached and the (config, type, index) triple is present.
    if (storage != nullptr) {
        auto blob_result = storage->get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if (blob_result.has_value()) {
            span_load_padded(desc, *blob_result);
        }
    }

    // Ensure the descriptor_type field reflects the requested variant
    // (for paired descriptors like STREAM_INPUT / STREAM_OUTPUT, the
    // handler sees the same C++ struct but different wire-type codes).
    desc.descriptor_type = ref.descriptor_type;
    desc.descriptor_index = ref.descriptor_index;

    // Delegate to the handler for dynamic fields.
    if (!(handler.*HandlerMethod)(DescriptorId{.ref = ref, .symbol = symbol}, desc)) {
        return 0;
    }
    return store_served_descriptor(desc, out);
}

/// Like dispatch_fixed, but for descriptors whose variable trailer is not
/// modeled inline in the wire struct (MATRIX's values trailer,
/// MATRIX_SIGNAL's signals list — see their wire_size() notes): the fixed
/// part goes through the struct and the handler exactly as dispatch_fixed,
/// then the blob's authored trailer bytes beyond the struct are appended
/// verbatim, so READ_DESCRIPTOR serves the full authored descriptor
/// instead of silently truncating it at the fixed length.
template <typename T, auto HandlerMethod>
auto dispatch_fixed_with_raw_trailer(
    AemEntityHandler& handler, DescriptorRef ref, uint32_t symbol, DescriptorStorage const* storage, std::span<uint8_t> out)
    -> size_t
{
    T desc{};
    std::span<uint8_t const> trailer{};
    if (storage != nullptr) {
        auto blob_result = storage->get_descriptor(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
        if (blob_result.has_value()) {
            span_load_padded(desc, *blob_result);
            if (blob_result->size() > T::LENGTH) {
                trailer = blob_result->subspan(T::LENGTH);
            }
        }
    }
    desc.descriptor_type = ref.descriptor_type;
    desc.descriptor_index = ref.descriptor_index;
    if (!(handler.*HandlerMethod)(DescriptorId{.ref = ref, .symbol = symbol}, desc)) {
        return 0;
    }
    auto const n = T::LENGTH + trailer.size();
    if (out.size() < n) {
        return 0;
    }
    span_store_wire(out.first(T::LENGTH), desc);
    std::copy(trailer.begin(), trailer.end(), out.begin() + long(T::LENGTH));
    return n;
}

/// Dispatch table size. AEM descriptor_type codes occupy 0x0000..~0x0027
/// in IEEE 1722.1, plus the 2016/2021 extensions. 0x80 leaves plenty of
/// headroom without bloating the table.
constexpr size_t DISPATCH_TABLE_SIZE = 0x80;

/// Build the get-descriptor dispatch table at compile time. Each entry
/// routes a specific DESCRIPTOR_* code to the appropriate
/// dispatch_fixed<T, &AemEntityHandler::on_get_X> instantiation.
///
/// Input/output pairs (STREAM_INPUT/OUTPUT, JACK_INPUT/OUTPUT, etc.)
/// point to the SAME handler method but different table slots, so the
/// handler branches on ref.descriptor_type to distinguish direction.
[[nodiscard]] constexpr auto build_get_dispatch_table() -> std::array<GetWireFn, DISPATCH_TABLE_SIZE>
{  // NOLINT(statusbar-block-statements) a dispatch table by descriptor type; pre-dates the gate
    std::array<GetWireFn, DISPATCH_TABLE_SIZE> table{};

    table[DESCRIPTOR_ENTITY] = &dispatch_fixed<DescriptorEntity, &AemEntityHandler::on_get_entity>;
    table[DESCRIPTOR_CONFIGURATION] = &dispatch_fixed<DescriptorConfiguration, &AemEntityHandler::on_get_configuration>;
    table[DESCRIPTOR_AUDIO_UNIT] = &dispatch_fixed<DescriptorAudioUnit, &AemEntityHandler::on_get_audio_unit>;
    table[DESCRIPTOR_VIDEO_UNIT] = &dispatch_fixed<DescriptorVideoUnit, &AemEntityHandler::on_get_video_unit>;
    table[DESCRIPTOR_SENSOR_UNIT] = &dispatch_fixed<DescriptorSensorUnit, &AemEntityHandler::on_get_sensor_unit>;
    table[DESCRIPTOR_STREAM_INPUT] = &dispatch_fixed<DescriptorStream, &AemEntityHandler::on_get_stream>;
    table[DESCRIPTOR_STREAM_OUTPUT] = &dispatch_fixed<DescriptorStream, &AemEntityHandler::on_get_stream>;
    table[DESCRIPTOR_JACK_INPUT] = &dispatch_fixed<DescriptorJack, &AemEntityHandler::on_get_jack>;
    table[DESCRIPTOR_JACK_OUTPUT] = &dispatch_fixed<DescriptorJack, &AemEntityHandler::on_get_jack>;
    table[DESCRIPTOR_AVB_INTERFACE] = &dispatch_fixed<DescriptorAvbInterface, &AemEntityHandler::on_get_avb_interface>;
    table[DESCRIPTOR_CLOCK_SOURCE] = &dispatch_fixed<DescriptorClockSource, &AemEntityHandler::on_get_clock_source>;
    table[DESCRIPTOR_MEMORY_OBJECT] = &dispatch_fixed<DescriptorMemoryObject, &AemEntityHandler::on_get_memory_object>;
    table[DESCRIPTOR_LOCALE] = &dispatch_fixed<DescriptorLocale, &AemEntityHandler::on_get_locale>;
    table[DESCRIPTOR_STRINGS] = &dispatch_fixed<DescriptorStrings, &AemEntityHandler::on_get_strings>;
    table[DESCRIPTOR_STREAM_PORT_INPUT] = &dispatch_fixed<DescriptorStreamPort, &AemEntityHandler::on_get_stream_port>;
    table[DESCRIPTOR_STREAM_PORT_OUTPUT] = &dispatch_fixed<DescriptorStreamPort, &AemEntityHandler::on_get_stream_port>;
    table[DESCRIPTOR_EXTERNAL_PORT_INPUT] = &dispatch_fixed<DescriptorExternalPort, &AemEntityHandler::on_get_external_port>;
    table[DESCRIPTOR_EXTERNAL_PORT_OUTPUT] = &dispatch_fixed<DescriptorExternalPort, &AemEntityHandler::on_get_external_port>;
    table[DESCRIPTOR_INTERNAL_PORT_INPUT] = &dispatch_fixed<DescriptorInternalPort, &AemEntityHandler::on_get_internal_port>;
    table[DESCRIPTOR_INTERNAL_PORT_OUTPUT] = &dispatch_fixed<DescriptorInternalPort, &AemEntityHandler::on_get_internal_port>;
    table[DESCRIPTOR_AUDIO_CLUSTER] = &dispatch_fixed<DescriptorAudioCluster, &AemEntityHandler::on_get_audio_cluster>;
    table[DESCRIPTOR_VIDEO_CLUSTER] = &dispatch_fixed<DescriptorVideoCluster, &AemEntityHandler::on_get_video_cluster>;
    table[DESCRIPTOR_SENSOR_CLUSTER] = &dispatch_fixed<DescriptorSensorCluster, &AemEntityHandler::on_get_sensor_cluster>;
    table[DESCRIPTOR_AUDIO_MAP] = &dispatch_fixed<DescriptorAudioMap, &AemEntityHandler::on_get_audio_map>;
    table[DESCRIPTOR_VIDEO_MAP] = &dispatch_fixed<DescriptorVideoMap, &AemEntityHandler::on_get_video_map>;
    table[DESCRIPTOR_SENSOR_MAP] = &dispatch_fixed<DescriptorSensorMap, &AemEntityHandler::on_get_sensor_map>;
    table[DESCRIPTOR_CONTROL] = &dispatch_fixed<DescriptorControl, &AemEntityHandler::on_get_control>;
    // SIGNAL_SELECTOR's sources list is a trailer wire_size() does not model
    // inline (like MATRIX / MATRIX_SIGNAL): serve the authored trailer
    // verbatim or READ_DESCRIPTOR truncates the source list away.
    table[DESCRIPTOR_SIGNAL_SELECTOR] =
        &dispatch_fixed_with_raw_trailer<DescriptorSignalSelector, &AemEntityHandler::on_get_signal_selector>;
    table[DESCRIPTOR_MIXER] = &dispatch_fixed<DescriptorMixer, &AemEntityHandler::on_get_mixer>;
    table[DESCRIPTOR_MATRIX] = &dispatch_fixed_with_raw_trailer<DescriptorMatrix, &AemEntityHandler::on_get_matrix>;
    table[DESCRIPTOR_MATRIX_SIGNAL] =
        &dispatch_fixed_with_raw_trailer<DescriptorMatrixSignal, &AemEntityHandler::on_get_matrix_signal>;
    table[DESCRIPTOR_SIGNAL_SPLITTER] = &dispatch_fixed<DescriptorSignalSplitter, &AemEntityHandler::on_get_signal_splitter>;
    table[DESCRIPTOR_SIGNAL_COMBINER] = &dispatch_fixed<DescriptorSignalCombiner, &AemEntityHandler::on_get_signal_combiner>;
    table[DESCRIPTOR_SIGNAL_DEMULTIPLEXER] =
        &dispatch_fixed<DescriptorSignalDemultiplexer, &AemEntityHandler::on_get_signal_demultiplexer>;
    table[DESCRIPTOR_SIGNAL_MULTIPLEXER] =
        &dispatch_fixed<DescriptorSignalMultiplexer, &AemEntityHandler::on_get_signal_multiplexer>;
    table[DESCRIPTOR_SIGNAL_TRANSCODER] = &dispatch_fixed<DescriptorSignalTranscoder, &AemEntityHandler::on_get_signal_transcoder>;
    table[DESCRIPTOR_CLOCK_DOMAIN] = &dispatch_fixed<DescriptorClockDomain, &AemEntityHandler::on_get_clock_domain>;
    table[DESCRIPTOR_CONTROL_BLOCK] = &dispatch_fixed<DescriptorControlBlock, &AemEntityHandler::on_get_control_block>;
    // TIMING's ptp_instances list is a trailer wire_size() does not model
    // inline either: without it a controller reads number_of_ptp_instances
    // entries past the end (la_avdecc: "Incorrect payload size").
    table[DESCRIPTOR_TIMING] = &dispatch_fixed_with_raw_trailer<DescriptorTiming, &AemEntityHandler::on_get_timing>;
    table[DESCRIPTOR_PTP_INSTANCE] = &dispatch_fixed<DescriptorPtpInstance, &AemEntityHandler::on_get_ptp_instance>;
    table[DESCRIPTOR_PTP_PORT] = &dispatch_fixed<DescriptorPtpPort, &AemEntityHandler::on_get_ptp_port>;

    return table;
}

constexpr auto GET_DISPATCH_TABLE = build_get_dispatch_table();

/// GET_NAME / SET_NAME response body size per IEEE 1722.1 Clause 7.4.18.1:
///   descriptor_type:2 + descriptor_index:2 + name_index:2 + configuration_index:2 + name:64 = 72
constexpr size_t NAME_RESPONSE_SIZE = 72;
constexpr size_t NAME_HEADER_SIZE = 8;
static_assert(NAME_RESPONSE_SIZE == NAME_HEADER_SIZE + AtdeccString::LENGTH);

/// The whole SET_NAME command body @p command_body via the wire struct; nullopt when it is short
/// or its name is not the well-formed UTF-8 an ATDECC string is (RFC 3629 Section 4).
[[nodiscard]] auto set_name_payload(std::span<uint8_t const> const command_body) -> std::optional<atdecc::aem::AemNamePayload>
{
    if (command_body.size() < NAME_RESPONSE_SIZE) {
        return std::nullopt;
    }
    atdecc::aem::AemNamePayload payload{};
    span_load(payload, command_body);
    std::string_view const octets{payload.name.data(), payload.name.size()};
    return atdecc::utf8_well_formed(octets.substr(0, octets.find('\0'))) ? std::optional{payload} : std::nullopt;
}

}  // namespace

auto AemEntityModel::symbol_for(DescriptorRef ref) const -> uint32_t
{
    // Resolve the symbol from this model's own attached storage if it has one,
    // otherwise from the handler's backing storage (DescriptorStorageHandler and
    // friends). This lets symbols resolve through the normal command path even when
    // the per-command AemEntityModel is built handler-only (the usual case).
    DescriptorStorage const* const store = storage_ ? &*storage_ : handler_->descriptor_storage();
    if (store == nullptr) {
        return 0;
    }
    auto result = store->get_symbol(ref.configuration_index, ref.descriptor_type, ref.descriptor_index);
    if (!result) {
        return 0;
    }
    return *result;
}

auto AemEntityModel::get_descriptor_for_wire(DescriptorRef ref, std::span<uint8_t> out) const -> size_t
{
    if (ref.descriptor_type >= GET_DISPATCH_TABLE.size()) {
        return 0;
    }
    auto const fn = GET_DISPATCH_TABLE[ref.descriptor_type];
    if (fn == nullptr) {
        return 0;
    }
    return fn(*handler_, ref, symbol_for(ref), static_store(), out);
}

auto AemEntityModel::get_name_for_wire(NameRef ref, std::span<uint8_t> out) const -> size_t
{
    if (out.size() < NAME_RESPONSE_SIZE) {
        return 0;
    }

    auto name_opt =
        handler_->on_get_name(DescriptorId{.ref = ref.descriptor, .symbol = symbol_for(ref.descriptor)}, ref.name_index);
    if (!name_opt) {
        return 0;
    }

    // Serialize the GET_NAME response body via the wire struct.
    atdecc::aem::AemNamePayload payload{
        .descriptor_type = ref.descriptor.descriptor_type,
        .descriptor_index = ref.descriptor.descriptor_index,
        .name_index = ref.name_index,
        .configuration_index = ref.descriptor.configuration_index};
    span_copy(make_span(payload.name), make_const_span(name_opt->value));
    span_store(out, payload);
    return NAME_RESPONSE_SIZE;
}

namespace {

/// The whole SET_NAME command body @p command_body via the wire struct; nullopt when short or when the
/// name is not the well-formed UTF-8 an ATDECC string is.
[[nodiscard]] auto set_name_payload(std::span<uint8_t const> const command_body) -> std::optional<atdecc::aem::AemNamePayload>
{
    if (command_body.size() < NAME_RESPONSE_SIZE) {
        return std::nullopt;
    }
    atdecc::aem::AemNamePayload payload{};
    span_load(payload, command_body);
    if (!atdecc::utf8_well_formed(atdecc::atdecc_string_text(payload.name))) {
        return std::nullopt;
    }
    return payload;
}

}  // namespace

auto AemEntityModel::apply_set_name(std::span<uint8_t const> command_body) -> uint8_t
{
    auto const payload = set_name_payload(command_body);
    if (!payload) {
        return AEM_STATUS_BAD_ARGUMENTS;
    }
    NameRef const ref{
        .descriptor =
            DescriptorRef{
                .configuration_index = payload->configuration_index.get(),
                .descriptor_type = payload->descriptor_type.get(),
                .descriptor_index = payload->descriptor_index.get()},
        .name_index = payload->name_index.get()};

    AtdeccString name{};
    span_copy(make_span(name.value), make_const_span(payload->name));

    return handler_->on_set_name(DescriptorId{.ref = ref.descriptor, .symbol = symbol_for(ref.descriptor)}, ref.name_index, name);
}

auto AemEntityModel::apply_set_descriptor_value(
    uint16_t const command_type, std::span<uint8_t const> command_body, std::span<uint8_t> out) -> SetValueResult
{
    // Command body: descriptor_type(2) + descriptor_index(2) + value bytes.
    if (command_body.size() < 4) {
        return {.status = AEM_STATUS_BAD_ARGUMENTS, .size = 0};
    }
    doublet_t dtype{};
    doublet_t dindex{};
    span_load(dtype, command_body.subspan(0, 2));
    span_load(dindex, command_body.subspan(2, 2));
    DescriptorRef const ref{
        .configuration_index = configuration_, .descriptor_type = dtype.get(), .descriptor_index = dindex.get()};

    auto const status = handler_->on_set_descriptor_value(
        command_type, DescriptorId{.ref = ref, .symbol = symbol_for(ref)}, command_body.subspan(4));

    // AECP echoes the SET command (descriptor_type/index + value) as the response body.
    size_t size = 0;
    if (out.size() >= command_body.size()) {
        span_copy(out, command_body);
        size = command_body.size();
    }
    return {.status = status, .size = size};
}

auto AemEntityModel::get_descriptor_value_for_wire(
    uint16_t const command_type, std::span<uint8_t const> command_body, std::span<uint8_t> out) const -> size_t
{
    // Command body: descriptor_type(2) + descriptor_index(2). Response echoes those,
    // then the handler's current value bytes.
    if (command_body.size() < 4 || out.size() < 4) {
        return 0;
    }
    doublet_t dtype{};
    doublet_t dindex{};
    span_load(dtype, command_body.subspan(0, 2));
    span_load(dindex, command_body.subspan(2, 2));
    DescriptorRef const ref{
        .configuration_index = configuration_, .descriptor_type = dtype.get(), .descriptor_index = dindex.get()};

    span_copy(out.first(4), command_body.first(4));
    auto const n = handler_->on_get_descriptor_value(
        command_type, DescriptorId{.ref = ref, .symbol = symbol_for(ref)}, command_body.subspan(4), out.subspan(4));
    if (n == 0) {
        return 0;  // no such descriptor / not implemented
    }
    return 4 + n;
}

}  // namespace statusbar::nanoavb
