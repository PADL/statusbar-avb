// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AVB Entity Stereo I/O Implementation
/// Implements the AvbEntityStereoIO class for stereo audio passthrough with DSP

#include "statusbar/avb_entity/avb_entity_stereo_io.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_adp.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_stream_rx_handler.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/dsp/dsp.hpp"
#include "statusbar/dsp/dsp_biquad.hpp"
#include "statusbar/dsp/dsp_vec_base.hpp"
#include "statusbar/gptp/gptp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/ieee/ieee_ethernet.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/nanoavb/nanoavb_acmp.hpp"
#include "statusbar/nanoavb/nanoavb_adp.hpp"
#include "statusbar/nanoavb/nanoavb_components.hpp"
#include "statusbar/nanoavb/nanoavb_entity.hpp"
#include "statusbar/nanoavb/nanoavb_entity_model.hpp"
#include "statusbar/nanoavb/nanoavb_gptp_sm.hpp"
#include "statusbar/nanoavb/nanoavb_msrp_talker_sm.hpp"
#include "statusbar/nanoavb/nanoavb_mvrp_sm.hpp"
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/nanoavb/nanoavb_supervisor_sm.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/ptpclient/ptpclient.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/catch_or_status.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <expected>
#include <functional>
#include <memory>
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
// Constructor / Destructor
//

AvbEntityStereoIO::AvbEntityStereoIO(AvbEntityStereoIOConfig config)
    // Build the control plane host in place from the hand-built model: 1 talker
    // stream (4 max listeners), 1 listener stream. create_entity_model() reads
    // config_ (constructed first); the host's NanoAvbComponents is non-movable.
    : config_{std::move(config)}
    , host_{create_entity_model(), default_adp_advertiser_config(), 1, 4, 1}
{  // NOLINT(statusbar-block-statements) construction wiring; pre-dates the gate
    // Configure biquad filters for both channels
    configure_filter(config_.filter_freq_hz, config_.filter_gain_db, config_.filter_q);

    // Size the interleaved TX scratch (TalkerStreams reads it in transmit_am824).
    audio_buffer_.assign(SAMPLES_PER_PACKET * CHANNELS, 0.0F);

    // Post-construction setup that needs config-supplied values.
    auto const& entity = host_.components().entity_model.get_entity();

    // Configure talker stream 0 with the hardwired multicast destination MAC.
    ieee::Eui64 stream_id{};
    span_copy(stream_id.span().first(6), entity.entity_id.span().first(6));
    // Taken: the host above was made with one talker stream, and a stream
    // index with no slot is all configure_stream() refuses.
    (void)host_.components().acmp_talker.configure_stream(0, stream_id, config_.talker_dest_mac, config_.vlan_id);

    // The MSRP SR-class domain; the VID itself is registered at start().
    host_.components().msrp_handler.set_domain(DomainInfo{
        .sr_class_id = 6,                   // SR Class A
        .sr_class_priority = 3,             // Priority 3
        .sr_class_vid = config_.vlan_id});  // VLAN ID
}

AvbEntityStereoIO::~AvbEntityStereoIO()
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
// Entity Model Creation
//

namespace {

/// Room for exactly what create_entity_model() adds: one of each descriptor,
/// and an audio cluster each way.
auto stereo_model_capacity() -> EntityModelConfig
{
    return EntityModelConfig{
        .max_configurations = 1,
        .max_audio_units = 1,
        .max_stream_inputs = 1,
        .max_stream_outputs = 1,
        .max_avb_interfaces = 1,
        .max_audio_clusters = 2};
}

/// What the entity can do: one stream each way, on configuration 0.
void set_stereo_capabilities(DescriptorEntity& entity)
{
    entity.entity_capabilities = atdecc::entity_capabilities::AEM_SUPPORTED | atdecc::entity_capabilities::CLASS_A_SUPPORTED |
        atdecc::entity_capabilities::GPTP_SUPPORTED;
    entity.talker_stream_sources.set(1);
    entity.talker_capabilities = atdecc::talker_capabilities::IMPLEMENTED | atdecc::talker_capabilities::AUDIO_SOURCE;
    entity.listener_stream_sinks.set(1);
    entity.listener_capabilities = atdecc::listener_capabilities::IMPLEMENTED | atdecc::listener_capabilities::AUDIO_SINK;
    entity.current_configuration.set(0);
}

/// The strings of the ENTITY descriptor: two from @p config, two fixed.
void name_stereo_entity(DescriptorEntity& entity, AvbEntityStereoIOConfig const& config)
{
    entity.entity_name = AtdeccString{config.entity_name};
    entity.firmware_version = AtdeccString{config.firmware_version};
    entity.group_name = AtdeccString{"Stereo I/O"};
    entity.serial_number = AtdeccString{"000001"};
}

/// The ENTITY descriptor of @p config.
auto stereo_entity(AvbEntityStereoIOConfig const& config) -> DescriptorEntity
{
    DescriptorEntity entity{};
    entity.entity_id = config.entity_id;
    entity.entity_model_id = config.entity_model_id;
    set_stereo_capabilities(entity);
    name_stereo_entity(entity, config);
    return entity;
}

auto stereo_configuration() -> DescriptorConfiguration
{
    DescriptorConfiguration config_desc{};
    config_desc.object_name = AtdeccString{"Default"};
    config_desc.localized_description.set(0xFFFF);
    config_desc.descriptor_counts_count.set(0);
    return config_desc;
}

/// The AVB_INTERFACE: its MAC address is set at run time from the network interface.
auto stereo_avb_interface() -> DescriptorAvbInterface
{
    DescriptorAvbInterface avb_if{};
    avb_if.object_name = AtdeccString{"AVB Port 1"};
    avb_if.localized_description.set(0xFFFF);
    return avb_if;
}

/// What the stream each way has in common. The format is AM824, 48 kHz, two
/// channels, encoded in an EUI-64 (IEC 61883-6 AM824, IEEE 1722.1-2021 Annex
/// A.5). This is a simplified encoding: a proper one would use the full
/// format descriptor structure.
void describe_stereo_stream(DescriptorStream& stream, size_t const buffer_length)
{
    stream.localized_description.set(0xFFFF);
    stream.clock_domain_index.set(0);
    stream.stream_flags.set(0);
    stream.current_format = ieee::Eui64{0x00, 0xA0, 0x02, 0x00, 0x02, 0x01, 0x00, 0x00};
    stream.avb_interface_index.set(0);
    stream.buffer_length.set(buffer_length);
}

/// The STREAM_INPUT or STREAM_OUTPUT (@p descriptor_type) named @p name.
auto stereo_stream(uint16_t const descriptor_type, AtdeccString const& name, size_t const buffer_length) -> DescriptorStream
{
    DescriptorStream stream{};
    stream.descriptor_type.set(descriptor_type);
    stream.object_name = name;
    describe_stereo_stream(stream, buffer_length);
    return stream;
}

}  // namespace

auto AvbEntityStereoIO::create_entity_model() const -> nanoavb::EntityModel
{
    EntityModel model{stereo_model_capacity()};
    model.set_entity(stereo_entity(config_));
    add_descriptors(model);
    return model;
}

void AvbEntityStereoIO::add_descriptors(nanoavb::EntityModel& model)
{
    size_t const buffer_length = SAMPLES_PER_PACKET * CHANNELS * 4;  // 4 bytes per sample (AM824)
    // Each of the four is taken: stereo_model_capacity() gives the model room
    // for exactly these, and a full table is all an add refuses.
    (void)model.add_configuration(stereo_configuration());
    (void)model.add_avb_interface(stereo_avb_interface());                                                              // as above
    (void)model.add_stream_input(stereo_stream(DESCRIPTOR_STREAM_INPUT, AtdeccString{"Stereo In"}, buffer_length));     // as above
    (void)model.add_stream_output(stereo_stream(DESCRIPTOR_STREAM_OUTPUT, AtdeccString{"Stereo Out"}, buffer_length));  // as above
}

//
// Stream-specific control-plane wiring (the host owns the generic SM wiring)
//

void AvbEntityStereoIO::wire_stream_callbacks()
{
    // One talker stream. The host declares the SR class domain for us before these
    // fire, then advertises/withdraws on the MSRP cycle. No transmit gate and no
    // listener hook here -- this entity's readiness is the host's generic SM drive.
    host_.set_advertise_streams([this](TimePoint time) { advertise_talker_stream(time); });
    host_.set_withdraw_streams(
        // talker_withdraw() refuses only a stream that was never handed over,
        // and nothing is declared for that one: there is nothing to undo.
        [this](TimePoint time) { (void)host_.components().msrp_handler.talker_withdraw(talker_stream_id(), time); });

    // (The ACMP talker connection callbacks are registered once, in start(),
    // where the gate publish is wired in — a second log-only registration
    // here would just be overwritten.)
}

//
// Start / Stop
//

auto AvbEntityStereoIO::start(net::MessageReactor& reactor, TimePoint const now) -> Status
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

auto AvbEntityStereoIO::bring_up_control_plane(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    // Bring up the shared control plane (net handlers + generic SM wiring), then
    // attach this entity's stream-specific callbacks.
    gate_.set_logger(host_.ctl_log());
    if (auto status = host_.start_control_plane(reactor, config_.interface_name, now); !status) {
        return status;
    }
    wire_stream_callbacks();
    // The VID, registered on every start: stop() withdraws it with the rest.
    host_.register_vlan(0, config_.vlan_id, now);
    return success();
}

auto AvbEntityStereoIO::open_data_plane(net::MessageReactor& reactor) -> Status
{
    // One stereo 48 kHz AM824 loopback.
    if (auto status = open_talker_slot(); !status) {
        return status;
    }
    if (auto status = open_listener_slot(); !status) {
        return status;
    }
    open_stream_port();
    // TX on the stream port (media-timer egress). A port that did not open is all open_tx()
    // refuses, and open_stream_port() said so: the entity then runs with no streams.
    (void)talker_.open_tx(stream_port_);
    attach_stream_rx(reactor);
    return success();
}

auto AvbEntityStereoIO::resolve_talker_stream() -> statusbar::tsn::StreamId
{
    // The talker stream identity (id + dest MAC) from ACMP stream 0, so the AVTP
    // stream, MSRP reservation, and ACMP all agree. Under MAAP the address is the
    // configured one until the block is defended and published.
    statusbar::tsn::StreamId sid{};
    if (auto const* s = host_.components().acmp_talker.get_stream(0); s != nullptr) {
        (void)statusbar::tsn::load_unchecked(s->stream_id.span(), &sid);
        stream_dest_mac_ = s->stream_dest_mac;
    }
    return sid;
}

auto AvbEntityStereoIO::am824_stream_spec() noexcept -> StreamSpec
{
    return StreamSpec{
        .index = 0,
        .format =
            StreamFormatFields{.kind = StreamKind::am824, .sample_rate_hz = SAMPLE_RATE, .channels = CHANNELS, .bit_depth = 24}};
}

auto AvbEntityStereoIO::open_talker_slot() -> Status
{
    auto const sid = resolve_talker_stream();
    // Deterministic media clock (r=1.0, gPTP-locked): supplies the smooth presentation
    // timestamp for the re-transmitted audio. The stream-output context adds ZERO extra
    // offset -- the timestamp handed to it is already the final presentation time.
    media_clock_ = ptpclient::MediaClockGenerator{ptpclient::MediaClockGenerator::Config{
        .sample_rate_hz = static_cast<double>(SAMPLE_RATE), .presentation_offset_ns = PRESENTATION_OFFSET_NS}};
    // Single AM824 TX slot at 48 kHz stereo (stream 0; no AAF/CRF).
    return talker_.open_stream(am824_stream_spec(), sid, stream_dest_mac_);
}

auto AvbEntityStereoIO::open_listener_slot() -> Status
{
    // Shared listener RX path: one AM824 input slot; the decoded per-channel
    // floats re-assemble the interleaved loopback block, published to the reclock
    // pipe at its presentation time.
    listener_ =
        std::make_unique<ListenerStreams>(config_.lock_tolerance_ns, host_.components(), last_gptp_ns_, /*audio_sink=*/nullptr);
    listener_->set_logger(host_.ctl_log());
    if (auto status = listener_->open_stream(am824_stream_spec()); !status) {
        return status;
    }
    listener_->set_consume(
        0, [this](uint8_t ch, std::span<float const> samples, uint64_t pts, uint64_t /*period*/) { consume_rx(ch, samples, pts); });
    return success();
}

void AvbEntityStereoIO::consume_rx(uint8_t const ch, std::span<float const> const samples, uint64_t const pts)
{
    if (ch >= CHANNELS) {
        return;
    }
    size_t const n = (samples.size() < SAMPLES_PER_PACKET) ? samples.size() : SAMPLES_PER_PACKET;
    for (size_t i = 0; i < n; ++i) {
        rx_block_.samples[(i * CHANNELS) + ch] = samples[i];
    }
    if (ch == (CHANNELS - 1)) {
        // Hand the block to the media thread at its gPTP presentation
        // time; a full pipe drops rather than blocking the RX thread.
        (void)loopback_pipe_.try_publish(pts, rx_block_);
    }
}

void AvbEntityStereoIO::open_stream_port()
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

void AvbEntityStereoIO::attach_stream_rx(net::MessageReactor& reactor)
{
    // RX, kept for the tool's SCHED_FIFO RX timer when stream_rx_rt_timer is set,
    // reactor-drained otherwise, joined at once to what HostTalkerAddresses says.
    std::array<ieee::Eui48, 1> const configured{stream_dest_mac_};
    auto const groups = addresses_.groups_joined_at_start(configured);
    if (auto rx = listener_->attach_rx(stream_port_, groups, reactor, config_.stream_rx_rt_timer)) {
        rt_rx_handler_ = std::move(*rx);
    }
}

void AvbEntityStereoIO::wire_data_plane_callbacks()
{
    // The per-stream transmit gate tracks MSRP Listener Ready + the ACMP connection count.
    host_.set_on_listener_ready(
        [this](nanoavb::StreamId const& stream_id, bool ready, TimePoint) { gate_.note_listener_ready(stream_id, ready); });
    wire_talker_connections();
    // Listener connect/disconnect: MSRP attach (Ready / AskingFailed per the
    // talker's registration) + multicast join/leave, via ListenerStreams.
    host_.components().acmp_listener.set_connection_callbacks(
        [this](uint16_t stream_index, ieee::Eui64 const& stream_id, ieee::Eui48 dest_mac, TimePoint now) {
            listener_->on_listener_connected(stream_index, stream_id, dest_mac, now);
        },
        [this](uint16_t stream_index, TimePoint now) {
            listener_->on_listener_disconnected(stream_index, now, StreamInputLoss::released);
        });
    // AECP GET_COUNTERS: expose the IEEE 1722.1 STREAM_INPUT health counters
    // (Clause 7.4.42) for our single AM824 listener stream (index 0).
    host_.components().aem_handler.set_get_counters(
        [this](uint16_t descriptor_type, uint16_t descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& counters) -> bool {
            if (descriptor_type == DESCRIPTOR_STREAM_INPUT) {
                return (listener_ != nullptr) && listener_->fill_stream_input_counters(descriptor_index, valid, counters);
            }
            return false;
        });
}

void AvbEntityStereoIO::wire_talker_connections()
{
    // The ACMP talker connection log, adding the gate publish -- the media timer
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

auto AvbEntityStereoIO::claim_addresses(net::MessageReactor& reactor, TimePoint const now) -> Status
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
            .our_mac = stream_base_mac_for(config_.interface_name, host_.components().entity_model.get_entity().entity_id),
            .talker = talker_,
            .stream_indices = indices,
            .realtime_ns = realtime_told_ns_,
            .now = now},
        [this](TimePoint const time) { advertise_talker_stream(time); });
}

void AvbEntityStereoIO::advertise_talker_stream(TimePoint const time)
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

auto AvbEntityStereoIO::stop(TimePoint const now) -> Status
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

void AvbEntityStereoIO::close_streams() noexcept
{
    rt_rx_handler_.reset();
    talker_.close_tx();
    if (listener_ != nullptr) {
        listener_->close_rx();
    }
    stream_port_.close();
}

//
// State Queries
//

void AvbEntityStereoIO::print_state() const
{
    logging::console().status(
        "State: supervisor={} gptp={} mvrp[vlan={} declared={} registered={}]",
        logging::static_str(state_string()),
        logging::static_str(host_.gptp_locked() ? "Locked" : "Unlocked"),
        config_.vlan_id,
        logging::static_str(host_.mvrp_declares(config_.vlan_id) ? "yes" : "no"),
        logging::static_str(host_.mvrp_peer_declares(config_.vlan_id) ? "yes" : "no"));
    logging::console().status(
        "  acmp_connections={} stream_tx={} rx_packets={} rx_bad={}",
        host_.components().acmp_talker.connection_count(0),
        talker_.slot_for(0) != nullptr ? talker_.slot_for(0)->tx_packets : 0,
        (listener_ != nullptr) && (listener_->slot_for(0) != nullptr) ? listener_->slot_for(0)->rx_packets.load() : 0,
        (listener_ != nullptr) && (listener_->slot_for(0) != nullptr) ? listener_->slot_for(0)->rx_bad.load() : 0);
    log_port_refusals(logging::console(), PORT_REFUSALS_IN_STATE, port_refusals());
    if (listener_ != nullptr) {
        listener_->print_timing();
    }
}

//
// MSRP talker reservation
//

auto AvbEntityStereoIO::talker_stream_id() const noexcept -> nanoavb::StreamId
{
    nanoavb::StreamId stream_id{};
    if (auto const* stream = host_.components().acmp_talker.get_stream(0); stream != nullptr) {
        (void)statusbar::tsn::load_unchecked(stream->stream_id.span(), &stream_id);
    }
    return stream_id;
}

auto AvbEntityStereoIO::make_talker_srp_info() const -> nanoavb::TalkerStreamSrpInfo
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
    // at 4 bytes each.
    constexpr uint16_t AVTP_AM824_HEADER_BYTES = 32;
    constexpr uint16_t AM824_QUADLET_BYTES = 4;
    info.max_frame_size = static_cast<uint16_t>(AVTP_AM824_HEADER_BYTES + (SAMPLES_PER_PACKET * CHANNELS * AM824_QUADLET_BYTES));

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
void AvbEntityStereoIO::on_link_up(TimePoint time)
{
    addresses_.on_link_up(time);  // MAAP first: the host's Link Up starts ADP, held while it probes
    host_.on_link_up(time);
}
void AvbEntityStereoIO::on_link_down(TimePoint time)
{
    addresses_.on_link_down();
    host_.on_link_down(time);
}
void AvbEntityStereoIO::on_gptp_announce(TimePoint time, bool has_grandmaster)
{
    host_.on_gptp_announce(time, has_grandmaster);
}
void AvbEntityStereoIO::on_timeout(TimePoint time)
{
    host_.on_timeout(time);
}

//
// Audio Processing
//

void AvbEntityStereoIO::process_audio(TimePoint time, realtime::MonotonicRawClock::time_point const raw_now)
{  // NOLINT(statusbar-block-statements) the media tick, pre-dates the gate
    int64_t const gptp_now_ns = time.time_since_epoch().count();
    auto const gptp_now = static_cast<uint64_t>(gptp_now_ns);
    // Publish this media-timer wake's gPTP time so the reactor-path RX drain stamps
    // ingress against it for the STREAM_INPUT LATE/EARLY classification.
    last_gptp_ns_.store(gptp_now_ns, std::memory_order_relaxed);

    // Advance the deterministic media clock (a rate of one, gPTP-locked -- stereo has no
    // separate GPS media clock). first_index anchors the smooth presentation
    // timestamp used for the re-transmitted packets (jitter-free, offset ahead).
    auto const tick = media_clock_.advance(
        realtime::GptpClock0::from_ns(gptp_now_ns),
        ptpclient::MediaClockGenerator::Rate{},
        static_cast<uint32_t>(SAMPLES_PER_PACKET));
    auto const pts_base = talker_.presentation_for(tick.first_index);

    // The gate is told this wake's RAW instant (its grace window's clock); decide
    // it once per wake.
    bool const gate_open = gate_.should_transmit(0, raw_now);

    // Reclock every loopback block whose gPTP presentation time has elapsed onto our
    // local media clock. Both ends run 48 kHz gPTP so the pipe is naturally rate-matched
    // (typically one due block per wake), but drain ALL due blocks to be safe.
    while (auto const block = loopback_pipe_.try_consume_due(gptp_now)) {
        // Copy the interleaved stereo block into the TX scratch (TalkerStreams reads it
        // in transmit_am824). Layout is [s0L,s0R,s1L,s1R,...].
        for (size_t i = 0; i < (SAMPLES_PER_PACKET * CHANNELS); ++i) {
            audio_buffer_[i] = block->samples[i];
        }
        // Process through biquad filters (even indices = left, odd = right).
        for (size_t i = 0; i < SAMPLES_PER_PACKET; ++i) {
            audio_buffer_[(i * 2)] = biquad_left_(audio_buffer_[(i * 2)]);
            audio_buffer_[(i * 2) + 1] = biquad_right_(audio_buffer_[(i * 2) + 1]);
        }
        // Call custom audio callback if set.
        if (audio_callback_) {
            audio_callback_(std::span{audio_buffer_}, SAMPLES_PER_PACKET);
        }
        // Re-transmit the processed audio, gated on an admitted downstream listener.
        if (gate_open) {
            if (auto* slot = talker_.slot_for(0); slot != nullptr) {
                talker_.transmit_am824(*slot, pts_base, static_cast<uint32_t>(SAMPLES_PER_PACKET), audio_buffer_);
            }
        }
        // The media thread logs nothing: what the port did not send goes with the next flush.
        (void)talker_.flush_tx();
    }
}

void AvbEntityStereoIO::configure_filter(double const freq_hz, double const gain_db, double const q)
{
    double const sample_rate_recip = 1.0 / static_cast<double>(SAMPLE_RATE);

    // Configure peak EQ filter for both channels
    // Negative gain = cut, positive gain = boost
    biquad_left_.coeffs.calculate_peak(
        {.sample_rate_recip = sample_rate_recip, .frequency = freq_hz, .q = q, .gain_db = gain_db, .channel = 0});
    biquad_right_.coeffs.calculate_peak(
        {.sample_rate_recip = sample_rate_recip, .frequency = freq_hz, .q = q, .gain_db = gain_db, .channel = 0});

    // Reset filter states
    biquad_left_.reset();
    biquad_right_.reset();
}

}  // namespace statusbar::avb_entity
