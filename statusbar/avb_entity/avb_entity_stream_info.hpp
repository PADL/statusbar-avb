#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Shared AEM GET_STREAM_INFO / GET_COUNTERS fills for kit entities
/// (refactor phase A — extracted from AvbEntityAudioIO /
/// AvbEntityToneGenerator, which carried line-for-line copies). Each
/// entity's aem_handler callback delegates here; the entity keeps only
/// what is genuinely per-entity (which descriptor types it serves).

#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/avb_entity/avb_entity_host.hpp"
#include "statusbar/avb_entity/avb_entity_stream_counters.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/nanoavb/nanoavb_entity_profile.hpp"
#include "statusbar/srp/srp_msrp.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace statusbar::avb_entity {

/// IEEE 1722.1-2021 Table 7-158: the STREAM_OUTPUT FRAMES_TX counter is bit 7
/// of counters_valid (bits 0-6: STREAM_START, STREAM_STOP, STREAM_INTERRUPTED,
/// MEDIA_RESET, TIMESTAMP_UNCERTAIN, TIMESTAMP_VALID, TIMESTAMP_NOT_VALID).
inline constexpr unsigned stream_output_frames_tx_bit = 7;
/// The other STREAM_OUTPUT counters a talker counts, by bit (Table 7-158;
/// Milan v1.3 Table 5.14 has the same).
inline constexpr unsigned stream_output_stream_start_bit = 0;
inline constexpr unsigned stream_output_stream_stop_bit = 1;
inline constexpr unsigned stream_output_media_reset_bit = 3;
inline constexpr unsigned stream_output_timestamp_uncertain_bit = 4;
/// Where a Milan STREAM_OUTPUT reports signal presence (Milan v1.3 Section 5.3.7.7.1):
/// ENTITY_SPECIFIC_9 for channels 0-31, ENTITY_SPECIFIC_10 for 32-59.
inline constexpr unsigned stream_output_signal_presence_0_31_bit = 23;
inline constexpr unsigned stream_output_signal_presence_32_59_bit = 22;

/// What GET_STREAM_INFO reports of a talker stream beyond its ACMP identity:
/// the entity's profile and the stream's MSRP and Milan state.
struct TalkerStreamStatus
{
    bool milan{true};
    /// The response form, which gives msrp_accumulated_latency its meaning.
    atdecc::aem::StreamInfoLayout layout{atdecc::aem::StreamInfoLayout::milan_v1_2};
    /// Declaring its Talker Advertise.
    bool declaring{false};
    /// The Listener declaration registered for it (Ignore: none).
    srp::msrp::ListenerDeclaration listener{srp::msrp::ListenerDeclaration::Ignore};
    /// Milan v1.2 Section 5.4.2.10.2: an output's msrp_accumulated_latency is
    /// its presentation time offset.
    uint32_t presentation_offset_ns{2'000'000};
    /// The AccumulatedLatency its Talker Advertise declares, ns: the IEEE 1722.1-2021
    /// layout's msrp_accumulated_latency (Milan v1.3 Section 5.4.2.10.2).
    uint32_t accumulated_latency_ns{0};
    /// Stopped by STOP_STREAMING: STREAMING_WAIT (IEEE 1722.1-2021 Table 7-145).
    bool stopped{false};
};

/// IEEE 1722.1-2021 Table 7-145 flags for a talker stream: the identity
/// fields a talker always knows, the format when its descriptor exists, the
/// live ACMP connection state, and STREAMING_WAIT for a stream "stopped with
/// STOP_STREAMING command". SR class A is the entities' only class, so
/// CLASS_B stays clear.
[[nodiscard]] inline auto talker_stream_info_flags(
    AvbEntityHost const& host, uint16_t const descriptor_index, bool const format_valid, bool const stopped) -> uint32_t
{
    namespace stream_info_flags = atdecc::aem::stream_info_flags;
    uint32_t flags = stream_info_flags::STREAM_ID_VALID | stream_info_flags::STREAM_DEST_MAC_VALID |
        stream_info_flags::STREAM_VLAN_ID_VALID | stream_info_flags::MSRP_ACC_LAT_VALID;
    if (format_valid) {
        flags |= stream_info_flags::STREAM_FORMAT_VALID;
    }
    if (host.components().acmp_talker.connection_count(descriptor_index) > 0) {
        flags |= stream_info_flags::CONNECTED;
    }
    if (stopped) {
        flags |= stream_info_flags::STREAMING_WAIT;
    }
    return flags;
}

/// The identity fields a talker always knows: its stream_id, destination
/// MAC and VLAN from the ACMP talker state, and @p latency_field as
/// msrp_accumulated_latency. What that field carries goes by the response's
/// length: in IEEE 1722.1-2021's 84 octets "the MSRP Talker Advertise
/// reported accumulated latency" (7.4.16.2; Milan v1.3 5.4.2.10.2: "the value
/// the talker announces"), in IEEE 1722.1-2013's 48 the presentation time
/// offset. The caller passes the one its response length calls for.
template <typename TalkerStream>
inline void copy_talker_identity(TalkerStream const& stream, uint64_t const latency_field, atdecc::aem::AemStreamInfoPayload& out)
{
    out.stream_id = stream.stream_id;
    out.stream_dest_mac = stream.stream_dest_mac;
    out.stream_vlan_id = ieee::doublet_t{stream.stream_vlan_id};
    out.msrp_accumulated_latency = ieee::quadlet_t{static_cast<uint32_t>(latency_field)};
}

/// What msrp_accumulated_latency of a stream output's response carries, by the length the
/// response goes out in: in the 84 octets of IEEE 1722.1-2021 "the value that is being advertised
/// by the Talker itself" (7.4.16.2), @p declared_latency; in IEEE 1722.1-2013's 48 the
/// presentation time offset. The layout decides, not the profile that happens to choose it.
[[nodiscard]] constexpr auto talker_latency_field(
    size_t const response_length, uint32_t const declared_latency, uint32_t const presentation_offset) noexcept -> uint64_t
{
    return response_length > atdecc::aem::AemStreamInfoPayload::LENGTH ? declared_latency : presentation_offset;
}

/// A talker that has no destination address of its own now, its MAAP block being probed at a
/// start or after a lost defence, says so: IEEE 1722.1-2021 7.4.16.2 has stream_dest_mac "zero
/// (00-00-00-00-00-00) if there is no address", and "the STREAM_DEST_MAC_VALID flag is set only
/// when this field contains a valid destination address".
inline void withhold_talker_address(atdecc::aem::AemStreamInfoPayload& out) noexcept
{
    out.stream_dest_mac = {};
    out.flags = ieee::quadlet_t{out.flags.get() & ~atdecc::aem::stream_info_flags::STREAM_DEST_MAC_VALID};
}

/// Fill the GET_STREAM_INFO response for a STREAM_OUTPUT (talker) index
/// from the live ACMP stream identity + the descriptor's current_format
/// (true if it is one of the host's talker streams). A Milan listener
/// queries this to verify the stream before sustaining a connection.
/// @p stopped is the talker's STOP_STREAMING latch: IEEE 1722.1-2021 Table
/// 7-145 reports a stream "stopped with STOP_STREAMING command" as
/// STREAMING_WAIT, the only way a controller can see that an output is stopped.
[[nodiscard]] inline auto fill_talker_stream_info(
    AvbEntityHost const& host,
    uint16_t const descriptor_index,
    uint64_t const latency_field,
    bool const stopped,
    atdecc::aem::AemStreamInfoPayload& out) -> bool
{
    auto const* stream = host.components().acmp_talker.get_stream(descriptor_index);
    if (stream == nullptr) {
        return false;
    }
    bool const format_valid = fill_stream_format(host, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, descriptor_index, out);
    copy_talker_identity(*stream, latency_field, out);
    out.flags = ieee::quadlet_t{talker_stream_info_flags(host, descriptor_index, format_valid, stopped)};
    return true;
}

/// What Milan v1.3 Table 5.9 reads of a stream output: whether its Talker attribute is declared,
/// the matching Listener attribute the port registers for the stream, if any, the
/// AccumulatedLatency it declares, and the Failure Code of the Talker Failed it declares when its
/// Talker attribute is one: 7 while a latency that grew waits to be advertised (IEEE 802.1Q
/// 35.2.2.8.6), which is the one Talker Failed an entity declares. MSRP_FAILURE_VALID follows it.
/// An end station names no bridge in its failure, so msrp_failure_bridge_id stays zero.
struct MilanSourceStreamInfo
{
    bool declared{false};
    std::optional<srp::msrp::ListenerDeclaration> listener{};
    uint32_t accumulated_latency{0};
    uint8_t failure_code{0};

    /// "Registering a matching Listener Ready or Listener Ready Failed attribute".
    [[nodiscard]] constexpr auto listener_ready() const noexcept -> bool
    {
        return listener == srp::msrp::ListenerDeclaration::Ready || listener == srp::msrp::ListenerDeclaration::ReadyFailed;
    }
    /// "Registering a matching Listener Asking Failed attribute".
    [[nodiscard]] constexpr auto listener_asking_failed() const noexcept -> bool
    {
        return listener == srp::msrp::ListenerDeclaration::AskingFailed;
    }
};

/// The one flag Table 5.9 makes of MSRP for a stream output whose Talker Advertise is declared:
/// CONNECTED while a matching Listener Ready or Listener Ready Failed is registered,
/// SRP_REGISTRATION_FAILED while a Listener Asking Failed is, NOT_REGISTERING_SRP while no
/// Listener attribute is. None while nothing is declared.
[[nodiscard]] constexpr auto milan_source_registration_flags(MilanSourceStreamInfo const& source) noexcept -> uint32_t
{
    namespace stream_info_flags = atdecc::aem::stream_info_flags;
    if (!source.declared) {
        return 0;
    }
    if (source.listener_ready()) {
        return stream_info_flags::CONNECTED;
    }
    return source.listener_asking_failed() ? stream_info_flags::SRP_REGISTRATION_FAILED : stream_info_flags::NOT_REGISTERING_SRP;
}

/// Every flag of Table 5.9 but STREAM_FORMAT_VALID. The stream's id, address and VLAN are marked
/// valid always: the table asks for it while the Talker attribute is declared and "does not
/// define the validity" otherwise, and a stream output knows the three before it declares. The
/// accumulated latency "shall always contain valid information". FAST_CONNECT, SAVED_STATE and
/// STREAMING_WAIT are "always set to 0". MSRP_FAILURE_VALID: the failure fields "shall contain
/// valid information when the Stream Output is declaring a Talker Failed attribute".
[[nodiscard]] constexpr auto milan_source_stream_info_flags(MilanSourceStreamInfo const& source) noexcept -> uint32_t
{
    namespace stream_info_flags = atdecc::aem::stream_info_flags;
    uint32_t const failure = source.failure_code != 0 ? stream_info_flags::MSRP_FAILURE_VALID : 0U;
    return stream_info_flags::STREAM_ID_VALID | stream_info_flags::STREAM_DEST_MAC_VALID | stream_info_flags::STREAM_VLAN_ID_VALID |
        stream_info_flags::MSRP_ACC_LAT_VALID | milan_source_registration_flags(source) | failure;
}

/// As fill_talker_stream_info() above, with @p milan the output as Milan v1.3 Table 5.9 reads it,
/// for an entity whose connection management is Milan's: the flags are then the table's and the
/// latency the one @p milan has, whatever @p latency_field and @p stopped say. nullopt for an
/// IEEE 1722.1 talker: exactly as above.
[[nodiscard]] inline auto fill_talker_stream_info(
    AvbEntityHost const& host,
    uint16_t const descriptor_index,
    uint64_t const latency_field,
    bool const stopped,
    std::optional<MilanSourceStreamInfo> const& milan,
    atdecc::aem::AemStreamInfoPayload& out) -> bool
{
    bool const filled = fill_talker_stream_info(host, descriptor_index, latency_field, stopped, out);
    if (filled && milan.has_value()) {
        uint32_t const format = out.flags.get() & atdecc::aem::stream_info_flags::STREAM_FORMAT_VALID;
        out.msrp_accumulated_latency = ieee::quadlet_t{milan->accumulated_latency};
        out.msrp_failure_code = ieee::octet_t{milan->failure_code};
        out.flags = ieee::quadlet_t{format | milan_source_stream_info_flags(*milan)};
    }
    return filled;
}

/// A connected sink knows the talker's stream identity: copy it into @p out
/// and return the Table 7-145 flags it validates (none while unconnected).
template <typename ListenerSink>
[[nodiscard]] inline auto copy_connected_sink_identity(ListenerSink const& sink, atdecc::aem::AemStreamInfoPayload& out) -> uint32_t
{
    if (!sink.connected) {
        return 0;
    }
    uint32_t flags = atdecc::aem::stream_info_flags::CONNECTED | atdecc::aem::stream_info_flags::STREAM_ID_VALID |
        atdecc::aem::stream_info_flags::STREAM_DEST_MAC_VALID;
    out.stream_id = sink.stream_id;
    out.stream_dest_mac = sink.stream_dest_mac;
    if (sink.stream_vlan_id != 0) {
        flags |= atdecc::aem::stream_info_flags::STREAM_VLAN_ID_VALID;
        out.stream_vlan_id = ieee::doublet_t{sink.stream_vlan_id};
    }
    return flags;
}

/// An IEEE 1722.1 listener's sink into @p out: copy_connected_sink_identity(), and STREAMING_WAIT
/// for an input that is stopped. Returns the flags.
template <typename ListenerSink>
[[nodiscard]] inline auto fill_ieee_sink_stream_info(
    ListenerSink const& sink, bool const stopped, atdecc::aem::AemStreamInfoPayload& out) -> uint32_t
{
    return copy_connected_sink_identity(sink, out) | (stopped ? atdecc::aem::stream_info_flags::STREAMING_WAIT : 0U);
}

/// What Milan v1.3 Table 5.8 reads of a stream input: whether its sink is bound and settled, its
/// started/stopped state, the SRP parameters its talker's PROBE_TX_RESPONSE gave while it is
/// settled, and the matching Talker attribute the port registers then (5.3.8.8), if any.
struct MilanSinkStreamInfo
{
    bool bound{false};
    bool settled{false};
    bool stopped{false};
    atdecc::MilanSrpParameters srp{};
    std::optional<nanoavb::RegisteredTalker> talker{};

    /// "Registering either a matching Talker Advertise or a matching Talker Failed attribute".
    [[nodiscard]] constexpr auto registering() const noexcept -> bool { return settled && talker.has_value(); }
    /// "Registering a matching Talker Failed attribute".
    [[nodiscard]] constexpr auto registering_failed() const noexcept -> bool { return registering() && talker->failed; }
};

/// The flags Table 5.8 sets for a stream input that is bound: FAST_CONNECT, SAVED_STATE and
/// CONNECTED, STREAMING_WAIT while it is stopped, and NOT_REGISTERING_SRP while it registers
/// no matching Talker attribute. None for one that is not bound.
[[nodiscard]] constexpr auto milan_bound_sink_flags(MilanSinkStreamInfo const& sink) noexcept -> uint32_t
{
    namespace stream_info_flags = atdecc::aem::stream_info_flags;
    if (!sink.bound) {
        return 0;
    }
    uint32_t const wait = sink.stopped ? stream_info_flags::STREAMING_WAIT : 0U;
    uint32_t const srp = sink.registering() ? 0U : stream_info_flags::NOT_REGISTERING_SRP;
    return stream_info_flags::FAST_CONNECT | stream_info_flags::SAVED_STATE | stream_info_flags::CONNECTED | wait | srp;
}

/// Every flag of Table 5.8 but STREAM_FORMAT_VALID: those of a bound input, the three that mark
/// the stream's id, address and VLAN valid "if, and only if, the Stream Input is settled",
/// MSRP_ACC_LAT_VALID while it registers a matching Talker attribute, and
/// SRP_REGISTRATION_FAILED with MSRP_FAILURE_VALID while that attribute is a Talker Failed.
[[nodiscard]] constexpr auto milan_sink_stream_info_flags(MilanSinkStreamInfo const& sink) noexcept -> uint32_t
{
    namespace stream_info_flags = atdecc::aem::stream_info_flags;
    uint32_t const settled = sink.settled
        ? stream_info_flags::STREAM_ID_VALID | stream_info_flags::STREAM_DEST_MAC_VALID | stream_info_flags::STREAM_VLAN_ID_VALID
        : 0U;
    uint32_t const latency = sink.registering() ? stream_info_flags::MSRP_ACC_LAT_VALID : 0U;
    uint32_t const failure =
        sink.registering_failed() ? stream_info_flags::SRP_REGISTRATION_FAILED | stream_info_flags::MSRP_FAILURE_VALID : 0U;
    return milan_bound_sink_flags(sink) | settled | latency | failure;
}

/// The stream's id, destination address and VLAN into @p out as the PROBE_TX_RESPONSE gave them
/// while the input is settled, zero otherwise (Milan v1.3 5.4.2.10.1).
inline void copy_milan_sink_stream(MilanSinkStreamInfo const& sink, atdecc::aem::AemStreamInfoPayload& out) noexcept
{
    out.stream_id = sink.settled ? sink.srp.stream_id : ieee::Eui64{};
    out.stream_dest_mac = sink.settled ? sink.srp.stream_dest_mac : ieee::Eui48{};
    out.stream_vlan_id = ieee::doublet_t{sink.settled ? sink.srp.stream_vlan_id : uint16_t{0}};
}

/// The fields of Milan v1.3 5.4.2.10.1 into @p out, each zero where Table 5.8 does not mark it
/// valid: the stream's id, destination address and VLAN as the PROBE_TX_RESPONSE gave them, the
/// accumulated latency of the registered Talker attribute, and a Talker Failed's bridge and code.
/// The entity adds no delay of its own to the latency: it knows none between the wire and its
/// MAC. Returns milan_sink_stream_info_flags().
inline auto fill_milan_sink_stream_info(MilanSinkStreamInfo const& sink, atdecc::aem::AemStreamInfoPayload& out) noexcept
    -> uint32_t
{
    copy_milan_sink_stream(sink, out);
    out.msrp_accumulated_latency = ieee::quadlet_t{sink.registering() ? sink.talker->accumulated_latency : 0U};
    out.msrp_failure_code = ieee::octet_t{sink.registering_failed() ? sink.talker->failure_code : uint8_t{0}};
    out.msrp_failure_bridge_id = sink.registering_failed() ? sink.talker->failure_bridge_id : ieee::Eui64{};
    return milan_sink_stream_info_flags(sink);
}

/// Fill the GET_STREAM_INFO response for a STREAM_INPUT (listener) index
/// from the ACMP listener sink state: the connected talker's stream_id /
/// dest MAC when bound, plus the descriptor's current_format — so a
/// controller can read what an input is connected to. @p stopped is the
/// input's stopped state (ListenerStreams::stream_stopped), reported as
/// STREAMING_WAIT: "1 if the Stream Input is bound and stopped" (Milan v1.3
/// Table 5.8), and IEEE 1722.1-2021 Table 7-145's stream "stopped with
/// STOP_STREAMING command".
///
/// @p milan is the input as a Milan sink has it (MilanSinkStreamInfo), for an
/// entity whose connection management is Milan's: the flags and fields are
/// then Table 5.8's and @p stopped is not read. nullopt for an IEEE 1722.1
/// listener.
[[nodiscard]] inline auto fill_listener_stream_info(
    AvbEntityHost const& host,
    uint16_t const descriptor_index,
    bool const stopped,
    std::optional<MilanSinkStreamInfo> const& milan,
    atdecc::aem::AemStreamInfoPayload& out) -> bool
{
    using atdecc::aem::DESCRIPTOR_STREAM_INPUT;
    namespace stream_info_flags = atdecc::aem::stream_info_flags;
    namespace probing_status = atdecc::aem::probing_status;

    auto const& listener = host.components().acmp_listener;
    auto const* sink = listener.get_stream(descriptor_index);
    if (sink == nullptr) {
        return false;
    }

    uint32_t flags = 0;

    if (auto const desc = host.get_descriptor(DESCRIPTOR_STREAM_INPUT, descriptor_index); desc.has_value()) {
        atdecc::aem::DescriptorStream stream_desc{};
        span_load_padded(stream_desc, *desc);
        span_copy(make_span(out.stream_format), stream_desc.current_format.span());
        flags |= stream_info_flags::STREAM_FORMAT_VALID;
    }

    // A connected sink knows the talker's stream identity.
    if (sink->connected) {
        flags |= stream_info_flags::CONNECTED | stream_info_flags::STREAM_ID_VALID | stream_info_flags::STREAM_DEST_MAC_VALID;
        out.stream_id = sink->stream_id;
        out.stream_dest_mac = sink->stream_dest_mac;
        if (sink->stream_vlan_id != 0) {
            flags |= stream_info_flags::STREAM_VLAN_ID_VALID;
            out.stream_vlan_id = ieee::doublet_t{sink->stream_vlan_id};
        }
    }

/// The MSRP fields of a registering Milan input's GET_STREAM_INFO from the talker's
/// declaration (Milan v1.2 Table 5.9); the flags they make valid.
[[nodiscard]] inline auto fill_milan_registration(
    AvbEntityHost const& host, atdecc::MilanSink const& sink, atdecc::aem::AemStreamInfoPayload& out) -> uint32_t
{
    namespace stream_info_flags = atdecc::aem::stream_info_flags;
    statusbar::tsn::StreamId sid{};
    (void)statusbar::tsn::load_unchecked(sink.stream.stream_id.span(), &sid);
    if (sink.registration == atdecc::MilanTalkerRegistration::failed) {
        auto const* failed = host.components().msrp_handler.peer_talker_failed(sid);
        if (failed == nullptr) {  // gone since the sink saw it: no failure fields to vouch for
            return stream_info_flags::REGISTERING_FAILED;
        }
        out.msrp_failure_code = failed->failure_code;
        out.msrp_failure_bridge_id = failed->failure_bridge_id;
        out.msrp_accumulated_latency = failed->advertise.accumulated_latency;
        return stream_info_flags::MSRP_ACC_LAT_VALID | stream_info_flags::REGISTERING_FAILED |
            stream_info_flags::MSRP_FAILURE_VALID;
    }
    if (auto const* advertise = host.components().msrp_handler.peer_talker_advertise(sid); advertise != nullptr) {
        out.msrp_accumulated_latency = advertise->accumulated_latency;
    }
    return stream_info_flags::MSRP_ACC_LAT_VALID;
}

/// The fields of a Milan input's GET_STREAM_INFO that its format, binding, stream and
/// registration give (Milan v1.2 Table 5.9); their flags.
[[nodiscard]] inline auto fill_milan_listener_fields(
    AvbEntityHost const& host,
    uint16_t const descriptor_index,
    atdecc::MilanSink const& sink,
    atdecc::aem::AemStreamInfoPayload& out) -> uint32_t
{
    namespace stream_info_flags = atdecc::aem::stream_info_flags;
    uint32_t flags = fill_stream_input_format(host, descriptor_index, out) ? stream_info_flags::STREAM_FORMAT_VALID : 0U;
    if (sink.bound()) {
        flags |= stream_info_flags::BOUND | stream_info_flags::FAST_CONNECT | stream_info_flags::SAVED_STATE;
        if (!sink.binding.started) {
            flags |= stream_info_flags::STREAMING_WAIT;
        }
    }
    if (sink.settled()) {
        flags |=
            stream_info_flags::STREAM_ID_VALID | stream_info_flags::STREAM_DEST_MAC_VALID | stream_info_flags::STREAM_VLAN_ID_VALID;
        out.stream_id = sink.stream.stream_id;
        out.stream_dest_mac = sink.stream.dest_mac;
        out.stream_vlan_id = ieee::doublet_t{sink.stream.vlan_id};
    }
    if (sink.registering()) {
        flags |= fill_milan_registration(host, sink, out);
    }
    return flags;
}

/// Fill the Milan GET_STREAM_INFO response for a STREAM_INPUT from its sink state machine in
/// @p layout (Milan v1.3 Section 5.4.2.10.1 Table 5.8 in IEEE 1722.1-2021's, Milan v1.2 Tables
/// 5.9-5.10 in its own; docs/AVB_ENTITY_KIT.md). False when the input or its sink does not exist.
[[nodiscard]] inline auto fill_milan_listener_stream_info(
    AvbEntityHost const& host,
    uint16_t const descriptor_index,
    atdecc::aem::StreamInfoLayout const layout,
    atdecc::aem::AemStreamInfoPayload& out,
    atdecc::aem::AemStreamInfoMilanExtension& ext) -> bool
{
    auto const* sink = host.components().acmp_listener.milan_sinks().sink(descriptor_index);
    if (sink == nullptr) {
        return false;
    }
    uint32_t flags = fill_milan_listener_fields(host, descriptor_index, *sink, out);
    if (layout == atdecc::aem::StreamInfoLayout::ieee_2021 && sink->bound() && !sink->registering()) {
        flags |= atdecc::aem::stream_info_flags::NOT_REGISTERING_SRP;
    }
    out.flags = ieee::quadlet_t{flags};
    ext.flags_ex = ieee::quadlet_t{sink->registering() ? atdecc::aem::stream_info_flags_ex::REGISTERING : 0U};
    ext.set_probing(sink->probing_status, sink->acmp_status);
    return true;
}

/// As above for an IEEE 1722.1 listener.
[[nodiscard]] inline auto fill_listener_stream_info(
    AvbEntityHost const& host, uint16_t const descriptor_index, bool const stopped, atdecc::aem::AemStreamInfoPayload& out) -> bool
{
    return fill_listener_stream_info(host, descriptor_index, stopped, std::nullopt, out);
}

/// What STREAM_OUTPUT @p descriptor_index has sent (TalkerTxCounters) as
/// StreamOutputTotals, its starts and stops of one instant; zeros for an
/// index past MAX_ENTITY_STREAMS. Reactor thread.
[[nodiscard]] inline auto talker_stream_totals(TalkerStreams const& talker, uint16_t const descriptor_index) -> StreamOutputTotals
{
    auto const* c = talker.tx_counters(descriptor_index);
    if (c == nullptr) {
        return {};
    }
    auto const relaxed = std::memory_order_relaxed;
    return {.pdus = c->pdus.load(relaxed), .tu_pdus = c->tu_pdus.load(relaxed), .mr_toggles = c->mr_toggles.load(relaxed)};
}

/// The classic GET_COUNTERS totals of STREAM_OUTPUT @p descriptor_index
/// (IEEE 1722.1-2021 Clause 7.4.42.2.5) into @p out, their bits into @p valid.
inline void fill_classic_talker_counters(
    TalkerStreams const& talker,
    uint16_t const descriptor_index,
    StreamOutputIntervals const& intervals,
    uint32_t& valid,
    std::array<uint32_t, 32>& out)
{  // NOLINT(statusbar-block-statements): one line per counter of IEEE 1722.1-2021 Clause 7.4.42.2.5
    using I = StreamOutputIntervals;
    auto const totals = talker_stream_totals(talker, descriptor_index);
    valid |= (1U << 0U) | (1U << 1U) | (1U << 3U) | (1U << 4U) | (1U << stream_output_frames_tx_bit);
    out[0] = intervals.values[I::STREAM_START];
    out[1] = intervals.values[I::STREAM_STOP];
    out[3] = totals.mr_toggles;
    out[4] = totals.tu_pdus;
    out[stream_output_frames_tx_bit] = totals.pdus;
}

/// A Milan v1.3 STREAM_OUTPUT's GET_COUNTERS (Milan v1.3 Table 5.14): @p intervals at IEEE
/// 1722.1-2021's positions, and its signal presence once monitored (Section 5.3.7.7.1).
inline void fill_milan_v13_talker_counters(StreamOutputIntervals const& intervals, uint32_t& valid, std::array<uint32_t, 32>& out)
{
    for (size_t i = 0; i < intervals.values.size(); ++i) {
        auto const position = StreamOutputIntervals::V1_3_POSITIONS[i];
        valid |= 1U << position;
        out[position] = intervals.values[i];
    }
    if (intervals.presence) {
        valid |= (1U << StreamOutputIntervals::PRESENCE_0_31) | (1U << StreamOutputIntervals::PRESENCE_32_59);
        out[StreamOutputIntervals::PRESENCE_0_31] = presence_quadlet(*intervals.presence, 0);
        out[StreamOutputIntervals::PRESENCE_32_59] = presence_quadlet(*intervals.presence, 32);
    }
}

/// Fill the GET_COUNTERS bitmap for a STREAM_OUTPUT index in @p profile's layout: Milan v1.3
/// Table 5.14, Milan v1.2 Table 5.17, or classic IEEE 1722.1-2021 Clause 7.4.42.2.5 totals.
/// False when the talker has no such stream.
[[nodiscard]] inline auto fill_talker_stream_counters(
    TalkerStreams const& talker,
    uint16_t const descriptor_index,
    StreamOutputIntervals const& intervals,
    nanoavb::EntityProfile const profile,
    uint32_t& valid,
    std::array<uint32_t, 32>& out) -> bool
{
    if (talker.slot_for(descriptor_index) == nullptr) {
        return false;
    }
    if (profile.milan_v1_3()) {
        fill_milan_v13_talker_counters(intervals, valid, out);
    } else if (profile.milan) {
        valid |= StreamOutputIntervals::VALID;
        std::copy(intervals.values.begin(), intervals.values.end(), out.begin());
    } else {
        fill_classic_talker_counters(talker, descriptor_index, intervals, valid, out);
    }
    return true;
}

}  // namespace statusbar::avb_entity
