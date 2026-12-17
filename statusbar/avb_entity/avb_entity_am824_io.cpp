// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AVB Entity AM824 I/O Implementation
/// Implements the AvbEntityAm824IO class with blob-loaded entity model and N-channel DSP

#include "statusbar/avb_entity/avb_entity_am824_io.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_adp.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_stream_rx_handler.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/dsp/dsp.hpp"
#include "statusbar/dsp/dsp_biquad.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/nanoavb/nanoavb_acmp.hpp"
#include "statusbar/nanoavb/nanoavb_adp.hpp"
#include "statusbar/nanoavb/nanoavb_aem_descriptor_storage_handler.hpp"
#include "statusbar/nanoavb/nanoavb_components.hpp"
#include "statusbar/nanoavb/nanoavb_entity.hpp"
#include "statusbar/nanoavb/nanoavb_entity_model.hpp"
#include "statusbar/nanoavb/nanoavb_gptp_sm.hpp"
#include "statusbar/nanoavb/nanoavb_msrp_talker_sm.hpp"
#include "statusbar/nanoavb/nanoavb_mvrp_sm.hpp"
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/nanoavb/nanoavb_supervisor_sm.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/catch_or_status.hpp"
#include "statusbar/status/status.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <numbers>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace statusbar::avb_entity {

using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::nanoavb;

//
// Factory method
//

namespace {

/// The model's storage: its blob parses, and its stream port has no more channels than the octet an
/// AM824 stream sends its count in (invalid_argument otherwise). With it, the count is the same
/// in the stream's format, in each AVTPDU and in the frame size the stream reserves.
auto checked_am824_storage(AvbEntityAm824IOConfig const& config) -> StatusValue<DescriptorStorage>
{
    auto storage = DescriptorStorage::create(model_blob(config));
    if (storage && (channels_from_storage(*storage, 2) > std::numeric_limits<uint8_t>::max())) {
        return failure(std::make_error_code(std::errc::invalid_argument));
    }
    return storage;
}

}  // namespace

auto AvbEntityAm824IO::create(AvbEntityAm824IOConfig config, std::pmr::memory_resource* memory_resource)
    -> StatusValue<std::unique_ptr<AvbEntityAm824IO>>
{
    // Step 1: Validate the descriptor storage blob
    auto storage_result = checked_am824_storage(config);
    if (!storage_result) {
        return failure(storage_result.error());
    }

    // Step 2: Symbol-aware. Serve descriptors from the blob through a
    // DescriptorStorageHandler (retains the blob + symbol table) instead of a parsed
    // EntityModel; the channel count for the data plane comes from the blob too.
    EntityIdentityDescriptorHandler handler{
        *storage_result,
        config.entity_id,
        config.entity_model_id,
        config.firmware_version,
        config.entity_name,
        /*iface_mac=*/std::nullopt,
        /*patch_avb_interface=*/false};

    // Step 3: Construct entity via make_unique (gated by CreateKey). The entity holds
    // the handler and builds NanoAvbComponents in place (it is non-movable), then
    // wires the talker stream / VLAN / MSRP domain.
    auto entity = std::make_unique<AvbEntityAm824IO>(
        AvbEntityAm824IO::CreateKey{},
        std::move(config),
        std::move(handler),
        channels_from_storage(*storage_result, 2),
        memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource());

    // Step 5: Configure filter
    entity->configure_filter(entity->config_.filter_freq_hz, entity->config_.filter_gain_db, entity->config_.filter_q);

    return success(std::move(entity));
}

//
// Constructor / Destructor
//

AvbEntityAm824IO::AvbEntityAm824IO(
    CreateKey,
    AvbEntityAm824IOConfig config,
    EntityIdentityDescriptorHandler handler,
    size_t channels,
    std::pmr::memory_resource* memory_resource)
    // Build the control plane host in place: 1 talker stream (4 max listeners), 1
    // listener stream. Symbol-aware: the host serves descriptors through the handler
    // (retains the blob); NanoAvbComponents is non-movable, built in place.
    : config_{std::move(config)}
    , handler_{std::move(handler)}
    , host_{handler_, default_adp_advertiser_config(), 1, 4, 1}
    , channels_{channels}
    , mem_resource_{memory_resource}
    , biquads_(channels, dsp::BiQuad<float>{}, mem_resource_)
    , audio_buffer_(SAMPLES_PER_PACKET * channels, 0.0f, mem_resource_)
    , oscillators_(channels, dsp::Oscillator<float>{}, mem_resource_)
{  // NOLINT(statusbar-block-statements) the entity's wiring, in order; pre-dates the gate
    // Configure the per-channel sine source: identical frequency, but a distinct
    // initial phase per channel so no two channels carry the same signal.
    double const sr_recip = 1.0 / static_cast<double>(SAMPLE_RATE);
    for (size_t ch = 0; ch < channels_; ++ch) {
        double const phase =
            channels_ > 0 ? (2.0 * std::numbers::pi * static_cast<double>(ch) / static_cast<double>(channels_)) : 0.0;
        oscillators_[ch].state_.set_frequency(
            dsp::FrequencyParameters<double>{
                .sample_rate_recip = sr_recip, .frequency = config_.tone_freq_hz, .phase_in_radians = phase},
            0);
        oscillators_[ch].coeffs_.set_amplitude(config_.tone_amplitude, 0);
    }

    // Post-construction setup that needs config-supplied values. Done here
    // (not in NanoAvbComponents) because it is entity-specific. The parsed
    // EntityModel is no longer populated (descriptors come from the handler), so the
    // talker stream id is based on config_.entity_id directly.

    // Configure talker stream 0: stream id = entity id (first 6 bytes), with
    // the hardwired multicast destination MAC from config.
    ieee::Eui64 stream_id{};
    span_copy(stream_id.span().first(6), config_.entity_id.span().first(6));
    // Taken: the host above was made with one talker stream, and a stream
    // index with no slot is all configure_stream() refuses.
    (void)host_.components().acmp_talker.configure_stream(0, stream_id, config_.talker_dest_mac, config_.vlan_id);

    // The MSRP SR-class domain; the VID itself is registered at start().
    host_.components().msrp_handler.set_domain(DomainInfo{
        .sr_class_id = 6,        // SR Class A
        .sr_class_priority = 3,  // Priority 3
        .sr_class_vid = config_.vlan_id});
}

AvbEntityAm824IO::~AvbEntityAm824IO()
{
    // Destructors must not throw; catch_or_status contains any exception from
    // stop() (and compiles to a plain call under -fno-exceptions).
    (void)statusbar::catch_or_status(
        [&]() -> statusbar::Status {
            if (host_.is_running()) {
                // Nobody tells a destructor the time: the latest the control plane was told serves.
                (void)stop(host_.last_told());  // running (the line above): not running is all stop() refuses
            }
            return {};
        },
        std::errc::io_error);
}

//
// Stream-specific control-plane wiring (the host owns the generic SM wiring)
//

void AvbEntityAm824IO::wire_stream_callbacks()
{
    // One talker stream. The host declares the SR class domain for us before these
    // fire, then advertises/withdraws on the MSRP cycle. No transmit gate and no
    // listener hook here -- readiness is the host's generic SM drive.
    host_.set_advertise_streams([this](TimePoint time) { advertise_talker_stream(time); });
    host_.set_withdraw_streams(
        // talker_withdraw() refuses only a stream that was never handed over,
        // and nothing is declared for that one: there is nothing to undo.
        [this](TimePoint time) { (void)host_.components().msrp_handler.talker_withdraw(talker_stream_id(), time); });

    // ACMP talker connection callbacks are wired once, in start(): the log +
    // gate-publish pair (a second registration here would just be overwritten).
}

//
// Start / Stop
//

auto AvbEntityAm824IO::start(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    if (auto status = bring_up_control_plane(reactor, now); !status) {
        return status;
    }
    if (auto status = claim_addresses(reactor, now); !status) {
        return status;
    }
    if (auto status = open_data_plane(reactor); !status) {
        return status;
    }
    wire_data_plane_callbacks();
    return success();
}

auto AvbEntityAm824IO::bring_up_control_plane(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    // Bring up the shared control plane (net handlers + generic SM wiring), then
    // attach this entity's stream-specific callbacks.
    gate_.set_logger(host_.ctl_log());
    listener_.set_logger(host_.ctl_log());
    if (auto status = host_.start_control_plane(reactor, config_.interface_name, now); !status) {
        return status;
    }
    wire_stream_callbacks();
    // The VID, registered on every start: stop() withdraws it with the rest.
    host_.register_vlan(0, config_.vlan_id, now);
    return success();
}

auto AvbEntityAm824IO::open_data_plane(net::MessageReactor& reactor) -> Status
{
    if (auto status = open_stream_slots(); !status) {
        return status;
    }
    open_stream_port();
    // Transmit on the stream port (PTP-thread egress). A port that did not open is all open_tx()
    // refuses, and open_stream_port() said so: the entity then runs with no streams.
    (void)talker_.open_tx(stream_port_);
    attach_stream_rx(reactor);
    return success();
}

auto AvbEntityAm824IO::resolve_talker_stream() -> statusbar::tsn::StreamId
{
    // The talker stream identity (stream id + dest MAC) from ACMP stream 0, so
    // the AVTP stream, MSRP reservation, and ACMP all agree. Under MAAP the
    // address is the configured one until the block is defended and published.
    statusbar::tsn::StreamId sid{};
    if (auto const* s = host_.components().acmp_talker.get_stream(0); s != nullptr) {
        (void)statusbar::tsn::load_unchecked(s->stream_id.span(), &sid);
        stream_dest_mac_ = s->stream_dest_mac;
    }
    return sid;
}

auto AvbEntityAm824IO::open_stream_slots() -> Status
{
    auto const sid = resolve_talker_stream();
    // Deterministic media clock (r=1.0, gPTP-locked): owns the presentation offset and
    // supplies the smooth avtp_timestamp, so the stream-output context adds ZERO extra
    // offset -- the timestamp handed to transmit_am824 is already the final
    // presentation time.
    media_clock_ = ptpclient::MediaClockGenerator{ptpclient::MediaClockGenerator::Config{
        .sample_rate_hz = static_cast<double>(SAMPLE_RATE), .presentation_offset_ns = PRESENTATION_OFFSET_NS}};
    // Single AM824 TX slot (stream 0), shaped by this entity's fixed format; the RX
    // slot mirrors it.
    StreamSpec const spec = am824_stream_spec();
    if (auto status = talker_.open_stream(spec, sid, stream_dest_mac_); !status) {
        return status;
    }
    listener_.set_presentation_offset_ns(PRESENTATION_OFFSET_NS);
    return listener_.open_stream(spec);
}

auto AvbEntityAm824IO::am824_stream_spec() const noexcept -> StreamSpec
{
    return StreamSpec{
        .index = 0,
        .format = StreamFormatFields{
            .kind = StreamKind::am824,
            .sample_rate_hz = SAMPLE_RATE,
            .channels = static_cast<uint16_t>(channels_),
            .bit_depth = 24}};
}

void AvbEntityAm824IO::open_stream_port()
{
    // The stream port, backend by name. Not fatal: an entity whose port
    // would not open keeps its control plane and has no streams, which is
    // what it did before when the socket would not open.
    if (auto status = stream_port_.open(
            {.backend = config_.net_backend,
             .interface_name = config_.interface_name,
             .stream_pcp = 3,
             .xdp_queue = config_.net_xdp_queue});
        !status) {
        host_.ctl_log().error(
            "stream port: {} did not open: {}",
            logging::embed<8>(config_.net_backend),
            logging::embed<40>(status.error().message()));
    } else {
        host_.ctl_log().status(
            "stream port: {}{}",
            logging::embed<48>(stream_port_.describe()),
            stream_port_.serialized() ? logging::lit(", TX and RX serialised") : logging::lit(""));
        log_untimed_frames_reach(host_.ctl_log(), config_.interface_name, stream_port_.untimed_frames_reach());
    }
}

void AvbEntityAm824IO::attach_stream_rx(net::MessageReactor& reactor)
{
    // Receive; the shared ListenerStreams owns the drain (decode, STREAM_INPUT
    // health counters), joined at once to what HostTalkerAddresses says.
    std::array<ieee::Eui48, 1> const configured{stream_dest_mac_};
    auto const groups = addresses_.groups_joined_at_start(configured);
    if (auto rx = listener_.attach_rx(stream_port_, groups, reactor, config_.stream_rx_rt_timer)) {
        rt_rx_handler_ = std::move(*rx);  // kept alive; drained by the tool's SCHED_FIFO RX timer
    }
}

void AvbEntityAm824IO::wire_data_plane_callbacks()
{
    // The per-stream transmit gate tracks MSRP Listener Ready + the ACMP connection
    // count. (Gating is disabled by default for this bench entity, so the gate admits
    // every frame unless gate_talker_on_listener is set; an address MAAP has not yet
    // defended keeps it shut all the same.)
    host_.set_on_listener_ready(
        [this](nanoavb::StreamId const& stream_id, bool ready, TimePoint) { gate_.note_listener_ready(stream_id, ready); });
    wire_talker_connections();
    // Listener connect/disconnect -> MSRP reserve + join/leave the talker's multicast
    // group on the RX socket. Wired as the acmp_listener connection callbacks.
    host_.components().acmp_listener.set_connection_callbacks(
        [this](uint16_t stream_index, ieee::Eui64 const& stream_id, ieee::Eui48 dest_mac, TimePoint now) {
            listener_.on_listener_connected(stream_index, stream_id, dest_mac, now);
        },
        [this](uint16_t stream_index, TimePoint now) {
            listener_.on_listener_disconnected(stream_index, now, StreamInputLoss::released);
        });
    // AECP GET_COUNTERS: expose the IEEE 1722.1 STREAM_INPUT health counters
    // (Clause 7.4.42) for our AM824 listener stream.
    host_.components().aem_handler.set_get_counters(
        [this](uint16_t descriptor_type, uint16_t descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& counters) -> bool {
            if (descriptor_type == DESCRIPTOR_STREAM_INPUT) {
                return listener_.fill_stream_input_counters(descriptor_index, valid, counters);
            }
            return false;
        });
}

void AvbEntityAm824IO::wire_talker_connections()
{
    // The ACMP talker connection log, MERGING the gate publish -- the media timer
    // never reads the reactor-mutated connection list directly.
    host_.components().acmp_talker.set_connection_callbacks(
        [this](uint16_t stream_index, ieee::Eui64 listener_entity_id, uint16_t listener_unique_id) {
            host_.ctl_log().status(
                "acmp: talker stream {} CONNECTED  by listener {:012x} unique_id {}",
                stream_index,
                listener_entity_id.to_uint64(),
                listener_unique_id);
            gate_.note_acmp_connections(
                stream_index, static_cast<uint32_t>(host_.components().acmp_talker.connection_count(stream_index)));
        },
        [this](uint16_t stream_index, ieee::Eui64 listener_entity_id, uint16_t listener_unique_id) {
            host_.ctl_log().status(
                "acmp: talker stream {} DISCONNECTED by listener {:012x} unique_id {}",
                stream_index,
                listener_entity_id.to_uint64(),
                listener_unique_id);
            gate_.note_acmp_connections(
                stream_index, static_cast<uint32_t>(host_.components().acmp_talker.connection_count(stream_index)));
        });
}

auto AvbEntityAm824IO::claim_addresses(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    // The talker's destination address: MAAP unless stream.address_mode is "static"
    // (HostTalkerAddresses). The Link Up begins the probing; the data plane, opened
    // after, receives on what the mode joins.
    std::array<uint16_t, 1> const indices{0};
    return addresses_.start(
        config_.stream_address_mode,
        HostTalkerAddressesStart{
            .reactor = reactor,
            .interface_name = config_.interface_name,
            .our_mac = stream_base_mac_for(config_.interface_name, config_.entity_id),
            .talker = talker_,
            .stream_indices = indices,
            .realtime_ns = realtime_told_ns_,
            .now = now},
        [this](TimePoint const time) { advertise_talker_stream(time); });
}

void AvbEntityAm824IO::advertise_talker_stream(TimePoint const time)
{
    // Under MAAP not before the block is defended: a Talker Advertise naming
    // another address than the one ACMP hands the listener ends in
    // AskingFailed. The defended block re-declares it.
    if (!addresses_.ready()) {
        return;
    }
    if (auto result = host_.components().msrp_handler.talker_advertise(make_talker_srp_info(), time); !result) {
        host_.ctl_log().warning("msrp: talker_advertise failed: errno {}", result.error().value());
    }
}

auto AvbEntityAm824IO::stop(TimePoint const now) -> Status
{
    if (!host_.is_running()) {
        return failure(std::make_error_code(std::errc::not_connected));
    }
    // The data plane first, once the timers that drive it have stopped,
    // then the control plane. start() builds both again; its first wake
    // transmits on a reservation made in it, not this run's.
    close_streams();
    gate_.notify_talker_withdrawn();
    addresses_.stop(now);  // Table B.7 Release!
    return host_.stop_control_plane(now);
}

void AvbEntityAm824IO::close_streams() noexcept
{
    rt_rx_handler_.reset();
    talker_.close_tx();
    listener_.close_rx();
    stream_port_.close();
}

//
// State Queries
//

void AvbEntityAm824IO::print_state() const
{
    logging::console().status(
        "State: supervisor={} gptp={} mvrp[vlan={} declared={} registered={}] acmp_connections={} channels={}",
        logging::static_str(state_string()),
        logging::static_str(host_.gptp_locked() ? "Locked" : "Unlocked"),
        config_.vlan_id,
        logging::static_str(host_.mvrp_declares(config_.vlan_id) ? "yes" : "no"),
        logging::static_str(host_.mvrp_peer_declares(config_.vlan_id) ? "yes" : "no"),
        host_.components().acmp_talker.connection_count(0),
        channels_);
    logging::console().status(
        "  stream_tx={} stream_rx={} rx_samples={} rx_bad={}",
        talker_.slot_for(0) != nullptr ? talker_.slot_for(0)->tx_packets : 0,
        listener_.slot_for(0) != nullptr ? listener_.slot_for(0)->rx_packets.load() : 0,
        listener_.slot_for(0) != nullptr ? listener_.slot_for(0)->rx_samples.load() : 0,
        listener_.slot_for(0) != nullptr ? listener_.slot_for(0)->rx_bad.load() : 0);
    log_port_refusals(logging::console(), PORT_REFUSALS_IN_STATE, port_refusals());
    listener_.print_timing();
}

//
// MSRP talker reservation
//

auto AvbEntityAm824IO::talker_stream_id() const noexcept -> nanoavb::StreamId
{
    nanoavb::StreamId stream_id{};
    if (auto const* stream = host_.components().acmp_talker.get_stream(0); stream != nullptr) {
        (void)statusbar::tsn::load_unchecked(stream->stream_id.span(), &stream_id);
    }
    return stream_id;
}

auto AvbEntityAm824IO::make_talker_srp_info() const -> nanoavb::TalkerStreamSrpInfo
{  // NOLINT(statusbar-block-statements) the Talker Advertise's fields, one by one; pre-dates the gate
    nanoavb::TalkerStreamSrpInfo info{};

    // Source stream id / destination / VLAN from the ACMP-configured talker
    // stream 0 so MSRP advertises the exact same stream the controller sees.
    if (auto const* stream = host_.components().acmp_talker.get_stream(0); stream != nullptr) {
        (void)statusbar::tsn::load_unchecked(stream->stream_id.span(), &info.stream_id);
        info.dest_address = stream->stream_dest_mac;
        info.vlan_id = stream->stream_vlan_id;
    } else {
        info.vlan_id = config_.vlan_id;
    }

    // SR class A: one AVTP packet per 125 us measurement interval.
    info.max_interval_frames = 1;

    // max_frame_size is the L2 payload (MSDU): AVTP stream header (24) + CIP
    // header (8) = 32 bytes, then SAMPLES_PER_PACKET AM824 quadlets per channel
    // at 4 bytes each (12 samples x channels x 4 at 96 kHz).
    constexpr uint16_t AVTP_AM824_HEADER_BYTES = 32;
    constexpr uint16_t AM824_QUADLET_BYTES = 4;
    info.max_frame_size = static_cast<uint16_t>(AVTP_AM824_HEADER_BYTES + (SAMPLES_PER_PACKET * channels_ * AM824_QUADLET_BYTES));

    // The talker port's own latency (IEEE 802.1Q-2022 Clause 35.2.2.8.6); downstream bridges add theirs.
    info.accumulated_latency = interface_talker_latency_ns(
        config_.interface_name,
        TalkerPort{.link_mbps = config_.link_mbps, .mtu = config_.mtu},
        interval_wire_octets(TSpec{.max_frame_size = info.max_frame_size}));
    return info;
}

//
// Event Handlers
//

// The entity's events drive the shared SM stack, owned by the host.
void AvbEntityAm824IO::on_link_up(TimePoint time)
{
    addresses_.on_link_up(time);  // MAAP first: the host's Link Up starts ADP, held while it probes
    host_.on_link_up(time);
}
void AvbEntityAm824IO::on_link_down(TimePoint time)
{
    addresses_.on_link_down();
    host_.on_link_down(time);
}
void AvbEntityAm824IO::on_gptp_announce(TimePoint time, bool has_grandmaster)
{
    host_.on_gptp_announce(time, has_grandmaster);
}
void AvbEntityAm824IO::on_timeout(TimePoint time)
{
    host_.on_timeout(time);
}

//
// Audio Processing
//

void AvbEntityAm824IO::process_audio(TimePoint time, realtime::MonotonicRawClock::time_point const raw_now)
{  // NOLINT(statusbar-block-statements) the media tick, pre-dates the gate
    // Publish this media-timer wake's gPTP time for the listener RX tally (the reactor /
    // RX-timer path reads it as the "now" for the STREAM_INPUT LATE/EARLY classification).
    last_gptp_ns_.store(time.time_since_epoch().count(), std::memory_order_relaxed);

    // Source: generate the per-channel sine into the interleaved buffer.
    for (size_t i = 0; i < SAMPLES_PER_PACKET; ++i) {
        for (size_t ch = 0; ch < channels_; ++ch) {
            audio_buffer_[(i * channels_) + ch] = oscillators_[ch](0.0F);
        }
    }

    // Process through per-channel biquad filters (interleaved layout).
    for (size_t i = 0; i < SAMPLES_PER_PACKET; ++i) {
        for (size_t ch = 0; ch < channels_; ++ch) {
            audio_buffer_[(i * channels_) + ch] = biquads_[ch](audio_buffer_[(i * channels_) + ch]);
        }
    }

    // Call custom audio callback if set.
    if (audio_callback_) {
        audio_callback_(std::span{audio_buffer_}, SAMPLES_PER_PACKET);
    }

    // Transmit via the shared TalkerStreams path. process_audio() only runs when the
    // media timer fires, which (with the linuxptp driver) only happens while the PTP
    // bridge is healthy — i.e. we have a usable clock. This entity deliberately does
    // NOT gate on the supervisor lock: loss of gPTP Announces must not stop
    // transmission (gate_talker_on_listener defaults false, so should_transmit is
    // always true). A proper "stop after prolonged sync loss" gate (drift-budget /
    // asCapable model) is future work — see the gptp-sync-loss-drift-budget note.
    realtime::GptpClock0::time_point const wake{time.time_since_epoch()};

    // Advance the deterministic media clock (a rate of one, gPTP-locked). first_index anchors
    // the smooth presentation timestamp used for the transmitted packet.
    auto const tick = media_clock_.advance(wake, ptpclient::MediaClockGenerator::Rate{}, static_cast<uint32_t>(SAMPLES_PER_PACKET));
    auto const pts = talker_.presentation_for(tick.first_index);

    // The gate is told this wake's RAW instant (its grace window's clock); decide
    // it once per wake.
    if (gate_.should_transmit(0, raw_now)) {
        if (auto* slot = talker_.slot_for(0); slot != nullptr) {
            talker_.transmit_am824(*slot, pts, static_cast<uint32_t>(SAMPLES_PER_PACKET), audio_buffer_);
        }
    }
    // The media thread logs nothing: what the port did not send goes with the next flush.
    (void)talker_.flush_tx();
}

void AvbEntityAm824IO::configure_filter(double const freq_hz, double const gain_db, double const q)
{
    double const sample_rate_recip = 1.0 / static_cast<double>(SAMPLE_RATE);

    // Apply the same peak EQ coefficients to all per-channel biquad filters
    for (size_t ch = 0; ch < channels_; ++ch) {
        biquads_[ch].coeffs.calculate_peak(
            {.sample_rate_recip = sample_rate_recip, .frequency = freq_hz, .q = q, .gain_db = gain_db, .channel = 0});
        biquads_[ch].reset();
    }
}

}  // namespace statusbar::avb_entity
