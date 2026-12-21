// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The kit at its stream bound, with no network: MAX_ENTITY_STREAMS outputs and
// inputs (16 AAF 32-channel + 4 CRF each way) all open; one more is refused when
// the tables are derived, and an extra slot by the stream paths themselves.

#include "statusbar/avb_entity/avb_entity_kit.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_acmp.hpp"
#include "statusbar/atdecc/atdecc_aecp_mvu.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_audio_mappings_file.hpp"
#include "statusbar/avb_entity/avb_entity_choices_test_support.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_maap.hpp"
#include "statusbar/avb_entity/avb_entity_milan_settings_file.hpp"
#include "statusbar/avb_entity/avb_entity_shaper.hpp"
#include "statusbar/avb_entity/avb_entity_stream_info.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/avb_entity/avb_entity_tone_generator.hpp"
#include "statusbar/avtp/avtp_aaf.hpp"
#include "statusbar/avtp/avtp_am824.hpp"
#include "statusbar/avtp/avtp_crf.hpp"
#include "statusbar/avtp/avtp_maap.hpp"
#include "statusbar/avtp/avtp_maap_handler.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/gptp/gptp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nanoavb/nanoavb_aem_blob_writer.hpp"
#include "statusbar/nanoavb/nanoavb_components.hpp"
#include "statusbar/nanoavb/nanoavb_interfaces_test_support.hpp"
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/nanoavb/nanoavb_test_support.hpp"
#include "statusbar/net/net_ethernet_port.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_test_port.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/srp/srp_msrp_test_support.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_temp_dir.hpp"

#include <unistd.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iterator>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <tuple>
#include <utility>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;
using atdecc::aem::DESCRIPTOR_AVB_INTERFACE;
using atdecc::aem::DESCRIPTOR_CONFIGURATION;
using atdecc::aem::DESCRIPTOR_ENTITY;
using atdecc::aem::DESCRIPTOR_STREAM_INPUT;
using atdecc::aem::DESCRIPTOR_STREAM_OUTPUT;

namespace {

/// AAF 48 kHz INT_24, 32 channels, 6 frames per packet (class A): subtype
/// 0x02, nsr 5, format 3, bit depth 24, channels << 22, frames << 12.
constexpr uint64_t AAF_48K_INT24_32CH = 0x0205031800000000ULL | (uint64_t{32} << 22) | (uint64_t{6} << 12);
/// Milan CRF: AUDIO_SAMPLE, 48 kHz base, interval 96, one timestamp a PDU.
constexpr uint64_t CRF_MILAN_48K = 0x041060010000BB80ULL;

template <typename Descriptor>
auto wire(Descriptor const& desc) -> std::span<uint8_t const>
{
    return std::span{reinterpret_cast<uint8_t const*>(&desc), desc.wire_size()};
}

/// ENTITY + CONFIGURATION + AVB_INTERFACE (with @p priority1, @p clock_identity), @p audio AAF streams then @p crf CRF
/// streams in each direction; with @p identify, CONTROL 0 is an IDENTIFY control.
auto make_blob(
    uint16_t const audio_outputs,
    uint16_t const audio_inputs,
    uint16_t const crf = 1,
    bool const identify = false,
    uint8_t const priority1 = 0,
    ieee::Eui64 const clock_identity = {}) -> std::vector<uint8_t>
{
    nanoavb::AemBlobWriter w;
    atdecc::aem::DescriptorEntity entity{};
    entity.configurations_count = 1;
    entity.talker_stream_sources = static_cast<uint16_t>(audio_outputs + crf);
    entity.listener_stream_sinks = static_cast<uint16_t>(audio_inputs + crf);
    w.add(0, DESCRIPTOR_ENTITY, 0, make_const_span(entity));
    atdecc::aem::DescriptorConfiguration config{};
    w.add(0, DESCRIPTOR_CONFIGURATION, 0, make_const_span(config));
    for (auto const [type, audio] :
         {std::pair{DESCRIPTOR_STREAM_OUTPUT, audio_outputs}, std::pair{DESCRIPTOR_STREAM_INPUT, audio_inputs}}) {
        for (uint16_t index = 0; index < audio + crf; ++index) {
            atdecc::aem::DescriptorStream stream{};
            stream.descriptor_type = type;
            stream.descriptor_index = index;
            stream.current_format.from_uint64(index < audio ? AAF_48K_INT24_32CH : CRF_MILAN_48K);
            w.add(0, type, index, wire(stream));
        }
    }
    atdecc::aem::DescriptorAvbInterface iface{};
    iface.priority1 = priority1;
    iface.clock_identity = clock_identity;
    w.add(0, DESCRIPTOR_AVB_INTERFACE, 0, make_const_span(iface));
    if (identify) {
        atdecc::aem::DescriptorControl control{};
        control.control_type = atdecc::aem::CONTROL_TYPE_IDENTIFY;
        control.control_value_type = 0x0001;  // CONTROL_LINEAR_UINT8
        control.number_of_values = 1;
        w.add(0, atdecc::aem::DESCRIPTOR_CONTROL, 0, wire(control));
    }
    return w.write();
}

/// The multi-rate model's AAF formats: INT_24 8 ch, and the Base formats
/// (Base Audio Formats FIS v1.1 Table 4: INT_32, class A framing).
constexpr uint64_t INT24_8CH_48K = 0x0205031802006000ULL;
constexpr uint64_t INT24_8CH_96K = 0x020703180200C000ULL;
constexpr auto base_format(uint32_t const rate, uint16_t const channels) -> uint64_t
{
    uint64_t const nsr = rate == 96000 ? 0x07 : 0x05;
    return (uint64_t{0x02} << 56) | (nsr << 48) | (uint64_t{0x02} << 40) | (uint64_t{32} << 32) | (uint64_t{channels} << 22) |
        (uint64_t{rate / 8000} << 12);
}
static_assert(base_format(48000, 2) == 0x0205022000806000ULL && base_format(96000, 8) == 0x020702200200C000ULL);

/// IEC 61883-6 AM824, 8 MBLA channels at 48 kHz (SFC 2).
constexpr uint64_t AM824_8CH_48K = 0x00a0020840000800ULL;

/// A multi-rate model: 8 ch INT_24 output and input (+ CRF each) at 48/96 kHz.
/// With @p ports, STREAM_PORT_INPUT 0 has eight 1-channel clusters and no
/// AUDIO_MAP, plus every Milan v1.2 Section 5.3.13 name's descriptor. With
/// @p one_rate the unit lists 48 kHz only and STREAM_PORT_OUTPUT 0 is dynamic.
/// With @p am824 both audio streams also list AM824_8CH_48K.
/// With @p narrow_output the output lists the 2-channel Base format too (and has no map to forbid it).
/// @p port_flags are both stream ports' (IEEE 1722.1-2021 Clause 7.2.13.1).
auto make_multirate_blob(
    bool const ports = false,
    bool const one_rate = false,
    bool const am824 = false,
    bool const narrow_output = false,
    uint16_t const port_flags = 0,
    bool const dynamic_output = false) -> std::vector<uint8_t>
{
    nanoavb::AemBlobWriter w;
    atdecc::aem::DescriptorEntity entity{};
    entity.configurations_count = 1;
    entity.talker_stream_sources = 2;
    entity.listener_stream_sinks = 2;
    w.add(0, DESCRIPTOR_ENTITY, 0, make_const_span(entity));
    atdecc::aem::DescriptorConfiguration config{};
    w.add(0, DESCRIPTOR_CONFIGURATION, 0, make_const_span(config));
    for (auto const type : {DESCRIPTOR_STREAM_OUTPUT, DESCRIPTOR_STREAM_INPUT}) {
        atdecc::aem::DescriptorStream stream{};
        stream.descriptor_type = type;
        stream.descriptor_index = 0;
        stream.current_format.from_uint64(INT24_8CH_48K);
        for (uint32_t const rate : {48000U, 96000U}) {
            (void)stream.push_stream_format(ieee::Eui64{}.from_uint64(rate == 48000 ? INT24_8CH_48K : INT24_8CH_96K));
            for (uint16_t const channels : {1, 2, 4, 6, 8}) {
                if (type == DESCRIPTOR_STREAM_INPUT || channels == 8 || ports || (narrow_output && channels == 2)) {
                    (void)stream.push_stream_format(ieee::Eui64{}.from_uint64(base_format(rate, channels)));
                }
            }
        }
        if (am824) {
            // And each kind the other stream has, which the kit refuses.
            (void)stream.push_stream_format(ieee::Eui64{}.from_uint64(AM824_8CH_48K));
            (void)stream.push_stream_format(ieee::Eui64{}.from_uint64(CRF_MILAN_48K));
        }
        w.add(0, type, 0, wire(stream));
        atdecc::aem::DescriptorStream crf{};
        crf.descriptor_type = type;
        crf.descriptor_index = 1;
        crf.current_format.from_uint64(CRF_MILAN_48K);
        if (am824) {
            (void)crf.push_stream_format(ieee::Eui64{}.from_uint64(AM824_8CH_48K));
        }
        w.add(0, type, 1, wire(crf));
    }
    atdecc::aem::DescriptorAudioUnit unit{};
    unit.current_sampling_rate = uint32_t{48000};
    unit.sampling_rates_count = static_cast<uint16_t>(one_rate ? 1 : 2);
    unit.sampling_rates[0] = uint32_t{48000};
    unit.sampling_rates[1] = static_cast<uint32_t>(one_rate ? 0 : 96000);
    if (ports) {
        unit.number_of_stream_input_ports = uint16_t{1};
        atdecc::aem::DescriptorStreamPort port{};
        port.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT;
        port.port_flags = port_flags;
        port.number_of_clusters = uint16_t{8};
        w.add(0, atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 0, make_const_span(port));
        for (uint16_t c = 0; c < 8; ++c) {
            atdecc::aem::DescriptorAudioCluster cluster{};
            cluster.descriptor_index = c;
            cluster.channel_count = uint16_t{1};
            w.add(0, atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER, c, make_const_span(cluster));
        }
        // STREAM_PORT_OUTPUT 0: one 8-channel cluster under a static
        // identity AUDIO_MAP (and the output lists narrower Base formats
        // than its map: the kit's backstop refuses them).
        unit.number_of_stream_output_ports = uint16_t{1};
        atdecc::aem::DescriptorStreamPort out_port{};
        out_port.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;
        out_port.port_flags = port_flags;
        out_port.number_of_clusters = uint16_t{1};
        out_port.base_cluster = uint16_t{8};
        out_port.number_of_maps = static_cast<uint16_t>(one_rate || dynamic_output ? 0 : 1);
        w.add(0, atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, 0, make_const_span(out_port));
        atdecc::aem::DescriptorAudioCluster out_cluster{};
        out_cluster.descriptor_index = uint16_t{8};
        out_cluster.channel_count = uint16_t{8};
        w.add(0, atdecc::aem::DESCRIPTOR_AUDIO_CLUSTER, 8, make_const_span(out_cluster));
        atdecc::aem::DescriptorAudioMap map{};
        for (uint16_t ch = 0; ch < 8; ++ch) {
            (void)map.push_mapping(
                {.mapping_stream_index = uint16_t{0},
                 .mapping_stream_channel = ch,
                 .mapping_cluster_offset = uint16_t{0},
                 .mapping_cluster_channel = ch});
        }
        if (!one_rate && !dynamic_output) {
            w.add(0, atdecc::aem::DESCRIPTOR_AUDIO_MAP, 0, wire(map));
        }
        atdecc::aem::DescriptorClockSource source{};
        w.add(0, atdecc::aem::DESCRIPTOR_CLOCK_SOURCE, 0, make_const_span(source));
        atdecc::aem::DescriptorClockDomain domain{};
        w.add(0, atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, 0, wire(domain));
        atdecc::aem::DescriptorControl control{};
        control.control_type = atdecc::aem::CONTROL_TYPE_IDENTIFY;
        w.add(0, atdecc::aem::DESCRIPTOR_CONTROL, 0, wire(control));
        atdecc::aem::DescriptorTiming timing{};
        w.add(0, atdecc::aem::DESCRIPTOR_TIMING, 0, wire(timing));
        atdecc::aem::DescriptorPtpInstance instance{};
        w.add(0, atdecc::aem::DESCRIPTOR_PTP_INSTANCE, 0, make_const_span(instance));
        atdecc::aem::DescriptorPtpPort ptp_port{};
        w.add(0, atdecc::aem::DESCRIPTOR_PTP_PORT, 0, make_const_span(ptp_port));
    }
    w.add(0, atdecc::aem::DESCRIPTOR_AUDIO_UNIT, 0, wire(unit));
    atdecc::aem::DescriptorAvbInterface iface{};
    w.add(0, DESCRIPTOR_AVB_INTERFACE, 0, make_const_span(iface));
    return w.write();
}

auto stream_id(uint64_t const value) -> tsn::StreamId
{
    tsn::StreamId sid{};
    ieee::Eui64 const eui = ieee::Eui64{}.from_uint64(value);
    (void)tsn::load_unchecked(eui.span(), &sid);
    return sid;
}

/// Whether ADP is advertising (NanoAvbAdpAdvertiser started, Milan v1.3 Table 5.54's DELAY or WAITING).
auto adp_advertising(nanoavb::NanoAvbAdpAdvertiser const& adp) -> bool
{
    return adp.state() == nanoavb::AdpAdvertiserState::Advertising;
}

}  // namespace

namespace {

/// The controller the fixtures' AEM commands come from.
ieee::Eui64 const TEST_CONTROLLER{0x02, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x01};

struct MilanKit
{
    /// A fixture's change to the model's talker specs and the configuration, before the kit is built.
    using Shape = void (*)(StreamSpecs& talkers, AvbEntityAudioIOConfig& config);

    explicit MilanKit(
        std::optional<bool> const milan,
        uint64_t const entity_low,
        bool const gate = true,
        std::vector<uint8_t> model = make_blob(1, 1),
        std::optional<uint16_t> const crf_clock_source = std::nullopt,
        net::ClockFn clock = net::monotonic_ns,
        bool const signal_presence = false,
        Shape const shape = nullptr)
        : blob{milan == false ? nanoavb::with_classic_profile(model) : std::move(model)}
        , storage{*atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{blob})}
        , talkers{*talker_stream_specs(storage, 0)}
        , listeners{*listener_stream_specs(storage, 0)}
        , config{shaped(make_config(entity_low, gate, signal_presence, milan != false), talkers, shape)}
        , handler{storage, config.entity_id, ieee::Eui64{}, "1.0.0", "kit milan", std::nullopt, /*patch_avb_interface=*/false}
        , kit{config,
              handler,
              talkers,
              listeners,
              48000,
              0,
              crf_clock_source,
              media_clock,
              last_gptp_ns,
              nullptr,
              std::pmr::get_default_resource()}
        , reactor{stop, std::move(clock), 0}
    {
        // A Milan entity's MSRP leaves at once on rLv! (Milan v1.3 Section 4.2.7.2.2), as atdecc.profile = "milan13".
        kit.host().components().msrp_handler.set_instant_leave(milan != false);
    }
    MilanKit(MilanKit const&) = delete;
    auto operator=(MilanKit const&) -> MilanKit& = delete;
    MilanKit(MilanKit&&) = delete;
    auto operator=(MilanKit&&) -> MilanKit& = delete;
    ~MilanKit() { (void)kit.stop(net::read_told_time()); }

    /// The kit's configuration.
    static auto make_config(uint64_t const entity_low, bool const gate, bool const signal_presence = false, bool const milan = true)
        -> AvbEntityAudioIOConfig
    {
        AvbEntityAudioIOConfig c{};
        c.signal_presence = signal_presence;
        c.gate_talker_on_listener = gate;
        c.interface_name = "kit-milan-test0";  // no such interface: no MAC, no sockets
        c.entity_id = ieee::Eui64{}.from_uint64(0x020000fffe000000ULL | entity_low);
        c.stream_address_mode = "static";
        c.milan = milan;          // a Milan model (entity.milan): milan13, and GET_MILAN_INFO to answer
        c.kit_data_plane = true;  // the kit's engines carry the audio: they re-time and route the identity
        return c;
    }

    /// @p c, and the talker specs @p talkers, as @p shape (if any) changes them.
    static auto shaped(AvbEntityAudioIOConfig c, StreamSpecs& talkers, Shape const shape) -> AvbEntityAudioIOConfig
    {
        if (shape != nullptr) {
            shape(talkers, c);
        }
        return c;
    }

    /// Start, capture what the ACMP talker and the AEM handler send, and bring
    /// the control plane to Ready (link up, gPTP locked).
    auto start_ready() -> bool
    {
        auto const now = net::read_told_time();
        if (!kit.start(reactor, now)) {
            return false;
        }
        auto& c = kit.host().components();
        c.acmp_talker.set_tx_response([this](atdecc::AcmpCommandResponse const& r) {
            acmp.push_back(r);
            return true;
        });
        if (c.milan_acmp_talker != nullptr) {
            c.milan_acmp_talker->set_tx_response([this](atdecc::AcmpCommandResponse const& r) {
                acmp.push_back(r);
                return true;
            });
        }
        c.aem_handler.set_send_response([this](ieee::Eui48 const&, std::span<uint8_t const> bytes) {
            aem.emplace_back(bytes.begin(), bytes.end());
            return true;
        });
        kit.on_link_up(now);
        kit.on_gptp_announce(now, true);
        return kit.host().is_ready();
    }

    [[nodiscard]] auto sid(uint16_t const idx) const -> tsn::StreamId
    {
        tsn::StreamId s{};
        (void)tsn::load_unchecked(kit.host().components().talker_stream(idx)->stream_id.span(), &s);
        return s;
    }

    [[nodiscard]] auto advertising(uint16_t const idx) const -> bool
    {
        auto const* t = kit.host().components().msrp_handler.get_talker_stream(sid(idx));
        using State = nanoavb::TalkerReservationState;
        return t != nullptr && t->state != State::Idle && t->state != State::Waiting;  // Waiting declares nothing
    }

    auto acmp_command(uint8_t const type, uint16_t const idx) -> atdecc::AcmpCommandResponse const&
    {
        atdecc::AcmpCommandResponse cmd{};
        cmd.init_command(type);
        cmd.talker_entity_id = config.entity_id;
        cmd.talker_unique_id = idx;
        cmd.listener_entity_id = ieee::Eui64{}.from_uint64(0x0200001111110001ULL);
        auto& c = kit.host().components();
        if (c.milan_acmp_talker != nullptr) {
            (void)c.milan_acmp_talker->receive_command(cmd, net::read_told_time());
        } else {
            (void)c.acmp_talker.receive_command(cmd, net::read_told_time());
        }
        return acmp.back();
    }

    struct AemResult
    {
        uint8_t status{0};
        std::vector<uint8_t> body;
    };
    auto aem_command(uint16_t const command, std::span<uint8_t const> body) -> AemResult
    {
        nanoavb::AemDu header{};
        header.init_command(command, static_cast<uint16_t>(nanoavb::AemDu::AEM_DATA_LENGTH + body.size()));
        header.controller_entity_id = TEST_CONTROLLER;  // a real one: zero is nobody's (Milan v1.3 5.4.5.3)
        std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
        auto const r = kit.host().components().aem_handler.handle_command(header, body, out);
        return {.status = r.status, .body = std::vector<uint8_t>(out.begin(), out.begin() + static_cast<std::ptrdiff_t>(r.size))};
    }
    auto stream_info(uint16_t const idx) -> AemResult
    {
        std::array<uint8_t, 4> body{0x00, 0x06, 0x00, static_cast<uint8_t>(idx)};
        return aem_command(atdecc::AEM_COMMAND_GET_STREAM_INFO, body);
    }

    /// A bridge port declaring a Listener @p decl for talker stream @p idx,
    /// its MSRPDUs fed to the MSRP of AVB interface @p avb_interface until registered.
    void bridge_listener(uint16_t const idx, srp::msrp::ListenerDeclaration const decl, uint16_t const avb_interface = 0)
    {
        if (!bridge_started) {
            bridge_now = net::read_told_time();
            bridge.set_send_pdu([this](std::span<uint8_t const> p) {
                bridge_out.emplace_back(p.begin(), p.end());
                return true;
            });
            bridge.start(bridge_now);
            bridge_started = true;
        }
        (void)bridge.declare_listener(sid(idx), decl, bridge_now);
        for (int i = 0; i < 4; ++i) {
            bridge_now += std::chrono::milliseconds(250);
            bridge.tick(bridge_now);
            for (auto const& p : bridge_out) {
                kit.host().components().msrp(avb_interface).receive_packet(p, bridge_now);
            }
            bridge_out.clear();
        }
    }

    /// The bridge port withdraws its Listener for talker stream @p idx, its MSRPDUs fed to the MSRP of
    /// AVB interface @p avb_interface.
    void bridge_withdraw(uint16_t const idx, uint16_t const avb_interface = 0)
    {
        bridge.withdraw_listener(sid(idx), bridge_now);
        for (int i = 0; i < 4; ++i) {
            bridge_now += std::chrono::milliseconds(250);
            bridge.tick(bridge_now);
            for (auto const& p : bridge_out) {
                kit.host().components().msrp(avb_interface).receive_packet(p, bridge_now);
            }
            bridge_out.clear();
        }
    }

    static auto steady_ns() -> int64_t
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    /// The gate's clock (CLOCK_MONOTONIC_RAW), as the reactor reads it once per event.
    static auto raw_now() -> AvbEntityKit::RawTimePoint { return net::rx_clock_now(); }

    std::vector<uint8_t> blob;
    atdecc::aem::DescriptorStorage storage;
    StreamSpecs talkers;
    StreamSpecs listeners;
    AvbEntityAudioIOConfig config;
    EntityIdentityDescriptorHandler handler;
    ptpclient::MediaClockGenerator media_clock{};
    std::atomic<int64_t> last_gptp_ns{0};
    AvbEntityKit kit;
    itc::StopToken stop{};
    net::MessageReactor reactor;
    std::vector<atdecc::AcmpCommandResponse> acmp;
    std::vector<std::vector<uint8_t>> aem;
    srp::msrp::MsrpParticipant bridge{srp::msrp::MsrpConfig{}, 0xb1d9e};
    std::vector<std::vector<uint8_t>> bridge_out;
    sm::TimePoint bridge_now{};  ///< the bridge's clock, monotonic across declarations
    bool bridge_started{false};
};

auto load_info(std::vector<uint8_t> const& body)
    -> std::pair<atdecc::aem::AemStreamInfoPayload, atdecc::aem::AemStreamInfoIpExtension>
{
    atdecc::aem::AemStreamInfoPayload info{};
    atdecc::aem::AemStreamInfoIpExtension ip{};
    span_load(info, std::span<uint8_t const>{body}.first(atdecc::aem::AemStreamInfoPayload::LENGTH));
    if (body.size() == atdecc::aem::AEM_STREAM_INFO_2021_LENGTH) {
        span_load(ip, std::span<uint8_t const>{body}.subspan(atdecc::aem::AemStreamInfoPayload::LENGTH));
    }
    return {info, ip};
}

/// A SET_MAX_TRANSIT_TIME of @p ns for STREAM_OUTPUT @p index (Milan v1.3 Section 5.4.2.30).
auto max_transit_body(uint16_t const index, uint64_t const ns)
    -> std::array<uint8_t, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH>
{
    atdecc::aem::AemSetMaxTransitTimePayload transit{};
    transit.descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
    transit.descriptor_index = index;
    transit.max_transit_time = ns;
    std::array<uint8_t, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH> body{};
    span_store(body, transit);
    return body;
}

}  // namespace

TEST(avb_entity_kit_bounds, every_stream_of_a_full_model_opens)
{
    constexpr auto audio = static_cast<uint16_t>(MAX_ENTITY_AUDIO_STREAMS);
    constexpr auto crf = static_cast<uint16_t>(MAX_ENTITY_CRF_STREAMS);
    auto const blob = make_blob(audio, audio, crf);
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{blob});
    EXPECT_TRUE(storage.has_value());
    auto const talkers = *talker_stream_specs(*storage, 0);
    auto const listeners = *listener_stream_specs(*storage, 0);

    AvbEntityAudioIOConfig config{};
    config.interface_name = "kit-bounds-test0";  // no such interface: no MAC, no sockets
    config.entity_id = ieee::Eui64{0x02, 0x00, 0x00, 0xff, 0xfe, 0x00, 0x00, 0x01};
    config.stream_address_mode = "static";
    EntityIdentityDescriptorHandler handler{
        *storage, config.entity_id, ieee::Eui64{}, "1.0.0", "kit bounds", std::nullopt, /*patch_avb_interface=*/false};
    ptpclient::MediaClockGenerator media_clock{};
    std::atomic<int64_t> last_gptp_ns{0};
    AvbEntityKit kit{
        config,
        handler,
        talkers,
        listeners,
        48000,
        /*initial_clock_source=*/0,
        /*crf_clock_source_index=*/std::nullopt,
        media_clock,
        last_gptp_ns,
        /*audio_sink=*/nullptr,
        std::pmr::get_default_resource()};
    auto& components = kit.host().components();

    // TX: one ACMP talker stream and one serializer slot per STREAM_OUTPUT.
    for (auto const& spec : talkers) {
        auto const* stream = components.acmp_talker.get_stream(spec.index);
        EXPECT_TRUE(stream != nullptr);
        tsn::StreamId sid{};
        (void)tsn::load_unchecked(stream->stream_id.span(), &sid);
        EXPECT_TRUE(kit.talker().open_stream(spec, sid, stream->stream_dest_mac).has_value());
    }
    EXPECT_EQ(kit.talker().slots_.size(), MAX_ENTITY_AUDIO_STREAMS + MAX_ENTITY_CRF_STREAMS);
    EXPECT_TRUE(kit.talker().slot_for(0)->aaf.has_value());
    for (uint16_t k = 0; k < crf; ++k) {
        EXPECT_TRUE(kit.talker().slot_for(audio + k)->crf.has_value());
        EXPECT_TRUE(kit.talker().toggle_media_clock_restart(audio + k).has_value());
    }

    // RX: one deserializer slot per STREAM_INPUT.
    EXPECT_TRUE(kit.listener() != nullptr);
    for (auto const& spec : listeners) {
        EXPECT_TRUE(kit.listener()->open_stream(spec).has_value());
    }
    EXPECT_EQ(kit.listener()->slots_.size(), MAX_ENTITY_AUDIO_STREAMS + MAX_ENTITY_CRF_STREAMS);
    EXPECT_EQ(kit.listener()->slot_for(0)->aaf->channel_count, uint16_t{32});
    for (uint16_t k = 0; k < crf; ++k) {
        EXPECT_TRUE(kit.listener()->slot_for(audio + k)->crf.has_value());
    }

    // MSRP: a Talker Advertise per talker stream and a Listener Ready per
    // listener stream all fit the participant's tables (MsrpConfig's default
    // 16 refused the 17th).
    auto const now = net::read_told_time();
    for (auto const& spec : talkers) {
        nanoavb::TalkerStreamSrpInfo info{};
        info.stream_id = stream_id(0x0200000000000100ULL + spec.index);
        info.vlan_id = 2;
        info.max_frame_size = AvbEntityKit::talker_tspec(spec, true).max_frame_size;
        info.max_interval_frames = 1;
        EXPECT_TRUE(components.msrp_handler.talker_advertise(info, now).has_value());
    }
    for (auto const& spec : listeners) {
        EXPECT_TRUE(components.msrp_handler.listener_ready(stream_id(0x0200000000000200ULL + spec.index), now).has_value());
    }
    for (auto const& spec : talkers) {
        EXPECT_TRUE(components.msrp_handler.get_talker_stream(stream_id(0x0200000000000100ULL + spec.index)) != nullptr);
    }

    // AEM: every STREAM_INPUT and STREAM_OUTPUT latches its own runtime state
    // (40 entries in a table both directions share); the outputs' STOP
    // reaches the talker slots.
    for (auto const type : {DESCRIPTOR_STREAM_OUTPUT, DESCRIPTOR_STREAM_INPUT}) {
        for (uint16_t index = 0; index < MAX_ENTITY_AUDIO_STREAMS + MAX_ENTITY_CRF_STREAMS; ++index) {
            nanoavb::DescriptorId const id{
                .ref = nanoavb::DescriptorRef{.configuration_index = 0, .descriptor_type = type, .descriptor_index = index}};
            EXPECT_EQ(handler.on_set_descriptor_value(atdecc::AEM_COMMAND_STOP_STREAMING, id, {}), atdecc::AEM_STATUS_SUCCESS);
        }
    }
    for (auto const& spec : talkers) {
        EXPECT_TRUE(kit.talker().stream_stopped(spec.index));
    }
}

//
// The talker streams and the SR class domain: ACMP's picture of each stream and the Talker
// Advertise carry the VLAN and priority the frames are tagged with (Milan v1.3 4.2.7.2.1)
//

namespace kit_domain {

using statusbar::ieee::Eui48;
using statusbar::ieee::Eui64;
using statusbar::nanoavb::DomainInfo;
using TimePoint = statusbar::sm::TimePoint;

namespace {

auto load_file(std::filesystem::path const& path) -> std::vector<uint8_t>
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Talker-only descriptor blob (committed fixture; source: examples/tone.json).
auto entity_tone_bin_path() -> std::filesystem::path
{
    return std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_tone.bin";
}

/// The reactor's clock for a kit started in a test: deterministic, 1 ms a read.
struct FakeClock
{
    std::atomic<int64_t>* now_ns;
    auto operator()() noexcept -> int64_t { return now_ns->fetch_add(1'000'000LL); }
};

/// A MAAP set-up's port with no socket: the handler the set-up made (seeded,
/// prepared, wired) is kept here, and the test drives it as the reactor would.
struct HeldMaapPort
{
    std::unique_ptr<avtp::MaapHandler> handler{};

    /// Take the handler of @p maap's next set-up.
    void open(MaapAddressAcquirer& maap)
    {
        maap.set_port_opener([this](std::unique_ptr<avtp::MaapHandler> made) {
            handler = std::move(made);
            handler->set_send([](Eui48 const&, std::span<uint8_t const>) { return true; });
            return true;
        });
    }

    /// PortOperational! at @p from_ns, then the probes and the announce until the block is defended (B.3).
    void defend(int64_t const from_ns) const
    {
        constexpr int64_t SEC = 1'000'000'000;
        handler->port_operational(from_ns);
        for (int k = 1; (k <= 12) && (!handler->is_acquired()); ++k) {
            handler->tick(from_ns + (k * SEC));
        }
    }
};

/// A kit over the tone blob, the way the tone generator builds its own, with
/// the collaborators the kit binds declared before it. start() brings up its
/// control plane on an interface that does not exist: every socket fails to
/// open (the handlers say so and carry on), so no frame leaves the test, and
/// the protocol handlers are fed by hand.
class KitUnderTest
{
  public:
    explicit KitUnderTest(AvbEntityAudioIOConfig config)
        : config_{std::move(config)}
        , storage_{*atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{config_.descriptor_storage_blob})}
        , handler_{storage_, config_.entity_id, config_.entity_model_id, "1.0", "kit test", std::nullopt, true}
        , talker_specs_{*talker_stream_specs(storage_, 0)}
        , listener_specs_{*listener_stream_specs(storage_, 0)}
        , kit_{
              config_,
              handler_,
              talker_specs_,
              listener_specs_,
              48000,
              0,
              std::nullopt,
              media_clock_,
              last_gptp_ns_,
              nullptr,
              std::pmr::get_default_resource()}
    {}

    auto operator->() noexcept -> AvbEntityKit* { return &kit_; }

    /// The ENTITY descriptor's entity_capabilities, as a controller reads them.
    [[nodiscard]] auto entity_capabilities() -> uint32_t
    {
        atdecc::aem::DescriptorEntity entity{};
        nanoavb::DescriptorId const id{
            .ref = {.configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_ENTITY, .descriptor_index = 0},
            .symbol = 0};
        return handler_.on_get_entity(id, entity) ? entity.entity_capabilities.get() : 0;
    }
    [[nodiscard]] auto talker_specs() const noexcept -> StreamSpecs const& { return talker_specs_; }

    /// Bring the control plane up (or up again), as the tool does at @p now.
    [[nodiscard]] auto start(TimePoint const now) -> bool { return kit_.start(reactor_, now).has_value(); }
    [[nodiscard]] auto stop(TimePoint const now) -> bool { return kit_.stop(now).has_value(); }

  private:
    AvbEntityAudioIOConfig config_;
    itc::StopToken stop_{};
    std::atomic<int64_t> now_ns_{1};
    net::MessageReactor reactor_{stop_, FakeClock{&now_ns_}, 5};
    atdecc::aem::DescriptorStorage storage_;
    EntityIdentityDescriptorHandler handler_;
    StreamSpecs talker_specs_;
    StreamSpecs listener_specs_;
    ptpclient::MediaClockGenerator media_clock_;
    std::atomic<int64_t> last_gptp_ns_{0};
    AvbEntityKit kit_;
};

auto make_config(uint16_t const vlan_id, std::string_view const profile, bool const milan = false) -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig config{};
    config.entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    config.entity_model_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    config.descriptor_storage_blob = load_file(entity_tone_bin_path());
    config.vlan_id = vlan_id;
    config.atdecc_profile = std::string{profile};
    config.milan = milan;
    config.interface_name = "no-such-interface-0";
    // The fixture's interface has no MAAP socket: a test of MAAP says "maap" and opens its
    // port with set_port_opener(); the rest are not about addresses.
    config.stream_address_mode = "static";
    // No sensor of the host the test runs on is read: a test of the readings names files of its own.
    config.sensors_hwmon.clear();
    config.sensors_cpu_times.clear();
    return config;
}

using Profile = nanoavb::AemCommandHandler::Profile;

auto profile_of(KitUnderTest& kit) -> Profile
{
    return kit->host().components().aem_handler.profile();
}

/// The entity_capabilities @p kit advertises in ADP.
auto advertised_capabilities(KitUnderTest& kit) -> uint32_t
{
    return kit->host().components().adp_advertiser.adpdu().entity_capabilities.get();
}

auto milan_info_of(KitUnderTest& kit) -> std::optional<nanoavb::AemCommandHandler::MilanInfo> const&
{
    return kit->host().components().aem_handler.milan_info();
}

/// What the kit says the Class A VLAN is, from every place it is said:
/// the SRP handler's Domain, the frames, ACMP's picture of each stream.
void expect_kit_on_vlan(KitUnderTest& kit, uint16_t const vlan_id, uint8_t const priority)
{
    EXPECT_EQ(kit->host().components().msrp_handler.domain().sr_class_vid, vlan_id);
    EXPECT_EQ(kit->host().components().msrp_handler.domain().sr_class_priority, priority);
    EXPECT_EQ(kit->talker().vlan_id(), vlan_id);
    for (auto const& spec : kit.talker_specs()) {
        auto const stream = kit->host().components().talker_stream(spec.index);
        EXPECT_TRUE(stream.has_value());
        if (stream.has_value()) {
            EXPECT_EQ(stream->stream_vlan_id, vlan_id);
        }
        auto const info = kit->make_talker_srp_info(spec);
        EXPECT_EQ(info.vlan_id, vlan_id);
        EXPECT_EQ(info.priority, priority);
    }
}

/// A bridge on the wire declaring a Class A Domain, its PDUs handed to the
/// kit's MSRP handler.
void bridge_declares_domain(KitUnderTest& kit, DomainInfo const& domain)
{
    std::vector<std::vector<uint8_t>> out;
    nanoavb::MsrpHandler<> bridge{
        statusbar::srp::msrp::MsrpConfig{}, nanoavb::MsrpCallbacks{.send_packet = [&out](std::span<uint8_t const> p) {
            out.emplace_back(p.begin(), p.end());
            return true;
        }}};
    bridge.set_domain(domain);
    TimePoint now{std::chrono::seconds{1}};
    (void)bridge.declare_domain(now);
    for (int round = 0; round < 6; ++round) {
        now += std::chrono::milliseconds{120};
        bridge.tick(now);
        kit->host().components().msrp_handler.tick(now);
        for (auto const& p : out) {
            kit->host().components().msrp_handler.receive_packet(p, now);
            EXPECT_EQ(kit->host().components().msrp_handler.malformed_pdu_count(), 0U);  // every PDU sent is read whole
        }
        out.clear();
    }
}

}  // namespace

TEST(avb_entity_kit_domain, acmp_and_the_talker_advertise_carry_the_configured_vlan)
{
    // VLAN 7, not the headers' default of 2: what ACMP answers (and
    // GET_STREAM_INFO shows) and what the Talker Advertise declares.
    KitUnderTest kit{make_config(7, "classic")};
    EXPECT_FALSE(kit.talker_specs().empty());
    for (auto const& spec : kit.talker_specs()) {
        auto const stream = kit->host().components().talker_stream(spec.index);
        EXPECT_TRUE(stream.has_value());
        if (stream.has_value()) {
            EXPECT_EQ(stream->stream_vlan_id, 7U);
        }
        auto const info = kit->make_talker_srp_info(spec);
        EXPECT_EQ(info.vlan_id, 7U);
        EXPECT_EQ(info.priority, 3U);
    }
    EXPECT_EQ(kit->talker().vlan_id(), 7U);
}

TEST(avb_entity_kit_domain, an_adopted_domain_moves_acmp_and_the_talker_advertise_with_the_frames)
{
    // Milan v1.3 4.2.7.2.1: the bridge's Class A Domain (priority 5, VLAN 5)
    // replaces ours. The frames moved already; ACMP's picture and the
    // Talker Advertise must say the same, or a listener reserves on VLAN 7
    // priority 3 for frames that arrive on VLAN 5 priority 5.
    KitUnderTest kit{make_config(7, "milan13")};
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});

    auto const& domain = kit->host().components().msrp_handler.domain();
    EXPECT_EQ(domain.sr_class_vid, 5U);
    EXPECT_EQ(domain.sr_class_priority, 5U);
    EXPECT_EQ(kit->talker().vlan_id(), 5U);
    EXPECT_EQ(kit->talker().stream_pcp(), 5U);
    for (auto const& spec : kit.talker_specs()) {
        auto const stream = kit->host().components().talker_stream(spec.index);
        EXPECT_TRUE(stream.has_value());
        if (stream.has_value()) {
            EXPECT_EQ(stream->stream_vlan_id, 5U);
        }
        auto const info = kit->make_talker_srp_info(spec);
        EXPECT_EQ(info.vlan_id, 5U);
        EXPECT_EQ(info.priority, 5U);
    }
}

TEST(avb_entity_kit_domain, a_started_kit_follows_the_domain_it_adopts)
{
    // The adoption hook is installed at construction; bringing the control
    // plane up installs the senders. A Domain adopted after start must still
    // move the frames, ACMP and the Talker Advertise, or the SRP handler
    // declares VLAN 5 for frames that go out on VLAN 7.
    KitUnderTest kit{make_config(7, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    expect_kit_on_vlan(kit, 5, 5);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_domain, after_a_restart_mvrp_registers_the_vlan_the_domain_declares)
{
    // stop() withdraws the VLAN and the Domain; start() registers the VLAN
    // again. It must be the one the Domain in force names, whatever that
    // is after an adoption, or MVRP and the declared Domain disagree until
    // the next adoption.
    KitUnderTest kit{make_config(7, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{3}}));

    auto const& domain = kit->host().components().msrp_handler.domain();
    auto const& mvrp = kit->host().components().mvrp_handler;
    EXPECT_EQ(kit->talker().vlan_id(), domain.sr_class_vid);
    for (uint16_t const vlan_id : {uint16_t{5}, uint16_t{7}}) {
        auto const want = vlan_id == domain.sr_class_vid ? nanoavb::VlanState::Pending : nanoavb::VlanState::Unregistered;
        EXPECT_EQ(mvrp.get_vlan_state(vlan_id), want);
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
}

/// MVRP's registrations, from the kit's point of view: @p registered Pending
/// (or Registered), every other VLAN in @p others Unregistered.
void expect_mvrp_on(KitUnderTest& kit, uint16_t const registered, std::initializer_list<uint16_t> const others)
{
    auto const& mvrp = kit->host().components().mvrp_handler;
    EXPECT_NE(mvrp.get_vlan_state(registered), nanoavb::VlanState::Unregistered);
    for (uint16_t const other : others) {
        EXPECT_EQ(mvrp.get_vlan_state(other), nanoavb::VlanState::Unregistered);
    }
}

TEST(avb_entity_kit_domain, start_returns_to_the_configured_domain)
{
    // Milan v1.3 4.2.7.2.1: "After startup ... a PAAD shall use SR Class
    // Priority 3 and Default VLAN ID 2 for Class A" (the configured Domain).
    // Whatever was adopted before, start() brings the frames, ACMP, the
    // Talker Advertise and MVRP back to it.
    KitUnderTest kit{make_config(7, "milan13")};
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    expect_kit_on_vlan(kit, 5, 5);

    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    expect_kit_on_vlan(kit, 7, 3);
    expect_mvrp_on(kit, 7, {5});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_domain, a_link_up_returns_to_the_configured_domain)
{
    // Milan v1.3 4.2.7.2.1: "... or a Link Up event". A link that bounces
    // onto another bridge starts from the configured Domain and adopts what
    // that bridge declares, not what the last one did.
    KitUnderTest kit{make_config(7, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    expect_kit_on_vlan(kit, 5, 5);
    expect_mvrp_on(kit, 5, {7});

    kit->on_link_up(TimePoint{std::chrono::seconds{3}});
    expect_kit_on_vlan(kit, 7, 3);
    expect_mvrp_on(kit, 7, {5});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
}

TEST(avb_entity_kit_domain, a_classic_kit_keeps_its_configured_domain)
{
    KitUnderTest kit{make_config(7, "classic")};
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    EXPECT_EQ(kit->talker().vlan_id(), 7U);
    for (auto const& spec : kit.talker_specs()) {
        auto const info = kit->make_talker_srp_info(spec);
        EXPECT_EQ(info.vlan_id, 7U);
        EXPECT_EQ(info.priority, 3U);
    }
}

TEST(avb_entity_kit_maap, an_adopted_vlan_survives_the_acquisition_of_a_block)
{
    // The block is acquired on every Link Up (B.3.5.9); publishing it writes
    // each stream's dest MAC into ACMP's picture of the stream, and that
    // picture also carries the VLAN. The VLAN is the Domain's - here the one
    // adopted from the bridge - and must come through the publication as it
    // was, or every Link Up would move the Talker Advertise, the
    // CONNECT_TX_RESPONSE and GET_STREAM_INFO back to the default VLAN while
    // the frames stayed on the adopted one.
    auto config = make_config(2, "milan13");
    config.stream_address_mode = "maap";
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));  // the talker slots exist from here
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    expect_kit_on_vlan(kit, 5, 5);

    std::vector<uint16_t> indices;
    for (auto const& spec : kit.talker_specs()) {
        indices.push_back(spec.index);
    }
    Eui48 const block{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x34};
    MaapAddressAcquirer::publish_block(kit->host().components(), kit->talker(), indices, block);

    for (size_t pos = 0; pos < indices.size(); ++pos) {
        auto const stream = kit->host().components().talker_stream(indices[pos]);
        EXPECT_TRUE(stream.has_value());
        if (stream.has_value()) {
            EXPECT_EQ(stream->stream_vlan_id, 5U);
            EXPECT_TRUE(stream->stream_dest_mac == avtp::maap_block_address(block, static_cast<uint16_t>(pos)));
        }
        auto const* slot = kit->talker().slot_for(indices[pos]);
        EXPECT_TRUE(slot != nullptr && slot->dest_mac == avtp::maap_block_address(block, static_cast<uint16_t>(pos)));
    }
    expect_kit_on_vlan(kit, 5, 5);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

// A MAAP block moves the streams' destinations, so it changes their frames: an offload data plane is told of
// each stream it moves, at the first block and at a new one after a conflict, and of none when the block is the same.
TEST(avb_entity_kit_maap, a_new_block_is_told_as_a_change_of_the_frames)
{
    auto config = make_config(2, "milan13");
    config.stream_address_mode = "maap";
    std::vector<uint16_t> told;  // outlives the kit
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    kit->talker().set_on_frames_changed([&told](uint16_t const idx) { told.push_back(idx); });
    std::vector<uint16_t> indices;
    for (auto const& spec : kit.talker_specs()) {
        indices.push_back(spec.index);
    }
    Eui48 const first{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x34};
    Eui48 const second{0x91, 0xE0, 0xF0, 0x00, 0x56, 0x00};
    MaapAddressAcquirer::publish_block(kit->host().components(), kit->talker(), indices, first);
    EXPECT_TRUE(told == indices);
    MaapAddressAcquirer::publish_block(kit->host().components(), kit->talker(), indices, first);
    EXPECT_EQ(told.size(), indices.size());
    MaapAddressAcquirer::publish_block(kit->host().components(), kit->talker(), indices, second);
    EXPECT_EQ(told.size(), 2 * indices.size());
    auto const* const slot = kit->talker().slot_for(indices.front());
    EXPECT_TRUE(slot != nullptr && slot->dest_mac == avtp::maap_block_address(second, 0));
    kit->talker().set_on_frames_changed({});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

TEST(avb_entity_kit_maap, a_link_up_while_the_link_is_up_is_a_repeat_and_a_restart_starts_afresh)
{
    // The runner raises the start-up Link Up itself and then installs a link
    // monitor that reports the first state it sees, so a kit sees two Link
    // Ups within milliseconds. The second must not reach MAAP, or it restarts
    // the probe sequence the first began (B.3.5.9 PortOperational! from
    // PROBE: five PROBEs for four). What on_link_up() tells the two apart by
    // is the link-up state, which a Link Down ends, and which stop() ends so
    // that the Link Up after a restart begins the acquisition again.
    auto config = make_config(2, "milan13");
    config.stream_address_mode = "maap";
    KitUnderTest kit{std::move(config)};
    EXPECT_FALSE(kit->link_up());

    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_FALSE(kit->link_up());
    auto const down = std::string{kit->host().state_string()};
    kit->on_link_up(TimePoint{std::chrono::seconds{2}});
    EXPECT_TRUE(kit->link_up());
    auto const after_first = std::string{kit->host().state_string()};
    EXPECT_NE(after_first, down);                                                        // the supervisor left Down on the first
    kit->on_link_up(TimePoint{std::chrono::seconds{2} + std::chrono::milliseconds{3}});  // the monitor's first report
    EXPECT_TRUE(kit->link_up());
    EXPECT_EQ(std::string{kit->host().state_string()}, after_first);  // and the repeat changed nothing

    kit->on_link_down(TimePoint{std::chrono::seconds{3}});
    EXPECT_FALSE(kit->link_up());
    kit->on_link_up(TimePoint{std::chrono::seconds{4}});  // a genuine bounce
    EXPECT_TRUE(kit->link_up());

    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
    EXPECT_FALSE(kit->link_up());  // the next start's Link Up is a first one
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{6}}));
    EXPECT_FALSE(kit->link_up());
    kit->on_link_up(TimePoint{std::chrono::seconds{7}});
    EXPECT_TRUE(kit->link_up());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{8}}));
}

// A Link Down clears the carrier of the interface's stream port, so no frame counts late at its kicks while the link
// is away (StreamPort::set_carrier()); the Link Up sets it again. The port has a carrier until told otherwise.
TEST(avb_entity_kit, a_link_down_clears_the_carrier_of_its_stream_port)
{
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit->stream_port().carrier());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    kit->on_link_up(TimePoint{std::chrono::seconds{2}});
    EXPECT_TRUE(kit->stream_port().carrier());
    kit->on_link_down(TimePoint{std::chrono::seconds{3}});
    EXPECT_FALSE(kit->stream_port().carrier());
    kit->on_link_up(TimePoint{std::chrono::seconds{4}});
    EXPECT_TRUE(kit->stream_port().carrier());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{5}}));
}

TEST(avb_entity_kit_maap, the_first_entity_available_waits_for_the_talker_addresses)
{
    // A Milan listener that receives ENTITY_AVAILABLE while the block is still
    // being probed probes at once, is told TALKER_DEST_MAC_FAIL and sits out
    // TMR_RETRY. Under the hold the host's Link Up starts ADP held, its
    // TMR_DELAY running, and owes the ENTITY_AVAILABLE; the acquirer's ready
    // callback releases it. A Link Down cancels the debt and the next Link Up
    // incurs it again. Driven at the host, since the fixture's MAAP socket
    // never opens (see below).
    KitUnderTest kit{make_config(2, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto& host = kit->host();
    auto const advertising = [&host] { return adp_advertising(host.components().adp_advertiser); };
    auto const held = [&host] { return host.components().adp_advertiser.held(); };
    host.hold_adp(true);
    host.on_link_up(TimePoint{std::chrono::seconds{2}});
    EXPECT_TRUE(advertising() && held());  // its TMR_DELAY runs, held
    EXPECT_TRUE(host.adp_owed());
    host.release_adp(TimePoint{std::chrono::seconds{3}});  // the block is defended
    EXPECT_TRUE(advertising() && !held());
    EXPECT_FALSE(host.adp_owed());
    host.release_adp(TimePoint{std::chrono::seconds{3}});  // a re-defend owes nothing
    EXPECT_TRUE(advertising());

    host.on_link_down(TimePoint{std::chrono::seconds{4}});
    EXPECT_FALSE(host.adp_owed());
    EXPECT_FALSE(advertising());
    host.on_link_up(TimePoint{std::chrono::seconds{5}});
    EXPECT_TRUE(host.adp_owed());  // the bounce asks again
    host.on_link_down(TimePoint{std::chrono::seconds{6}});
    EXPECT_FALSE(host.adp_owed());  // and a Link Down before the defend cancels it
    host.release_adp(TimePoint{std::chrono::seconds{7}});
    EXPECT_FALSE(advertising());  // nothing owed: stays down

    host.hold_adp(false);
    host.on_link_up(TimePoint{std::chrono::seconds{8}});
    EXPECT_TRUE(advertising());  // no hold: at once, as a static kit
    EXPECT_FALSE(host.adp_owed());
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{9}}));
}

TEST(avb_entity_kit_maap, the_range_file_holds_one_line_and_reads_back_what_was_written)
{
    SKIP_WITHOUT_STATE_STORE();
    SavedMaapRange const range{.start = Eui48{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x34}, .count = 3};
    EXPECT_EQ(encode_maap_range(range), std::string{"91e0f0001234 3\n"});
    EXPECT_TRUE(decode_maap_range("91e0f0001234 3\n") == std::optional{range});
    EXPECT_TRUE(decode_maap_range("91e0f0001234 3") == std::optional{range});  // the newline is a courtesy
    EXPECT_FALSE(decode_maap_range("").has_value());
    EXPECT_FALSE(decode_maap_range("91e0f0001234").has_value());      // no count
    EXPECT_FALSE(decode_maap_range("91e0f0001234 0\n").has_value());  // a count of 0
    EXPECT_FALSE(decode_maap_range("91e0f0001234 x\n").has_value());
    EXPECT_FALSE(decode_maap_range("91e0f000123g 3\n").has_value());  // not hex
    EXPECT_FALSE(decode_maap_range("001122334455 3\n").has_value());  // outside the dynamic pool
    EXPECT_FALSE(decode_maap_range("91e0f000fdff 2\n").has_value());  // runs off the pool's end
    EXPECT_TRUE(decode_maap_range("91e0f000fdff 1\n").has_value());

    statusbar::test::TempDir const scratch{"maap-range-test"};
    auto const path = (scratch.path() / "range").string();
    EXPECT_FALSE(load_maap_range(path).has_value());  // no file: a fresh draw
    EXPECT_TRUE(save_maap_range(path, range).has_value());
    EXPECT_TRUE(load_maap_range(path) == std::optional{range});
    SavedMaapRange const moved{.start = Eui48{0x91, 0xE0, 0xF0, 0x00, 0xAB, 0xCD}, .count = 2};
    EXPECT_TRUE(save_maap_range(path, moved).has_value());  // replaced, not appended
    EXPECT_TRUE(load_maap_range(path) == std::optional{moved});
    {
        std::ofstream damaged{path, std::ios::trunc};
        damaged << "not a range\n";
    }
    EXPECT_FALSE(load_maap_range(path).has_value());
}

TEST(avb_entity_kit_maap, the_seed_mixes_the_mac_with_the_real_time_clock)
{
    // IEEE 1722-2025 B.3.6.1: a station draws a different sequence after every
    // boot, and two stations booted at one instant draw different ones.
    Eui48 const mac_a{0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    Eui48 const mac_b{0x00, 0x11, 0x22, 0x33, 0x44, 0x56};
    EXPECT_NE(maap_seed(mac_a, 1'700'000'000'000'000'000LL), maap_seed(mac_a, 1'700'000'001'000'000'000LL));
    EXPECT_NE(maap_seed(mac_a, 1'700'000'000'000'000'000LL), maap_seed(mac_b, 1'700'000'000'000'000'000LL));
    EXPECT_EQ(maap_seed(mac_a, 0), mac_a.to_uint64());
    // Never 0, which the handler would read as "the MAC alone".
    EXPECT_EQ(maap_seed(Eui48{}, 0), 1U);
}

// A set-up is told the real-time clock or told none; nothing under the loop reads one. Told none, the seed is the 0
// the handler reads as "the MAC alone".
TEST(avb_entity_kit_maap, a_set_up_told_no_real_time_clock_seeds_from_the_mac_alone)
{
    Eui48 const mac{0x00, 0x11, 0x22, 0x33, 0x44, 0x55};
    constexpr int64_t TOLD = 1'700'000'000'000'000'000LL;
    EXPECT_EQ(maap_seed_told(mac, TOLD), maap_seed(mac, TOLD));
    EXPECT_EQ(maap_seed_told(mac, std::nullopt), uint64_t{0});
    EXPECT_EQ(maap_seed_told(Eui48{}, 0), uint64_t{1});  // told the instant 0 is told: never the "MAC alone" 0
    EXPECT_EQ(MaapAddressAcquirer{}.seed(), uint64_t{0});
}

TEST(avb_entity_kit_tspec, a_milan_kit_declares_table_4_4_frame_sizes_and_a_classic_kit_its_headroom)
{
    // Milan v1.3 Table 4.4 sizes the Talker Advertise's TSpec exactly; the
    // classic profile keeps one sample of headroom per channel.
    KitUnderTest milan{make_config(2, "milan13")};
    KitUnderTest classic{make_config(2, "classic")};
    EXPECT_FALSE(milan.talker_specs().empty());
    for (auto const& spec : milan.talker_specs()) {
        auto const info = milan->make_talker_srp_info(spec);
        bool const am824 = spec.format.kind == StreamKind::am824;  // not a Milan format: its spare sample stays
        EXPECT_EQ(info.max_frame_size, am824 ? srp_max_frame_size(spec.format) : milan_srp_max_frame_size(spec.format));
        EXPECT_EQ(info.max_interval_frames, 1U);
    }
    for (auto const& spec : classic.talker_specs()) {
        auto const info = classic->make_talker_srp_info(spec);
        EXPECT_EQ(info.max_frame_size, srp_max_frame_size(spec.format));
        if (spec.format.kind != StreamKind::crf) {  // CRF is exact under both
            EXPECT_NE(info.max_frame_size, milan_srp_max_frame_size(spec.format));
        }
    }
}

TEST(avb_entity_kit_profile, a_milan_kit_runs_mrp_on_table_4_3_and_a_classic_kit_on_table_10_7)
{
    // Milan v1.3 Table 4.3: joinTime 200 ms, LeaveTime 5000 ms, a leavealltimer
    // of 10 to 15 s, a 1000 ms periodictimer, on MSRP and MVRP alike. Any
    // other profile keeps IEEE 802.1Q Table 10-7, whose LeaveTime is 1000 ms.
    KitUnderTest milan{make_config(2, "milan13")};
    KitUnderTest classic{make_config(2, "classic")};
    EXPECT_TRUE(milan->host().components().msrp_handler.mrp_timers() == nanoavb::MILAN_MRP_TIMERS);
    EXPECT_TRUE(milan->host().components().mvrp_handler.mrp_timers() == nanoavb::MILAN_MRP_TIMERS);
    EXPECT_EQ(nanoavb::MILAN_MRP_TIMERS.join_time.count(), 200);
    EXPECT_EQ(nanoavb::MILAN_MRP_TIMERS.leave_time.count(), 5000);
    EXPECT_EQ(nanoavb::MILAN_MRP_TIMERS.leave_all_time_min.count(), 10000);
    EXPECT_EQ(nanoavb::MILAN_MRP_TIMERS.leave_all_time_max.count(), 15000);
    EXPECT_EQ(nanoavb::MILAN_MRP_TIMERS.periodic_time.count(), 1000);
    EXPECT_TRUE(classic->host().components().msrp_handler.mrp_timers() == srp::mrp::TimerConfig{});
    EXPECT_TRUE(classic->host().components().mvrp_handler.mrp_timers() == srp::mrp::TimerConfig{});
}

TEST(avb_entity_kit_profile, the_loop_does_not_sleep_past_an_mrp_timer)
{
    // The reactor loop waits at most 100 ms a cycle. An MRP jointimer falls
    // due 200 ms after a declaration: the wait is cut to what is left of it,
    // so its message goes out on time and not up to 100 ms late.
    KitUnderTest kit{make_config(2, "classic")};
    auto& msrp = kit->host().components().msrp_handler;
    EXPECT_FALSE(msrp.next_deadline_ns().has_value());  // not running yet
    statusbar::tsn::StreamId sid{ieee::Eui48{0x00, 0x01, 0x02, 0x03, 0x04, 0x05}, 1};
    int64_t const start_ns = 5'000'000'000;
    EXPECT_TRUE(msrp.listener_ready(sid, TimePoint{std::chrono::nanoseconds{start_ns}}).has_value());
    EXPECT_EQ(msrp.next_deadline_ns().value_or(0), start_ns + 200'000'000);
    EXPECT_EQ(kit->poll_timeout_ms(100, start_ns), 100);
    EXPECT_EQ(kit->poll_timeout_ms(100, start_ns + 150'000'000), 50);
    EXPECT_EQ(kit->poll_timeout_ms(100, start_ns + 199'500'000), 1);
    EXPECT_EQ(kit->poll_timeout_ms(100, start_ns + 200'000'000), 0);
}

TEST(avb_entity_kit_profile, a_talker_given_no_presentation_offset_takes_its_profiles)
{
    // Milan v1.3 5.3.7.6: "By default, the PAAD-AE shall use a 2ms Presentation
    // time offset for all its Stream Outputs." An entity held to 1722.1 alone
    // keeps 1 ms. A value the configuration gives is used under either profile.
    auto milan = make_config(2, "milan13");
    auto classic = make_config(2, "classic");
    auto milan_model = make_config(2, "", true);
    EXPECT_EQ(milan.presentation_offset_ns, 0U);
    EXPECT_EQ(effective_presentation_offset_ns(milan), 2'000'000U);
    EXPECT_EQ(effective_presentation_offset_ns(classic), 1'000'000U);
    EXPECT_EQ(effective_presentation_offset_ns(milan_model), 2'000'000U);

    milan.presentation_offset_ns = 1'000'000;
    classic.presentation_offset_ns = 3'000'000;
    EXPECT_EQ(effective_presentation_offset_ns(milan), 1'000'000U);
    EXPECT_EQ(effective_presentation_offset_ns(classic), 3'000'000U);
}

// Milan v1.3 4.3.5.1: "A PAAD shall use destination MAC addresses allocated with MAAP for its Output Streams", the
// default under either profile.
TEST(avb_entity_kit_profile, the_wire_version_given_by_nobody_is_the_profiles_and_the_address_mode_maap)
{
    // Milan v1.3 5.3.3 has the descriptors of IEEE 1722.1-2021; an entity held
    // to 1722.1 alone keeps the 2013/2016 lengths. Milan v1.3 4.3.3.1 has a
    // talker's addresses come from MAAP, and so does 1722.1 alone: two entities
    // of one kind on one network would otherwise share their fixed addresses.
    // What the configuration says is used under either profile.
    auto milan = make_config(2, "milan13");
    auto classic = make_config(2, "classic");
    auto milan_model = make_config(2, "", true);
    auto pinned = make_config(2, "classic", true);
    for (auto* config : {&milan, &classic, &milan_model, &pinned}) {
        config->stream_address_mode.clear();  // the fixture's is "static": here, what nobody names
    }
    EXPECT_TRUE(AvbEntityAudioIOConfig{}.stream_address_mode.empty());
    EXPECT_TRUE(milan.atdecc_version.empty());
    EXPECT_TRUE(milan.stream_address_mode.empty());
    EXPECT_EQ(effective_atdecc_version(milan), std::string_view{"2021"});
    EXPECT_EQ(effective_atdecc_version(classic), std::string_view{"2016"});
    EXPECT_EQ(effective_atdecc_version(milan_model), std::string_view{"2021"});
    EXPECT_EQ(effective_atdecc_version(pinned), std::string_view{"2016"});
    EXPECT_EQ(effective_stream_address_mode(milan), std::string_view{"maap"});
    EXPECT_EQ(effective_stream_address_mode(classic), std::string_view{"maap"});
    EXPECT_EQ(effective_stream_address_mode(milan_model), std::string_view{"maap"});
    EXPECT_EQ(effective_stream_address_mode(pinned), std::string_view{"maap"});

    milan.atdecc_version = "2016";
    milan.stream_address_mode = "static";
    classic.atdecc_version = "2021";
    classic.stream_address_mode = "static";
    EXPECT_EQ(effective_atdecc_version(milan), std::string_view{"2016"});
    EXPECT_EQ(effective_stream_address_mode(milan), std::string_view{"static"});
    EXPECT_EQ(effective_atdecc_version(classic), std::string_view{"2021"});
    EXPECT_EQ(effective_stream_address_mode(classic), std::string_view{"static"});
}

TEST(avb_entity_kit_profile, a_kit_sends_its_descriptors_in_its_profiles_wire_version)
{
    KitUnderTest milan{make_config(2, "milan13")};
    KitUnderTest classic{make_config(2, "classic")};
    EXPECT_FALSE(milan->host().components().aem_handler.legacy_2016());
    EXPECT_TRUE(classic->host().components().aem_handler.legacy_2016());

    auto asked = make_config(2, "milan13");
    asked.atdecc_version = "2016";
    KitUnderTest held{asked};
    EXPECT_TRUE(held->host().components().aem_handler.legacy_2016());
}

TEST(avb_entity_kit_profile, a_milan_entity_says_vendor_unique_and_interface_index_valid)
{
    // Milan v1.3 5.3.3.1 (ENTITY descriptor) and 5.6.2 (ADPDU): both bits are
    // 1. The model authors neither: they follow the entity answering MVU,
    // which a Milan model does under either profile and a plain one under
    // the Milan profile alone.
    using namespace atdecc::entity_capabilities;
    uint32_t const milan_bits = VENDOR_UNIQUE_SUPPORTED | AEM_INTERFACE_INDEX_VALID;
    // What the tone model has: its three flags, and the IDENTIFY control its generator names.
    uint32_t const authored = AEM_SUPPORTED | CLASS_A_SUPPORTED | GPTP_SUPPORTED | AEM_IDENTIFY_CONTROL_INDEX_VALID;

    KitUnderTest plain{make_config(2, "")};
    EXPECT_EQ(plain.entity_capabilities(), authored);
    EXPECT_EQ(advertised_capabilities(plain), authored);

    KitUnderTest milan{make_config(2, "", true)};
    EXPECT_EQ(milan.entity_capabilities(), authored | milan_bits);
    EXPECT_EQ(advertised_capabilities(milan), authored | milan_bits);

    KitUnderTest pinned{make_config(2, "classic", true)};
    EXPECT_EQ(pinned.entity_capabilities(), authored | milan_bits);
    EXPECT_EQ(advertised_capabilities(pinned), authored | milan_bits);

    // The Milan profile on a model that does not say it is a Milan one: a Milan device all the same.
    KitUnderTest opted_in{make_config(2, "milan13")};
    EXPECT_EQ(opted_in.entity_capabilities(), authored | milan_bits);
    EXPECT_EQ(advertised_capabilities(opted_in), authored | milan_bits);
}

TEST(avb_entity_kit_profile, an_empty_profile_is_the_models_and_an_explicit_one_wins)
{
    // Nothing said: a plain 1722.1 model answers to 1722.1 and has no Milan info.
    KitUnderTest plain{make_config(2, "")};
    EXPECT_FALSE(plain->milan_profile());
    EXPECT_EQ(profile_of(plain), Profile::classic);
    EXPECT_FALSE(milan_info_of(plain).has_value());

    // Nothing said of a Milan model: Milan v1.3, and GET_MILAN_INFO to answer.
    KitUnderTest milan{make_config(2, "", true)};
    EXPECT_TRUE(milan->milan_profile());
    EXPECT_EQ(profile_of(milan), Profile::milan13);
    EXPECT_TRUE(milan_info_of(milan).has_value());

    // An explicit profile wins; the model stays a Milan device for GET_MILAN_INFO.
    KitUnderTest pinned{make_config(2, "classic", true)};
    EXPECT_FALSE(pinned->milan_profile());
    EXPECT_EQ(profile_of(pinned), Profile::classic);
    EXPECT_TRUE(milan_info_of(pinned).has_value());

    // Held to Milan v1.3 by the profile alone: its connection management is run by BIND_STREAM and
    // found by GET_MILAN_INFO (5.4.4.1, 5.4.4.6), so the entity answers them.
    KitUnderTest opted_in{make_config(2, "milan13")};
    EXPECT_TRUE(opted_in->milan_profile());
    EXPECT_EQ(profile_of(opted_in), Profile::milan13);
    EXPECT_TRUE(milan_info_of(opted_in).has_value());
    EXPECT_TRUE(milan_info_of(opted_in) == milan_info_of(milan));
}

TEST(avb_entity_kit_profile, the_milan_info_comes_from_the_configuration)
{
    auto config = make_config(2, "", true);
    config.milan_features_flags = atdecc::MVU_FEATURE_TALKER_DYNAMIC_MAPPINGS_WHILE_RUNNING;
    config.milan_certification_version = "1.2";
    config.milan_specification_version = "1.3.0.0";
    KitUnderTest kit{config};
    auto const& info = milan_info_of(kit);
    EXPECT_TRUE(info.has_value());
    if (info) {
        EXPECT_EQ(
            info->features_flags, atdecc::MVU_FEATURE_TALKER_DYNAMIC_MAPPINGS_WHILE_RUNNING | atdecc::MVU_FEATURE_MVU_BINDING);
        EXPECT_EQ(info->certification_version, atdecc::mvu_version(1, 2));
        EXPECT_EQ(info->specification_version, atdecc::mvu_version(1, 3));
    }

    // Defaults: no certification, Milan 1.3, and the one feature the Milan profile brings.
    KitUnderTest defaults{make_config(2, "", true)};
    auto const& given = milan_info_of(defaults);
    EXPECT_TRUE(given.has_value());
    if (given) {
        EXPECT_EQ(given->features_flags, atdecc::MVU_FEATURE_MVU_BINDING);
        EXPECT_EQ(given->certification_version, 0U);
        EXPECT_EQ(given->specification_version, atdecc::mvu_version(1, 3));
    }

    // A version that is not dotted numbers falls back to the default, and is logged.
    auto bad = make_config(2, "", true);
    bad.milan_certification_version = "one point two";
    bad.milan_specification_version = "1.3.";
    KitUnderTest fallback{bad};
    auto const& fell = milan_info_of(fallback);
    EXPECT_TRUE(fell.has_value());
    if (fell) {
        EXPECT_EQ(fell->certification_version, 0U);
        EXPECT_EQ(fell->specification_version, atdecc::mvu_version(1, 3));
    }
}

// A Milan device (entity.milan) with no atdecc.profile runs milan13 throughout: its entity profile
// (MRP timers, ACMP) and its AEM handler, and it adopts the bridge's Class A Domain (Milan v1.3 4.2.7.2.1).
TEST(avb_entity_kit_domain, a_milan_device_without_a_profile_runs_milan13)
{
    KitUnderTest kit{make_config(7, "", true)};
    EXPECT_TRUE(kit->host().components().acmp_is_milan());
    EXPECT_TRUE(kit->host().components().aem_handler.profile() == nanoavb::AemCommandHandler::Profile::milan13);
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    EXPECT_EQ(kit->talker().vlan_id(), 5U);
    EXPECT_EQ(kit->host().components().msrp_handler.domain().sr_class_vid, 5U);
}

TEST(avb_entity_kit_profile, mvu_binding_is_advertised_when_bind_stream_is_answered_and_only_then)
{
    // Milan v1.3 5.4.4.6: the flag says the commands are implemented. They
    // are under the Milan profile, whatever the configuration leaves out,
    // and are not under IEEE 1722.1 connection management, whatever it claims.
    // REDUNDANCY likewise follows the redundant streams the entity runs (none
    // here); a flag the kit does not decide passes through.
    auto claimed = make_config(2, "classic", true);
    claimed.milan_features_flags =
        atdecc::MVU_FEATURE_MVU_BINDING | atdecc::MVU_FEATURE_REDUNDANCY | atdecc::MVU_FEATURE_TALKER_SIGNAL_PRESENCE;
    KitUnderTest classic{claimed};
    EXPECT_FALSE(classic->host().components().acmp_is_milan());
    EXPECT_EQ(milan_info_of(classic)->features_flags, atdecc::MVU_FEATURE_TALKER_SIGNAL_PRESENCE);

    KitUnderTest milan{make_config(2, "", true)};
    EXPECT_TRUE(milan->host().components().acmp_is_milan());
    EXPECT_EQ(milan_info_of(milan)->features_flags, atdecc::MVU_FEATURE_MVU_BINDING);
}

//
// SET_SAMPLING_RATE - IEEE 1722.1-2021 Clause 7.4.21
//

namespace {

constexpr uint64_t AAF_48K_8CH = 0x0205022002006000ULL;  // AAF 48k INT_32 8ch 6 samples/frame
constexpr uint64_t AAF_96K_8CH = 0x020702200200C000ULL;  // AAF 96k INT_32 8ch 12 samples/frame
constexpr uint64_t CRF_48K = 0x041060010000BB80ULL;
Eui64 const RATE_ENTITY{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};  // make_config's
Eui64 const RATE_CONTROLLER_A{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0xA1};
Eui64 const RATE_CONTROLLER_B{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0xB2};
Eui48 const RATE_MAC_A{0x02, 0x00, 0x00, 0x00, 0x00, 0xA1};
Eui48 const RATE_MAC_B{0x02, 0x00, 0x00, 0x00, 0x00, 0xB2};

/// A model whose AUDIO_UNIT 0 lists 48, 96 and 192 kHz, with an AAF stream input and output listing
/// their format at 48 and 96 kHz, a CRF output, and dynamic stream ports (source: entity_rates.json).
auto make_rates_config(std::string_view const profile) -> AvbEntityAudioIOConfig
{
    auto config = make_config(2, profile);
    config.descriptor_storage_blob = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_rates.bin");
    return config;
}

/// One frame the kit's AEM handler sent: where to, and the AECPDU.
struct SentFrame
{
    Eui48 dest{};
    std::vector<uint8_t> frame;

    [[nodiscard]] auto header() const -> atdecc::AemDu
    {
        atdecc::AemDu du{};
        span_load(du, std::span<uint8_t const>{frame});
        return du;
    }
    [[nodiscard]] auto body() const -> std::span<uint8_t const>
    {
        return std::span<uint8_t const>{frame}.subspan(atdecc::AemDu::LENGTH);
    }
};

/// The kit's AEM handler as two controllers see it: commands go in through process_packet(),
/// every frame it sends is kept.
struct RateControllers
{
    KitUnderTest& kit;
    std::vector<SentFrame> sent{};
    uint16_t sequence_id{0};

    explicit RateControllers(KitUnderTest& under_test)
        : kit{under_test}
    {
        kit->host().components().aem_handler.set_send_response([this](Eui48 const& dest, std::span<uint8_t const> const frame) {
            sent.push_back({.dest = dest, .frame = {frame.begin(), frame.end()}});
            return true;
        });
    }

    /// @p controller at @p mac sends AEM @p command with @p body; its response's status.
    auto command(Eui64 const& controller, Eui48 const& mac, uint16_t const command, std::span<uint8_t const> const body) -> uint8_t
    {
        atdecc::AemDu header{};
        header.init_command(command, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
        header.target_entity_id = RATE_ENTITY;
        header.controller_entity_id = controller;
        header.sequence_id = ++sequence_id;
        std::vector<uint8_t> frame(atdecc::AemDu::LENGTH + body.size());
        span_store(std::span{frame}, header);
        std::ranges::copy(body, frame.begin() + atdecc::AemDu::LENGTH);
        size_t const before = sent.size();
        (void)kit->host().components().aem_handler.process_packet(mac, frame, header.target_entity_id);
        auto const response = std::find_if(sent.begin() + static_cast<std::ptrdiff_t>(before), sent.end(), [](SentFrame const& f) {
            return !f.header().is_unsolicited();
        });
        return response != sent.end() ? response->header().status() : uint8_t{0xFF};
    }

    auto set_rate(uint32_t const rate) -> uint8_t
    {
        std::array<uint8_t, atdecc::aem::AemSamplingRatePayload::LENGTH> body{};
        span_store(
            std::span{body},
            atdecc::aem::AemSamplingRatePayload{
                .descriptor_type = atdecc::aem::DESCRIPTOR_AUDIO_UNIT, .descriptor_index = 0, .sampling_rate = rate});
        return command(RATE_CONTROLLER_A, RATE_MAC_A, atdecc::AEM_COMMAND_SET_SAMPLING_RATE, body);
    }

    /// The rate GET_SAMPLING_RATE answers for AUDIO_UNIT 0.
    auto rate() -> uint32_t
    {
        std::array<uint8_t, 4> const body{0x00, 0x02, 0x00, 0x00};
        (void)command(RATE_CONTROLLER_A, RATE_MAC_A, atdecc::AEM_COMMAND_GET_SAMPLING_RATE, body);
        atdecc::aem::AemSamplingRatePayload answer{};
        span_load(answer, sent.back().body());
        return answer.sampling_rate.get();
    }

    /// The format GET_STREAM_FORMAT answers for stream (@p type, @p index).
    auto format(uint16_t const type, uint16_t const index) -> uint64_t
    {
        std::array<uint8_t, 4> const body{0x00, static_cast<uint8_t>(type), 0x00, static_cast<uint8_t>(index)};
        (void)command(RATE_CONTROLLER_A, RATE_MAC_A, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, body);
        ieee::octlet_t word{};
        span_load(word, sent.back().body().subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format)));
        return word.get();
    }

    void register_b()
    {
        (void)command(RATE_CONTROLLER_B, RATE_MAC_B, atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, {});
        sent.clear();
    }

    /// The unsolicited SET_STREAM_FORMATs in sent: (type, index, format).
    [[nodiscard]] auto format_notifications() const -> std::vector<std::tuple<uint16_t, uint16_t, uint64_t>>
    {
        std::vector<std::tuple<uint16_t, uint16_t, uint64_t>> found;
        for (auto const& f : sent) {
            if (f.header().is_unsolicited() && f.header().command_code() == atdecc::AEM_COMMAND_SET_STREAM_FORMAT) {
                atdecc::aem::AemStreamFormatPayload payload{};
                span_load(payload, f.body());
                ieee::octlet_t word{};
                span_load(word, f.body().subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format)));
                found.emplace_back(payload.descriptor_type.get(), payload.descriptor_index.get(), word.get());
            }
        }
        return found;
    }
};

/// What the entity's data plane was asked: each rate with its streams.
struct UnitRateRecorder
{
    std::vector<std::pair<uint32_t, std::vector<AvbEntityKit::RetimedFormat>>> asked{};
    uint8_t answer{atdecc::AEM_STATUS_SUCCESS};

    void install(KitUnderTest& kit)
    {
        kit->set_on_unit_rate_changed([this](uint32_t const rate, std::span<AvbEntityKit::RetimedFormat const> const streams) {
            asked.emplace_back(rate, std::vector<AvbEntityKit::RetimedFormat>{streams.begin(), streams.end()});
            return answer;
        });
    }
};

}  // namespace

TEST(avb_entity_kit_rate, without_a_unit_rate_hook_only_the_rate_in_force_is_accepted)
{
    KitUnderTest kit{make_rates_config("classic")};
    RateControllers controllers{kit};
    EXPECT_EQ(controllers.set_rate(48'000), atdecc::AEM_STATUS_SUCCESS);
    // The data plane keeps its rate, so the unit does not report another (IEEE 1722.1-2021 Clause 7.4.21).
    EXPECT_EQ(controllers.set_rate(96'000), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(controllers.rate(), 48'000U);
    EXPECT_EQ(controllers.format(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, 0), AAF_48K_8CH);
    EXPECT_EQ(kit->sample_rate(), 48'000U);
}

TEST(avb_entity_kit_rate, a_unit_rate_hook_retimes_the_units_streams_notified_after_the_response)
{
    KitUnderTest kit{make_rates_config("classic")};
    RateControllers controllers{kit};
    UnitRateRecorder data_plane;
    data_plane.install(kit);
    controllers.register_b();

    EXPECT_EQ(controllers.set_rate(96'000), atdecc::AEM_STATUS_SUCCESS);
    // The AAF output and input, their layout kept; the CRF output stays.
    EXPECT_EQ(data_plane.asked.size(), size_t{1});
    if (data_plane.asked.size() == 1) {
        auto const& [rate, streams] = data_plane.asked.front();
        EXPECT_EQ(rate, 96'000U);
        EXPECT_EQ(streams.size(), size_t{2});
        EXPECT_TRUE(std::ranges::all_of(streams, [](auto const& s) { return s.from == AAF_48K_8CH && s.to == AAF_96K_8CH; }));
    }
    // The response first, to A; then, to B alone, the rate's notification and each stream's.
    EXPECT_FALSE(controllers.sent.empty());
    EXPECT_FALSE(controllers.sent.front().header().is_unsolicited());
    EXPECT_TRUE(std::ranges::all_of(
        controllers.sent.begin() + 1, controllers.sent.end(), [](SentFrame const& f) { return f.dest == RATE_MAC_B; }));
    EXPECT_EQ(controllers.sent.size(), size_t{4});
    using Notice = std::tuple<uint16_t, uint16_t, uint64_t>;
    EXPECT_TRUE(
        controllers.format_notifications() ==
        (std::vector<Notice>{
            {atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, 0, AAF_96K_8CH}, {atdecc::aem::DESCRIPTOR_STREAM_INPUT, 0, AAF_96K_8CH}}));

    // The descriptors report what the data plane runs.
    EXPECT_EQ(controllers.rate(), 96'000U);
    EXPECT_EQ(controllers.format(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, 0), AAF_96K_8CH);
    EXPECT_EQ(controllers.format(atdecc::aem::DESCRIPTOR_STREAM_INPUT, 0), AAF_96K_8CH);
    EXPECT_EQ(controllers.format(atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, 1), CRF_48K);
    // The kit's specs and engines keep the rate they were built with: the media thread reads them.
    EXPECT_EQ(kit->sample_rate(), 48'000U);
    EXPECT_EQ(kit->talker_specs().front().format.sample_rate_hz, 48'000U);
    EXPECT_EQ(kit->talker_specs().front().format_word, AAF_48K_8CH);
}

TEST(avb_entity_kit_rate, a_refused_or_unlisted_rate_moves_nothing)
{
    KitUnderTest kit{make_rates_config("classic")};
    RateControllers controllers{kit};
    UnitRateRecorder data_plane;
    data_plane.install(kit);
    controllers.register_b();

    // The unit lists 192 kHz, its AAF streams do not: the data plane is not asked.
    EXPECT_EQ(controllers.set_rate(192'000), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_TRUE(data_plane.asked.empty());
    // The data plane refuses: its status, and the rate and formats in force.
    data_plane.answer = atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    EXPECT_EQ(controllers.set_rate(96'000), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(data_plane.asked.size(), size_t{1});
    EXPECT_TRUE(controllers.format_notifications().empty());
    EXPECT_EQ(controllers.rate(), 48'000U);
    EXPECT_EQ(controllers.format(atdecc::aem::DESCRIPTOR_STREAM_INPUT, 0), AAF_48K_8CH);
    EXPECT_EQ(kit->sample_rate(), 48'000U);
}

TEST(avb_entity_kit_rate, a_bound_milan_input_keeps_the_rate)
{
    KitUnderTest kit{make_rates_config("milan13")};
    RateControllers controllers{kit};
    UnitRateRecorder data_plane;
    data_plane.install(kit);
    auto& sinks = *kit->host().components().milan_acmp_listener;
    EXPECT_TRUE(sinks.restore_binding(
        atdecc::MilanBinding{.listener_unique_id = 0, .talker_entity_id = RATE_CONTROLLER_B}, TimePoint{std::chrono::seconds{1}}));

    // Milan v1.3 Section 5.4.2.7: as the input's own SET_STREAM_FORMAT would be.
    EXPECT_EQ(controllers.set_rate(96'000), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_TRUE(data_plane.asked.empty());
    EXPECT_EQ(controllers.rate(), 48'000U);
}

// Milan v1.3 Section 5.4.2.13 lets a PAAD-AE refuse a rate that would leave a mapping on a stream
// at another rate. The kit's data plane hook re-times every stream with its unit, so none is
// left: a mapping held does not refuse the re-time, and holds after it. With no such hook the
// stream would stay at its rate, and the rate is refused.
TEST(avb_entity_kit_rate, a_held_mapping_is_re_timed_with_its_stream)
{
    KitUnderTest kit{make_rates_config("classic")};
    RateControllers controllers{kit};
    auto& aem = kit->host().components().aem_handler;
    auto const mapping = [&controllers](uint16_t const command) {
        std::array<uint8_t, atdecc::aem::AemAudioMappingsCommandHeader::LENGTH + atdecc::aem::AemAudioMapping::LENGTH> body{};
        span_store(
            std::span{body},
            atdecc::aem::AemAudioMappingsCommandHeader{
                .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, .descriptor_index = 0, .number_of_mappings = 1});
        span_store(
            std::span{body}.subspan(atdecc::aem::AemAudioMappingsCommandHeader::LENGTH),
            atdecc::aem::AemAudioMapping{.stream_index = 0, .stream_channel = 0, .cluster_offset = 0, .cluster_channel = 0});
        return controllers.command(RATE_CONTROLLER_A, RATE_MAC_A, command, body);
    };
    EXPECT_EQ(mapping(atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS), atdecc::AEM_STATUS_SUCCESS);
    auto const held = kit->audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 0).size();
    EXPECT_TRUE(held != 0);
    EXPECT_EQ(controllers.set_rate(96'000), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(controllers.rate(), 48'000U);

    UnitRateRecorder data_plane;
    data_plane.install(kit);
    EXPECT_EQ(controllers.set_rate(96'000), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(data_plane.asked.size(), size_t{1});
    EXPECT_EQ(controllers.rate(), 96'000U);
    EXPECT_EQ(kit->audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 0).size(), held);
    EXPECT_TRUE(aem.mappings_hold());
}

}  // namespace kit_domain

using kit_domain::HeldMaapPort;

// A restart with the link up declares the Domain again, which resumes MSRP, and the
// bridge's Class A VID 7 is adopted once it re-declares (Milan v1.2 Section 4.2.7.2.1)
TEST(avb_entity_kit_domain, a_restart_with_the_link_up_adopts_a_bridges_vid)
{
    MilanKit m{std::nullopt, 0x31};
    EXPECT_TRUE(m.start_ready());
    auto& components = m.kit.host().components();
    components.msrp_handler.set_adopt_domain(true);  // as atdecc.profile = "milan13"
    std::vector<std::vector<uint8_t>> bridge_out;
    srp::msrp::MsrpParticipant bridge{srp::msrp::MsrpConfig{}, 0xb1d9e};
    bridge.set_send_pdu([&bridge_out](std::span<uint8_t const> p) {
        bridge_out.emplace_back(p.begin(), p.end());
        return true;
    });
    auto now = net::read_told_time();
    auto const exchange = [&] {
        for (int i = 0; i < 4; ++i) {
            now += std::chrono::milliseconds(250);
            bridge.tick(now);
            for (auto const& p : std::exchange(bridge_out, {})) {
                components.msrp_handler.receive_packet(p, now);
            }
        }
    };
    bridge.start(now);
    (void)bridge.declare_domain(srp::msrp::DomainFirstValue{.sr_class_vid = 7}, now);
    exchange();
    EXPECT_EQ(components.msrp_handler.domain().sr_class_vid, uint16_t{7});

    EXPECT_TRUE(m.kit.stop(net::read_told_time()).has_value());
    EXPECT_TRUE(m.start_ready());
    EXPECT_FALSE(components.msrp_handler.withdrawn());
    components.msrp_handler.set_adopt_domain(true);
    bridge.restart_port(now);  // the bridge's LeaveAll, which the resumed run answers
    exchange();
    EXPECT_EQ(components.msrp_handler.domain().sr_class_vid, uint16_t{7});
    EXPECT_EQ(components.talker_stream(0)->stream_vlan_id, uint16_t{7});
    EXPECT_TRUE(components.mvrp_handler.get_vlan_state(7) != nanoavb::VlanState::Unregistered);
}

// The auto backend opens xdp, else rawnet, the reason xdp did not open kept: on an interface
// that does not exist both refuse, and both reasons are there.
TEST(avb_entity_kit_stream_port, the_auto_backend_tries_xdp_then_rawnet)
{
    MilanKit m{std::nullopt, 0x0A};
    m.config.net_backend = "auto";
    EXPECT_TRUE(m.start_ready());
    EXPECT_TRUE(static_cast<bool>(m.kit.stream_xdp_error()));
    EXPECT_TRUE(static_cast<bool>(m.kit.stream_tx_error()));

    MilanKit r{std::nullopt, 0x0B};
    EXPECT_TRUE(r.start_ready());  // rawnet alone: no xdp tried
    EXPECT_FALSE(static_cast<bool>(r.kit.stream_xdp_error()));
}

// The Milan talker through the kit on a nonexistent interface (sends fail
// quietly): declarations follow probes (Milan v1.2 Section 4.3.3.1), and the
// presentation offset goes through the entity's hook where it has one, never while streaming.

TEST(avb_entity_kit_milan_talker, presentation_offset_through_the_entity)
{
    MilanKit m{std::nullopt, 0x13};
    EXPECT_TRUE(m.start_ready());
    auto const body = max_transit_body(1, 2'500'000);

    // An entity with no hook: the kit's own talker shifts the stream by the difference (Milan v1.3 5.4.2.30).
    EXPECT_EQ(
        m.aem_command(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, max_transit_body(1, 2'250'000)).status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.kit.presentation_offset_ns(1), 2'250'000U);
    EXPECT_EQ(m.kit.talker().presentation_shift(1), 250'000);

    // With the hook: applied, then stored, reported and readable.
    std::vector<std::pair<uint16_t, uint32_t>> applied;
    m.kit.set_on_presentation_offset_changed([&applied](uint16_t const idx, uint32_t const ns) -> uint8_t {
        applied.emplace_back(idx, ns);
        return atdecc::AEM_STATUS_SUCCESS;
    });
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, body).status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE((applied.size() == 1 && applied.front() == std::pair<uint16_t, uint32_t>(1, 2'500'000)));
    EXPECT_EQ(m.kit.presentation_offset_ns(1), 2'500'000U);
    EXPECT_EQ(m.kit.presentation_offset_ns(0), 2'000'000U);
    std::array<uint8_t, 4> get{0x00, 0x06, 0x00, 0x01};
    auto const transit = m.aem_command(atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME, get);
    EXPECT_EQ(transit.status, atdecc::AEM_STATUS_SUCCESS);
    atdecc::aem::AemGetMaxTransitTimeResponsePayload resp{};
    span_load(resp, std::span<uint8_t const>{transit.body}.first(atdecc::aem::AemGetMaxTransitTimeResponsePayload::LENGTH));
    EXPECT_EQ(resp.max_transit_time.get(), uint64_t{2'500'000});

    // The entity may veto; the offset stays.
    m.kit.set_on_presentation_offset_changed([](uint16_t, uint32_t) -> uint8_t { return atdecc::AEM_STATUS_BAD_ARGUMENTS; });
    atdecc::aem::AemSetMaxTransitTimePayload transit_set{};
    transit_set.descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
    transit_set.descriptor_index = uint16_t{1};
    transit_set.max_transit_time = uint64_t{1'000'000};
    std::array<uint8_t, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH> transit_body{};
    span_store(transit_body, transit_set);
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, transit_body).status, atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(m.kit.presentation_offset_ns(1), 2'500'000U);

    // Milan stream outputs cannot be stopped.
    std::array<uint8_t, 4> output{0x00, 0x06, 0x00, 0x00};
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_STOP_STREAMING, output).status, atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_FALSE(m.kit.talker().stream_stopped(0));
}

// IEEE 802.1Q-2022 Clause 35.2.2.8.6: the Talker declares its port's latency at the link speed told,
// and GET_STREAM_INFO reports the value it declares.
TEST(avb_entity_kit_milan_talker, a_talker_advertise_declares_the_port_latency_at_the_link_speed)
{
    MilanKit m{std::nullopt, 0x16};
    EXPECT_TRUE(m.start_ready());
    m.kit.tell_link_speed(100);
    // Every talker's frames queue in class A behind one 1542-octet frame; 80 ns an octet at 100 Mbit/s.
    uint64_t octets = MAX_INTERFERING_FRAME_OCTETS;
    for (auto const& spec : m.kit.talker_specs()) {
        auto const tspec = m.kit.talker_tspec(spec);
        octets += stream_interval_octets(tspec.max_frame_size, tspec.max_interval_frames);
    }
    auto const at_100 = static_cast<uint32_t>((octets * 80) + DEFAULT_TALKER_INTERNAL_LATENCY_NS + MAX_LINK_PROPAGATION_NS);
    EXPECT_EQ(load_info(m.stream_info(0).body).first.msrp_accumulated_latency.get(), at_100);  // not declared yet
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    auto const* declared = m.kit.host().components().msrp_handler.get_talker_stream(m.sid(0));
    EXPECT_TRUE(declared != nullptr);
    EXPECT_EQ(declared != nullptr ? declared->accumulated_latency : 0U, at_100);
}

// Milan v1.3 Section 5.4.2.10.2: in the IEEE 1722.1-2021 layout an output reports the
// AccumulatedLatency its Talker Advertise declares; Milan v1.2's keeps the offset.
TEST(avb_entity_kit_milan_talker, the_2021_layout_reports_the_declared_accumulated_latency)
{
    MilanKit m{std::nullopt, 0x15};
    EXPECT_TRUE(m.start_ready());
    m.kit.set_on_presentation_offset_changed([](uint16_t, uint32_t) -> uint8_t { return atdecc::AEM_STATUS_SUCCESS; });
    atdecc::aem::AemSetMaxTransitTimePayload transit{};
    transit.descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
    transit.max_transit_time = uint64_t{2'500'000};
    std::array<uint8_t, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH> transit_body{};
    span_store(transit_body, transit);
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, transit_body).status, atdecc::AEM_STATUS_SUCCESS);
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    auto const* declared = m.kit.host().components().msrp_handler.get_talker_stream(m.sid(0));
    EXPECT_TRUE(declared != nullptr);

    auto const info = m.stream_info(0);
    EXPECT_EQ(info.status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(info.body.size(), atdecc::aem::AEM_STREAM_INFO_2021_LENGTH);
    auto const payload = load_info(info.body).first;
    EXPECT_TRUE((payload.flags.get() & atdecc::aem::stream_info_flags::MSRP_ACC_LAT_VALID) != 0);
    EXPECT_EQ(payload.msrp_accumulated_latency.get(), declared != nullptr ? declared->accumulated_latency : 1U);

    // GET_MAX_TRANSIT_TIME reads the presentation time offset.
    std::array<uint8_t, 4> get{0x00, 0x06, 0x00, 0x00};
    auto const read = m.aem_command(atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME, get);
    atdecc::aem::AemGetMaxTransitTimeResponsePayload resp{};
    span_load(resp, std::span<uint8_t const>{read.body}.first(atdecc::aem::AemGetMaxTransitTimeResponsePayload::LENGTH));
    EXPECT_EQ(resp.max_transit_time.get(), uint64_t{2'500'000});
}

// Milan v1.3 Table 5.9: the SRP flags of an output in the IEEE 1722.1-2021 layout.
TEST(avb_entity_kit_milan_talker, the_2021_layout_reports_v13_output_flags)
{
    MilanKit m{std::nullopt, 0x16};
    EXPECT_TRUE(m.start_ready());
    namespace f = atdecc::aem::stream_info_flags;
    uint32_t const srp = f::NOT_REGISTERING_SRP | f::REGISTERING_FAILED | f::CONNECTED | f::MSRP_FAILURE_VALID;
    auto const srp_flags = [&m, srp] { return load_info(m.stream_info(0).body).first.flags.get() & srp; };

    // Not declaring: none.
    EXPECT_EQ(srp_flags(), 0U);
    // Declaring, no Listener registered.
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    EXPECT_EQ(srp_flags(), f::NOT_REGISTERING_SRP);
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::AskingFailed);
    EXPECT_EQ(srp_flags(), f::REGISTERING_FAILED);
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready);
    EXPECT_EQ(srp_flags(), f::CONNECTED);
    uint32_t const always = f::STREAM_FORMAT_VALID | f::MSRP_ACC_LAT_VALID | f::STREAM_ID_VALID | f::STREAM_VLAN_ID_VALID;
    EXPECT_EQ(load_info(m.stream_info(0).body).first.flags.get() & always, always);

    // SET_STREAM_INFO's offset is BAD_ARGUMENTS here (Milan v1.3 Section 5.4.2.9).
    m.kit.set_on_presentation_offset_changed([](uint16_t, uint32_t) -> uint8_t { return atdecc::AEM_STATUS_SUCCESS; });
    atdecc::aem::AemStreamInfoPayload set{};
    set.descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
    set.descriptor_index = uint16_t{1};
    set.flags = f::MSRP_ACC_LAT_VALID;
    set.msrp_accumulated_latency = uint32_t{3'000'000};
    std::array<uint8_t, atdecc::aem::AemStreamInfoPayload::LENGTH> body{};
    span_store(body, set);
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_SET_STREAM_INFO, body).status, atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(m.kit.presentation_offset_ns(1), 2'000'000U);
}

// With the transmit gate disabled (bench debugging: every stream transmits)
// the presentation offset is still settable while no Listener is registered:
// "streaming" is Milan's (declaring and a Listener Ready registered).
// Milan v1.3 5.4.2.30: a streaming output refuses SET_MAX_TRANSIT_TIME, the gate disabled or not.
TEST(avb_entity_kit_milan_talker, offset_refused_while_streaming_with_the_gate_disabled)
{
    MilanKit m{std::nullopt, 0x18, /*gate=*/false};
    EXPECT_TRUE(m.start_ready());
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    EXPECT_TRUE(m.advertising(0));
    m.kit.set_on_presentation_offset_changed([](uint16_t, uint32_t) -> uint8_t { return atdecc::AEM_STATUS_SUCCESS; });
    atdecc::aem::AemSetMaxTransitTimePayload set{};
    set.descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
    set.descriptor_index = uint16_t{0};
    set.max_transit_time = uint64_t{3'000'000};
    std::array<uint8_t, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH> body{};
    span_store(body, set);
    auto const before = m.kit.presentation_offset_ns(0);
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, body).status, atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(m.kit.presentation_offset_ns(0), before);
}

namespace {

/// A Milan kit's talker stream 0, probed and registered by a bridge's Listener Ready, run past
/// the 15 s probe window on the MRP clock so only the Listener keeps it declared.
struct ListenerDepartureRig
{
    static constexpr auto STEP = std::chrono::milliseconds{100};

    explicit ListenerDepartureRig(uint64_t const entity_low)
        : m{std::nullopt, entity_low}
    {
        ok = m.start_ready();
        (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
        m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready);
        run(std::chrono::seconds{16}, /*bridge=*/true);
    }

    /// One STEP of the MRP clock: the bridge's MSRPDUs delivered (when @p bridge), the entity ticked.
    void step(bool const bridge)
    {
        m.bridge_now += STEP;
        if (bridge) {
            m.bridge.tick(m.bridge_now);
            deliver();
        }
        m.kit.host().components().msrp_handler.tick(m.bridge_now);
    }
    void run(std::chrono::milliseconds const span, bool const bridge)
    {
        for (auto left = span; left > std::chrono::milliseconds{0}; left -= STEP) {
            step(bridge);
        }
    }
    void deliver()
    {
        for (auto const& p : std::exchange(m.bridge_out, {})) {
            m.kit.host().components().msrp_handler.receive_packet(p, m.bridge_now);
        }
    }
    void leave_all() { m.kit.host().components().msrp_handler.receive_packet(srp::msrp::listener_leave_all_pdu(), m.bridge_now); }

    /// Stream 0 is declared and its gate open, on the gate's clock now.
    [[nodiscard]] auto streaming() -> bool
    {
        return m.advertising(0) && !m.kit.admitted_talker_streams(MilanKit::raw_now()).empty();
    }
    /// Steps (the bridge silent) until stream 0 is neither declared nor admitted; returns the time elapsed.
    auto time_to_withdrawal(std::chrono::milliseconds const limit) -> std::chrono::milliseconds
    {
        auto elapsed = std::chrono::milliseconds{0};
        for (; elapsed < limit && (m.advertising(0) || !m.kit.admitted_talker_streams(MilanKit::raw_now()).empty());
             elapsed += STEP) {
            step(false);
        }
        return elapsed;
    }
    /// SET_MAX_TRANSIT_TIME on stream 0: STREAM_IS_RUNNING while it streams (Milan v1.3 Section 5.4.2.30).
    auto set_offset(uint64_t const offset_ns) -> uint8_t
    {
        atdecc::aem::AemSetMaxTransitTimePayload set{};
        set.descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
        set.descriptor_index = uint16_t{0};
        set.max_transit_time = offset_ns;
        std::array<uint8_t, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH> body{};
        span_store(body, set);
        return m.aem_command(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, body).status;
    }

    MilanKit m;
    bool ok{false};
};

}  // namespace

// Milan v1.3 Sections 4.2.7.2.2 and 5.5.2.5: the last Listener's Lv withdraws the Talker
// Advertise and stops the stream at once, and its settings are no longer STREAM_IS_RUNNING.
TEST(avb_entity_kit_milan_talker, the_last_listeners_leave_withdraws_at_once)
{
    ListenerDepartureRig rig{0x19};
    EXPECT_TRUE(rig.ok);
    rig.m.kit.set_on_presentation_offset_changed([](uint16_t, uint32_t) -> uint8_t { return atdecc::AEM_STATUS_SUCCESS; });
    EXPECT_TRUE(rig.streaming());
    EXPECT_EQ(rig.set_offset(3'000'000), atdecc::AEM_STATUS_STREAM_IS_RUNNING);

    rig.m.bridge.withdraw_listener(rig.m.sid(0), rig.m.bridge_now);
    for (int i = 0; i < 5; ++i) {
        rig.step(true);  // the bridge's Lv goes on its JoinTime
    }
    EXPECT_FALSE(rig.m.advertising(0));
    EXPECT_TRUE(rig.m.kit.admitted_talker_streams(MilanKit::raw_now()).empty());
    EXPECT_FALSE(rig.m.kit.admission_deadline().has_value());
    EXPECT_EQ(rig.set_offset(3'000'000), atdecc::AEM_STATUS_SUCCESS);
}

// A Listener gone without an Lv is retired by the next LeaveAll after LeaveTime (5 s, Milan v1.3
// Table 4.3): the stream is withdrawn then, within 6 s of the LeaveAll, and not before.
TEST(avb_entity_kit_milan_talker, a_listener_lost_through_a_leave_all_withdraws_after_leave_time)
{
    ListenerDepartureRig rig{0x1C};
    EXPECT_TRUE(rig.ok);
    EXPECT_TRUE(rig.streaming());
    rig.leave_all();
    auto const elapsed = rig.time_to_withdrawal(std::chrono::seconds{10});
    EXPECT_TRUE(elapsed >= nanoavb::MILAN_MRP_TIMERS.leave_time);
    EXPECT_TRUE(elapsed <= nanoavb::MILAN_MRP_TIMERS.leave_time + ListenerDepartureRig::STEP);
    EXPECT_FALSE(rig.m.advertising(0));
    EXPECT_FALSE(rig.m.kit.admission_deadline().has_value());
}

// A Listener left in LV by a LeaveAll it was not re-declared in, then withdrawn with an Lv, goes
// LV to MT (IEEE 802.1Q-2022 Clause 10.7.5, Milan v1.3 Section 4.2.7.2.2): the stream stops at once.
TEST(avb_entity_kit_milan_talker, a_listeners_leave_after_a_leave_all_withdraws_at_once)
{
    ListenerDepartureRig rig{0x1E};
    EXPECT_TRUE(rig.ok);
    rig.leave_all();
    EXPECT_TRUE(rig.streaming());
    rig.m.bridge.withdraw_listener(rig.m.sid(0), rig.m.bridge_now);
    for (int i = 0; i < 5; ++i) {
        rig.step(true);  // the bridge's Lv goes on its JoinTime, well within LeaveTime
    }
    EXPECT_FALSE(rig.m.advertising(0));
    EXPECT_TRUE(rig.m.kit.admitted_talker_streams(MilanKit::raw_now()).empty());
}

// A Listener re-declaring within LeaveTime of a LeaveAll (3 s late here) keeps the stream
// declared and streaming throughout.
TEST(avb_entity_kit_milan_talker, a_listener_redeclaring_after_a_leave_all_keeps_streaming)
{
    ListenerDepartureRig rig{0x1D};
    EXPECT_TRUE(rig.ok);
    rig.leave_all();
    rig.m.bridge.receive_pdu(srp::msrp::listener_leave_all_pdu(), rig.m.bridge_now);  // its re-declaration held back
    bool held = true;
    for (int i = 0; i < 30; ++i) {
        rig.step(false);
        held = held && rig.streaming();
    }
    rig.deliver();
    for (int i = 0; i < 100; ++i) {
        rig.step(true);
        held = held && rig.streaming();
    }
    EXPECT_TRUE(held);
}

// ---- What the state directory keeps ----------------------------------------------

namespace {

/// A fresh, empty directory for one test
auto state_dir(std::string const& name) -> std::filesystem::path
{
    auto dir = std::filesystem::temp_directory_path() / ("avb-kit-state-" + std::to_string(::getpid()) + "-" + name);
    std::filesystem::remove_all(dir);
    std::filesystem::create_directories(dir);
    return dir;
}

ieee::Eui48 const CONTROLLER_MAC{0x02, 0x00, 0x00, 0xC0, 0x00, 0x01};

/// The stream-formats file of the MilanKit with @p entity_low in state directory @p dir, its directory made; the
/// entity's other files are beside it.
auto kit_state_path(std::filesystem::path const& dir, uint64_t const entity_low = 0x30) -> std::string
{
    auto const entity_dir = entity_state_dir_path(dir.string(), ieee::Eui64{}.from_uint64(0x020000fffe000000ULL | entity_low));
    std::filesystem::create_directories(entity_dir);
    return entity_state_file_path(entity_dir, entity_state_file::STREAM_FORMATS);
}

/// The file of @p kind beside @p path, in the same entity directory.
auto beside(std::string const& path, std::string_view const kind) -> std::string
{
    return (std::filesystem::path{path}.parent_path() / kind).string();
}

/// The stream formats saved beside @p path; none when there is no file or it cannot be read.
auto saved_formats(std::string const& path) -> SavedStreamFormats
{
    return load_stream_formats(beside(path, entity_state_file::STREAM_FORMATS)).value_or(SavedStreamFormats{});
}

/// The sampling rates saved beside @p path; none when there is no file or it cannot be read.
auto saved_rates(std::string const& path) -> SavedSamplingRates
{
    return load_sampling_rates(beside(path, entity_state_file::SAMPLING_RATES)).value_or(SavedSamplingRates{});
}

/// Whether the clock-sources file beside @p path keeps @p source for clock domain @p domain.
auto saved_source(std::string const& path, uint16_t const domain, uint16_t const source) -> bool
{
    auto const saved = load_clock_sources(beside(path, entity_state_file::CLOCK_SOURCES)).value_or(SavedClockSources{});
    return std::ranges::contains(saved, SavedClockSource{.clock_domain = domain, .clock_source = source});
}

/// A kit keeping its state in the entity directory @p path is in, with a capture of what its
/// MVU handler sends
struct PersistentKit : MilanKit
{
    explicit PersistentKit(
        std::string const& path,
        uint64_t const entity_low = 0x30,
        std::optional<bool> const milan = std::nullopt,
        std::vector<uint8_t> model = make_blob(1, 1),
        bool const gate = true)
        : MilanKit{milan, entity_low, gate, std::move(model)}
    {
        if (!path.empty()) {
            // The state directory the file is in: <state_dir>/<entity ID>/stream-formats.
            config.state_dir = std::filesystem::path{path}.parent_path().parent_path().string();
        }
    }

    /// An AEM command through process_packet (as from the network: the
    /// settings hook runs after the response)
    auto aem_packet(uint16_t const command, std::span<uint8_t const> const body) -> uint8_t
    {
        nanoavb::AemDu header{};
        header.init_command(command, static_cast<uint16_t>(nanoavb::AemDu::AEM_DATA_LENGTH + body.size()));
        header.controller_entity_id = TEST_CONTROLLER;  // a real one: zero is nobody's (Milan v1.3 5.4.5.3)
        header.target_entity_id = config.entity_id;
        std::vector<uint8_t> frame(nanoavb::AemDu::LENGTH + body.size());
        span_store(std::span<uint8_t>{frame}.first(nanoavb::AemDu::LENGTH), header);
        std::ranges::copy(body, frame.begin() + nanoavb::AemDu::LENGTH);
        aem.clear();
        (void)kit.host().components().aem_handler.process_packet(CONTROLLER_MAC, frame, config.entity_id);
        nanoavb::AemDu reply{};
        span_load(reply, std::span<uint8_t const>{aem.front()}.first(nanoavb::AemDu::LENGTH));
        return reply.status();
    }

    /// An MVU command through the MVU handler; the response's status
    auto mvu_packet(uint16_t const command, std::span<uint8_t const> const body) -> uint8_t
    {
        atdecc::AecpMvuDu header{};
        header.init_command(command, static_cast<uint16_t>(body.size()));
        header.common.target_entity_id = config.entity_id;
        std::vector<uint8_t> frame(atdecc::AecpMvuDu::LENGTH + body.size());
        span_store(std::span<uint8_t>{frame}.first(atdecc::AecpMvuDu::LENGTH), header);
        std::ranges::copy(body, frame.begin() + atdecc::AecpMvuDu::LENGTH);
        std::vector<uint8_t> response;
        kit.host().components().aem_handler.set_send_response([&response](ieee::Eui48 const&, std::span<uint8_t const> bytes) {
            response.assign(bytes.begin(), bytes.end());
            return true;
        });
        (void)kit.host().components().aem_handler.process_packet(CONTROLLER_MAC, frame, config.entity_id);
        atdecc::AecpMvuDu reply{};
        span_load(reply, std::span<uint8_t const>{response}.first(atdecc::AecpMvuDu::LENGTH));
        return reply.common.status();
    }

    /// READ_DESCRIPTOR of the ENTITY: its entity_name
    auto entity_name() -> std::string
    {
        atdecc::aem::AemReadDescriptorCommandPayload read{};
        read.descriptor_type = DESCRIPTOR_ENTITY;
        std::array<uint8_t, atdecc::aem::AemReadDescriptorCommandPayload::LENGTH> body{};
        span_store(body, read);
        auto const r = aem_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, body);
        EXPECT_EQ(r.status, atdecc::AEM_STATUS_SUCCESS);
        atdecc::aem::DescriptorEntity entity{};
        span_load_padded(entity, std::span<uint8_t const>{r.body}.subspan(atdecc::aem::AemReadDescriptorResponsePayload::LENGTH));
        return std::string{entity.entity_name.as_string_view()};
    }

    auto set_entity_name(std::string_view const name) -> uint8_t
    {
        std::array<uint8_t, 8 + 64> body{};  // ENTITY 0, name_index 0, configuration 0, the name
        std::ranges::copy(name, body.begin() + 8);
        return aem_packet(atdecc::AEM_COMMAND_SET_NAME, body);
    }

    /// SET_NAME of a descriptor's object_name (name_index 0)
    auto set_object_name(uint16_t const type, uint16_t const index, std::string_view const name) -> uint8_t
    {
        std::array<uint8_t, 8 + 64> body{};  // descriptor type, index, name_index 0, configuration 0, the name
        body[0] = static_cast<uint8_t>(type >> 8U);
        body[1] = static_cast<uint8_t>(type);
        body[2] = static_cast<uint8_t>(index >> 8U);
        body[3] = static_cast<uint8_t>(index);
        std::ranges::copy(name, body.begin() + 8);
        return aem_packet(atdecc::AEM_COMMAND_SET_NAME, body);
    }

    /// READ_DESCRIPTOR of a stream: its object_name
    auto stream_name(uint16_t const type, uint16_t const index) -> std::string
    {
        atdecc::aem::AemReadDescriptorCommandPayload read{};
        read.descriptor_type = type;
        read.descriptor_index = index;
        std::array<uint8_t, atdecc::aem::AemReadDescriptorCommandPayload::LENGTH> body{};
        span_store(body, read);
        auto const r = aem_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, body);
        EXPECT_EQ(r.status, atdecc::AEM_STATUS_SUCCESS);
        atdecc::aem::DescriptorStream stream{};
        span_load_padded(stream, std::span<uint8_t const>{r.body}.subspan(atdecc::aem::AemReadDescriptorResponsePayload::LENGTH));
        return std::string{stream.object_name.as_string_view()};
    }
};

}  // namespace

// SET_NAME is saved (Milan v1.3 5.3.13, the entity-name file); a kit rebuilt on the same
// state directory serves the name in READ_DESCRIPTOR
TEST(avb_entity_kit_persistence, set_name_survives_a_rebuild)
{
    auto const dir = state_dir("name");
    auto const path = kit_state_path(dir, 0x30);
    auto const file = std::filesystem::path{path}.parent_path() / entity_state_file::ENTITY_NAME;
    {
        PersistentKit m{path};
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE(m.entity_name() == "kit milan");
        EXPECT_EQ(m.set_entity_name("FOH bridge"), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(m.entity_name() == "FOH bridge");
        EXPECT_TRUE(std::filesystem::exists(file));
    }
    {
        PersistentKit m{path};
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE(m.entity_name() == "FOH bridge");
        // An empty name: the configured one again, a saved name or not
        EXPECT_EQ(m.set_entity_name(""), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(m.entity_name() == "kit milan");
    }
    std::filesystem::remove_all(dir);
}

// A stream's SET_NAME is served (Milan v1.3 5.3.13), saved in the user-names file and
// restored, and every name change (the entity's too) is told to the hook; a name put back
// at a start is no change and is not told
TEST(avb_entity_kit_persistence, stream_names_are_renameable_saved_and_told)
{
    auto const dir = state_dir("stream-name");
    auto const path = kit_state_path(dir, 0x30);
    std::vector<std::tuple<uint16_t, uint16_t, std::string>> told;
    auto const hook = [&told](uint16_t const type, uint16_t const index, atdecc::aem::AtdeccString const& name) {
        told.emplace_back(type, index, std::string{name.as_string_view()});
    };
    {
        PersistentKit m{path};
        m.handler.set_on_name_changed(hook);
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.set_object_name(DESCRIPTOR_STREAM_INPUT, 0, "Desk"), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(m.set_object_name(DESCRIPTOR_STREAM_OUTPUT, 0, "To FOH"), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(m.set_entity_name("FOH bridge"), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(m.stream_name(DESCRIPTOR_STREAM_INPUT, 0) == "Desk");
        EXPECT_TRUE(m.stream_name(DESCRIPTOR_STREAM_OUTPUT, 0) == "To FOH");
        std::vector<std::tuple<uint16_t, uint16_t, std::string>> const expected{
            {DESCRIPTOR_STREAM_INPUT, 0, "Desk"}, {DESCRIPTOR_STREAM_OUTPUT, 0, "To FOH"}, {DESCRIPTOR_ENTITY, 0, "FOH bridge"}};
        EXPECT_TRUE(told == expected);
    }
    told.clear();
    {
        PersistentKit m{path};
        m.handler.set_on_name_changed(hook);
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE(m.stream_name(DESCRIPTOR_STREAM_INPUT, 0) == "Desk");
        EXPECT_TRUE(m.stream_name(DESCRIPTOR_STREAM_OUTPUT, 0) == "To FOH");
        EXPECT_TRUE(m.entity_name() == "FOH bridge");
        EXPECT_TRUE(told.empty());
        // an empty name clears back to the authored one (empty in this model)
        EXPECT_EQ(m.set_object_name(DESCRIPTOR_STREAM_INPUT, 0, ""), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(m.stream_name(DESCRIPTOR_STREAM_INPUT, 0).empty());
        EXPECT_TRUE(told.size() == 1 && std::get<2>(told[0]).empty());
        // ... and an empty entity name to the configured one, which GET_NAME,
        // READ_DESCRIPTOR and the SET_NAME response report
        told.clear();
        EXPECT_EQ(m.set_entity_name(""), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(m.entity_name() == "kit milan");
        EXPECT_TRUE(told.size() == 1 && std::get<2>(told[0]) == "kit milan");
        auto const& response = m.aem.front();
        EXPECT_TRUE(
            std::string_view{reinterpret_cast<char const*>(response.data()) + nanoavb::AemDu::LENGTH + 8}.starts_with("kit milan"));
    }
    {
        PersistentKit m{path};
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE(m.stream_name(DESCRIPTOR_STREAM_INPUT, 0).empty());
        EXPECT_TRUE(m.stream_name(DESCRIPTOR_STREAM_OUTPUT, 0) == "To FOH");
    }
    std::filesystem::remove_all(dir);
}

namespace {

/// LOCK_ENTITY (@p unlock: UNLOCK) of @p m from another controller, through the AEM handler.
auto lock_entity(MilanKit& m, bool const unlock = false) -> uint8_t
{
    std::array<uint8_t, atdecc::aem::AemLockEntityPayload::LENGTH> lock{};
    lock[3] = unlock ? 0x01 : 0x00;
    nanoavb::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_LOCK_ENTITY, static_cast<uint16_t>(nanoavb::AemDu::AEM_DATA_LENGTH + lock.size()));
    header.controller_entity_id = ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL);
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return m.kit.host().components().aem_handler.handle_command(header, lock, out).status;
}

}  // namespace

// Identify set by other than ATDECC, through the AEM handler or the host, is refused while a
// controller holds the lock under milan13 (Milan v1.3 Section 5.4.2.17)
TEST(avb_entity_kit_lock, a_local_identify_is_refused_while_locked)
{
    MilanKit m{std::nullopt, 0x3A, true, make_blob(1, 1, 1, /*identify=*/true)};
    EXPECT_TRUE(m.start_ready());
    auto& aem = m.kit.host().components().aem_handler;
    aem.set_profile(nanoavb::AemCommandHandler::Profile::classic);  // as atdecc.profile = "classic"
    std::vector<bool> told;
    aem.set_identify_changed([&told](bool const on) { told.push_back(on); });
    EXPECT_EQ(aem.set_local_identify(true), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(lock_entity(m), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.kit.host().set_local_identify(false));  // classic
    m.kit.host().components().aem_handler.set_profile(nanoavb::AemCommandHandler::Profile::milan13);
    EXPECT_EQ(aem.set_local_identify(true), atdecc::AEM_STATUS_ENTITY_LOCKED);
    EXPECT_FALSE(m.kit.host().set_local_identify(true));
    EXPECT_TRUE(told == std::vector<bool>({true, false}));  // the refused changes applied nothing
    EXPECT_EQ(lock_entity(m, true), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.kit.host().set_local_identify(true));
}

// Every local path of the AEM handler answers the lock refusal under milan13
// (Milan v1.3 Section 5.3.4.1), its change not applied
TEST(avb_entity_kit_lock, every_local_aem_path_is_refused_while_locked)
{
    PersistentKit m{"", 0x3B};
    EXPECT_TRUE(m.start_ready());
    auto& aem = m.kit.host().components().aem_handler;
    EXPECT_EQ(lock_entity(m), atdecc::AEM_STATUS_SUCCESS);
    m.kit.host().components().aem_handler.set_profile(nanoavb::AemCommandHandler::Profile::milan13);
    std::array<uint8_t, 8 + atdecc::aem::AtdeccString::LENGTH> name{};
    std::ranges::copy(std::string_view{"Locked"}, name.begin() + 8);
    EXPECT_EQ(aem.apply_local_name(name), atdecc::AEM_STATUS_ENTITY_LOCKED);
    EXPECT_TRUE(m.entity_name() == "kit milan");
    EXPECT_EQ(
        aem.apply_local_audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 0, {}, {}), atdecc::AEM_STATUS_ENTITY_LOCKED);
    std::array<uint8_t, atdecc::aem::AemStreamFormatPayload::LENGTH> format{};
    EXPECT_EQ(aem.apply_local_descriptor_value(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format), atdecc::AEM_STATUS_ENTITY_LOCKED);
}

// The entity renamed by other than ATDECC (the bridge's control socket): as
// a controller's SET_NAME, saved and told to every controller; refused while
// a controller has the entity locked; an empty name is the configured one
TEST(avb_entity_kit_persistence, request_entity_name_is_a_local_set_name)
{
    auto const dir = state_dir("request-name");
    auto const path = kit_state_path(dir, 0x30);
    PersistentKit m{path};
    std::vector<std::string> told;
    m.handler.set_on_name_changed(
        [&told](uint16_t, uint16_t, atdecc::aem::AtdeccString const& name) { told.emplace_back(name.as_string_view()); });
    EXPECT_TRUE(m.start_ready());
    m.kit.host().components().aem_handler.set_profile(
        nanoavb::AemCommandHandler::Profile::classic);  // as atdecc.profile = "classic"
    m.aem.clear();
    EXPECT_EQ(m.kit.request_entity_name("Stage bridge"), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.entity_name() == "Stage bridge");
    EXPECT_TRUE(told.size() == 1 && told[0] == "Stage bridge");
    EXPECT_TRUE(std::filesystem::exists(std::filesystem::path{path}.parent_path() / entity_state_file::ENTITY_NAME));
    EXPECT_EQ(m.kit.request_entity_name(std::string(65, 'x')), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    std::array<uint8_t, atdecc::aem::AemLockEntityPayload::LENGTH> lock{};
    auto const lock_entity = [&m, &lock] {
        nanoavb::AemDu header{};
        header.init_command(atdecc::AEM_COMMAND_LOCK_ENTITY, static_cast<uint16_t>(nanoavb::AemDu::AEM_DATA_LENGTH + lock.size()));
        header.controller_entity_id = ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL);
        std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
        return m.kit.host().components().aem_handler.handle_command(header, lock, out).status;
    };
    EXPECT_EQ(lock_entity(), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_FALSE(m.kit.local_change_refusal().has_value());  // classic (Milan v1.3 Section 5.3.4.1 is milan13's)
    EXPECT_EQ(m.kit.request_entity_name("Locked"), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.entity_name() == "Locked");
    m.kit.host().components().aem_handler.set_profile(nanoavb::AemCommandHandler::Profile::milan13);
    EXPECT_EQ(m.kit.request_entity_name("Other"), atdecc::AEM_STATUS_ENTITY_LOCKED);
    EXPECT_TRUE(m.entity_name() == "Locked");
    lock[3] = 0x01;  // UNLOCK
    EXPECT_EQ(lock_entity(), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_FALSE(m.kit.local_change_refusal().has_value());
    EXPECT_EQ(m.kit.request_entity_name(""), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.entity_name() == "kit milan");
    std::filesystem::remove_all(dir);
}

// The talker presentation offset (SET_STREAM_INFO) is saved and
// handed to the entity's data plane again at the next start
TEST(avb_entity_kit_persistence, presentation_offset_survives_a_rebuild)
{
    auto const dir = state_dir("offset");
    auto const path = kit_state_path(dir, 0x30);
    std::vector<std::pair<uint16_t, uint32_t>> applied;
    auto const hook = [&applied](uint16_t const idx, uint32_t const ns) -> uint8_t {
        applied.emplace_back(idx, ns);
        return atdecc::AEM_STATUS_SUCCESS;
    };
    {
        PersistentKit m{path};
        m.kit.set_on_presentation_offset_changed(hook);
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, max_transit_body(1, 2'500'000)), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(m.kit.presentation_offset_ns(1), 2'500'000U);
    }
    applied.clear();
    {
        PersistentKit m{path};
        m.kit.set_on_presentation_offset_changed(hook);
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE((applied.size() == 1 && applied.front() == std::pair<uint16_t, uint32_t>(1, 2'500'000)));
        EXPECT_EQ(m.kit.presentation_offset_ns(1), 2'500'000U);
        EXPECT_EQ(m.kit.presentation_offset_ns(0), 2'000'000U);
    }
    // An entity with no hook: the kit's own talker puts it back (Milan v1.3 5.4.2.30)
    {
        PersistentKit m{path};
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.kit.presentation_offset_ns(1), 2'500'000U);
        EXPECT_EQ(m.kit.talker().presentation_shift(1), 500'000);
    }
    std::filesystem::remove_all(dir);
}

// The text form of default_mcr_priorities: comma-separated octets, empty for none
TEST(avb_entity_kit, default_mcr_priorities_parse)
{
    EXPECT_TRUE(parse_default_mcr_priorities("224") == std::vector<uint8_t>{224});
    EXPECT_TRUE(parse_default_mcr_priorities("224,0,255") == (std::vector<uint8_t>{224, 0, 255}));
    EXPECT_TRUE(parse_default_mcr_priorities("")->empty());
    EXPECT_FALSE(parse_default_mcr_priorities("256").has_value());
    EXPECT_FALSE(parse_default_mcr_priorities("224,").has_value());
    EXPECT_FALSE(parse_default_mcr_priorities("-1").has_value());
    EXPECT_FALSE(parse_default_mcr_priorities("0x10").has_value());
}

// A saved format the model refuses is dropped at the start: the file is written again with the formats in force,
// here the model's own, which it does not keep; a file that cannot be read leaves the model's formats
TEST(avb_entity_kit_persistence, a_saved_format_the_model_refuses_is_dropped)
{
    auto const dir = state_dir("refused");
    auto const path = kit_state_path(dir, 0x30);
    std::array<SavedStreamFormat, 2> const formats{{
        {.descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = 0, .format = 0x1},
        {.descriptor_type = DESCRIPTOR_STREAM_INPUT, .descriptor_index = 0, .format = AAF_48K_INT24_32CH},
    }};
    EXPECT_TRUE(save_stream_formats(path, formats).has_value());
    {
        PersistentKit m{path};
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE(m.entity_name() == "kit milan");
        EXPECT_TRUE(saved_formats(path).empty());  // the model's own format is nothing to keep
    }
    {
        std::ofstream out{path};
        out << "not the format\n";
    }
    {
        PersistentKit m{path};
        EXPECT_TRUE(m.start_ready());                         // the model's formats stand
        EXPECT_FALSE(load_stream_formats(path).has_value());  // left until a format changes
    }
    std::filesystem::remove_all(dir);
}

// Without the entity's hooks only the stream's own format and the kit's rate
// are accepted, so nothing else is saved
TEST(avb_entity_kit_persistence, formats_and_rates_follow_the_data_plane)
{
    auto const dir = state_dir("formats");
    auto const path = kit_state_path(dir, 0x30);
    PersistentKit m{path};
    EXPECT_TRUE(m.start_ready());
    std::array<uint8_t, 12> body{0x00, 0x05, 0x00, 0x00};  // STREAM_INPUT 0
    ieee::Eui64 other{};
    other.from_uint64(CRF_MILAN_48K);
    span_store(std::span{body}.subspan(4, 8), other);
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, body), atdecc::AEM_STATUS_NOT_SUPPORTED);
    ieee::Eui64 same{};
    same.from_uint64(AAF_48K_INT24_32CH);
    span_store(std::span{body}.subspan(4, 8), same);
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, body), atdecc::AEM_STATUS_SUCCESS);
    std::filesystem::remove_all(dir);
}

// --- Formats and the sampling rate ---------------------------------------------

namespace {

/// SET_STREAM_FORMAT's body: the stream, the format.
auto format_body(uint16_t const type, uint16_t const index, uint64_t const format) -> std::array<uint8_t, 12>
{
    std::array<uint8_t, 12> body{
        static_cast<uint8_t>(type >> 8U),
        static_cast<uint8_t>(type),
        static_cast<uint8_t>(index >> 8U),
        static_cast<uint8_t>(index)};
    span_store(std::span{body}.subspan(4, 8), ieee::Eui64{}.from_uint64(format));
    return body;
}

/// SET_SAMPLING_RATE's body: AUDIO_UNIT 0, the rate.
auto rate_body(uint32_t const rate) -> std::array<uint8_t, 8>
{
    return {
        0x00,
        0x02,
        0x00,
        0x00,
        static_cast<uint8_t>(rate >> 24U),
        static_cast<uint8_t>(rate >> 16U),
        static_cast<uint8_t>(rate >> 8U),
        static_cast<uint8_t>(rate)};
}

/// The multi-rate model's kit, with a format hook that records what the
/// entity was asked.
struct RateKit : PersistentKit
{
    explicit RateKit(
        std::string const& path = {},
        uint64_t const entity_low = 0x70,
        bool const ports = false,
        bool const one_rate = false,
        bool const am824 = false,
        bool const gate = true,
        uint16_t const port_flags = 0,
        bool const dynamic_output = false)
        : PersistentKit{
              path,
              entity_low,
              std::nullopt,
              make_multirate_blob(ports || one_rate, one_rate, am824, false, port_flags, dynamic_output),
              gate}
    {
        kit.set_on_stream_format_changed([this](uint16_t const type, uint16_t const index, StreamFormatFields const& format) {
            formats.push_back({type, index, format});
            return format_status;
        });
        kit.set_on_unit_rate_changed([this](uint32_t const rate, std::span<AvbEntityKit::RetimedFormat const> const streams) {
            unit_rates.push_back({rate, streams.size()});
            return unit_status;
        });
    }

    /// GET_STREAM_FORMAT of a stream
    auto current_format(uint16_t const type, uint16_t const index) -> uint64_t
    {
        std::array<uint8_t, 4> body{
            static_cast<uint8_t>(type >> 8U),
            static_cast<uint8_t>(type),
            static_cast<uint8_t>(index >> 8U),
            static_cast<uint8_t>(index)};
        auto const r = aem_command(atdecc::AEM_COMMAND_GET_STREAM_FORMAT, body);
        EXPECT_EQ(r.status, atdecc::AEM_STATUS_SUCCESS);
        if (r.body.size() < 12) {
            return 0;
        }
        ieee::Eui64 format{};
        span_load(format, std::span<uint8_t const>{r.body}.subspan(4, 8));
        return format.to_uint64();
    }

    struct Format
    {
        uint16_t type{0};
        uint16_t index{0};
        StreamFormatFields fields{};
    };
    std::vector<Format> formats;
    uint8_t format_status{atdecc::AEM_STATUS_SUCCESS};
    std::vector<std::pair<uint32_t, size_t>> unit_rates;  ///< each unit-rate hook call: the rate, how many streams
    uint8_t unit_status{atdecc::AEM_STATUS_SUCCESS};
};

/// The unsolicited AEM responses in @p frames with command @p command.
ieee::Eui64 const OTHER_CONTROLLER{0x02, 0x00, 0x00, 0xC0, 0x00, 0x00, 0x00, 0x02};
ieee::Eui48 const OTHER_CONTROLLER_MAC{0x02, 0x00, 0x00, 0xC0, 0x00, 0x02};

/// Register a second controller for unsolicited notifications.
void register_other_controller(MilanKit& m)
{
    nanoavb::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, nanoavb::AemDu::AEM_DATA_LENGTH);
    header.target_entity_id = m.config.entity_id;
    header.controller_entity_id = OTHER_CONTROLLER;
    std::array<uint8_t, nanoavb::AemDu::LENGTH> frame{};
    span_store(frame, header);
    (void)m.kit.host().components().aem_handler.process_packet(OTHER_CONTROLLER_MAC, frame, m.config.entity_id);
}

auto unsolicited(std::vector<std::vector<uint8_t>> const& frames, uint16_t const command) -> std::vector<std::vector<uint8_t>>
{
    std::vector<std::vector<uint8_t>> out;
    for (auto const& frame : frames) {
        nanoavb::AemDu du{};
        span_load(du, std::span<uint8_t const>{frame}.first(nanoavb::AemDu::LENGTH));
        if (du.is_unsolicited() && du.command_code() == command) {
            out.emplace_back(frame.begin() + nanoavb::AemDu::LENGTH, frame.end());
        }
    }
    return out;
}

}  // namespace

// A re-declaration is per stream: SET_STREAM_FORMAT on one of two declared outputs re-advertises
// that one with its new TSpec at the next reactor pass (the hook is told no time), not the table.
TEST(avb_entity_kit_formats, a_format_change_re_advertises_one_output)
{
    size_t sent = 0;  // before the kit, whose stop at destruction still sends
    RateKit m{"", 0x1C};
    EXPECT_TRUE(m.start_ready());
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 1);
    EXPECT_TRUE(m.advertising(0) && m.advertising(1));
    auto& msrp = m.kit.host().components().msrp_handler;
    msrp.set_send_packet([&sent](std::span<uint8_t const> const p) {
        sent += p.size();
        return true;
    });
    auto now = net::read_told_time();
    auto const drain = [&] {  // a reactor pass, then the join timers of what it declared
        m.kit.end_cycle(std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count());
        for (int i = 0; i < 4; ++i) {
            now += std::chrono::milliseconds{250};
            msrp.tick(now);
        }
    };
    drain();
    sent = 0;
    auto const frame_size = [&](uint16_t const idx) { return msrp.get_talker_stream(m.sid(idx))->max_frame_size; };
    uint16_t const before0 = frame_size(0);
    uint16_t const before1 = frame_size(1);
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, 8))),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(sent, size_t{0});  // asked for, run at the next pass
    EXPECT_EQ(frame_size(0), before0);
    drain();
    EXPECT_TRUE(sent > 0);
    EXPECT_TRUE(m.advertising(0) && m.advertising(1));
    EXPECT_EQ(m.kit.talker_specs()[0].format_word, base_format(48000, 8));
    EXPECT_TRUE(frame_size(0) != before0);  // output 0's TSpec re-declared (INT24 -> INT32 samples)
    EXPECT_EQ(frame_size(1), before1);      // output 1's as it was

    // A re-declaration asked for just before a stop is not replayed after the next start.
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_48K)),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.kit.stop(net::read_told_time()).has_value());
}

namespace {

/// Two AAF outputs at 48 kHz, each listing INT_24 8 ch (its current format) and the 8-channel Base format.
auto make_two_output_blob(bool const multirate = false) -> std::vector<uint8_t>
{
    nanoavb::AemBlobWriter w;
    atdecc::aem::DescriptorEntity entity{};
    entity.configurations_count = 1;
    entity.talker_stream_sources = 2;
    w.add(0, DESCRIPTOR_ENTITY, 0, make_const_span(entity));
    atdecc::aem::DescriptorConfiguration const config{};
    w.add(0, DESCRIPTOR_CONFIGURATION, 0, make_const_span(config));
    for (uint16_t index = 0; index < 2; ++index) {
        atdecc::aem::DescriptorStream stream{};
        stream.descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
        stream.descriptor_index = index;
        stream.current_format.from_uint64(INT24_8CH_48K);
        (void)stream.push_stream_format(ieee::Eui64{}.from_uint64(INT24_8CH_48K));
        (void)stream.push_stream_format(ieee::Eui64{}.from_uint64(base_format(48000, 8)));
        if (multirate) {
            (void)stream.push_stream_format(ieee::Eui64{}.from_uint64(INT24_8CH_96K));
        }
        w.add(0, DESCRIPTOR_STREAM_OUTPUT, index, wire(stream));
    }
    atdecc::aem::DescriptorAudioUnit unit{};
    unit.current_sampling_rate = uint32_t{48000};
    unit.sampling_rates_count = static_cast<uint16_t>(multirate ? 2 : 1);
    unit.sampling_rates[0] = uint32_t{48000};
    unit.sampling_rates[1] = static_cast<uint32_t>(multirate ? 96000 : 0);
    w.add(0, atdecc::aem::DESCRIPTOR_AUDIO_UNIT, 0, wire(unit));
    return w.write();
}

/// A kit over the two-output model on two AVB interfaces (Milan unless @p milan is false), STREAM_OUTPUT 0
/// moved to AVB interface 1, accepting every format (its hook, as RateKit's).
struct SecondInterfaceKit : MilanKit
{
    explicit SecondInterfaceKit(bool const milan = true)
        : MilanKit{milan, 0x1D, true, make_two_output_blob(), std::nullopt, net::monotonic_ns, false, &on_two_interfaces}
    {
        kit.set_on_stream_format_changed([](uint16_t, uint16_t, StreamFormatFields const&) { return atdecc::AEM_STATUS_SUCCESS; });
    }

    static void on_two_interfaces(StreamSpecs& talkers, AvbEntityAudioIOConfig& config)
    {
        talkers[0].avb_interface_index = 1;
        config.interface_mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x20};
        config.further_interfaces.push_back({.name = "kit-milan-test1", .mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x21}});
    }
    /// SET_STREAM_FORMAT of STREAM_OUTPUT @p idx to @p format: the status.
    auto set_output_format(uint16_t const idx, uint64_t const format) -> uint8_t
    {
        return aem_command(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, idx, format)).status;
    }
    /// The frame size output @p idx's Talker Advertise declares on interface @p avb_interface's MSRP, 0 for none.
    [[nodiscard]] auto declared_frame_size(uint16_t const idx, uint16_t const avb_interface) -> uint16_t
    {
        auto const id = kit.make_talker_srp_info(kit.talker_specs()[idx]).stream_id;
        auto const* const stream = kit.host().components().msrp(avb_interface).get_talker_stream(id);
        return stream != nullptr ? stream->max_frame_size : uint16_t{0};
    }
    /// Interface @p avb_interface to Ready at @p now: link up, gPTP locked.
    void bring_up(uint16_t const avb_interface, sm::TimePoint const now)
    {
        kit.on_link_up(avb_interface, now);
        kit.on_gptp_announce(avb_interface, now, true);
    }
    /// Output 0's record in interface 1's MSRP, null for none.
    [[nodiscard]] auto output_0_record() -> nanoavb::TalkerStreamSrpInfo const*
    {
        return kit.host().components().msrp(1).get_talker_stream(kit.make_talker_srp_info(kit.talker_specs()[0]).stream_id);
    }
    /// Output 0 handed to interface 1's MSRP at @p now as the kit would, its AccumulatedLatency @p shift_ns off.
    void hand_output_0_shifted(int32_t const shift_ns, sm::TimePoint const now)
    {
        auto info = kit.make_talker_srp_info(kit.talker_specs()[0]);
        info.accumulated_latency = static_cast<uint32_t>(static_cast<int64_t>(info.accumulated_latency) + shift_ns);
        EXPECT_TRUE(kit.host().components().msrp(1).talker_advertise(info, now).has_value());
    }
    /// The bridge's and interface 1's MRP clocks run for @p span, the bridge's MSRPDUs delivered.
    void run_interface_1(std::chrono::milliseconds const span)
    {
        for (auto left = span; left > std::chrono::milliseconds{0}; left -= std::chrono::milliseconds{100}) {
            bridge_now += std::chrono::milliseconds{100};
            bridge.tick(bridge_now);
            for (auto const& p : std::exchange(bridge_out, {})) {
                kit.host().components().msrp(1).receive_packet(p, bridge_now);
            }
            kit.host().components().msrp(1).tick(bridge_now);
        }
    }
};

}  // namespace

// The re-declaration a format change asks for goes to the MSRP of the stream's own interface, and
// waits on that interface alone: output 0 on interface 1 re-advertises with interface 0 down, while
// output 1's, on interface 0, is dropped.
TEST(avb_entity_kit_formats, a_format_change_re_advertises_on_the_streams_own_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    SecondInterfaceKit m;
    EXPECT_TRUE(m.kit.start(m.reactor, sm::TimePoint{seconds{1}}).has_value());
    m.bring_up(1, sm::TimePoint{seconds{2}});
    EXPECT_TRUE(m.kit.host().streams_up(1));
    EXPECT_FALSE(m.kit.host().streams_up(0));
    uint16_t const before = m.declared_frame_size(0, 1);
    EXPECT_TRUE(before != 0);

    EXPECT_EQ(m.set_output_format(0, base_format(48000, 8)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.set_output_format(1, base_format(48000, 8)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.declared_frame_size(0, 1), before);  // asked for, run at the next pass
    m.kit.end_cycle(3'000'000'000);
    EXPECT_TRUE(m.declared_frame_size(0, 1) != before);   // INT24 -> INT32 samples, re-declared on interface 1
    EXPECT_EQ(m.declared_frame_size(1, 0), uint16_t{0});  // output 1's interface is down: not handed to its MSRP
}

// With interface 0 up and interface 1 down, output 0's re-declaration is dropped, and output 0 declares
// the format in force when interface 1 comes up.
TEST(avb_entity_kit_formats, a_format_change_on_a_down_interface_is_declared_when_it_comes_up)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    using std::chrono::seconds;
    SecondInterfaceKit m;
    EXPECT_TRUE(m.kit.start(m.reactor, sm::TimePoint{seconds{1}}).has_value());
    m.bring_up(0, sm::TimePoint{seconds{2}});
    EXPECT_TRUE(m.kit.host().streams_up(0));
    EXPECT_FALSE(m.kit.host().streams_up(1));
    uint16_t const before = m.declared_frame_size(1, 0);  // output 1, on interface 0: INT24
    EXPECT_TRUE(before != 0);

    EXPECT_EQ(m.set_output_format(0, base_format(48000, 8)), atdecc::AEM_STATUS_SUCCESS);
    m.kit.end_cycle(3'000'000'000);
    EXPECT_EQ(m.declared_frame_size(0, 1), uint16_t{0});  // interface 1 is down: dropped, not handed to its MSRP
    EXPECT_EQ(m.declared_frame_size(0, 0), uint16_t{0});  // nor to interface 0's

    m.bring_up(1, sm::TimePoint{seconds{4}});
    EXPECT_TRUE(m.declared_frame_size(0, 1) != 0);
    EXPECT_TRUE(m.declared_frame_size(0, 1) != before);  // INT32 samples: the format in force
}

namespace {

/// A kit over the two-output model (at 48 and 96 kHz when `multirate`) with its outputs a redundant pair, output 1 on
/// AVB interface 1, the entity's format hook recording each stream it is told of and refusing what `refuse` names.
struct RedundantOutputsKit : MilanKit
{
    explicit RedundantOutputsKit(bool const multirate = false)
        : MilanKit{true, 0x1E, true, make_two_output_blob(multirate), std::nullopt, net::monotonic_ns, false, &on_pair}
    {
        kit.set_on_stream_format_changed([this](uint16_t, uint16_t const index, StreamFormatFields const& fields) {
            told.push_back(index);
            return refuse && refuse(index, fields) ? atdecc::AEM_STATUS_BAD_ARGUMENTS : atdecc::AEM_STATUS_SUCCESS;
        });
        kit.set_on_unit_rate_changed(
            [](uint32_t, std::span<AvbEntityKit::RetimedFormat const>) { return atdecc::AEM_STATUS_SUCCESS; });
    }

    static void on_pair(StreamSpecs& talkers, AvbEntityAudioIOConfig& config)
    {
        talkers[1].avb_interface_index = 1;
        talkers[0].redundant_peer = talkers[1].index;
        talkers[1].redundant_peer = talkers[0].index;
        config.interface_mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x30};
        config.further_interfaces.push_back({.name = "kit-milan-test1", .mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x31}});
    }
    /// SET_STREAM_FORMAT of STREAM_OUTPUT @p idx to @p format: the status.
    auto set_output_format(uint16_t const idx, uint64_t const format) -> uint8_t
    {
        return aem_command(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, idx, format)).status;
    }
    /// GET_STREAM_FORMAT of STREAM_OUTPUT @p idx: the format its descriptor reports.
    auto output_format(uint16_t const idx) -> uint64_t
    {
        std::array<uint8_t, 4> const body{0x00, 0x06, 0x00, static_cast<uint8_t>(idx)};
        auto const reply = aem_command(atdecc::AEM_COMMAND_GET_STREAM_FORMAT, body);
        ieee::octlet_t word{};
        span_load(word, std::span<uint8_t const>{reply.body}.subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format)));
        return word.get();
    }
    /// Whether output @p idx runs @p format: its spec, its TX slot's serializer and its descriptor.
    auto output_runs(uint16_t const idx, uint64_t const format, avtp::AafFormat const samples) -> bool
    {
        auto const* const slot = kit.talker().slot_for(idx);
        return kit.talker_specs()[idx].format_word == format && slot != nullptr && slot->aaf && slot->aaf->format == samples &&
            output_format(idx) == format;
    }

    std::vector<uint16_t> told;
    std::function<bool(uint16_t, StreamFormatFields const&)> refuse;
};

}  // namespace

// Milan v1.3 Section 8.3.2.3.1: with the kit's engines as the data plane, SET_STREAM_FORMAT on one of a redundant pair
// re-shapes both streams, the entity told of each, and both descriptors report the format; refused for the peer,
// neither stream changes.
TEST(avb_entity_kit_formats, a_redundant_pair_changes_format_together)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    RedundantOutputsKit m;
    EXPECT_TRUE(m.kit.start(m.reactor, sm::TimePoint{std::chrono::seconds{1}}).has_value());
    EXPECT_TRUE(m.output_runs(0, INT24_8CH_48K, avtp::AafFormat::int_24bit));
    EXPECT_TRUE(m.output_runs(1, INT24_8CH_48K, avtp::AafFormat::int_24bit));

    m.refuse = [](uint16_t const index, StreamFormatFields const&) { return index == 1; };
    EXPECT_EQ(m.set_output_format(0, base_format(48000, 8)), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(m.output_runs(0, INT24_8CH_48K, avtp::AafFormat::int_24bit));
    EXPECT_TRUE(m.output_runs(1, INT24_8CH_48K, avtp::AafFormat::int_24bit));

    m.refuse = nullptr;
    m.told.clear();
    EXPECT_EQ(m.set_output_format(1, base_format(48000, 8)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.told == std::vector<uint16_t>({1, 0}));
    EXPECT_TRUE(m.output_runs(0, base_format(48000, 8), avtp::AafFormat::int_32bit));
    EXPECT_TRUE(m.output_runs(1, base_format(48000, 8), avtp::AafFormat::int_32bit));
}

// The peer refuses a format and the commanded stream refuses being put back: that stream says what it runs (its
// descriptor at the format it is left at), and a SET_STREAM_FORMAT of its peer to that format joins the pair again.
TEST(avb_entity_kit_formats, a_pair_left_split_says_what_it_runs_and_joins_again)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    RedundantOutputsKit m;
    EXPECT_TRUE(m.kit.start(m.reactor, sm::TimePoint{std::chrono::seconds{1}}).has_value());
    m.refuse = [](uint16_t const index, StreamFormatFields const& fields) {
        return index == 1 || fields.aaf_format == avtp::AafFormat::int_24bit;
    };
    EXPECT_EQ(m.set_output_format(0, base_format(48000, 8)), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(m.output_runs(0, base_format(48000, 8), avtp::AafFormat::int_32bit));
    EXPECT_TRUE(m.output_runs(1, INT24_8CH_48K, avtp::AafFormat::int_24bit));

    // The SET naming output 0's format in force is answered as it is (IEEE 1722.1-2021 Clause 7.4.9.1); the other leg's
    // joins the pair.
    m.refuse = nullptr;
    EXPECT_EQ(m.set_output_format(1, base_format(48000, 8)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.output_runs(0, base_format(48000, 8), avtp::AafFormat::int_32bit));
    EXPECT_TRUE(m.output_runs(1, base_format(48000, 8), avtp::AafFormat::int_32bit));
}

// A re-time the secondary refuses is undone stream by stream, as it was made, not through the pair: the primary goes
// back to the unit's rate though its peer refuses every format.
TEST(avb_entity_kit_formats, a_re_time_the_secondary_refuses_puts_the_primary_back)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    RedundantOutputsKit m{true};
    EXPECT_TRUE(m.kit.start(m.reactor, sm::TimePoint{std::chrono::seconds{1}}).has_value());
    m.refuse = [](uint16_t const index, StreamFormatFields const&) { return index == 1; };
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)).status, atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(m.kit.sample_rate(), 48000U);
    EXPECT_TRUE(m.output_runs(0, INT24_8CH_48K, avtp::AafFormat::int_24bit));
    EXPECT_TRUE(m.output_runs(1, INT24_8CH_48K, avtp::AafFormat::int_24bit));
}

// A re-time restarts a redundant pair's media clock once (IEEE 1722-2016 Clause 4.4.4.3): its legs share one restart
// count, so the kit asks the pair once and a send between two asks cannot toggle mr twice.
TEST(avb_entity_kit_formats, a_re_time_asks_a_redundant_pair_one_restart)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    RedundantOutputsKit m{true};
    EXPECT_TRUE(m.kit.start(m.reactor, sm::TimePoint{std::chrono::seconds{1}}).has_value());
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)).status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.kit.talker().media_clock_restart_requests(0), uint32_t{1});
    EXPECT_EQ(m.kit.talker().media_clock_restart_requests(1), uint32_t{1});
}

// A pair whose primary is closed and secondary open: a re-time's restart, asked of the pair through its lower leg, is
// asked through the open one, and the secondary's mr toggles once.
TEST(avb_entity_kit_formats, a_pair_with_its_primary_closed_restarts_through_its_secondary)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    RedundantOutputsKit m{true};
    EXPECT_TRUE(m.kit.start(m.reactor, sm::TimePoint{std::chrono::seconds{1}}).has_value());
    auto& talker = m.kit.talker();
    talker.close_tx();
    auto const& secondary = m.kit.talker_specs()[1];
    EXPECT_TRUE(talker.open_stream(secondary, m.kit.make_talker_srp_info(secondary).stream_id, ieee::Eui48{}).has_value());
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)).status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(talker.media_clock_restart_requests(1), uint32_t{1});
    auto* const slot = talker.slot_for(1);
    EXPECT_TRUE(slot != nullptr && talker.next_mr(*slot));  // toggled
    EXPECT_TRUE(slot != nullptr && talker.next_mr(*slot));  // and held: once
}

// A talker on interface 1 is declared by interface 1's MSRP. A classic one is declared once its
// interface is Ready, so a Listener Ready registered there, with no ACMP connection to open the gate, makes
// the stream streaming (Milan v1.2 Section 5.3.7.3): SET_MAX_TRANSIT_TIME is refused.
TEST(avb_entity_kit_classic_talker, a_talker_is_declared_by_the_msrp_of_its_own_interface)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    SecondInterfaceKit m{false};
    m.kit.set_on_presentation_offset_changed([](uint16_t, uint32_t) -> uint8_t { return atdecc::AEM_STATUS_SUCCESS; });
    EXPECT_TRUE(m.kit.start(m.reactor, net::read_told_time()).has_value());
    EXPECT_FALSE(m.kit.talker_declared(0));
    m.bring_up(1, net::read_told_time());
    EXPECT_TRUE(m.kit.talker_declared(0));
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready, 1);
    EXPECT_TRUE(m.kit.admitted_talker_streams(MilanKit::raw_now()).empty());  // no ACMP connection

    atdecc::aem::AemSetMaxTransitTimePayload set{};
    set.descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
    set.descriptor_index = uint16_t{0};
    set.max_transit_time = uint64_t{3'000'000};
    std::array<uint8_t, atdecc::aem::AemSetMaxTransitTimePayload::LENGTH> body{};
    span_store(body, set);
    auto const before = m.kit.presentation_offset_ns(0);
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_SET_MAX_TRANSIT_TIME, body).status, atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(m.kit.presentation_offset_ns(0), before);
}

// A PROBE_TX_COMMAND hands interface 1's MSRP a talker that is not declared, and leaves a declared one
// alone (Milan v1.3 4.3.3.1): what that MSRP declares for it stays as it was.
TEST(avb_entity_kit_classic_talker, a_probe_leaves_a_talker_declared_on_its_own_interface_alone)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    SecondInterfaceKit m{false};
    auto const now = net::read_told_time();
    EXPECT_TRUE(m.kit.start(m.reactor, now).has_value());
    m.bring_up(1, now);
    EXPECT_TRUE(m.kit.talker_declared(0));
    uint32_t const kit_latency = m.output_0_record()->accumulated_latency;
    m.hand_output_0_shifted(-1000, now);  // a lower latency: still declared
    EXPECT_TRUE(m.kit.talker_declared(0));

    m.kit.notify_talker_probe(0, now);
    auto const* const record = m.output_0_record();
    EXPECT_TRUE(record != nullptr && record->accumulated_latency == kit_latency - 1000);  // not handed over again
}

// A Talker Failed standing for a latency that grew (IEEE 802.1Q-2022 Clause 35.2.2.8.6) is not a declared
// Talker Advertise: a PROBE_TX_COMMAND hands the stream over again with its latency as it is now.
TEST(avb_entity_kit_classic_talker, a_probe_refreshes_a_failed_talker_with_its_latency_now)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    SecondInterfaceKit m{false};
    auto const now = net::read_told_time();
    EXPECT_TRUE(m.kit.start(m.reactor, now).has_value());
    m.bring_up(1, now);
    uint32_t const kit_latency = m.output_0_record()->accumulated_latency;
    m.hand_output_0_shifted(1'000'000, now);
    EXPECT_TRUE(m.output_0_record()->state == nanoavb::TalkerReservationState::Failed);
    EXPECT_FALSE(m.kit.talker_declared(0));

    m.kit.notify_talker_probe(0, now);
    auto const* const record = m.output_0_record();
    EXPECT_TRUE(record != nullptr && record->state == nanoavb::TalkerReservationState::Advertising);
    EXPECT_EQ(record->accumulated_latency, kit_latency);
    EXPECT_TRUE(m.kit.talker_declared(0));
}

// Milan v1.3 4.3.3.1 on interface 1: a talker there is declared once a probe arrives, stays declared
// past the probe's 15 s while a listener registered on interface 1 wants it, and not once it leaves.
TEST(avb_entity_kit_milan_talker, a_talker_on_its_own_interface_is_declared_while_wanted)
{
    SKIP_WITHOUT_SECOND_AVB_INTERFACE();
    SecondInterfaceKit m;
    auto const now = net::read_told_time();
    EXPECT_TRUE(m.kit.start(m.reactor, now).has_value());
    m.bring_up(1, now);
    EXPECT_FALSE(m.kit.talker_declared(0));  // waiting for a listener

    m.kit.notify_talker_probe(0, now);
    m.kit.host().components().msrp(1).tick(now);
    EXPECT_TRUE(m.kit.talker_declared(0));
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready, 1);
    m.run_interface_1(std::chrono::seconds{16});
    EXPECT_TRUE(m.kit.talker_declared(0));  // past the probe: the listener holds it

    m.bridge_withdraw(0, 1);
    m.run_interface_1(std::chrono::seconds{1});
    EXPECT_FALSE(m.kit.talker_declared(0));
}

// A held re-declaration waits on the stream's MAAP block as on its interface: dropped while the block is
// not defended, and the stream declares the format in force once it is (Milan v1.3 4.3.3.1).
TEST(avb_entity_kit_formats, a_format_change_before_the_maap_block_is_defended_is_declared_with_it)
{
    constexpr int64_t SEC = 1'000'000'000;
    MilanKit m{
        true,
        0x1E,
        true,
        make_two_output_blob(),
        std::nullopt,
        net::monotonic_ns,
        false,
        [](StreamSpecs&, AvbEntityAudioIOConfig& c) { c.stream_address_mode = "maap"; }};
    m.kit.set_on_stream_format_changed([](uint16_t, uint16_t, StreamFormatFields const&) { return atdecc::AEM_STATUS_SUCCESS; });
    kit_domain::HeldMaapPort port;
    port.open(m.kit.maap());
    EXPECT_TRUE(m.start_ready());
    EXPECT_FALSE(m.kit.maap().ready());
    auto const& msrp = m.kit.host().components().msrp_handler;

    auto const body = format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, 8));
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, body).status, atdecc::AEM_STATUS_SUCCESS);
    m.kit.end_cycle(3 * SEC);
    EXPECT_TRUE(msrp.get_talker_stream(m.sid(0)) == nullptr);  // no block: not handed to MSRP

    port.defend(4 * SEC);
    EXPECT_TRUE(m.kit.maap().ready());
    auto const* const declared = msrp.get_talker_stream(m.sid(0));
    auto const* const other = msrp.get_talker_stream(m.sid(1));  // output 1: INT_24, as output 0 was
    EXPECT_TRUE(declared != nullptr && other != nullptr && declared->max_frame_size != other->max_frame_size);
}

// SET_STREAM_FORMAT accepts a listed format of the stream's kind at the kit's
// rate, through the entity's hook, and re-shapes the stream (spec, TX or RX
// slot); refused while the input is bound or the output streams
TEST(avb_entity_kit_formats, set_stream_format_reshapes_the_stream)
{
    RateKit m;
    EXPECT_TRUE(m.start_ready());

    // An input accepts a 2-channel Base format: the entity is told, the RX slot
    // follows (what it accepts is the new format).
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, base_format(48000, 2))),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.formats.size(), size_t{1});
    EXPECT_TRUE(m.formats.back().type == DESCRIPTOR_STREAM_INPUT && m.formats.back().fields.channels == 2);
    EXPECT_TRUE(m.formats.back().fields.aaf_format == avtp::AafFormat::int_32bit);
    EXPECT_EQ(m.kit.listener_specs().front().format_word, base_format(48000, 2));
    EXPECT_EQ(m.kit.listener()->slot_for(0)->spec.format.channels, uint16_t{2});
    EXPECT_EQ(m.kit.listener()->slot_for(0)->aaf->channel_count, uint16_t{2});
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), base_format(48000, 2));
    {
        // GET_STREAM_INFO reports the current format too.
        std::array<uint8_t, 4> body{0x00, 0x05, 0x00, 0x00};
        auto const info = load_info(m.aem_command(atdecc::AEM_COMMAND_GET_STREAM_INFO, body).body).first;
        ieee::Eui64 format{};
        span_load(format, make_const_span(info.stream_format));
        EXPECT_EQ(format.to_uint64(), base_format(48000, 2));
    }

    // An output accepts the 8-channel Base format: the TX slot serializes it,
    // and the TSpec follows.
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, 8))),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.kit.talker().slot_for(0)->aaf->format == avtp::AafFormat::int_32bit);
    EXPECT_EQ(m.kit.talker_tspec(m.kit.talker_specs().front()).max_frame_size, uint16_t{(6 * 8 * 4) + 24});

    // Refused: an unlisted format (the handler), the CRF's, and the entity's
    // own refusal (nothing changes).
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, 2))),
        atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 1, CRF_MILAN_48K ^ 1)),
        atdecc::AEM_STATUS_NOT_SUPPORTED);
    m.format_status = atdecc::AEM_STATUS_BAD_ARGUMENTS;
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, INT24_8CH_48K)),
        atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), base_format(48000, 2));
    EXPECT_EQ(m.kit.listener()->slot_for(0)->aaf->channel_count, uint16_t{2});  // the RX slot put back
    m.format_status = atdecc::AEM_STATUS_SUCCESS;

    // Milan v1.2 Section 5.4.2.7: a streaming output keeps its format.
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready);
    EXPECT_TRUE(m.kit.output_streaming(0, MilanKit::raw_now()));
    size_t const asked = m.formats.size();
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_48K)),
        atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_EQ(m.formats.size(), asked);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), base_format(48000, 8));
}

// A bound input keeps its format; a saved format is
// restored at the next start through the entity's hook
TEST(avb_entity_kit_formats, bound_inputs_and_saved_formats)
{
    auto const dir = state_dir("stage8-formats");
    auto const path = kit_state_path(dir, 0x70);
    {
        RateKit m{path};
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, base_format(48000, 6))),
            atdecc::AEM_STATUS_SUCCESS);
        auto const saved = saved_formats(path);
        EXPECT_TRUE(saved.size() == 1 && saved[0].format == base_format(48000, 6));
    }
    {
        RateKit m{path};
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.formats.size(), size_t{1});  // the saved format, through the hook
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), base_format(48000, 6));
        EXPECT_EQ(m.kit.listener()->slot_for(0)->spec.format.channels, uint16_t{6});
        EXPECT_TRUE(m.kit.host().components().milan_acmp_listener->restore_binding(
            atdecc::MilanBinding{.listener_unique_id = 0, .talker_entity_id = ieee::Eui64{}.from_uint64(0x0200001111110001ULL)},
            net::read_told_time()));
        EXPECT_TRUE(m.kit.input_running(0));
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, base_format(48000, 8))),
            atdecc::AEM_STATUS_STREAM_IS_RUNNING);
        // Milan v1.3 Section 5.4.2.7: the bound input refuses the unit's re-time as its own SET_STREAM_FORMAT would.
        EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
        EXPECT_EQ(m.kit.sample_rate(), 48000U);
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), base_format(48000, 6));
        EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(48000)), atdecc::AEM_STATUS_SUCCESS);
    }
    std::filesystem::remove_all(dir);
}

// A stream-formats file that cannot be read is never written over that run: the model's formats stand, a format a
// controller then sets is in force, and the file stays as it was for a later start to read
TEST(avb_entity_kit_formats, an_unreadable_formats_file_is_not_written_over)
{
    auto const dir = state_dir("unreadable-formats");
    auto const path = kit_state_path(dir, 0x70);
    {
        std::ofstream out{path};
        out << "not the format\n";
    }
    RateKit m{path};
    EXPECT_TRUE(m.start_ready());
    EXPECT_TRUE(m.formats.empty());
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, base_format(48000, 6))),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), base_format(48000, 6));
    std::ifstream in{path};
    std::string const text{std::istreambuf_iterator<char>{in}, {}};
    EXPECT_TRUE(text == "not the format\n");
    std::filesystem::remove_all(dir);
}

// IEEE 1722.1-2021 Clause 7.4.21: with no stream running, another listed rate re-times every audio
// stream at the unit's rate through the entity's hook; the CRF stays; an unlisted rate is NOT_SUPPORTED
TEST(avb_entity_kit_formats, an_idle_rate_change_retimes_the_unit_streams)
{
    RateKit m;
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(192000)), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.kit.sample_rate(), 96000U);
    EXPECT_EQ(m.formats.size(), size_t{2});
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_96K);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), INT24_8CH_96K);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 1), CRF_MILAN_48K);
    EXPECT_EQ(m.kit.listener()->slot_for(0)->spec.format.sample_rate_hz, 96000U);
    std::array<uint8_t, 4> get_rate{0x00, 0x02, 0x00, 0x00};
    auto const r = m.aem_command(atdecc::AEM_COMMAND_GET_SAMPLING_RATE, get_rate);
    EXPECT_TRUE(r.status == atdecc::AEM_STATUS_SUCCESS && r.body.size() >= 8 && r.body[6] == 0x77 && r.body[7] == 0x00);
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(48000)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);
}

// The re-timed streams are notified as SET_STREAM_FORMATs to every other registered controller, after the response
TEST(avb_entity_kit_formats, a_rate_change_notifies_the_retimed_formats)
{
    RateKit m;
    EXPECT_TRUE(m.start_ready());
    register_other_controller(m);
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_SUCCESS);
    auto const sent = unsolicited(m.aem, atdecc::AEM_COMMAND_SET_STREAM_FORMAT);
    EXPECT_EQ(sent.size(), size_t{2});
    EXPECT_TRUE(sent.size() == 2 && sent[0].size() >= 12 && sent[0][1] == DESCRIPTOR_STREAM_OUTPUT && sent[0][6] == 0x03);
    m.aem.clear();
    m.kit.end_cycle(MilanKit::steady_ns());
    EXPECT_TRUE(unsolicited(m.aem, atdecc::AEM_COMMAND_SET_STREAM_FORMAT).empty());  // sent once
}

// A stream the entity refuses at the new rate refuses the change: those re-timed go back, nothing is notified
TEST(avb_entity_kit_formats, a_refused_rate_change_is_undone)
{
    RateKit m;
    EXPECT_TRUE(m.start_ready());
    m.kit.set_on_stream_format_changed([&m](uint16_t const type, uint16_t const index, StreamFormatFields const& format) {
        m.formats.push_back({type, index, format});
        bool const refused = type == DESCRIPTOR_STREAM_INPUT && format.sample_rate_hz == 96000;
        return refused ? atdecc::AEM_STATUS_NO_RESOURCES : atdecc::AEM_STATUS_SUCCESS;
    });
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_NO_RESOURCES);
    EXPECT_EQ(m.kit.sample_rate(), 48000U);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);  // re-timed, then put back
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), INT24_8CH_48K);
    EXPECT_EQ(m.formats.size(), size_t{3});
    EXPECT_TRUE(m.unit_rates == (std::vector<std::pair<uint32_t, size_t>>{{96000, 2}, {48000, 2}}));  // the data plane back
    m.kit.end_cycle(MilanKit::steady_ns());
    EXPECT_TRUE(unsolicited(m.aem, atdecc::AEM_COMMAND_SET_STREAM_FORMAT).empty());
}

// Milan v1.2 Section 5.3.4: the unit's rate is saved and restored at the next start, before the formats
TEST(avb_entity_kit_formats, a_saved_sampling_rate_is_restored_at_start)
{
    auto const dir = state_dir("multi-rate");
    auto const path = kit_state_path(dir, 0x70);
    {
        RateKit m{path};
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_SUCCESS);
        auto const rates = saved_rates(path);
        EXPECT_TRUE(rates.size() == 1 && rates[0].rate_hz == 96000U);
        EXPECT_EQ(saved_formats(path).size(), size_t{2});  // the unit's streams, at its rate
    }
    {
        RateKit m{path};
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.kit.sample_rate(), 96000U);
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_96K);
        EXPECT_EQ(m.kit.listener()->slot_for(0)->spec.format.sample_rate_hz, 96000U);
        m.kit.end_cycle(MilanKit::steady_ns());
        EXPECT_TRUE(unsolicited(m.aem, atdecc::AEM_COMMAND_SET_STREAM_FORMAT).empty());  // a restore notifies nobody
    }
    std::filesystem::remove_all(dir);
}

// Milan v1.3 Section 5.4.2.13: a streaming output on a port that converts rates keeps its format while the unit
// changes rate; the idle input follows
TEST(avb_entity_kit_formats, a_running_output_on_a_converting_port_keeps_its_format)
{
    constexpr uint16_t SYNC_SAMPLE_RATE_CONV = 0x0004;
    RateKit m{"", 0x71, true, false, false, true, SYNC_SAMPLE_RATE_CONV};
    EXPECT_TRUE(m.start_ready());
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready);
    EXPECT_TRUE(m.kit.output_streaming(0, MilanKit::raw_now()));
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.kit.sample_rate(), 96000U);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), INT24_8CH_96K);
    EXPECT_TRUE(m.unit_rates == (std::vector<std::pair<uint32_t, size_t>>{{96000, 1}}));
}

// The same output on a port that converts no rates cannot follow: NOT_SUPPORTED, the data plane not asked
TEST(avb_entity_kit_formats, a_running_output_on_a_plain_port_refuses_the_rate)
{
    RateKit m{"", 0x72, true};
    EXPECT_TRUE(m.start_ready());
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready);
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(m.kit.sample_rate(), 48000U);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), INT24_8CH_48K);
    EXPECT_TRUE(m.unit_rates.empty() && m.formats.empty());
}

// The identity the kit installed on a dynamic output port that converts no rates maps the stream too: a streaming
// output there cannot follow the unit, and the rate is refused rather than the output unmapped under its stream
TEST(avb_entity_kit_formats, a_running_output_under_the_kits_identity_refuses_the_rate)
{
    RateKit m{"", 0x78, true, false, false, true, 0, true};
    EXPECT_TRUE(m.start_ready());
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready);
    EXPECT_TRUE(m.kit.output_streaming(0, MilanKit::raw_now()));
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(m.kit.sample_rate(), 48000U);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);
    EXPECT_TRUE(m.unit_rates.empty() && m.formats.empty());
}

// IEEE 802.1Q-2022 Clause 34.3.1: a re-time past the class A budget is refused before the data plane moves
TEST(avb_entity_kit_formats, a_retime_past_the_class_a_budget_is_refused_first)
{
    RateKit m;
    EXPECT_TRUE(m.start_ready());
    m.kit.set_link_mbps(1);
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_NO_RESOURCES);
    EXPECT_TRUE(m.unit_rates.empty() && m.formats.empty());
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);
}

namespace {

/// Two AAF outputs (8 ch INT_24, 48 and 96 kHz listed), both carried by STREAM_PORT_OUTPUT 0 of AUDIO_UNIT 0;
/// with @p two_units output 1 and a second unit (port 1) are in clock domain 1, or with @p shared both in 0.
auto make_two_unit_blob(bool const two_units, bool const shared = false) -> std::vector<uint8_t>
{
    nanoavb::AemBlobWriter w;
    atdecc::aem::DescriptorEntity entity{};
    entity.configurations_count = 1;
    entity.talker_stream_sources = 2;
    w.add(0, DESCRIPTOR_ENTITY, 0, make_const_span(entity));
    atdecc::aem::DescriptorConfiguration config{};
    w.add(0, DESCRIPTOR_CONFIGURATION, 0, make_const_span(config));
    for (uint16_t index = 0; index < 2; ++index) {
        atdecc::aem::DescriptorStream stream{};
        stream.descriptor_type = DESCRIPTOR_STREAM_OUTPUT;
        stream.descriptor_index = index;
        stream.clock_domain_index = static_cast<uint16_t>(two_units && !shared ? index : 0);
        stream.current_format.from_uint64(INT24_8CH_48K);
        (void)stream.push_stream_format(ieee::Eui64{}.from_uint64(INT24_8CH_48K));
        (void)stream.push_stream_format(ieee::Eui64{}.from_uint64(INT24_8CH_96K));
        w.add(0, DESCRIPTOR_STREAM_OUTPUT, index, wire(stream));
    }
    for (uint16_t index = 0; index < (two_units ? 2 : 1); ++index) {
        atdecc::aem::DescriptorStreamPort port{};
        port.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;
        port.descriptor_index = index;
        w.add(0, atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, index, make_const_span(port));
        atdecc::aem::DescriptorAudioUnit unit{};
        unit.clock_domain_index = static_cast<uint16_t>(shared ? 0 : index);
        unit.current_sampling_rate = uint32_t{48000};
        unit.sampling_rates_count = uint16_t{2};
        unit.sampling_rates[0] = uint32_t{48000};
        unit.sampling_rates[1] = uint32_t{96000};
        unit.number_of_stream_output_ports = uint16_t{1};
        unit.base_stream_output_port = index;
        w.add(0, atdecc::aem::DESCRIPTOR_AUDIO_UNIT, index, wire(unit));
    }
    atdecc::aem::DescriptorAvbInterface iface{};
    w.add(0, DESCRIPTOR_AVB_INTERFACE, 0, make_const_span(iface));
    return w.write();
}

/// The two-unit model's kit, both hooks accepting and counting what they were asked.
struct TwoUnitKit : PersistentKit
{
    explicit TwoUnitKit(bool const two_units, uint64_t const entity_low, bool const shared = false)
        : PersistentKit{{}, entity_low, std::nullopt, make_two_unit_blob(two_units, shared)}
    {
        kit.set_on_stream_format_changed([this](uint16_t, uint16_t, StreamFormatFields const&) {
            ++formats;
            return atdecc::AEM_STATUS_SUCCESS;
        });
        kit.set_on_unit_rate_changed([this](uint32_t, std::span<AvbEntityKit::RetimedFormat const> const streams) {
            asked.push_back(streams.size());
            return atdecc::AEM_STATUS_SUCCESS;
        });
    }

    size_t formats{0};
    std::vector<size_t> asked;
};

}  // namespace

// A unit holds the streams of its clock domain, not another unit's (IEEE 1722.1-2021 Clauses 7.2.3, 7.2.6)
TEST(avb_entity_kit_formats, a_rate_change_retimes_its_own_units_streams_only)
{
    TwoUnitKit m{true, 0x74};
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.asked == std::vector<size_t>{1});
    EXPECT_EQ(m.kit.talker_specs()[0].format_word, INT24_8CH_96K);
    EXPECT_EQ(m.kit.talker_specs()[1].format_word, INT24_8CH_48K);
}

// One port carrying several streams: the unit re-times every one of them, not only the port's own index
TEST(avb_entity_kit_formats, every_stream_one_port_carries_follows_the_unit)
{
    TwoUnitKit m{false, 0x75};
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.asked == std::vector<size_t>{2});
    EXPECT_EQ(m.formats, size_t{2});
    EXPECT_EQ(m.kit.talker_specs()[0].format_word, INT24_8CH_96K);
    EXPECT_EQ(m.kit.talker_specs()[1].format_word, INT24_8CH_96K);
}

// Two units in one clock domain: no stream is unit 0's alone (Clauses 7.2.3, 7.2.6 tie no stream to a unit's
// rate), so its rate stays: NOT_SUPPORTED, the data plane not asked
TEST(avb_entity_kit_formats, a_unit_sharing_its_clock_domain_keeps_its_rate)
{
    TwoUnitKit m{true, 0x76, true};
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_TRUE(m.asked.empty());
    EXPECT_EQ(m.kit.sample_rate(), 48000U);
}

// A running stream kept at 48 kHz while the unit went to 96 kHz is still at 48 kHz after a restart: the rate is
// restored first, then every stream of the unit at the format it had
TEST(avb_entity_kit_formats, a_stream_kept_at_its_rate_stays_there_across_a_restart)
{
    constexpr uint16_t SYNC_SAMPLE_RATE_CONV = 0x0004;
    auto const dir = state_dir("kept-rate");
    auto const path = kit_state_path(dir, 0x77);
    {
        RateKit m{path, 0x77, true, false, false, true, SYNC_SAMPLE_RATE_CONV};
        EXPECT_TRUE(m.start_ready());
        (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
        m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready);
        EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);
    }
    {
        RateKit m{path, 0x77, true, false, false, true, SYNC_SAMPLE_RATE_CONV};
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.kit.sample_rate(), 96000U);
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), INT24_8CH_96K);
    }
    std::filesystem::remove_all(dir);
}

// A stream path refuses a format it cannot carry and keeps its own
TEST(avb_entity_kit_formats, a_refused_reshape_leaves_the_slot)
{
    RateKit m;
    EXPECT_TRUE(m.start_ready());
    auto spec = m.kit.talker_specs().front();
    spec.format.sample_rate_hz = 12345;  // no AAF code
    EXPECT_FALSE(m.kit.talker().reformat_stream(spec).has_value());
    EXPECT_TRUE(m.kit.talker().slot_for(0)->aaf->sample_rate == avtp::AafSampleRate::rate_48_khz);
    EXPECT_FALSE(m.kit.listener()->reformat_stream(spec).has_value());  // index 0 is an AAF input too
    EXPECT_EQ(m.kit.listener()->slot_for(0)->aaf->channel_count, uint16_t{8});
    spec = m.kit.talker_specs().back();                             // the CRF
    EXPECT_TRUE(m.kit.talker().reformat_stream(spec).has_value());  // its own format: nothing to do
    spec.format_word ^= 1;
    EXPECT_FALSE(m.kit.talker().reformat_stream(spec).has_value());
}

// IEEE 802.1Q-2022 Clause 34.3.1: a talker format change that pushes every talker's
// TSpec bandwidth (Milan v1.2 Table 4.4) past 75% of the link is NO_RESOURCES; the other
// talkers' current formats count, a change lowering the total is always accepted
TEST(avb_entity_kit_formats, a_talker_change_keeps_within_the_class_a_budget)
{
    RateKit m;
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(m.kit.link_mbps(), 1000U);
    auto const output = [&m](uint64_t const word) {
        return m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, word));
    };
    // INT24 8 ch: 13504 kbit/s, INT32 8 ch: 16576, the CRF talker: 5632.
    // At 28 Mbit/s (21000 kbit/s) the INT32 output fits alone, not beside the CRF.
    m.kit.set_link_mbps(28);
    EXPECT_EQ(output(base_format(48000, 8)), atdecc::AEM_STATUS_NO_RESOURCES);
    EXPECT_TRUE(m.formats.empty());
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);
    // At 30 Mbit/s (22500 kbit/s) the 22208 fits.
    m.kit.set_link_mbps(30);
    EXPECT_EQ(output(base_format(48000, 8)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), base_format(48000, 8));
    // Over budget already, narrowing back is accepted; listeners never count.
    m.kit.set_link_mbps(1);
    EXPECT_EQ(output(INT24_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, base_format(48000, 8))),
        atdecc::AEM_STATUS_SUCCESS);
}

// IEEE 802.1Q-2022 Clause 34.3.1: with no shaper, the link speed told at Link Up is the class A
// budget's link, so a faster link admits what a slower one refuses
TEST(avb_entity_kit_formats, a_told_link_speed_sets_the_class_a_budget)
{
    RateKit m;
    EXPECT_TRUE(m.start_ready());
    auto const output = [&m](uint64_t const word) {
        return m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, word));
    };
    // INT32 8 ch beside the CRF needs 22208 kbit/s: past 28 Mbit/s's 21000, within 30 Mbit/s's 22500.
    m.kit.tell_link_speed(28);
    EXPECT_EQ(m.kit.link_mbps(), 28U);
    EXPECT_EQ(output(base_format(48000, 8)), atdecc::AEM_STATUS_NO_RESOURCES);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);
    m.kit.tell_link_speed(30);
    EXPECT_EQ(m.kit.link_mbps(), 30U);
    EXPECT_EQ(output(base_format(48000, 8)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), base_format(48000, 8));
}

// --- The Milan listener -------------------------------------------------------

namespace {

ieee::Eui64 const BINDING_CONTROLLER = ieee::Eui64{}.from_uint64(0x001B92FFFE00C001ULL);

namespace sif = atdecc::aem::stream_info_flags;

}  // namespace

// BIND_RX answered at once; the probe makes the talker declare; the listener
// settles and declares Ready; UNBIND withdraws without a DISCONNECT_TX.

// Settled before the talker's Advertise reaches it, the listener declares
// nothing (Milan v1.2 Section 5.3.8.5); once registered, Listener Ready

// START/STOP_STREAMING on a bound input (Milan v1.2 Sections 5.4.2.19-20):
// stopped discards the stream's AVTPDUs and shows STREAMING_WAIT; no effect
// on an unbound input; outputs still refuse them

// A locked entity accepts BIND_RX / UNBIND_RX only from the locking controller

// A sink settled on a VID other than the Class A one joins it with MVRP,
// and leaves it when it unsettles (Milan v1.2 Section 4.4.1)

// Rebound to another talker's stream, a settled input leaves its group before
// it joins the new one: each group is joined once while it is listened to

// stop() releases the connected group before it closes the port, which drops what else it holds;
// the log outlives the port

// A locked entity's stop() still unbinds its inputs, as the locking controller

// stop() drops the input's connection, not its saved binding: after a restart
// it is unconnected until the binding settles again, declared and joined anew

// A classic input is disconnected by stop() with its fast-connect goal kept;
// after a restart the goal connects it again

// [avb] milan = false keeps the classic listener: CONNECT_RX relayed as
// CONNECT_TX, no Milan sink bound

// The bound state is saved and restored: PRB_W_AVAIL until the talker
// advertises, then a probe (Milan v1.2 Sections 5.3.8.2-3, 5.3.8.7, 5.5.3.5.2).

// --- Counters, GET_AS_PATH and GET_AVB_INFO ----------------------------------

namespace {

/// The unsolicited AEM responses for @p command among @p sent.
auto unsolicited_count(std::vector<std::vector<uint8_t>> const& sent, uint16_t const command) -> int
{
    int n = 0;
    for (auto const& bytes : sent) {
        if (bytes.size() < nanoavb::AemDu::LENGTH) {
            continue;
        }
        nanoavb::AemDu hdr{};
        span_load(hdr, std::span<uint8_t const>{bytes}.first(nanoavb::AemDu::LENGTH));
        if (hdr.is_response() && hdr.is_unsolicited() && hdr.command_code() == command) {
            ++n;
        }
    }
    return n;
}

auto load_counters(std::vector<uint8_t> const& body) -> atdecc::aem::AemCountersPayload
{
    atdecc::aem::AemCountersPayload c{};
    span_load(c, std::span<uint8_t const>{body}.first(sizeof(atdecc::aem::AemCountersPayload)));
    return c;
}

auto counters_of(MilanKit& m, uint16_t const type, uint16_t const index) -> atdecc::aem::AemCountersPayload
{
    std::array<uint8_t, 4> body{
        static_cast<uint8_t>(type >> 8U),
        static_cast<uint8_t>(type),
        static_cast<uint8_t>(index >> 8U),
        static_cast<uint8_t>(index)};
    auto const r = m.aem_command(atdecc::AEM_COMMAND_GET_COUNTERS, body);
    EXPECT_EQ(r.status, atdecc::AEM_STATUS_SUCCESS);
    return load_counters(r.body);
}

}  // namespace

// A stream's new format is told as a change of its frames once the entity's hook accepted it, after the kit's stream
// path has the new shape; a format the hook refuses, and the format in force, tell nothing.
TEST(avb_entity_kit_offload, an_accepted_format_is_told_as_a_change_of_the_frames)
{
    std::vector<uint16_t> told;  // outlives the kit
    MilanKit p{std::nullopt, 0x67, true, make_multirate_blob(false, false, false, true)};
    uint8_t answer = atdecc::AEM_STATUS_SUCCESS;
    p.kit.set_on_stream_format_changed([&answer](uint16_t, uint16_t, StreamFormatFields const&) { return answer; });
    EXPECT_TRUE(p.start_ready());
    p.kit.talker().set_on_frames_changed([&told, &p](uint16_t const idx) {
        told.push_back(idx);
        told.push_back(p.kit.talker().slot_for(idx)->spec.format.channels);  // the frames are the new format's
    });
    auto const set = [&p](uint16_t const channels) {
        return p
            .aem_command(
                atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, channels)))
            .status;
    };
    answer = atdecc::AEM_STATUS_NOT_SUPPORTED;
    EXPECT_EQ(set(2), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_TRUE(told.empty());
    answer = atdecc::AEM_STATUS_SUCCESS;
    EXPECT_EQ(set(2), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(told == (std::vector<uint16_t>{0, 2}));
    EXPECT_EQ(set(2), atdecc::AEM_STATUS_SUCCESS);  // the format in force
    EXPECT_EQ(told.size(), size_t{2});
    p.kit.talker().set_on_frames_changed({});
}

// IEEE 1722.1-2021 Table 7-145: a classic output stopped by STOP_STREAMING reports STREAMING_WAIT
// until START_STREAMING; each command is pushed as an unsolicited GET_STREAM_INFO.
TEST(avb_entity_kit_classic_talker, a_stopped_output_reports_streaming_wait)
{
    MilanKit m{false, 0x63};
    EXPECT_TRUE(m.start_ready());
    register_other_controller(m);
    m.aem.clear();
    auto const waiting = [&m] {
        return (load_info(m.stream_info(0).body).first.flags.get() & atdecc::aem::stream_info_flags::STREAMING_WAIT) != 0;
    };
    std::array<uint8_t, 4> output{0x00, 0x06, 0x00, 0x00};
    EXPECT_FALSE(waiting());

    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_STOP_STREAMING, output).status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(waiting());
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_STREAM_INFO), 1);
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_STOP_STREAMING, output).status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(waiting());
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_STREAM_INFO), 2);

    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_START_STREAMING, output).status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_FALSE(waiting());
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_STREAM_INFO), 3);
}

// Milan v1.3 Table 4.4: a v1.3 entity declares the AVTPDU as MaxFrameSize, the shaper the drift byte
TEST(avb_entity_kit_formats, milan_v1_3_tspec)
{
    MilanKit m{std::nullopt, 0x65, true, make_blob(1, 1), std::nullopt, net::monotonic_ns};
    auto const tspec = m.kit.talker_tspec(m.kit.talker_specs().front());
    EXPECT_EQ(tspec.max_frame_size, milan_srp_max_frame_size(m.kit.talker_specs().front().format));
    EXPECT_EQ(tspec.clock_drift_bytes, MILAN_TSPEC_SPARE_BYTES);
    EXPECT_TRUE(m.kit.host().components().acmp_is_milan());
    EXPECT_TRUE(m.kit.host().components().aem_handler.stream_info_length() == atdecc::aem::AEM_STREAM_INFO_2021_LENGTH);
}

// What an offload data plane received of an input reaches GET_COUNTERS as the kit's own reception does: Milan
// v1.2 Table 5.16's interval counters, MEDIA_LOCKED from its check of the lock.

// Milan v1.2 Table 5.16: the input's ten counters; zeroed when it becomes
// bound (Section 5.3.8.10), not when it is unbound; the fold counts intervals.

// A CRF input locks on a steady timestamp step (timestamp_interval events, IEEE 1722-2016
// Clause 10.4) and unlocks on a lost PDU; a PDU of another format is discarded (Milan v1.2
// Section 4.4.2.2) and counted in UNSUPPORTED_FORMAT.

// Milan v1.3 Section 5.3.8.10: a CRF PDU the input rejects is still a Stream Data AVTPDU, counted
// in UNSUPPORTED_FORMAT and holding its place in the sequence.

// A CRF PDU cut short past its AVTP common header still counts in UNSUPPORTED_FORMAT and holds its
// place in the sequence (Milan v1.3 Section 5.3.8.10).

// A frame of another AVTP subtype carrying a CRF input's stream_id is a Stream Data AVTPDU of
// that stream in a format it does not accept: UNSUPPORTED_FORMAT, in sequence (Milan v1.3 Section 5.3.8.10).

// GET_AS_PATH (Milan v1.2 Section 5.4.2.24) from the Announces' path trace,
// and its notification; GET_AVB_INFO notified asynchronously when the
// grandmaster changes (Table 5.22).
TEST(avb_entity_kit_counters, as_path_and_avb_info_follow_gptp)
{
    MilanKit m{std::nullopt, 0x62};
    EXPECT_TRUE(m.start_ready());
    auto* handlers = m.kit.host().net_handlers();
    EXPECT_TRUE(handlers != nullptr);
    std::array<uint8_t, 0> none{};
    (void)m.aem_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, none);
    m.aem.clear();

    std::array<uint8_t, 4> query{};
    auto r = m.aem_command(atdecc::AEM_COMMAND_GET_AS_PATH, query);
    EXPECT_EQ(r.status, atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(r.body.size(), size_t{4});  // no grandmaster: an empty path

    gptp::AnnounceMessage announce{};
    announce.init();
    announce.grandmaster_identity = gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL};
    nanoavb::AsPath trace{};
    trace.push_back(ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL));
    trace.push_back(ieee::Eui64{}.from_uint64(0x001B'21FF'FE00'0002ULL));
    handlers->gptp_handler().set_callbacks(nanoavb::GptpAnnounceCallbacks{
        .grandmaster_id_changed = [&m](int64_t, gptp::ClockIdentity const& gm, gptp::AnnounceMessage const&) {
            m.kit.notify_grandmaster_changed(gm);
        }});
    handlers->gptp_handler().set_on_path_trace_changed([&m](int64_t) { m.kit.notify_as_path_changed(); });
    handlers->gptp_handler().observe_announce(MilanKit::steady_ns(), announce, trace);
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_AS_PATH), 1);
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_AVB_INFO), 1);
    r = m.aem_command(atdecc::AEM_COMMAND_GET_AS_PATH, query);
    EXPECT_EQ(r.body.size(), size_t{4 + 16});  // no MAC here: our own identity is not known
    EXPECT_EQ(r.body[3], 2);
    EXPECT_EQ(r.body[4 + 8 + 7], 0x02);

    // The same Announce again: nothing new.
    handlers->gptp_handler().observe_announce(MilanKit::steady_ns(), announce, trace);
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_AS_PATH), 1);
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_AVB_INFO), 1);
}

// GPTP_GM_CHANGED (Milan v1.3 Section 5.3.6.3, IEEE 1722.1-2021 Clause 7.4.42.2.2) follows the grandmaster
// in force: the first is none; lost to the Announce receipt timeout, this grandmaster-capable entity is its
// own (one), the same one found again another, and a different one another.
TEST(avb_entity_kit_counters, gptp_gm_changed_follows_the_grandmaster_in_force)
{
    MilanKit m{std::nullopt, 0x9A};
    EXPECT_TRUE(m.start_ready());
    auto& announces = m.kit.host().net_handlers()->gptp_handler();
    announces.set_callbacks(nanoavb::GptpAnnounceCallbacks{
        .grandmaster_id_changed =
            [&m](int64_t, gptp::ClockIdentity const& gm, gptp::AnnounceMessage const&) { m.kit.notify_grandmaster_changed(gm); },
        .grandmaster_lost = [&m](int64_t) { m.kit.notify_grandmaster_lost(); }});
    gptp::AnnounceMessage announce{};
    announce.init();
    announce.header.log_message_interval = 0;  // 1 s: lost after 3 s
    announce.grandmaster_identity = gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL};

    int64_t t = MilanKit::steady_ns();
    announces.observe_announce(t, announce);
    announces.tick(t += 10'000'000'000);
    EXPECT_FALSE(announces.has_grandmaster());
    announces.observe_announce(t += 1'000'000'000, announce);
    EXPECT_TRUE(announces.has_grandmaster());
    EXPECT_EQ(counters_of(m, DESCRIPTOR_AVB_INTERFACE, 0).counters[5].get(), 2U);  // GPTP_GM_CHANGED

    announce.grandmaster_identity = gptp::ClockIdentity{0x0011'22FF'FE33'6677ULL};
    announces.observe_announce(t + 1'000'000'000, announce);
    EXPECT_EQ(counters_of(m, DESCRIPTOR_AVB_INTERFACE, 0).counters[5].get(), 3U);
}

// The control plane's own gPTP wiring (setup_nanoavb_callbacks): a new path trace is an unsolicited GET_AS_PATH
// (IEEE 1722.1-2021 Clause 7.4.41), and a lost grandmaster leaves ADP naming what GET_AVB_INFO answers, a
// grandmaster-capable entity's own clock (Milan v1.3 Section 4.2.6.2.1), not zero.
TEST(avb_entity_kit_counters, the_default_gptp_wiring_notifies_the_path_and_names_the_own_clock)
{
    auto const own = ieee::Eui64{}.from_uint64(0x0200'00FF'FE00'00C1ULL);
    MilanKit m{std::nullopt, 0xC1, true, make_blob(1, 1, 1, false, 0, own)};
    EXPECT_TRUE(m.start_ready());
    auto* handlers = m.kit.host().net_handlers();
    EXPECT_TRUE(handlers != nullptr);
    std::array<uint8_t, 0> none{};
    (void)m.aem_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, none);
    m.aem.clear();
    auto const& adp = m.kit.host().components().adp_advertiser;

    gptp::AnnounceMessage announce{};
    announce.init();
    announce.grandmaster_identity = gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL};
    nanoavb::AsPath trace{};
    trace.push_back(ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL));
    int64_t const t0 = MilanKit::steady_ns();
    handlers->gptp_handler().observe_announce(t0, announce, trace);
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_AS_PATH), 1);
    EXPECT_EQ(adp.adpdu().gptp_grandmaster_id.to_uint64(), 0x0011'22FF'FE33'4455ULL);

    handlers->gptp_handler().tick(t0 + 10'000'000'000);
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_AS_PATH), 2);  // the path cleared
    EXPECT_EQ(m.kit.host().avb_info(0).gptp_grandmaster_id.to_uint64(), own.to_uint64());
    EXPECT_EQ(adp.adpdu().gptp_grandmaster_id.to_uint64(), own.to_uint64());
}

namespace {

/// A bridge port declaring Class A Domains to a started kit, and registering the kit's.
struct DomainBridge
{
    explicit DomainBridge(MilanKit& kit)
        : m{kit}
    {
        bridge.set_send_pdu([this](std::span<uint8_t const> p) {
            to_entity.emplace_back(p.begin(), p.end());
            return true;
        });
        (void)bridge.subscribe(srp::msrp::Observer{.on_domain = [this](srp::msrp::DomainFirstValue const& fv, srp::mrp::Operation) {
            registered.push_back(fv.sr_class_vid.get());
        }});
        m.kit.host().components().msrp_handler.set_send_packet([this](std::span<uint8_t const> p) {
            to_bridge.emplace_back(p.begin(), p.end());
            return true;
        });
        bridge.start(now);
    }
    DomainBridge(DomainBridge const&) = delete;
    auto operator=(DomainBridge const&) -> DomainBridge& = delete;
    DomainBridge(DomainBridge&&) = delete;
    auto operator=(DomainBridge&&) -> DomainBridge& = delete;
    /// The kit outlives the bridge: what it sends at its stop goes nowhere.
    ~DomainBridge() { m.kit.host().components().msrp_handler.set_send_packet({}); }
    /// A second of MRP traffic both ways.
    void exchange()
    {
        for (int i = 0; i < 4; ++i) {
            now += std::chrono::milliseconds(250);
            bridge.tick(now);
            m.kit.host().components().msrp_handler.tick(now);
            for (auto const& p : std::exchange(to_entity, {})) {
                m.kit.host().components().msrp_handler.receive_packet(p, now);
            }
            for (auto const& p : std::exchange(to_bridge, {})) {
                bridge.receive_pdu(p, now);
            }
        }
    }
    /// The kit's streams, ACMP, Talker Advertise and MVRP all on @p vid.
    [[nodiscard]] auto all_on(uint16_t const vid) const -> bool
    {
        auto& c = m.kit.host().components();
        auto const stream = c.talker_stream(0);
        return c.msrp_handler.domain().sr_class_vid == vid && m.kit.talker().vlan_id() == vid && stream.has_value() &&
            stream->stream_vlan_id == vid && m.kit.make_talker_srp_info(m.kit.talker_specs()[0]).vlan_id == vid &&
            c.mvrp_handler.get_vlan_state(vid) != nanoavb::VlanState::Unregistered;
    }

    MilanKit& m;
    sm::TimePoint now{net::read_told_time()};
    srp::msrp::MsrpParticipant bridge{srp::msrp::MsrpConfig{}, 0xb1d9f};
    std::vector<std::vector<uint8_t>> to_entity;
    std::vector<std::vector<uint8_t>> to_bridge;
    std::vector<uint16_t> registered;  ///< the VIDs of the kit's Domain declarations, as the bridge registered them
};

}  // namespace

// An adopted Domain is told to GET_AVB_INFO's subscribers through the host's refresh (Milan v1.3 Table 5.20),
// so only a changed answer is notified, and once: here no MSRP socket is open, the answer lists no
// msrp_mappings, and neither the adoption nor a later refresh notifies anything.
TEST(avb_entity_kit_domain, an_adopted_domain_notifies_avb_info_only_for_a_changed_answer)
{
    MilanKit m{std::nullopt, 0x34};
    EXPECT_TRUE(m.start_ready());
    std::array<uint8_t, 0> none{};
    (void)m.aem_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, none);
    DomainBridge b{m};
    m.aem.clear();
    auto const before = m.kit.host().avb_info(0);
    EXPECT_TRUE(before.msrp_mappings.empty());
    (void)b.bridge.declare_domain(srp::msrp::DomainFirstValue{.sr_class_vid = 100}, b.now);
    b.exchange();
    EXPECT_TRUE(b.all_on(100));
    EXPECT_EQ(m.kit.host().avb_info(0).msrp_mappings.size(), before.msrp_mappings.size());  // none listed
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_AVB_INFO), 0);
    m.kit.host().notify_port_as_capable(std::nullopt);  // a refresh with nothing changed
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_AVB_INFO), 0);
}

namespace {

/// The instant the tu tests tell the kit: any instant will do, none is read from a clock.
constexpr auto TU_RAW = TalkerGate::RawTimePoint{std::chrono::seconds{200}};

/// Whether the kit's talker sets AVTP tu at TU_RAW, the cycle told, and one second later (past Milan v1.3
/// Annex B.1.1's window).
auto tu_now_and_later(MilanKit& m) -> std::pair<bool, bool>
{
    return {m.kit.talker().timestamp_uncertain(TU_RAW), m.kit.talker().timestamp_uncertain(TU_RAW + std::chrono::seconds{1})};
}

}  // namespace

// AVTP tu on the Announce path (IEEE 1722-2016 Clause 4.4.4.7): a grandmaster coming into force opens the window;
// a grandmaster-capable entity whose Announces time out is its own grandmaster, certain at once; one with
// priority1 255 is uncertain.
TEST(avb_entity_kit_tu, an_announce_timeout_is_certain_for_a_capable_entity_alone)
{
    gptp::AnnounceMessage announce{};
    announce.init();
    announce.header.log_message_interval = 0;  // 1 s: lost after 3 s
    announce.grandmaster_identity = gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL};
    auto const run = [&announce](MilanKit& m) {
        EXPECT_TRUE(m.start_ready());
        m.kit.tell_cycle_time(0, TU_RAW);
        auto& announces = m.kit.host().net_handlers()->gptp_handler();
        announces.set_callbacks(
            nanoavb::GptpAnnounceCallbacks{// as EntityUpkeep wires them
                                           .grandmaster_id_changed =
                                               [&m](int64_t, gptp::ClockIdentity const& gm, gptp::AnnounceMessage const&) {
                                                   m.kit.notify_grandmaster_changed(gm);
                                               },
                                           .grandmaster_lost = [&m](int64_t) { m.kit.notify_grandmaster_lost(); }});
        announces.observe_announce(1'000'000'000, announce);
        auto const found = tu_now_and_later(m);
        announces.tick(20'000'000'000);  // the receipt timeout
        return std::pair{found, tu_now_and_later(m)};
    };
    MilanKit capable{std::nullopt, 0xA1};
    auto const [found, lost] = run(capable);
    EXPECT_TRUE((found == std::pair{true, false}));
    EXPECT_TRUE((lost == std::pair{false, false}));

    MilanKit incapable{std::nullopt, 0xA2, true, make_blob(1, 1, 1, false, 255)};
    EXPECT_TRUE((run(incapable).second == std::pair{true, true}));
}

namespace {

/// The clock identities GET_AS_PATH of AVB_INTERFACE 0 names (IEEE 1722.1-2021 Clause 7.4.41), grandmaster first.
auto reported_as_path(MilanKit& m) -> std::vector<uint64_t>
{
    std::array<uint8_t, 4> query{};
    auto const r = m.aem_command(atdecc::AEM_COMMAND_GET_AS_PATH, query);
    std::vector<uint64_t> ids;
    for (size_t at = 4; at + ieee::Eui64::LENGTH <= r.body.size(); at += ieee::Eui64::LENGTH) {
        ieee::Eui64 id{};
        span_load(id, std::span<uint8_t const>{r.body}.subspan(at));
        ids.push_back(id.to_uint64());
    }
    return ids;
}

/// An Announce from @p sender naming grandmaster @p grandmaster.
auto announce_from(uint64_t const sender, uint64_t const grandmaster) -> gptp::AnnounceMessage
{
    gptp::AnnounceMessage announce{};
    announce.init();
    announce.header.source_port_identity = gptp::SourcePortIdentity{gptp::ClockIdentity{sender}, 1};
    announce.grandmaster_identity = gptp::ClockIdentity{grandmaster};
    return announce;
}

constexpr uint64_t STACK_GM = 0x0011'22FF'FE33'4455ULL;
constexpr uint64_t STACK_BRIDGE = 0x001B'21FF'FE00'0002ULL;
constexpr uint64_t FOREIGN_GM = 0x0011'22FF'FE33'6677ULL;
constexpr uint64_t KIT_CLOCK = 0x0200'00FF'FE00'00C1ULL;
constexpr uint64_t STACK_CLOCK = 0x507C'6FFF'FE69'C4BAULL;  ///< the clock of the PTP instance the stack runs

/// What a gPTP stack tells of a grandmaster (AvbEntityHost::tell_gptp): @p grandmaster (0: none) by @p path,
/// grandmaster first (empty: the grandmaster then @p clock), the stack's own instance's clock @p clock.
struct StackReport
{
    nanoavb::FollowedGrandmaster grandmaster{};
    std::optional<GptpInstance> instance{};
};

auto stack_naming(uint64_t const grandmaster, std::vector<uint64_t> path = {}, uint64_t const clock = STACK_CLOCK) -> StackReport
{
    StackReport report{.instance = GptpInstance{.clock_identity = ieee::Eui64{}.from_uint64(clock)}};
    report.grandmaster.identity = gptp::ClockIdentity{grandmaster};
    if (grandmaster == 0) {
        return report;
    }
    if (path.empty()) {
        path = grandmaster == clock ? std::vector<uint64_t>{grandmaster} : std::vector<uint64_t>{grandmaster, clock};
    }
    report.grandmaster.path_trace = nanoavb::AsPath{};
    for (auto const id : path) {
        report.grandmaster.path_trace->push_back(ieee::Eui64{}.from_uint64(id));
    }
    return report;
}

/// @p report told to @p m's host for AVB interface 0 now.
void report_stack(MilanKit& m, StackReport const& report)
{
    m.kit.host().tell_gptp(0, MilanKit::steady_ns(), report.grandmaster, {}, report.instance);
}

/// @p m's Announce handler callbacks as EntityUpkeep wires them, the kit told of each grandmaster found or lost.
void wire_as_upkeep(MilanKit& m)
{
    m.kit.host().net_handlers()->gptp_handler().set_callbacks(nanoavb::GptpAnnounceCallbacks{
        .grandmaster_id_changed =
            [&m](int64_t const now_ns, gptp::ClockIdentity const& gm, gptp::AnnounceMessage const&) {
                m.kit.notify_grandmaster_changed(gm);
                m.kit.on_gptp_announce(sm::TimePoint{std::chrono::nanoseconds{now_ns}}, true);
            },
        .grandmaster_lost = [&m](int64_t) { m.kit.notify_grandmaster_lost(); }});
}

/// A kit whose own clock is KIT_CLOCK, told its gPTP facts from the start (tell_gptp_from_start) as a host with its
/// own ptp4l client does, wired as EntityUpkeep wires it, registered for notifications.
struct StackKit
{
    StackKit()
        : m{std::nullopt, 0xC1, true, make_blob(1, 1, 1, false, 0, ieee::Eui64{}.from_uint64(KIT_CLOCK))}
    {
        m.kit.host().tell_gptp_from_start();
        started_ready = m.start_ready();
        wire_as_upkeep(m);
        std::array<uint8_t, 0> none{};
        (void)m.aem_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, none);
    }

    /// The stack names STACK_GM, reached through STACK_BRIDGE.
    void name_stack_gm() { report_stack(m, stack_naming(STACK_GM, {STACK_GM, STACK_BRIDGE, STACK_CLOCK})); }

    MilanKit m;
    bool started_ready{false};
};

}  // namespace

// A kit told its facts from the start (tell_gptp_from_start) follows the stack's grandmaster: none in force and not
// locked until the stack names one, then the stack's grandmaster is the gPTP lock and GET_AS_PATH is the stack's path
// (IEEE 1722.1-2021 Clause 7.4.41), told once per change.
TEST(avb_entity_kit_gptp, a_told_stack_gives_the_lock_the_grandmaster_and_the_path)
{
    StackKit k;
    EXPECT_FALSE(k.started_ready);  // the stack names no grandmaster yet: not locked
    EXPECT_EQ(k.m.kit.host().avb_info(0).gptp_grandmaster_id.to_uint64(), uint64_t{0});
    k.m.aem.clear();
    k.name_stack_gm();
    EXPECT_TRUE(k.m.kit.host().is_ready());
    EXPECT_EQ(k.m.kit.host().avb_info(0).gptp_grandmaster_id.to_uint64(), STACK_GM);
    EXPECT_TRUE(reported_as_path(k.m) == (std::vector<uint64_t>{STACK_GM, STACK_BRIDGE, STACK_CLOCK}));
    EXPECT_EQ(unsolicited_count(k.m.aem, atdecc::AEM_COMMAND_GET_AS_PATH), 1);

    k.name_stack_gm();  // the same again: nothing to tell
    EXPECT_EQ(unsolicited_count(k.m.aem, atdecc::AEM_COMMAND_GET_AS_PATH), 1);
    report_stack(k.m, stack_naming(0));  // the stack names none: unlocked (Degraded), no path
    EXPECT_FALSE(k.m.kit.host().is_ready());
    EXPECT_EQ(k.m.kit.host().state_string(), std::string_view{"Degraded"});
    EXPECT_TRUE(reported_as_path(k.m).empty());
    EXPECT_EQ(unsolicited_count(k.m.aem, atdecc::AEM_COMMAND_GET_AS_PATH), 2);
}

// A grandmaster the stack names, and its loss, each move the lock before GET_AVB_INFO is notified: one notification
// carries the grandmaster with the AS_CAPABLE the lock brings (Milan v1.3 Table 5.20), not one for each.
TEST(avb_entity_kit_gptp, a_told_grandmaster_and_its_lock_are_one_notification)
{
    StackKit k;
    k.m.aem.clear();
    auto const notified = [&k] { return unsolicited_count(k.m.aem, atdecc::AEM_COMMAND_GET_AVB_INFO); };
    k.name_stack_gm();
    EXPECT_EQ(notified(), 1);
    EXPECT_TRUE((k.m.kit.host().avb_info(0).flags & atdecc::aem::avb_info_flags::AS_CAPABLE) != 0);
    report_stack(k.m, stack_naming(0));
    EXPECT_EQ(notified(), 2);
    EXPECT_TRUE((k.m.kit.host().avb_info(0).flags & atdecc::aem::avb_info_flags::AS_CAPABLE) == 0);
}

// Without the opt-in (tell_gptp_from_start) a stack's tell is the told path as it was: its grandmaster in force over
// the Announces' from the first tell, the lock still on_gptp_announce's, and an interface the control plane does not
// run takes nothing.
TEST(avb_entity_kit_gptp, a_tell_without_the_opt_in_keeps_the_lock_on_the_announce_events)
{
    MilanKit m{std::nullopt, 0xC4};
    EXPECT_TRUE(m.start_ready());
    auto& host = m.kit.host();
    host.net_handlers()->gptp_handler().observe_announce(MilanKit::steady_ns(), announce_from(FOREIGN_GM, FOREIGN_GM));
    EXPECT_EQ(host.avb_info(0).gptp_grandmaster_id.to_uint64(), FOREIGN_GM);
    report_stack(m, stack_naming(STACK_GM));
    EXPECT_EQ(host.avb_info(0).gptp_grandmaster_id.to_uint64(), STACK_GM);
    host.net_handlers()->gptp_handler().observe_announce(MilanKit::steady_ns(), announce_from(FOREIGN_GM, FOREIGN_GM));
    EXPECT_EQ(host.avb_info(0).gptp_grandmaster_id.to_uint64(), STACK_GM);  // the Announces no longer name it
    m.kit.on_gptp_announce(net::read_told_time(), false);
    EXPECT_FALSE(host.gptp_locked());
    m.kit.host().tell_gptp(1, MilanKit::steady_ns(), {}, {}, std::nullopt);  // no such interface: nothing
    EXPECT_EQ(host.avb_interface_count(), size_t{1});
}

// ptp4l's reports across a change of grandmaster, as a host tells them (followed_grandmaster, followed_path_trace):
// the new parent with the last path held while its PATH_TRACE_LIST is awaited, then that list. GET_AS_PATH changes
// once.
TEST(avb_entity_kit_gptp, a_grandmaster_change_from_ptp4l_is_one_as_path_notification)
{
    StackKit k;
    auto const first = ieee::Eui64{}.from_uint64(STACK_GM);
    auto const second = ieee::Eui64{}.from_uint64(FOREIGN_GM);
    auto const own = ieee::Eui64{}.from_uint64(KIT_CLOCK);
    ptpclient::PtpManagementState state{.status = ptpclient::PtpManagementStatus::locked, .grandmaster = first};
    state.parent = ptpclient::ParentDataSet{.grandmaster_priority1 = 128, .grandmaster_identity = first};
    state.default_data_set = ptpclient::DefaultDataSet{.number_ports = 1, .clock_identity = own};
    state.port = gptp::SourcePortIdentity{gptp::ClockIdentity{own}, 1};  // the AVB port, SLAVE
    state.port_state = ptpclient::PortState::slave;
    state.path_trace = ptpclient::PathTraceList{};
    state.path_trace->path.push_back(first);
    state.path_trace->path.push_back(own);
    auto const report_ptp4l = [&k, &state] {
        auto grandmaster = followed_grandmaster(state, 0);
        grandmaster.path_trace = followed_path_trace(state);
        k.m.kit.host().tell_gptp(0, MilanKit::steady_ns(), grandmaster, {}, followed_instance(state));
    };
    report_ptp4l();
    EXPECT_TRUE(reported_as_path(k.m) == (std::vector<uint64_t>{STACK_GM, KIT_CLOCK}));
    k.m.aem.clear();

    state.grandmaster = second;  // the new parent: its path awaited, the last one held
    state.parent->grandmaster_identity = second;
    state.path_trace_awaited = true;
    report_ptp4l();
    EXPECT_EQ(k.m.kit.host().avb_info(0).gptp_grandmaster_id.to_uint64(), FOREIGN_GM);
    state.path_trace->path.front() = second;  // its PATH_TRACE_LIST
    state.path_trace_awaited = false;
    report_ptp4l();
    EXPECT_TRUE(reported_as_path(k.m) == (std::vector<uint64_t>{FOREIGN_GM, KIT_CLOCK}));
    EXPECT_EQ(unsolicited_count(k.m.aem, atdecc::AEM_COMMAND_GET_AS_PATH), 1);
}

// A told path is complete, as the stack gives it (ptp4l's PATH_TRACE_LIST ends with its own clock, AVB_INTERFACE's
// clock_identity): GET_AS_PATH (IEEE 1722.1-2021 Clause 7.4.41) reports it as given, and an empty one stays empty.
TEST(avb_entity_kit_gptp, a_told_path_is_reported_as_given)
{
    StackKit k;
    report_stack(k.m, stack_naming(STACK_GM, {STACK_GM, STACK_BRIDGE, STACK_CLOCK}));
    EXPECT_TRUE(reported_as_path(k.m) == (std::vector<uint64_t>{STACK_GM, STACK_BRIDGE, STACK_CLOCK}));

    auto empty = stack_naming(STACK_GM);  // a grandmaster named with no path
    empty.grandmaster.path_trace->clear();
    report_stack(k.m, empty);
    EXPECT_TRUE(reported_as_path(k.m).empty());
}

// ptp4l relaying a grandmaster whose Announces carry no path trace (a PTPv1 or Dante one on another port) answers an
// empty PATH_TRACE_LIST: GET_AS_PATH is that grandmaster then ptp4l's clock, which AVB_INTERFACE reports as its
// clock_identity (IEEE 1722.1-2021 Clauses 7.2.8, 7.4.41), not this NIC's own.
TEST(avb_entity_kit_gptp, a_path_from_a_ptp4l_whose_parent_sends_none_ends_at_ptp4ls_clock)
{
    StackKit k;
    auto const gm = ieee::Eui64{}.from_uint64(STACK_GM);
    ptpclient::PtpManagementState state{.status = ptpclient::PtpManagementStatus::locked, .grandmaster = gm};
    state.parent = ptpclient::ParentDataSet{.grandmaster_priority1 = 127, .grandmaster_identity = gm};
    state.default_data_set = ptpclient::DefaultDataSet{.number_ports = 2, .clock_identity = ieee::Eui64{}.from_uint64(STACK_CLOCK)};
    state.port = gptp::SourcePortIdentity{gptp::ClockIdentity{STACK_CLOCK}, 2};  // the AVB port, MASTER
    state.port_state = ptpclient::PortState::master;
    state.path_trace = ptpclient::PathTraceList{};  // the parent sends none
    auto grandmaster = followed_grandmaster(state, 0);
    grandmaster.path_trace = followed_path_trace(state);
    k.m.kit.host().tell_gptp(0, MilanKit::steady_ns(), grandmaster, {}, followed_instance(state));
    EXPECT_TRUE(k.m.kit.host().is_ready());
    EXPECT_EQ(k.m.kit.host().avb_info(0).gptp_grandmaster_id.to_uint64(), STACK_GM);
    EXPECT_TRUE(reported_as_path(k.m) == (std::vector<uint64_t>{STACK_GM, STACK_CLOCK}));
}

namespace {

/// READ_DESCRIPTOR of AVB_INTERFACE 0 as the kit answers it (IEEE 1722.1-2021 Clauses 7.2.8, 7.4.5).
auto read_avb_interface(MilanKit& m) -> atdecc::aem::DescriptorAvbInterface
{
    atdecc::aem::AemReadDescriptorCommandPayload read{};
    read.descriptor_type = DESCRIPTOR_AVB_INTERFACE;
    std::array<uint8_t, atdecc::aem::AemReadDescriptorCommandPayload::LENGTH> body{};
    span_store(body, read);
    auto const r = m.aem_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, body);
    atdecc::aem::DescriptorAvbInterface desc{};
    EXPECT_EQ(r.status, atdecc::AEM_STATUS_SUCCESS);
    span_load_padded(desc, std::span<uint8_t const>{r.body}.subspan(atdecc::aem::AemReadDescriptorResponsePayload::LENGTH));
    return desc;
}

}  // namespace

// AVB_INTERFACE's gPTP fields are the PTP Instance's (IEEE 1722.1-2021 Clause 7.2.8): those a stack tells are read
// over the stored model, a change of them too (a domain alone included), and none told leaves the model's own again.
TEST(avb_entity_kit_gptp, a_told_ptp_instance_is_read_in_avb_interface)
{
    StackKit k;
    auto const model = read_avb_interface(k.m);
    auto report = stack_naming(STACK_GM);
    *report.instance = GptpInstance{
        .clock_identity = ieee::Eui64{}.from_uint64(STACK_CLOCK),
        .priority1 = 128,
        .clock_class = 248,
        .clock_accuracy = 0xFE,
        .offset_scaled_log_variance = 0xFFFF,
        .priority2 = 128,
        .intervals = GptpPortIntervals{.log_sync_interval = -3}};
    report_stack(k.m, report);
    auto read = read_avb_interface(k.m);
    EXPECT_EQ(static_cast<uint8_t>(read.priority1), uint8_t{128});
    EXPECT_EQ(static_cast<uint8_t>(read.priority2), uint8_t{128});
    EXPECT_EQ(static_cast<uint8_t>(read.clock_class), uint8_t{248});
    EXPECT_EQ(read.offset_scaled_log_variance.get(), uint16_t{0xFFFF});
    EXPECT_EQ(static_cast<int8_t>(static_cast<uint8_t>(read.log_sync_interval)), int8_t{-3});

    report.instance->priority1 = 100;  // ptp4l restarted with another priority1
    report_stack(k.m, report);
    EXPECT_EQ(static_cast<uint8_t>(read_avb_interface(k.m).priority1), uint8_t{100});
    report.instance->domain_number = 5;
    report_stack(k.m, report);
    EXPECT_EQ(static_cast<uint8_t>(read_avb_interface(k.m).domain_number), uint8_t{5});

    report.instance.reset();
    report_stack(k.m, report);
    read = read_avb_interface(k.m);
    EXPECT_EQ(static_cast<uint8_t>(read.priority1), static_cast<uint8_t>(model.priority1));
    EXPECT_EQ(static_cast<uint8_t>(read.priority2), static_cast<uint8_t>(model.priority2));
}

// A change of the told grandmaster's domain alone is notified (GET_AVB_INFO, Milan v1.3 Table 5.20) and read in ADP
// (IEEE 1722.1-2021 Clause 6.2.2.16); a change of the told instance's domain alone is read in AVB_INTERFACE.
TEST(avb_entity_kit_gptp, a_told_domain_change_alone_is_notified_and_read)
{
    StackKit k;
    k.name_stack_gm();
    k.m.aem.clear();
    auto moved = stack_naming(STACK_GM, {STACK_GM, STACK_BRIDGE, STACK_CLOCK});
    moved.grandmaster.domain_number = 5;
    report_stack(k.m, moved);
    EXPECT_EQ(unsolicited_count(k.m.aem, atdecc::AEM_COMMAND_GET_AVB_INFO), 1);
    EXPECT_EQ(k.m.kit.host().avb_info(0).gptp_domain_number, uint8_t{5});
    EXPECT_EQ(k.m.kit.host().components().adp(0).adpdu().gptp_domain_number.get(), uint8_t{5});
    moved.instance->domain_number = 7;
    report_stack(k.m, moved);
    EXPECT_EQ(static_cast<uint8_t>(read_avb_interface(k.m).domain_number), uint8_t{7});
}

// A told clockIdentity reaches AVB_INTERFACE without a readable NIC MAC (this kit's interface has none): the
// descriptor reports the PTP Instance's clock, and a later one (IEEE 1722.1-2021 7.2.8), the path ending at it.
TEST(avb_entity_kit_gptp, a_told_clock_is_read_in_avb_interface_without_a_nic_mac)
{
    constexpr uint64_t RESTARTED_CLOCK = 0x507C'6FFF'FE69'C4BCULL;
    StackKit k;
    auto const model = read_avb_interface(k.m);
    EXPECT_EQ(model.clock_identity.to_uint64(), KIT_CLOCK);
    report_stack(k.m, stack_naming(STACK_GM));
    auto const read = read_avb_interface(k.m);
    EXPECT_EQ(read.clock_identity.to_uint64(), STACK_CLOCK);
    EXPECT_EQ(read.clock_identity.to_uint64(), reported_as_path(k.m).back());
    report_stack(k.m, stack_naming(STACK_GM, {}, RESTARTED_CLOCK));
    EXPECT_EQ(read_avb_interface(k.m).clock_identity.to_uint64(), RESTARTED_CLOCK);
}

// ptp4l's reports across a change between two grandmasters whose parents send no path trace, as a host tells them:
// the AS path goes from the first then ptp4l's clock to the second then ptp4l's clock, one notification, never empty.
TEST(avb_entity_kit_gptp, a_grandmaster_change_with_empty_lists_is_one_as_path_change)
{
    StackKit k;
    auto const first = ieee::Eui64{}.from_uint64(STACK_GM);
    auto const second = ieee::Eui64{}.from_uint64(FOREIGN_GM);
    ptpclient::PtpManagementState state{.status = ptpclient::PtpManagementStatus::locked, .grandmaster = first};
    state.parent = ptpclient::ParentDataSet{.grandmaster_priority1 = 127, .grandmaster_identity = first};
    state.default_data_set = ptpclient::DefaultDataSet{.number_ports = 2, .clock_identity = ieee::Eui64{}.from_uint64(STACK_CLOCK)};
    state.port = gptp::SourcePortIdentity{gptp::ClockIdentity{STACK_CLOCK}, 2};
    state.port_state = ptpclient::PortState::master;
    state.path_trace = ptpclient::PathTraceList{};
    auto const report_ptp4l = [&k, &state] {
        auto grandmaster = followed_grandmaster(state, 0);
        grandmaster.path_trace = followed_path_trace(state);
        k.m.kit.host().tell_gptp(0, MilanKit::steady_ns(), grandmaster, {}, followed_instance(state));
    };
    report_ptp4l();
    EXPECT_TRUE(reported_as_path(k.m) == (std::vector<uint64_t>{STACK_GM, STACK_CLOCK}));
    k.m.aem.clear();
    state.grandmaster = second;  // the new parent, its list awaited and the empty one held
    state.parent->grandmaster_identity = second;
    state.path_trace_awaited = true;
    report_ptp4l();
    EXPECT_TRUE(reported_as_path(k.m) == (std::vector<uint64_t>{FOREIGN_GM, STACK_CLOCK}));
    state.path_trace_awaited = false;  // its own list, empty
    report_ptp4l();
    EXPECT_TRUE(reported_as_path(k.m) == (std::vector<uint64_t>{FOREIGN_GM, STACK_CLOCK}));
    EXPECT_EQ(unsolicited_count(k.m.aem, atdecc::AEM_COMMAND_GET_AS_PATH), 1);
}

// The Announce tap's path trace ends at the last hop before this system: GET_AS_PATH appends this interface's clock
// (IEEE 802.1AS-2020 Clause 10.3.9.23).
TEST(avb_entity_kit_gptp, the_announce_taps_path_gets_this_interfaces_clock)
{
    MilanKit m{std::nullopt, 0xC1, true, make_blob(1, 1, 1, false, 0, ieee::Eui64{}.from_uint64(KIT_CLOCK))};
    EXPECT_TRUE(m.start_ready());
    nanoavb::AsPath trace{};
    trace.push_back(ieee::Eui64{}.from_uint64(STACK_GM));
    trace.push_back(ieee::Eui64{}.from_uint64(STACK_BRIDGE));
    m.kit.host().net_handlers()->gptp_handler().observe_announce(
        MilanKit::steady_ns(), announce_from(STACK_BRIDGE, STACK_GM), trace);
    EXPECT_TRUE(reported_as_path(m) == (std::vector<uint64_t>{STACK_GM, STACK_BRIDGE, KIT_CLOCK}));
}

// Under a told stack the Announces, and the events an upkeep loop or an integrator derives from them (another master
// found, the lock lost), leave the grandmaster, path and lock as the stack says.
TEST(avb_entity_kit_gptp, announce_events_change_nothing_under_a_told_stack)
{
    StackKit k;
    k.name_stack_gm();
    EXPECT_TRUE(k.m.kit.host().is_ready());
    k.m.aem.clear();
    nanoavb::AsPath trace{};
    trace.push_back(ieee::Eui64{}.from_uint64(STACK_GM));
    k.m.kit.host().net_handlers()->gptp_handler().observe_announce(MilanKit::steady_ns(), announce_from(STACK_GM, STACK_GM), trace);
    k.m.kit.notify_grandmaster_changed(gptp::ClockIdentity{FOREIGN_GM});
    k.m.kit.notify_grandmaster_lost();
    EXPECT_TRUE(k.m.kit.host().is_ready());
    EXPECT_EQ(k.m.kit.host().avb_info(0).gptp_grandmaster_id.to_uint64(), STACK_GM);
    EXPECT_TRUE(reported_as_path(k.m) == (std::vector<uint64_t>{STACK_GM, STACK_BRIDGE, STACK_CLOCK}));
    EXPECT_EQ(unsolicited_count(k.m.aem, atdecc::AEM_COMMAND_GET_AS_PATH), 0);
    EXPECT_EQ(unsolicited_count(k.m.aem, atdecc::AEM_COMMAND_GET_AVB_INFO), 0);
}

// GET_AVB_INFO is notified against one baseline, what the last notification carried (Milan v1.3 Table 5.20): a
// delay that becomes known is told once, not again by a refresh for another field; a few nanoseconds of wander
// are not told however the refresh comes about; LINK_DELAY_NOTIFY_NS is; and a delay that becomes unknown is.
TEST(avb_entity_kit_counters, the_link_delay_is_notified_against_the_last_notification)
{
    MilanKit m{std::nullopt, 0xC2};
    EXPECT_TRUE(m.start_ready());
    std::array<uint8_t, 0> none{};
    (void)m.aem_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, none);
    auto& host = m.kit.host();
    host.notify_port_as_capable(true);
    m.aem.clear();
    auto const notified = [&m] { return unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_AVB_INFO); };
    host.set_propagation_delay_ns(30);  // known now, below the threshold
    host.notify_port_as_capable(true);  // a refresh for asCapable, unchanged
    EXPECT_EQ(notified(), 1);
    for (uint32_t const wander : {33U, 28U, 41U}) {
        host.set_propagation_delay_ns(wander);
        host.notify_port_as_capable(true);
    }
    EXPECT_EQ(notified(), 1);
    EXPECT_EQ(host.avb_info(0).propagation_delay, 41U);  // a GET reads the link as it is
    host.set_propagation_delay_ns(30 + LINK_DELAY_NOTIFY_NS);
    host.notify_port_as_capable(true);
    EXPECT_EQ(notified(), 2);
    host.set_propagation_delay_ns(0);  // unknown again
    EXPECT_EQ(notified(), 3);
}

// A measured delay of 0 ns is a known delay, not an unknown one: readings that wander about zero (ptp4l's below
// zero read 0, followed_link) are one known delay that never moves LINK_DELAY_NOTIFY_NS, so only the first is told.
TEST(avb_entity_kit_counters, a_delay_wandering_through_zero_is_notified_once)
{
    MilanKit m{std::nullopt, 0xC3};
    EXPECT_TRUE(m.start_ready());
    std::array<uint8_t, 0> none{};
    (void)m.aem_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, none);
    auto& host = m.kit.host();
    host.notify_port_as_capable(true);
    m.aem.clear();
    ptpclient::PtpManagementState state{.status = ptpclient::PtpManagementStatus::locked};
    for (int64_t const reading : {3, -2, 4, 0, 5, -1, 2, 0, 6}) {
        state.peer_mean_path_delay_ns = reading;
        host.set_propagation_delay_ns(followed_link(state).propagation_delay_ns.value_or(0));
    }
    EXPECT_EQ(unsolicited_count(m.aem, atdecc::AEM_COMMAND_GET_AVB_INFO), 1);
    EXPECT_EQ(host.avb_info(0).propagation_delay, 6U);
}

// AVTP tu following a told stack: none named yet or none named is uncertain until one is, another clock opens the
// window, the stack's own clock is certain at once, and the Announce handler changes nothing.
TEST(avb_entity_kit_tu, tu_follows_the_told_stack)
{
    MilanKit m{std::nullopt, 0xA3};
    m.kit.host().tell_gptp_from_start();
    (void)m.start_ready();
    m.kit.tell_cycle_time(0, TU_RAW);
    EXPECT_TRUE((tu_now_and_later(m) == std::pair{true, true}));
    report_stack(m, stack_naming(0x0011'22FF'FE33'4455ULL));
    EXPECT_TRUE((tu_now_and_later(m) == std::pair{true, false}));
    report_stack(m, stack_naming(STACK_CLOCK));
    EXPECT_TRUE((tu_now_and_later(m) == std::pair{false, false}));
    m.kit.notify_grandmaster_changed(gptp::ClockIdentity{0x0011'22FF'FE33'6677ULL});
    m.kit.notify_grandmaster_lost();
    EXPECT_TRUE((tu_now_and_later(m) == std::pair{false, false}));
    report_stack(m, stack_naming(0));
    EXPECT_TRUE((tu_now_and_later(m) == std::pair{true, true}));
    report_stack(m, stack_naming(0x0011'22FF'FE33'6677ULL));
    EXPECT_TRUE((tu_now_and_later(m) == std::pair{true, false}));
}

// While a told stack (ptp4l) names the grandmaster, its reports alone decide tu: the Announce handler's receipt
// timeout, which may fire in linuxptp's randomised Announce gap with nothing lost, leaves tu and ADP alone.
TEST(avb_entity_kit_tu, an_announce_timeout_changes_nothing_while_the_stack_names_a_grandmaster)
{
    MilanKit m{std::nullopt, 0xA4};
    auto& host = m.kit.host();
    host.tell_gptp_from_start();
    EXPECT_TRUE(m.start_ready() == false);  // locked only once the stack names a grandmaster
    m.kit.tell_cycle_time(0, TU_RAW);
    report_stack(m, stack_naming(0x0011'22FF'FE33'4455ULL));
    EXPECT_TRUE(host.is_ready());
    gptp::AnnounceMessage announce{};
    announce.init();
    announce.header.log_message_interval = 0;
    announce.grandmaster_identity = gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL};
    auto& announces = host.net_handlers()->gptp_handler();
    announces.observe_announce(1'000'000'000, announce);
    announces.tick(20'000'000'000);
    EXPECT_TRUE((tu_now_and_later(m) == std::pair{true, false}));  // the stack's first: the window alone
    EXPECT_EQ(host.avb_info(0).gptp_grandmaster_id.to_uint64(), 0x0011'22FF'FE33'4455ULL);
}

// Milan v1.3 Section 5.5.2.7: connection_count stays 0 whatever listens; a Listener's
// registration and its departure reach a controller as GET_STREAM_INFO notifications
// with CONNECTED set and cleared (Table 5.9).
TEST(avb_entity_kit_milan_talker, listeners_are_notified_through_registering_not_connection_count)
{
    MilanKit m{std::nullopt, 0x1B};
    EXPECT_TRUE(m.start_ready());
    std::array<uint8_t, 0> none{};
    (void)m.aem_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, none);
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    m.kit.end_cycle(0);  // the first look (Milan v1.3 Table 5.20: changes are told at a cycle's end)
    m.aem.clear();

    auto const registering = [&m]() -> std::optional<uint32_t> {
        auto const notes = unsolicited(m.aem, atdecc::AEM_COMMAND_GET_STREAM_INFO);
        if (notes.empty()) {
            return std::nullopt;
        }
        auto const info = load_info(notes.back()).first;
        EXPECT_EQ(info.descriptor_type.get(), DESCRIPTOR_STREAM_OUTPUT);
        return info.flags.get() & atdecc::aem::stream_info_flags::CONNECTED;  // Milan v1.3 Table 5.9
    };
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready);
    m.kit.end_cycle(0);
    EXPECT_EQ(registering(), std::optional<uint32_t>{atdecc::aem::stream_info_flags::CONNECTED});
    EXPECT_EQ(m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_GET_TX_STATE_COMMAND, 0).connection_count.get(), uint16_t{0});

    // The Leave ages the registration out on the entity's leave timer (Milan LeaveTime, 5 s).
    m.aem.clear();
    m.bridge_withdraw(0);
    for (int i = 0; i < 60; ++i) {
        m.bridge_now += std::chrono::milliseconds(100);
        m.kit.host().components().msrp_handler.tick(m.bridge_now);
    }
    m.kit.end_cycle(0);
    EXPECT_EQ(registering(), std::optional<uint32_t>{0U});
    EXPECT_EQ(m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_GET_TX_STATE_COMMAND, 0).connection_count.get(), uint16_t{0});
}

TEST(avb_entity_kit_counters, as_path_ends_with_this_entity)
{
    nanoavb::AsPath trace{};
    auto const gm = ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL);
    auto const self = ieee::Eui64{}.from_uint64(0x001B'21FF'FE00'00AAULL);
    EXPECT_TRUE(compose_as_path(trace, self).empty());
    trace.push_back(gm);
    auto path = compose_as_path(trace, self);
    EXPECT_EQ(path.size(), size_t{2});
    EXPECT_TRUE(path.back() == self);
    EXPECT_EQ(compose_as_path(trace, std::nullopt).size(), size_t{1});
    // This entity's gPTP daemon is the grandmaster: its own Announce's trace.
    nanoavb::AsPath own{};
    own.push_back(self);
    EXPECT_EQ(compose_as_path(own, self).size(), size_t{1});
}

// A binding restored at start is bound: unbinding it is no interruption, and
// is a change of binding (notified, counters kept); a stopped input's
// discarded stream is none either.

// ---- Names and dynamic input mappings ------------------------------------------

namespace {

/// SET_NAME of (@p type, @p index, @p name_index).
auto set_name(PersistentKit& m, uint16_t const type, uint16_t const index, uint16_t const name_index, std::string_view const name)
    -> uint8_t
{
    std::array<uint8_t, 8 + 64> body{};
    body[0] = static_cast<uint8_t>(type >> 8U);
    body[1] = static_cast<uint8_t>(type);
    body[2] = static_cast<uint8_t>(index >> 8U);
    body[3] = static_cast<uint8_t>(index);
    body[5] = static_cast<uint8_t>(name_index);
    std::ranges::copy(name, body.begin() + 8);
    return m.aem_packet(atdecc::AEM_COMMAND_SET_NAME, body);
}

/// READ_DESCRIPTOR of (@p type, @p index): its object_name (offset 4; the
/// ENTITY's group_name at @p name_at).
auto read_name(PersistentKit& m, uint16_t const type, uint16_t const index, size_t const name_at = 4) -> std::string
{
    atdecc::aem::AemReadDescriptorCommandPayload read{};
    read.descriptor_type = type;
    read.descriptor_index = index;
    std::array<uint8_t, atdecc::aem::AemReadDescriptorCommandPayload::LENGTH> body{};
    span_store(body, read);
    auto const r = m.aem_command(atdecc::AEM_COMMAND_READ_DESCRIPTOR, body);
    size_t const at = atdecc::aem::AemReadDescriptorResponsePayload::LENGTH + name_at;
    if (r.status != atdecc::AEM_STATUS_SUCCESS || r.body.size() < at + 64) {
        return "(none)";
    }
    auto const* p = reinterpret_cast<char const*>(r.body.data()) + at;
    return std::string{p, ::strnlen(p, 64)};
}

/// ADD (@p add) or REMOVE_AUDIO_MAPPINGS of @p list on STREAM_PORT_INPUT 0.
auto map_command(
    PersistentKit& m,
    bool const add,
    std::vector<nanoavb::DynamicAudioMapping> const& list,
    uint16_t const port_type = atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT) -> uint8_t
{
    std::vector<uint8_t> body(8 + (list.size() * 8));
    atdecc::aem::AemAudioMappingsCommandHeader header{};
    header.descriptor_type = port_type;
    header.number_of_mappings = static_cast<uint16_t>(list.size());
    span_store(std::span{body}.first(8), header);
    for (size_t i = 0; i < list.size(); ++i) {
        atdecc::aem::AemAudioMapping wire{};
        wire.stream_index = list[i].stream_index;
        wire.stream_channel = list[i].stream_channel;
        wire.cluster_offset = list[i].cluster_offset;
        wire.cluster_channel = list[i].cluster_channel;
        span_store(std::span{body}.subspan(8 + (i * 8), 8), wire);
    }
    return m.aem_packet(add ? atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS : atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, body);
}

auto mapping(uint16_t const stream_ch, uint16_t const cluster) -> nanoavb::DynamicAudioMapping
{
    return {.stream_index = 0, .stream_channel = stream_ch, .cluster_offset = cluster, .cluster_channel = 0};
}

/// A copy of the mappings in force on STREAM_PORT_INPUT 0, or STREAM_PORT_OUTPUT 0.
auto held_input(AvbEntityKit const& kit) -> std::vector<nanoavb::DynamicAudioMapping>
{
    auto const held = kit.audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT, 0);
    return {held.begin(), held.end()};
}
auto held_output(AvbEntityKit const& kit) -> std::vector<nanoavb::DynamicAudioMapping>
{
    auto const held = kit.audio_mappings(atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT, 0);
    return {held.begin(), held.end()};
}

/// The mappings the audio-mappings file beside @p path keeps for
/// STREAM_PORT_INPUT 0; nullopt when there is no file or it does not name the port.
auto saved_input_mappings(std::string const& path) -> std::optional<std::vector<nanoavb::DynamicAudioMapping>>
{
    auto const saved =
        load_audio_mappings((std::filesystem::path{path}.parent_path() / entity_state_file::AUDIO_MAPPINGS).string());
    if (!saved) {
        return std::nullopt;
    }
    auto const port = std::ranges::find_if(*saved, [](SavedPortMappings const& p) {
        return p.port_type == atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT && p.port_index == 0;
    });
    return port != saved->end() ? std::optional{port->mappings} : std::nullopt;
}

}  // namespace

// Milan v1.2 Section 5.3.13: every kept name is settable, notified, saved,
// restored, and cleared by an empty name; group_name is ENTITY name_index 1.
TEST(avb_entity_kit_names, every_milan_name_is_settable_saved_and_notified)
{
    auto const dir = state_dir("stage7-names");
    auto const path = kit_state_path(dir, 0x71);
    using namespace atdecc::aem;
    std::vector<std::pair<uint16_t, uint16_t>> const named{
        {DESCRIPTOR_CONFIGURATION, 0},
        {DESCRIPTOR_AUDIO_UNIT, 0},
        {DESCRIPTOR_STREAM_INPUT, 0},
        {DESCRIPTOR_STREAM_OUTPUT, 0},
        {DESCRIPTOR_AVB_INTERFACE, 0},
        {DESCRIPTOR_CLOCK_SOURCE, 0},
        {DESCRIPTOR_AUDIO_CLUSTER, 3},
        {DESCRIPTOR_CLOCK_DOMAIN, 0},
        {DESCRIPTOR_CONTROL, 0},  // the IDENTIFY control
        {DESCRIPTOR_TIMING, 0},
        {DESCRIPTOR_PTP_INSTANCE, 0},
        {DESCRIPTOR_PTP_PORT, 0}};
    auto const name_of = [](uint16_t const type) { return "name " + std::to_string(type); };
    constexpr size_t GROUP_NAME_AT = offsetof(DescriptorEntity, group_name);
    {
        RateKit m{path, 0x71, true};
        m.handler.manage_object_names();
        std::vector<uint16_t> told;
        m.handler.set_on_name_changed([&told](uint16_t const type, uint16_t, AtdeccString const&) { told.push_back(type); });
        EXPECT_TRUE(m.start_ready());
        register_other_controller(m);
        for (auto const& [type, index] : named) {
            EXPECT_EQ(set_name(m, type, index, 0, name_of(type)), atdecc::AEM_STATUS_SUCCESS);
            EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_SET_NAME).size(), size_t{1});
            EXPECT_TRUE(read_name(m, type, index) == name_of(type));
        }
        EXPECT_EQ(set_name(m, DESCRIPTOR_ENTITY, 0, 1, "Stage left"), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_SET_NAME).size(), size_t{1});
        EXPECT_TRUE(read_name(m, DESCRIPTOR_ENTITY, 0, GROUP_NAME_AT) == "Stage left");
        EXPECT_EQ(told.size(), named.size());  // the group name is no entity name: not told
        // No such descriptor, or a name the entity does not keep.
        EXPECT_EQ(set_name(m, DESCRIPTOR_AUDIO_CLUSTER, 9, 0, "x"), atdecc::AEM_STATUS_NOT_IMPLEMENTED);
        EXPECT_EQ(set_name(m, DESCRIPTOR_ENTITY, 0, 2, "x"), atdecc::AEM_STATUS_NOT_IMPLEMENTED);
        // Milan v1.2 Section 5.4.2.11: refused while another controller holds the lock.
        std::array<uint8_t, AemLockEntityPayload::LENGTH> lock{};
        nanoavb::AemDu header{};
        header.init_command(atdecc::AEM_COMMAND_LOCK_ENTITY, static_cast<uint16_t>(nanoavb::AemDu::AEM_DATA_LENGTH + lock.size()));
        header.controller_entity_id = OTHER_CONTROLLER;
        std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
        EXPECT_EQ(m.kit.host().components().aem_handler.handle_command(header, lock, out).status, atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(set_name(m, DESCRIPTOR_CLOCK_DOMAIN, 0, 0, "locked out"), atdecc::AEM_STATUS_ENTITY_LOCKED);
        auto const kept = load_user_names((std::filesystem::path{path}.parent_path() / entity_state_file::USER_NAMES).string());
        EXPECT_TRUE(kept.has_value() && kept->objects.size() == named.size() && kept->group.has_value());
    }
    {
        RateKit m{path, 0x71, true};
        m.handler.manage_object_names();
        EXPECT_TRUE(m.start_ready());
        for (auto const& [type, index] : named) {
            EXPECT_TRUE(read_name(m, type, index) == name_of(type));
        }
        EXPECT_TRUE(read_name(m, DESCRIPTOR_ENTITY, 0, GROUP_NAME_AT) == "Stage left");
        // Empty: the authored name again (empty in this model), nothing kept.
        EXPECT_EQ(set_name(m, DESCRIPTOR_ENTITY, 0, 1, ""), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(set_name(m, DESCRIPTOR_AUDIO_CLUSTER, 3, 0, ""), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(read_name(m, DESCRIPTOR_ENTITY, 0, GROUP_NAME_AT).empty());
        EXPECT_TRUE(read_name(m, DESCRIPTOR_AUDIO_CLUSTER, 3).empty());
        auto const kept = load_user_names((std::filesystem::path{path}.parent_path() / entity_state_file::USER_NAMES).string());
        EXPECT_TRUE(kept.has_value() && kept->objects.size() == named.size() - 1 && !kept->group.has_value());
    }
    std::filesystem::remove_all(dir);
}

// Input port mappings: identity default, hook, notify, persist, restore; a
// format dropping a mapped channel is BAD_ARGUMENTS (Milan v1.2 Section 5.4.2.7);
// mappings change while bound (Section 5.3.10.1).
TEST(avb_entity_kit_mappings, default_change_persist_restore_and_formats)
{
    auto const dir = state_dir("stage7-maps");
    auto const path = kit_state_path(dir, 0x72);
    std::vector<nanoavb::DynamicAudioMapping> identity;
    for (uint16_t ch = 0; ch < 8; ++ch) {
        identity.push_back(mapping(ch, ch));
    }
    {
        RateKit m{path, 0x72, true};
        std::vector<std::vector<nanoavb::DynamicAudioMapping>> routed;
        m.kit.set_on_audio_mappings_changed(
            [&routed](uint16_t, uint16_t const port, std::span<nanoavb::DynamicAudioMapping const> list) {
                EXPECT_EQ(port, uint16_t{0});
                routed.emplace_back(list.begin(), list.end());
                return atdecc::AEM_STATUS_SUCCESS;
            });
        EXPECT_TRUE(m.start_ready());
        register_other_controller(m);
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), identity));
        EXPECT_TRUE(routed.empty());  // the first ones are seeded at start, not told: the entity reads them

        // A 2-channel format would drop mapped channels 2-7.
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, base_format(48000, 2))),
            atdecc::AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_TRUE(m.formats.empty());
        std::vector<nanoavb::DynamicAudioMapping> upper(identity.begin() + 2, identity.end());
        EXPECT_EQ(map_command(m, false, upper), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS).size(), size_t{1});
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, base_format(48000, 2))),
            atdecc::AEM_STATUS_SUCCESS);
        // Each change is saved in audio-mappings, the 2-channel identity too.
        EXPECT_TRUE(saved_input_mappings(path) == std::vector(identity.begin(), identity.begin() + 2));

        // Swap the two channels and feed cluster 5 from channel 0 as well.
        EXPECT_EQ(map_command(m, false, {mapping(0, 0), mapping(1, 1)}), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(map_command(m, true, {mapping(1, 0), mapping(0, 1), mapping(0, 5)}), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS).size(), size_t{1});
        std::vector<nanoavb::DynamicAudioMapping> const swapped{mapping(1, 0), mapping(0, 1), mapping(0, 5)};
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), swapped));
        EXPECT_TRUE(!routed.empty() && routed.back() == swapped);
        // A channel the 2-channel format lacks.
        EXPECT_EQ(map_command(m, true, {mapping(2, 2)}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_TRUE(saved_input_mappings(path) == swapped);
    }
    // Restart, then bound: the saved format, then the saved mappings, through the hooks.
    {
        RateKit m{path, 0x72, true};
        std::vector<std::vector<nanoavb::DynamicAudioMapping>> routed;
        m.kit.set_on_audio_mappings_changed([&routed](uint16_t, uint16_t, std::span<nanoavb::DynamicAudioMapping const> list) {
            routed.emplace_back(list.begin(), list.end());
            return atdecc::AEM_STATUS_SUCCESS;
        });
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), base_format(48000, 2));
        std::vector<nanoavb::DynamicAudioMapping> const swapped{mapping(1, 0), mapping(0, 1), mapping(0, 5)};
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), swapped));
        EXPECT_TRUE(routed.empty());  // the saved set restored, not told: the entity reads it
        EXPECT_TRUE(m.kit.host().components().milan_acmp_listener->restore_binding(
            atdecc::MilanBinding{.listener_unique_id = 0, .talker_entity_id = ieee::Eui64{}.from_uint64(0x0200001111110001ULL)},
            net::read_told_time()));
        EXPECT_TRUE(m.kit.input_running(0));
        // Bound: the format stays, the mappings change.
        EXPECT_EQ(map_command(m, false, {mapping(0, 5)}), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(map_command(m, true, {mapping(1, 7)}), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(held_input(m.kit).size(), size_t{3});
        // The entity refusing a set changes nothing.
        m.kit.set_on_audio_mappings_changed(
            [](uint16_t, uint16_t, std::span<nanoavb::DynamicAudioMapping const>) { return atdecc::AEM_STATUS_BAD_ARGUMENTS; });
        EXPECT_EQ(map_command(m, true, {mapping(0, 6)}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_EQ(held_input(m.kit).size(), size_t{3});
        EXPECT_EQ(saved_input_mappings(path).value_or(std::vector<nanoavb::DynamicAudioMapping>{}).size(), size_t{3});
    }
    // A saved set the model no longer accepts gives way to the port's first ones.
    auto const maps_path = (std::filesystem::path{path}.parent_path() / entity_state_file::AUDIO_MAPPINGS).string();
    auto maps = load_audio_mappings(maps_path);
    EXPECT_TRUE(maps.has_value());
    if (maps.has_value()) {
        for (auto& port : *maps) {
            if (port.port_type == atdecc::aem::DESCRIPTOR_STREAM_PORT_INPUT) {
                port.mappings.push_back({.stream_index = 0, .stream_channel = 9, .cluster_offset = 6, .cluster_channel = 0});
            }
        }
    }
    EXPECT_TRUE(maps.has_value() && save_audio_mappings(maps_path, *maps).has_value());
    {
        RateKit m{path, 0x72, true};
        m.kit.set_on_audio_mappings_changed(
            [](uint16_t, uint16_t, std::span<nanoavb::DynamicAudioMapping const>) { return atdecc::AEM_STATUS_SUCCESS; });
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), m.kit.default_input_mappings(0)));
        EXPECT_EQ(held_input(m.kit).size(), size_t{2});  // the 2-channel identity
    }
    std::filesystem::remove_all(dir);
}

// request_audio_mappings: a local REMOVE then ADD, all or nothing, through the hook,
// notified and saved; refused as a controller's would be, and while locked
TEST(avb_entity_kit_mappings, request_audio_mappings_is_a_local_remove_and_add)
{
    auto const dir = state_dir("local-maps");
    auto const path = kit_state_path(dir, 0x75);
    std::vector<nanoavb::DynamicAudioMapping> identity;
    for (uint16_t ch = 0; ch < 8; ++ch) {
        identity.push_back(mapping(ch, ch));
    }
    std::vector<nanoavb::DynamicAudioMapping> const upper(identity.begin() + 2, identity.end());
    std::vector<nanoavb::DynamicAudioMapping> const swapped{mapping(1, 0), mapping(0, 1)};
    {
        RateKit m{path, 0x75, true};
        std::vector<std::vector<nanoavb::DynamicAudioMapping>> routed;
        uint8_t verdict = atdecc::AEM_STATUS_SUCCESS;
        m.kit.set_on_audio_mappings_changed([&](uint16_t, uint16_t, std::span<nanoavb::DynamicAudioMapping const> list) {
            routed.emplace_back(list.begin(), list.end());
            return verdict;
        });
        EXPECT_TRUE(m.start_ready());
        register_other_controller(m);
        routed.clear();

        // Drop channels 2-7, then the narrower format is accepted.
        m.aem.clear();
        EXPECT_EQ(m.kit.request_audio_mappings(0, {}, upper), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS).size(), size_t{1});
        EXPECT_TRUE(unsolicited(m.aem, atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS).empty());
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, base_format(48000, 2))),
            atdecc::AEM_STATUS_SUCCESS);

        // Swap the two channels in one call: one hook call, a REMOVE and an ADD told, saved.
        m.aem.clear();
        std::vector<nanoavb::DynamicAudioMapping> const both{mapping(0, 0), mapping(1, 1)};
        EXPECT_EQ(m.kit.request_audio_mappings(0, swapped, both), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(routed.size() == 2 && routed.back() == swapped);
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), swapped));
        EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS).size(), size_t{1});
        EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS).size(), size_t{1});
        EXPECT_TRUE(saved_input_mappings(path) == swapped);

        // No change: no hook, nothing told.
        m.aem.clear();
        EXPECT_EQ(m.kit.request_audio_mappings(0, swapped, std::vector{mapping(0, 5)}), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(routed.size(), size_t{2});
        EXPECT_TRUE(m.aem.empty());

        // Refused as a controller's: a channel the format lacks, a cluster channel
        // mapped twice, no such port, the hook's verdict; nothing changes or is told.
        EXPECT_EQ(m.kit.request_audio_mappings(0, std::vector{mapping(2, 2)}, {}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_EQ(m.kit.request_audio_mappings(0, std::vector{mapping(0, 0)}, {}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_EQ(m.kit.request_audio_mappings(0, {}, std::vector{mapping(0, 99)}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_EQ(m.kit.request_audio_mappings(9, std::vector{mapping(0, 2)}, {}), atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);
        verdict = atdecc::AEM_STATUS_NOT_SUPPORTED;
        EXPECT_EQ(m.kit.request_audio_mappings(0, std::vector{mapping(0, 2)}, {}), atdecc::AEM_STATUS_NOT_SUPPORTED);
        verdict = atdecc::AEM_STATUS_SUCCESS;
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), swapped));
        EXPECT_TRUE(m.aem.empty());

        // Milan v1.3 Section 5.3.4.1, under milan13: no local change while a controller holds the lock.
        std::array<uint8_t, atdecc::aem::AemLockEntityPayload::LENGTH> lock{};
        nanoavb::AemDu header{};
        header.init_command(atdecc::AEM_COMMAND_LOCK_ENTITY, static_cast<uint16_t>(nanoavb::AemDu::AEM_DATA_LENGTH + lock.size()));
        header.controller_entity_id = OTHER_CONTROLLER;
        std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
        EXPECT_EQ(m.kit.host().components().aem_handler.handle_command(header, lock, out).status, atdecc::AEM_STATUS_SUCCESS);
        m.kit.host().components().aem_handler.set_profile(nanoavb::AemCommandHandler::Profile::milan13);
        EXPECT_EQ(m.kit.request_audio_mappings(0, std::vector{mapping(0, 2)}, {}), atdecc::AEM_STATUS_ENTITY_LOCKED);
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), swapped));
        m.kit.host().components().aem_handler.set_profile(nanoavb::AemCommandHandler::Profile::classic);
    }
    {
        RateKit m{path, 0x75, true};
        m.kit.set_on_audio_mappings_changed(
            [](uint16_t, uint16_t, std::span<nanoavb::DynamicAudioMapping const>) { return atdecc::AEM_STATUS_SUCCESS; });
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), swapped));  // restored
    }
    std::filesystem::remove_all(dir);
}

// Milan v1.2 Section 5.4.2.7 for an output: a format narrower than the
// channels its static AUDIO_MAP names is BAD_ARGUMENTS (after
// STREAM_IS_RUNNING), a wide enough one accepted
TEST(avb_entity_kit_mappings, an_output_keeps_the_channels_its_static_map_names)
{
    RateKit m{{}, 0x73, true};
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(m.kit.output_static_map_channels(0), uint16_t{8});
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, 2))),
        atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(m.formats.empty());
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, 8))),
        atdecc::AEM_STATUS_SUCCESS);
    // Streaming, STREAM_IS_RUNNING comes first.
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready);
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, 2))),
        atdecc::AEM_STATUS_STREAM_IS_RUNNING);
}

// A kit started before the entity's mapping hook (its data plane not up
// yet) keeps the saved mappings, validated; a later save keeps them too
TEST(avb_entity_kit_mappings, saved_mappings_survive_a_start_before_the_hook)
{
    auto const dir = state_dir("stage7-maps-nohook");
    auto const path = kit_state_path(dir, 0x74);
    std::vector<nanoavb::DynamicAudioMapping> const swapped{mapping(1, 0), mapping(0, 1), mapping(2, 2)};
    {
        RateKit m{path, 0x74, true};
        m.kit.set_on_audio_mappings_changed(
            [](uint16_t, uint16_t, std::span<nanoavb::DynamicAudioMapping const>) { return atdecc::AEM_STATUS_SUCCESS; });
        EXPECT_TRUE(m.start_ready());
        std::vector<nanoavb::DynamicAudioMapping> rest;
        for (uint16_t ch = 0; ch < 8; ++ch) {
            rest.push_back(mapping(ch, ch));
        }
        EXPECT_EQ(map_command(m, false, rest), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(map_command(m, true, swapped), atdecc::AEM_STATUS_SUCCESS);
    }
    {
        RateKit m{path, 0x74, true};  // no hook
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), swapped));
        EXPECT_TRUE(saved_input_mappings(path) == swapped);
    }
    std::filesystem::remove_all(dir);
}

// The audio-mappings file does not bring back a dynamic output port's identity: after a restart it
// is the identity of the output's restored format, whatever the file kept for it.
TEST(avb_entity_kit_mappings, a_dynamic_output_identity_after_a_restart_is_that_of_its_restored_format)
{
    auto const dir = state_dir("output-identity");
    auto const path = kit_state_path(dir, 0x7a);
    auto const output_to = [](RateKit& m, uint64_t const format) {
        return m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, format));
    };
    {
        // The file is written while the output is at 96 kHz (no identity), the output then back at 48 kHz.
        RateKit m{path, 0x7a, false, true};
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(output_to(m, INT24_8CH_96K), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(held_output(m.kit).empty());
        EXPECT_EQ(map_command(m, false, {mapping(0, 0)}), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(output_to(m, INT24_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(held_output(m.kit).size(), size_t{8});
    }
    {
        RateKit m{path, 0x7a, false, true};
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(held_output(m.kit).size(), size_t{8});
        EXPECT_TRUE(std::ranges::equal(held_output(m.kit), m.kit.default_output_mappings(0)));
        // Now the file keeps the identity (written at 48 kHz) and the output goes to 96 kHz.
        EXPECT_EQ(map_command(m, false, {mapping(1, 1)}), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(output_to(m, INT24_8CH_96K), atdecc::AEM_STATUS_SUCCESS);
    }
    {
        RateKit m{path, 0x7a, false, true};
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_96K);
        EXPECT_TRUE(m.kit.default_output_mappings(0).empty());
        EXPECT_TRUE(held_output(m.kit).empty());
    }
    std::filesystem::remove_all(dir);
}

// With controller_output_mappings a dynamic output port's mappings are a controller's (Milan v1.3 Section
// 5.3.9.1): ADD and REMOVE reach the entity's hook, a format change keeps them, and a narrower format
// waits for the mappings of the channels it drops (Section 5.4.2.7).
TEST(avb_entity_kit_mappings, a_controllers_output_mappings_are_kept_across_formats)
{
    RateKit m{{}, 0x7c, true, true};
    m.config.controller_output_mappings = true;
    std::vector<std::pair<uint16_t, size_t>> routed;
    m.kit.set_on_audio_mappings_changed(
        [&routed](uint16_t const type, uint16_t, std::span<nanoavb::DynamicAudioMapping const> const list) {
            routed.emplace_back(type, list.size());
            return atdecc::AEM_STATUS_SUCCESS;
        });
    EXPECT_TRUE(m.start_ready());
    auto const output_to = [&m](uint16_t const channels) {
        return m.aem_packet(
            atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, channels)));
    };
    auto const out = [](uint16_t const stream_ch, uint16_t const cluster_ch) {
        return nanoavb::DynamicAudioMapping{
            .stream_index = 0, .stream_channel = stream_ch, .cluster_offset = 0, .cluster_channel = cluster_ch};
    };
    constexpr uint16_t PORT_OUTPUT = atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;
    EXPECT_EQ(held_output(m.kit).size(), size_t{8});
    EXPECT_EQ(output_to(2), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(
        map_command(m, false, {out(1, 1), out(2, 2), out(3, 3), out(4, 4), out(5, 5), out(6, 6), out(7, 7)}, PORT_OUTPUT),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(map_command(m, true, {out(1, 5)}, PORT_OUTPUT), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(routed.size(), size_t{2});
    EXPECT_TRUE(!routed.empty() && routed.back() == std::pair(PORT_OUTPUT, size_t{2}));
    EXPECT_EQ(output_to(2), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(held_output(m.kit) == (std::vector{out(0, 0), out(1, 5)}));
    EXPECT_EQ(output_to(8), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(held_output(m.kit) == (std::vector{out(0, 0), out(1, 5)}));
}

// A fallback before start() leaves the file alone: the store holds the first mappings then, not the
// saved ones, which start() restores. Once restored, a fallback is saved.
TEST(avb_entity_kit_mappings, a_fallback_before_start_leaves_the_saved_mappings)
{
    auto const dir = state_dir("fallback-before-start");
    auto const path = kit_state_path(dir, 0x7b);
    std::vector<nanoavb::DynamicAudioMapping> const swapped{mapping(1, 0), mapping(0, 1), mapping(2, 2)};
    {
        RateKit m{path, 0x7b, true};
        EXPECT_TRUE(m.start_ready());
        std::vector<nanoavb::DynamicAudioMapping> rest;
        for (uint16_t ch = 0; ch < 8; ++ch) {
            rest.push_back(mapping(ch, ch));
        }
        EXPECT_EQ(map_command(m, false, rest), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(map_command(m, true, swapped), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(saved_input_mappings(path) == swapped);
    }
    RateKit m{path, 0x7b, true};
    EXPECT_EQ(m.kit.fall_back_to_default_mappings(0).size(), size_t{8});
    EXPECT_TRUE(saved_input_mappings(path) == swapped);
    EXPECT_TRUE(m.start_ready());
    EXPECT_TRUE(std::ranges::equal(held_input(m.kit), swapped));
    EXPECT_EQ(m.kit.fall_back_to_default_mappings(0).size(), size_t{8});
    auto const saved = saved_input_mappings(path);
    EXPECT_TRUE(saved.has_value() && saved->size() == 8);
    std::filesystem::remove_all(dir);
}

// --- Streams at another rate than the unit's ------------------------------------

namespace {

/// GET_AUDIO_MAP of STREAM_PORT_OUTPUT 0, map 0: the status and the mappings' count.
auto output_map(PersistentKit& m) -> std::pair<uint8_t, uint16_t>
{
    atdecc::aem::AemGetAudioMapCommandPayload cmd{};
    cmd.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;
    std::array<uint8_t, atdecc::aem::AemGetAudioMapCommandPayload::LENGTH> body{};
    span_store(body, cmd);
    auto const r = m.aem_command(atdecc::AEM_COMMAND_GET_AUDIO_MAP, body);
    atdecc::aem::AemAudioMapResponseHeader resp{};
    if (r.body.size() >= atdecc::aem::AemAudioMapResponseHeader::LENGTH) {
        span_load(resp, std::span<uint8_t const>{r.body}.first(atdecc::aem::AemAudioMapResponseHeader::LENGTH));
    }
    return {r.status, resp.number_of_mappings.get()};
}

}  // namespace

// Milan v1.2 Sections 5.4.2.7, 5.4.2.27: an input accepts a format at another rate
// than the unit's only while no mapping names it, keeps no default there, is
// notified and saved, and comes back to the unit's rate unmapped
TEST(avb_entity_kit_mixed_rates, an_unmapped_input_accepts_another_rate)
{
    auto const dir = state_dir("mixed-input");
    auto const path = kit_state_path(dir, 0x76);
    std::vector<nanoavb::DynamicAudioMapping> identity;
    for (uint16_t ch = 0; ch < 8; ++ch) {
        identity.push_back(mapping(ch, ch));
    }
    {
        RateKit m{path, 0x76, false, true};
        m.kit.set_on_audio_mappings_changed(
            [](uint16_t, uint16_t, std::span<nanoavb::DynamicAudioMapping const>) { return atdecc::AEM_STATUS_SUCCESS; });
        EXPECT_TRUE(m.start_ready());
        register_other_controller(m);
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), identity));
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, INT24_8CH_96K)),
            atdecc::AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_TRUE(m.formats.empty());
        // Unmapped (the bridge removes them first, as a controller would), it is accepted.
        EXPECT_EQ(m.kit.request_audio_mappings(0, {}, identity), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, INT24_8CH_96K)),
            atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_SET_STREAM_FORMAT).size(), size_t{1});
        EXPECT_TRUE(m.formats.size() == 1 && m.formats.back().fields.sample_rate_hz == 96000U);
        EXPECT_EQ(m.kit.sample_rate(), 48000U);
        EXPECT_EQ(m.kit.listener()->slot_for(0)->spec.format.sample_rate_hz, 96000U);
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), INT24_8CH_96K);
        EXPECT_TRUE(m.kit.default_input_mappings(0).empty());
        EXPECT_EQ(map_command(m, true, {mapping(0, 0)}), atdecc::AEM_STATUS_BAD_ARGUMENTS);
        // Another format at the same rate needs no mapping either.
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, base_format(96000, 2))),
            atdecc::AEM_STATUS_SUCCESS);
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, INT24_8CH_96K)),
            atdecc::AEM_STATUS_SUCCESS);
        auto const saved = saved_formats(path);
        EXPECT_TRUE(saved.size() == 1 && saved[0].format == INT24_8CH_96K);
        EXPECT_TRUE(saved_input_mappings(path) == std::vector<nanoavb::DynamicAudioMapping>{});
    }
    {
        // Restored at 96 kHz before the mappings: unmapped, the RX slot at its rate.
        RateKit m{path, 0x76, false, true};
        m.kit.set_on_audio_mappings_changed(
            [](uint16_t, uint16_t, std::span<nanoavb::DynamicAudioMapping const>) { return atdecc::AEM_STATUS_SUCCESS; });
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), INT24_8CH_96K);
        EXPECT_EQ(m.kit.listener()->slot_for(0)->spec.format.sample_rate_hz, 96000U);
        EXPECT_TRUE(held_input(m.kit).empty());
        // Back at the unit's rate the port is still empty: the caller restores its mappings.
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, INT24_8CH_48K)),
            atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(held_input(m.kit).empty());
        EXPECT_EQ(m.kit.request_audio_mappings(0, identity, {}), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(std::ranges::equal(held_input(m.kit), m.kit.default_input_mappings(0)));
    }
    std::filesystem::remove_all(dir);
}

// Milan v1.2 Sections 5.4.2.13, 5.3.3.3: a unit listing one rate accepts that rate
// as a no-op and refuses any other, with streams at other rates or not
TEST(avb_entity_kit_mixed_rates, a_one_rate_unit_keeps_its_rate)
{
    RateKit m{{}, 0x77, false, true};
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(48000)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(96000)), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_96K)),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_SAMPLING_RATE, rate_body(48000)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.kit.sample_rate(), 48000U);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_96K);
}

// A dynamic output port carries the kit's identity while its stream is at the
// unit's rate and none at another (Milan v1.2 Section 5.4.2.27), told as REMOVE
// and ADD_AUDIO_MAPPINGS; controllers cannot change it; the class A budget holds
TEST(avb_entity_kit_mixed_rates, a_dynamic_output_identity_follows_the_rate)
{
    RateKit m{{}, 0x78, false, true};
    EXPECT_TRUE(m.start_ready());
    register_other_controller(m);
    EXPECT_TRUE(m.kit.has_dynamic_output_map(0));
    EXPECT_EQ(m.kit.output_static_map_channels(0), uint16_t{0});
    EXPECT_EQ(held_output(m.kit).size(), size_t{8});
    EXPECT_TRUE(std::ranges::equal(held_output(m.kit), m.kit.default_output_mappings(0)));
    EXPECT_TRUE((output_map(m) == std::pair{atdecc::AEM_STATUS_SUCCESS, uint16_t{8}}));
    {
        std::vector<uint8_t> body(16);
        atdecc::aem::AemAudioMappingsCommandHeader header{};
        header.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;
        header.number_of_mappings = uint16_t{1};
        span_store(std::span{body}.first(8), header);
        EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS, body), atdecc::AEM_STATUS_NOT_SUPPORTED);
    }
    // 96 kHz doubles the AAF talker past a 28 Mbit/s link's budget (see above).
    m.kit.set_link_mbps(28);
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_96K)),
        atdecc::AEM_STATUS_NO_RESOURCES);
    EXPECT_EQ(held_output(m.kit).size(), size_t{8});
    m.kit.set_link_mbps(1000);
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_96K)),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS).size(), size_t{1});
    EXPECT_TRUE(held_output(m.kit).empty());
    EXPECT_TRUE((output_map(m) == std::pair{atdecc::AEM_STATUS_SUCCESS, uint16_t{0}}));
    EXPECT_EQ(m.kit.talker().slot_for(0)->spec.format.sample_rate_hz, 96000U);
    EXPECT_EQ(m.kit.talker_tspec(m.kit.talker_specs().front()).max_frame_size, uint16_t{(12 * 8 * 3) + 24});
    EXPECT_EQ(m.kit.talker().config_.sample_rate, 48000U);  // the media clock stays at the unit's rate
    // Back at the unit's rate the identity returns.
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, 4))),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_ADD_AUDIO_MAPPINGS).size(), size_t{1});
    EXPECT_EQ(held_output(m.kit).size(), size_t{4});
    EXPECT_TRUE((output_map(m) == std::pair{atdecc::AEM_STATUS_SUCCESS, uint16_t{4}}));
}

// A static output map names its stream: no format at another rate while it does (the default)
TEST(avb_entity_kit_mixed_rates, a_static_output_map_keeps_the_unit_rate)
{
    RateKit m{{}, 0x79, true};
    EXPECT_FALSE(m.kit.output_mappings_across_rates());
    EXPECT_TRUE(m.start_ready());
    EXPECT_FALSE(m.kit.has_dynamic_output_map(0));
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_96K)),
        atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(m.formats.empty());
    EXPECT_TRUE((output_map(m) == std::pair{atdecc::AEM_STATUS_NOT_SUPPORTED, uint16_t{0}}));  // its AUDIO_MAP says it
}

// Opted out of Milan v1.2 Section 5.4.2.27's rate should: an output under a static identity
// map accepts a listed format at another rate, still mapped; its channels still bound it (Section 5.4.2.7)
TEST(avb_entity_kit_mixed_rates, a_static_output_map_holds_across_rates_when_opted_in)
{
    RateKit m{{}, 0x7A, true};
    m.kit.set_output_mappings_across_rates(true);
    EXPECT_TRUE(m.kit.output_mappings_across_rates());
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_96K)),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(m.formats.size() == 1 && m.formats.back().fields.sample_rate_hz == 96000U);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_96K);
    EXPECT_EQ(m.kit.output_static_map_channels(0), uint16_t{8});
    EXPECT_EQ(m.kit.sample_rate(), 48000U);
    EXPECT_TRUE((output_map(m) == std::pair{atdecc::AEM_STATUS_NOT_SUPPORTED, uint16_t{0}}));
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(96000, 2))),
        atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_48K)),
        atdecc::AEM_STATUS_SUCCESS);
}

// Opted out, an output's saved 96 kHz format is restored under its static map after a restart;
// a kit that follows the should refuses it at restore and keeps the model's format
TEST(avb_entity_kit_mixed_rates, a_saved_off_rate_output_format_is_restored_when_opted_in)
{
    auto const dir = state_dir("mixed-output-restore");
    auto const path = kit_state_path(dir, 0x7D);
    {
        RateKit m{path, 0x7D, true};
        m.kit.set_output_mappings_across_rates(true);
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(
            m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_96K)),
            atdecc::AEM_STATUS_SUCCESS);
        auto const saved = saved_formats(path);
        EXPECT_TRUE(saved.size() == 1 && saved[0].format == INT24_8CH_96K);
    }
    {
        RateKit m{path, 0x7D, true};
        m.kit.set_output_mappings_across_rates(true);
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_96K);
        EXPECT_EQ(m.kit.talker().slot_for(0)->spec.format.sample_rate_hz, 96000U);
        EXPECT_EQ(m.kit.output_static_map_channels(0), uint16_t{8});
        EXPECT_EQ(m.kit.sample_rate(), 48000U);
    }
    {
        RateKit m{path, 0x7D, true};
        EXPECT_TRUE(m.start_ready());
        EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);
    }
    std::filesystem::remove_all(dir);
}

// Opted out, a dynamic output port keeps the kit's identity at another rate: nothing removed or told
TEST(avb_entity_kit_mixed_rates, a_dynamic_output_identity_holds_across_rates_when_opted_in)
{
    RateKit m{{}, 0x7B, false, true};
    m.kit.set_output_mappings_across_rates(true);
    EXPECT_TRUE(m.start_ready());
    register_other_controller(m);
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_96K)),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(unsolicited(m.aem, atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS).empty());
    EXPECT_EQ(held_output(m.kit).size(), size_t{8});
    EXPECT_TRUE(std::ranges::equal(held_output(m.kit), m.kit.default_output_mappings(0)));
    EXPECT_TRUE((output_map(m) == std::pair{atdecc::AEM_STATUS_SUCCESS, uint16_t{8}}));
}

// The switch covers outputs only: a mapped input still keeps the unit's rate
TEST(avb_entity_kit_mixed_rates, a_mapped_input_keeps_the_unit_rate_when_outputs_opt_in)
{
    RateKit m{{}, 0x7C, true};
    m.kit.set_output_mappings_across_rates(true);
    m.kit.set_on_audio_mappings_changed(
        [](uint16_t, uint16_t, std::span<nanoavb::DynamicAudioMapping const>) { return atdecc::AEM_STATUS_SUCCESS; });
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(held_input(m.kit).size(), size_t{8});
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_INPUT, 0, INT24_8CH_96K)),
        atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_TRUE(m.formats.empty());
}

// Milan v1.3 Section 5.3.3.7: ports that set SYNC_SAMPLE_RATE_CONV map a stream at another rate than the unit's
// like any other: a 96 kHz input keeps the identity, mappings hold across 48 <-> 96 kHz, an output's static map
// too without set_output_mappings_across_rates; Section 5.4.2.7's channel rule still holds
TEST(avb_entity_kit_mixed_rates, a_converting_port_keeps_its_mappings_across_rates)
{
    constexpr uint16_t SYNC_SAMPLE_RATE_CONV = 0x0004;
    PersistentKit m{{}, 0x7E, std::nullopt, make_multirate_blob(true, false, false, false, SYNC_SAMPLE_RATE_CONV)};
    m.kit.set_on_stream_format_changed([](uint16_t, uint16_t, StreamFormatFields const&) { return atdecc::AEM_STATUS_SUCCESS; });
    m.kit.set_on_audio_mappings_changed(
        [](uint16_t, uint16_t, std::span<nanoavb::DynamicAudioMapping const>) { return atdecc::AEM_STATUS_SUCCESS; });
    EXPECT_TRUE(m.start_ready());
    register_other_controller(m);
    auto const set = [&m](uint16_t const type, uint64_t const word) {
        return m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(type, 0, word));
    };
    std::vector<nanoavb::DynamicAudioMapping> identity;
    identity.reserve(8);
    for (uint16_t ch = 0; ch < 8; ++ch) {
        identity.push_back(mapping(ch, ch));
    }
    EXPECT_TRUE(std::ranges::equal(held_input(m.kit), identity));
    EXPECT_EQ(set(DESCRIPTOR_STREAM_INPUT, INT24_8CH_96K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.kit.listener()->slot_for(0)->spec.format.sample_rate_hz, 96000U);
    EXPECT_TRUE(unsolicited(m.aem, atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS).empty());
    EXPECT_TRUE(std::ranges::equal(held_input(m.kit), identity));
    EXPECT_TRUE(std::ranges::equal(m.kit.default_input_mappings(0), identity));  // mapped with the identity at 96 kHz
    EXPECT_EQ(map_command(m, false, {mapping(0, 0), mapping(1, 1)}), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(map_command(m, true, {mapping(1, 0), mapping(0, 1)}), atdecc::AEM_STATUS_SUCCESS);
    auto const swapped = held_input(m.kit);
    EXPECT_EQ(set(DESCRIPTOR_STREAM_INPUT, INT24_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(std::ranges::equal(held_input(m.kit), swapped));
    EXPECT_EQ(set(DESCRIPTOR_STREAM_INPUT, base_format(96000, 2)), atdecc::AEM_STATUS_BAD_ARGUMENTS);  // channels 2-7 mapped
    EXPECT_FALSE(m.kit.output_mappings_across_rates());
    EXPECT_EQ(set(DESCRIPTOR_STREAM_OUTPUT, INT24_8CH_96K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.kit.output_static_map_channels(0), uint16_t{8});
}

// ASYNC_SAMPLE_RATE_CONV converts as well: a dynamic output port keeps the kit's identity at 96 kHz, nothing removed
TEST(avb_entity_kit_mixed_rates, a_converting_dynamic_output_keeps_its_identity_across_rates)
{
    constexpr uint16_t ASYNC_SAMPLE_RATE_CONV = 0x0002;
    PersistentKit m{{}, 0x7F, std::nullopt, make_multirate_blob(true, true, false, false, ASYNC_SAMPLE_RATE_CONV)};
    m.kit.set_on_stream_format_changed([](uint16_t, uint16_t, StreamFormatFields const&) { return atdecc::AEM_STATUS_SUCCESS; });
    EXPECT_TRUE(m.start_ready());
    register_other_controller(m);
    EXPECT_TRUE(m.kit.has_dynamic_output_map(0));
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, INT24_8CH_96K)),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(unsolicited(m.aem, atdecc::AEM_COMMAND_REMOVE_AUDIO_MAPPINGS).empty());
    EXPECT_EQ(held_output(m.kit).size(), size_t{8});
}

// --- An audio stream's kind (AAF, AM824) ---------------------------------------

// SET_STREAM_FORMAT moves a stream that lists both kinds between AAF and AM824
// while it is not running: the entity is told, controllers notified, the format
// reads back, and the TX slot's sequence number and sample count go on
TEST(avb_entity_kit_kind, an_audio_stream_switches_between_aaf_and_am824)
{
    RateKit m{{}, 0x74, false, false, /*am824=*/true};
    EXPECT_TRUE(m.start_ready());
    register_other_controller(m);
    auto const set = [&m](uint16_t const type, uint64_t const word) {
        return m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(type, 0, word));
    };

    m.kit.talker().slot_for(0)->aaf->sequence_num = 41;
    m.kit.talker().slot_for(0)->aaf->running_sample_count = 600;
    EXPECT_EQ(set(DESCRIPTOR_STREAM_OUTPUT, AM824_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_SET_STREAM_FORMAT).size(), size_t{1});
    EXPECT_TRUE(m.formats.size() == 1 && m.formats.back().fields.kind == StreamKind::am824);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), AM824_8CH_48K);
    auto const* out = m.kit.talker().slot_for(0);
    EXPECT_TRUE(out->am824.has_value() && !out->aaf.has_value() && !out->reframer.has_value());
    EXPECT_EQ(out->am824->sequence_num, uint8_t{41});
    EXPECT_EQ(out->am824->running_dbc, uint32_t{600});
    EXPECT_EQ(
        m.kit.talker_tspec(m.kit.talker_specs().front()).max_frame_size, srp_max_frame_size(decode_stream_format(AM824_8CH_48K)));

    EXPECT_EQ(set(DESCRIPTOR_STREAM_INPUT, AM824_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    auto const* in = m.kit.listener()->slot_for(0);
    EXPECT_TRUE(in->kind.load() == StreamKind::am824 && in->am824.has_value() && !in->aaf.has_value());
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), AM824_8CH_48K);

    m.kit.talker().slot_for(0)->am824->sequence_num = 7;
    EXPECT_EQ(set(DESCRIPTOR_STREAM_OUTPUT, INT24_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(out->aaf.has_value() && !out->am824.has_value() && out->reframer.has_value());
    EXPECT_EQ(out->aaf->sequence_num, uint8_t{7});
    EXPECT_EQ(set(DESCRIPTOR_STREAM_INPUT, INT24_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(in->kind.load() == StreamKind::aaf && in->aaf.has_value() && !in->am824.has_value());
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 0), INT24_8CH_48K);
    EXPECT_EQ(m.formats.size(), size_t{4});
}

// Milan v1.2 Section 5.4.2.7: a streaming output keeps its kind as any format;
// a CRF stream never changes kind, nor an audio stream to CRF
TEST(avb_entity_kit_kind, refused_while_running_and_for_crf)
{
    RateKit m{{}, 0x75, false, false, /*am824=*/true};
    EXPECT_TRUE(m.start_ready());
    auto const set = [&m](uint16_t const type, uint16_t const index, uint64_t const word) {
        return m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(type, index, word));
    };
    (void)m.acmp_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 0);
    m.bridge_listener(0, srp::msrp::ListenerDeclaration::Ready);
    EXPECT_TRUE(m.kit.output_streaming(0, MilanKit::raw_now()));
    EXPECT_EQ(set(DESCRIPTOR_STREAM_OUTPUT, 0, AM824_8CH_48K), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_TRUE(m.kit.talker().slot_for(0)->aaf.has_value());
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_OUTPUT, 0), INT24_8CH_48K);
    EXPECT_TRUE(m.formats.empty());

    EXPECT_EQ(set(DESCRIPTOR_STREAM_OUTPUT, 1, AM824_8CH_48K), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(set(DESCRIPTOR_STREAM_INPUT, 1, AM824_8CH_48K), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(set(DESCRIPTOR_STREAM_INPUT, 0, CRF_MILAN_48K), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(m.current_format(DESCRIPTOR_STREAM_INPUT, 1), CRF_MILAN_48K);
    EXPECT_TRUE(m.formats.empty());
    EXPECT_TRUE(m.kit.talker().slot_for(1)->crf.has_value());
    EXPECT_TRUE(m.kit.listener()->slot_for(0)->kind.load() == StreamKind::aaf);
}

// An input pre-joins the group of the first talker output of its kind: a kind
// change on either side leaves the old group and joins the new one
TEST(avb_entity_kit_kind, the_static_rx_group_follows_the_kind)
{
    RateKit m{{}, 0x76, false, false, /*am824=*/true};
    EXPECT_TRUE(m.kit.stream_port().open_test({.hardware_address = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x76}}).has_value());
    auto& wire = *m.kit.stream_port().test_port();
    EXPECT_TRUE(m.start_ready());
    auto const group = m.kit.talker().slot_for(0)->dest_mac;
    auto const joined = [&wire, group] { return std::ranges::contains(wire.joined_multicast_groups(), group); };
    auto const set = [&m](uint16_t const type, uint64_t const word) {
        return m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(type, 0, word));
    };
    EXPECT_TRUE(joined());
    EXPECT_EQ(set(DESCRIPTOR_STREAM_INPUT, AM824_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_FALSE(joined());  // no AM824 output
    EXPECT_EQ(set(DESCRIPTOR_STREAM_OUTPUT, AM824_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(joined());
    EXPECT_EQ(set(DESCRIPTOR_STREAM_OUTPUT, INT24_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_FALSE(joined());
    EXPECT_EQ(set(DESCRIPTOR_STREAM_INPUT, INT24_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(joined());
}

// A stop forgets the static groups with the port that held them: a port opened again before the
// next start sees no kind change leave or join, and the start joins each group once
TEST(avb_entity_kit_kind, a_port_reopened_before_start_holds_each_static_group_once)
{
    std::vector<net::TestPortContext::MembershipChange> log;  // outlives the port and the fixture
    RateKit m{{}, 0x78, false, false, /*am824=*/true};
    auto const mac = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x78};
    EXPECT_TRUE(m.kit.stream_port().open_test({.hardware_address = mac}).has_value());
    EXPECT_TRUE(m.start_ready());
    auto const group = m.kit.talker().slot_for(0)->dest_mac;
    EXPECT_TRUE(m.kit.stop(net::read_told_time()).has_value());

    EXPECT_TRUE(m.kit.stream_port().open_test({.hardware_address = mac}).has_value());
    m.kit.stream_port().test_port()->record_memberships(&log);
    auto const set = [&m](uint64_t const word) {
        return m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, word));
    };
    EXPECT_EQ(set(AM824_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(set(INT24_8CH_48K), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(log.empty());
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(std::ranges::count(m.kit.stream_port().test_port()->joined_multicast_groups(), group), 1);
}

// A Milan input settled on its own output's pre-joined group holds two memberships of it: the output's kind
// change leaves the static one, the unbind the connection's (one leave per join)
TEST(avb_entity_kit_kind, a_static_group_shared_with_a_connection_is_left_by_each)
{
    std::vector<net::TestPortContext::MembershipChange> log;  // outlives the port and the fixture
    RateKit m{{}, 0x79, false, false, /*am824=*/true};
    EXPECT_TRUE(m.kit.stream_port().open_test({.hardware_address = ieee::Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x79}}).has_value());
    m.kit.stream_port().test_port()->record_memberships(&log);
    EXPECT_TRUE(m.start_ready());
    auto const group = m.kit.talker().slot_for(0)->dest_mac;
    auto const held = [&log, group] {
        return std::ranges::count(log, net::TestPortContext::MembershipChange{.group = group, .joined = true}) -
            std::ranges::count(log, net::TestPortContext::MembershipChange{.group = group, .joined = false});
    };
    EXPECT_EQ(held(), 1);  // pre-joined

    std::vector<atdecc::AcmpCommandResponse> sent;
    auto const keep = [&sent](atdecc::AcmpCommandResponse const& pdu) {
        sent.push_back(pdu);
        return true;
    };
    m.kit.host().components().milan_acmp_listener->set_senders(keep, keep);
    auto const receive = [&m](atdecc::AcmpCommandResponse const& pdu) {
        std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
        m.kit.host().net_handlers()->atdecc_handler().dispatch_frame(
            MilanKit::steady_ns(), ieee::Eui48{0x02, 0, 0, 0, 0, 0x09}, atdecc::acmp_serialize_2016(pdu, buf));
    };
    atdecc::AcmpCommandResponse bind{};
    bind.init_command(atdecc::ACMP_MESSAGE_TYPE_CONNECT_RX_COMMAND);  // BIND_RX
    bind.controller_entity_id = TEST_CONTROLLER;
    bind.talker_entity_id = ieee::Eui64{}.from_uint64(0x0200000000000042ULL);
    bind.listener_entity_id = m.config.entity_id;
    receive(bind);
    auto probe = std::ranges::find_if(
        sent, [](auto const& pdu) { return pdu.message_type() == atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND; });
    EXPECT_TRUE(probe != sent.end());
    if (probe != sent.end()) {
        auto answer = *probe;
        answer.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE);
        answer.stream_id = ieee::Eui64{}.from_uint64(0x0200000000000777ULL);
        answer.stream_dest_mac = group;
        answer.stream_vlan_id = uint16_t{2};
        receive(answer);
    }
    EXPECT_TRUE(m.kit.host().components().milan_acmp_listener->sink(0)->is_settled());
    EXPECT_EQ(held(), 2);

    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, AM824_8CH_48K)),
        atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(held(), 1);
    bind.set_message_type(atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_RX_COMMAND);  // UNBIND_RX
    receive(bind);
    EXPECT_EQ(held(), 0);
}

// ---- Clock sources and clock domain lock (IEEE 1722.1-2021 Clauses 7.2.32, 7.4.23-24, 7.4.42) ----

namespace {

/// make_blob(1, 1) plus three CLOCK_SOURCEs and two CLOCK_DOMAINs: domain 0 lists sources 0 and 1,
/// domain 1 sources 1 and 2, each at its first.
auto make_clock_domains_blob() -> std::vector<uint8_t>
{
    auto const base = make_blob(1, 1);
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{base});
    nanoavb::AemBlobWriter w;
    for (uint16_t const type : {DESCRIPTOR_ENTITY, DESCRIPTOR_CONFIGURATION, DESCRIPTOR_AVB_INTERFACE}) {
        w.add(0, type, 0, *storage->get_descriptor(0, type, 0));
    }
    for (uint16_t const type : {DESCRIPTOR_STREAM_OUTPUT, DESCRIPTOR_STREAM_INPUT}) {
        for (uint16_t index = 0; index < 2; ++index) {
            w.add(0, type, index, *storage->get_descriptor(0, type, index));
        }
    }
    for (uint16_t index = 0; index < 3; ++index) {
        atdecc::aem::DescriptorClockSource source{};
        source.descriptor_index = index;
        w.add(0, atdecc::aem::DESCRIPTOR_CLOCK_SOURCE, index, make_const_span(source));
    }
    for (uint16_t index = 0; index < 2; ++index) {
        atdecc::aem::DescriptorClockDomain domain{};
        domain.descriptor_index = index;
        domain.clock_source_index = index;
        (void)domain.push_clock_source(index);
        (void)domain.push_clock_source(static_cast<uint16_t>(index + 1));
        w.add(0, atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, index, wire(domain));
    }
    return w.write();
}

/// The SET/GET_CLOCK_SOURCE body for CLOCK_DOMAIN @p domain and source @p source.
auto clock_source_body(uint16_t const domain, uint16_t const source) -> std::array<uint8_t, 8>
{
    return {
        0x00,
        static_cast<uint8_t>(atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN),
        0x00,
        static_cast<uint8_t>(domain),
        0x00,
        static_cast<uint8_t>(source),
        0x00,
        0x00};
}

/// GET_CLOCK_SOURCE of CLOCK_DOMAIN @p domain: its clock_source_index.
auto get_clock_source(MilanKit& m, uint16_t const domain) -> uint16_t
{
    auto const body = clock_source_body(domain, 0);
    auto const r = m.aem_command(atdecc::AEM_COMMAND_GET_CLOCK_SOURCE, std::span{body}.first(4));
    EXPECT_EQ(r.status, atdecc::AEM_STATUS_SUCCESS);
    return r.body.size() >= 6 ? static_cast<uint16_t>((r.body[4] << 8U) | r.body[5]) : uint16_t{0xFFFF};
}

}  // namespace

// Milan v1.3 Sections 5.4.4.2 and 5.4.4.4: SET_SYSTEM_UNIQUE_ID and SET_MEDIA_CLOCK_REFERENCE_INFO are
// non-volatile: a rebuilt kit answers what the last run was given.
TEST(avb_entity_kit_persistence, mvu_values_survive_a_rebuild)
{
    auto const dir = state_dir("mvu");
    auto const path = kit_state_path(dir, 0x84);
    {
        PersistentKit m{path, 0x84, std::nullopt, make_clock_domains_blob()};
        EXPECT_TRUE(m.start_ready());
        atdecc::MvuSystemUniqueIdPayload id{};
        id.system_unique_id = uint64_t{4242};
        EXPECT_EQ(m.mvu_packet(atdecc::MVU_COMMAND_SET_SYSTEM_UNIQUE_ID, make_const_span(id)), atdecc::MVU_STATUS_SUCCESS);
        atdecc::MvuMediaClockReferenceInfoPayload mcr{};
        mcr.flags = atdecc::MVU_MCR_FLAGS_SUPPORTED;
        mcr.user_mcr_prio = uint8_t{210};
        mcr.media_clock_domain_name = atdecc::aem::AtdeccString{"Stage"};
        EXPECT_EQ(
            m.mvu_packet(atdecc::MVU_COMMAND_SET_MEDIA_CLOCK_REFERENCE_INFO, make_const_span(mcr)), atdecc::MVU_STATUS_SUCCESS);
        auto const kept =
            load_milan_settings((std::filesystem::path{path}.parent_path() / entity_state_file::MILAN_SETTINGS).string());
        EXPECT_TRUE(kept.has_value() && kept->domains.size() == 1 && kept->system.has_value());
    }
    {
        PersistentKit m{path, 0x84, std::nullopt, make_clock_domains_blob()};
        EXPECT_TRUE(m.start_ready());
        auto const& aem = m.kit.host().components().aem_handler;
        EXPECT_EQ(aem.system_unique_id().system_unique_id.get(), uint64_t{4242});
        auto const info = aem.media_clock_reference_info(0);
        EXPECT_EQ(info.user_mcr_prio, uint8_t{210});
        EXPECT_TRUE(info.media_clock_domain_name.value == atdecc::aem::AtdeccString{"Stage"}.value);
    }
    std::filesystem::remove_all(dir);
}

// SET_CLOCK_SOURCE on CLOCK_DOMAIN 1 reaches the entity's hook; GET_CLOCK_SOURCE reports it, it is
// notified and saved, and the saved source reaches the hook again at the next start.
TEST(avb_entity_kit_clock_source, set_clock_source_on_domain_one_reaches_the_host)
{
    auto const dir = state_dir("clock-source");
    auto const path = kit_state_path(dir, 0x80);
    std::vector<std::pair<uint16_t, uint16_t>> calls;
    auto const hook = [&calls](uint16_t const domain, uint16_t const source) -> uint8_t {
        calls.emplace_back(domain, source);
        return atdecc::AEM_STATUS_SUCCESS;
    };
    {
        PersistentKit m{path, 0x80, std::nullopt, make_clock_domains_blob()};
        m.kit.set_on_clock_source_changed(hook);
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE(calls.empty());
        EXPECT_EQ(get_clock_source(m, 1), uint16_t{1});
        register_other_controller(m);
        EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, clock_source_body(1, 2)), atdecc::AEM_STATUS_SUCCESS);
        EXPECT_TRUE(calls == (std::vector<std::pair<uint16_t, uint16_t>>{{1, 2}}));
        EXPECT_EQ(m.kit.clock_source(1).value_or(0), uint16_t{2});
        EXPECT_EQ(get_clock_source(m, 1), uint16_t{2});
        EXPECT_EQ(m.kit.active_clock_source(), uint16_t{0});  // domain 0's is unchanged
        EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_SET_CLOCK_SOURCE).size(), size_t{1});
        // A source the domain does not list never reaches the hook.
        EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, clock_source_body(1, 0)), atdecc::AEM_STATUS_BAD_ARGUMENTS);
        EXPECT_EQ(calls.size(), size_t{1});
    }
    calls.clear();
    {
        PersistentKit m{path, 0x80, std::nullopt, make_clock_domains_blob()};
        m.kit.set_on_clock_source_changed(hook);
        EXPECT_TRUE(m.start_ready());
        EXPECT_TRUE(calls == (std::vector<std::pair<uint16_t, uint16_t>>{{1, 2}}));
        EXPECT_EQ(m.kit.clock_source(1).value_or(0), uint16_t{2});
        EXPECT_FALSE(m.kit.clock_source(2).has_value());
    }
    std::filesystem::remove_all(dir);
}

// A refused SET_CLOCK_SOURCE answers the hook's status and changes, notifies and saves nothing; on
// domain 0 an accepted one is the active source media_rate() reads.
TEST(avb_entity_kit_clock_source, a_vetoed_clock_source_leaves_the_domain_unchanged)
{
    auto const dir = state_dir("clock-source-veto");
    auto const path = kit_state_path(dir, 0x81);
    PersistentKit m{path, 0x81, std::nullopt, make_clock_domains_blob()};
    m.kit.set_on_clock_source_changed([](uint16_t const domain, uint16_t) -> uint8_t {
        return domain == 1 ? atdecc::AEM_STATUS_NOT_SUPPORTED : atdecc::AEM_STATUS_SUCCESS;
    });
    EXPECT_TRUE(m.start_ready());
    register_other_controller(m);
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, clock_source_body(1, 2)), atdecc::AEM_STATUS_NOT_SUPPORTED);
    EXPECT_EQ(get_clock_source(m, 1), uint16_t{1});
    EXPECT_TRUE(unsolicited(m.aem, atdecc::AEM_COMMAND_SET_CLOCK_SOURCE).empty());
    EXPECT_FALSE(saved_source(path, 1, 2));

    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, clock_source_body(0, 1)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(m.kit.active_clock_source(), uint16_t{1});
    EXPECT_TRUE(saved_source(path, 0, 1));
    std::filesystem::remove_all(dir);
}

// A source the entity applied itself is reported by GET_CLOCK_SOURCE, notified and saved without
// reaching its hook; a source the domain does not list is refused and changes nothing.
TEST(avb_entity_kit_clock_source, a_host_clock_source_is_notified_without_the_hook)
{
    auto const dir = state_dir("clock-source-host");
    auto const path = kit_state_path(dir, 0x83);
    PersistentKit m{path, 0x83, std::nullopt, make_clock_domains_blob()};
    int calls = 0;
    m.kit.set_on_clock_source_changed([&calls](uint16_t, uint16_t) -> uint8_t {
        ++calls;
        return atdecc::AEM_STATUS_SUCCESS;
    });
    EXPECT_TRUE(m.start_ready());
    register_other_controller(m);
    EXPECT_EQ(m.kit.request_clock_source(1, 2), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(calls, 0);
    EXPECT_EQ(get_clock_source(m, 1), uint16_t{2});
    EXPECT_EQ(unsolicited(m.aem, atdecc::AEM_COMMAND_SET_CLOCK_SOURCE).size(), size_t{1});
    EXPECT_TRUE(saved_source(path, 1, 2));

    EXPECT_EQ(m.kit.request_clock_source(1, 0), atdecc::AEM_STATUS_BAD_ARGUMENTS);
    EXPECT_EQ(get_clock_source(m, 1), uint16_t{2});
    // A source the host has applied is followed while locked under milan13.
    EXPECT_EQ(lock_entity(m), atdecc::AEM_STATUS_SUCCESS);
    m.kit.host().components().aem_handler.set_profile(nanoavb::AemCommandHandler::Profile::milan13);
    EXPECT_EQ(m.kit.request_clock_source(1, 2), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(lock_entity(m, true), atdecc::AEM_STATUS_SUCCESS);
    m.kit.host().components().aem_handler.set_profile(nanoavb::AemCommandHandler::Profile::classic);
    // A controller's change still asks the hook.
    EXPECT_EQ(m.aem_packet(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, clock_source_body(1, 1)), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(calls, 1);
    std::filesystem::remove_all(dir);
}

namespace {

/// The unsolicited GET_COUNTERS of descriptor @p type @p index the kit has sent.
auto told_counters(MilanKit& m, uint16_t const type, uint16_t const index) -> int
{
    auto const told = unsolicited(m.aem, atdecc::AEM_COMMAND_GET_COUNTERS);
    return static_cast<int>(std::ranges::count_if(told, [type, index](std::vector<uint8_t> const& body) {
        auto const c = load_counters(body);
        return c.descriptor_type.get() == type && c.descriptor_index.get() == index;
    }));
}

/// Cycle ends past COUNTERS_NOTIFY_FOLDS observation intervals from @p now_ns: the kit notifies what changed.
void notify_counters(MilanKit& m, int64_t& now_ns)
{
    for (unsigned fold = 0; fold <= AvbEntityKit::COUNTERS_NOTIFY_FOLDS; ++fold) {
        now_ns += AvbEntityKit::COUNTERS_INTERVAL_NS;
        m.kit.end_cycle(now_ns);
    }
}

}  // namespace

// IEEE 1722.1-2021 Clause 7.4.42.2.3: the entity's lock reports drive a CLOCK_DOMAIN's LOCKED and
// UNLOCKED counters, a transition counting once; Milan v1.3 Table 5.20: the change is notified with
// the counters' next notification; a domain the model lacks is refused.
TEST(avb_entity_kit_clock_source, clock_domain_counters_follow_the_entity_s_reports)
{
    using atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN;
    MilanKit m{std::nullopt, 0x82, true, make_clock_domains_blob()};
    EXPECT_TRUE(m.start_ready());
    std::array<uint8_t, 0> none{};
    (void)m.aem_command(atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, none);
    m.aem.clear();
    int64_t now_ns = MilanKit::steady_ns();
    EXPECT_EQ(counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 1).counters_valid.get(), 0U);  // not reported yet

    EXPECT_TRUE(m.kit.notify_clock_domain_locked(1, false));  // already unlocked: no transition
    auto c = counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 1);
    EXPECT_EQ(c.counters_valid.get(), 0x3U);
    EXPECT_EQ(c.counters[0].get(), 0U);
    EXPECT_EQ(c.counters[1].get(), 0U);
    EXPECT_TRUE(m.kit.notify_clock_domain_locked(1, true));
    EXPECT_TRUE(m.kit.notify_clock_domain_locked(1, true));
    EXPECT_TRUE(m.kit.notify_clock_domain_locked(1, false));
    EXPECT_TRUE(m.kit.notify_clock_domain_locked(1, true));
    c = counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 1);
    EXPECT_EQ(c.counters[0].get(), 2U);  // LOCKED
    EXPECT_EQ(c.counters[1].get(), 1U);  // UNLOCKED
    EXPECT_EQ(told_counters(m, DESCRIPTOR_CLOCK_DOMAIN, 1), 0);
    notify_counters(m, now_ns);
    EXPECT_EQ(told_counters(m, DESCRIPTOR_CLOCK_DOMAIN, 1), 1);
    notify_counters(m, now_ns);
    EXPECT_EQ(told_counters(m, DESCRIPTOR_CLOCK_DOMAIN, 1), 1);  // no change since

    // Domain 0 is the entity's from its first report: the cycle's media clock no longer counts.
    auto const before = counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 0);
    EXPECT_TRUE(m.kit.notify_clock_domain_locked(0, true));
    notify_counters(m, now_ns);
    auto const after = counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 0);
    EXPECT_EQ(after.counters[0].get(), before.counters[0].get() + 1);
    EXPECT_EQ(after.counters[1].get(), before.counters[1].get());
    EXPECT_FALSE(m.kit.notify_clock_domain_locked(2, true));
}

// Released, CLOCK_DOMAIN 0 follows the media clock again from the next cycle's end; another domain
// counts as unlocked and reports no counters until the entity reports it again.
TEST(avb_entity_kit_clock_source, a_released_clock_domain_hands_its_counters_back)
{
    using atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN;
    MilanKit m{std::nullopt, 0x83, true, make_clock_domains_blob()};
    EXPECT_TRUE(m.start_ready());
    int64_t now_ns = MilanKit::steady_ns();
    notify_counters(m, now_ns);  // no grandmaster: the media clock is unlocked
    auto const start = counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 0);
    EXPECT_TRUE(m.kit.notify_clock_domain_locked(0, true));
    notify_counters(m, now_ns);
    auto c = counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 0);
    EXPECT_EQ(c.counters[0].get(), start.counters[0].get() + 1);
    EXPECT_EQ(c.counters[1].get(), start.counters[1].get());

    EXPECT_TRUE(m.kit.release_clock_domain_lock(0));
    EXPECT_EQ(counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 0).counters[1].get(), start.counters[1].get());  // at the cycle's end
    notify_counters(m, now_ns);
    c = counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 0);
    EXPECT_EQ(c.counters_valid.get(), 0x3U);
    EXPECT_EQ(c.counters[1].get(), start.counters[1].get() + 1);
    EXPECT_TRUE(m.kit.release_clock_domain_lock(0));  // safe twice
    notify_counters(m, now_ns);
    EXPECT_EQ(counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 0).counters[1].get(), start.counters[1].get() + 1);

    // Domain 1 released while locked counts UNLOCKED, so its next lock counts again.
    EXPECT_TRUE(m.kit.notify_clock_domain_locked(1, true));
    EXPECT_EQ(counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 1).counters_valid.get(), 0x3U);
    EXPECT_TRUE(m.kit.release_clock_domain_lock(1));
    EXPECT_EQ(counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 1).counters_valid.get(), 0U);
    EXPECT_TRUE(m.kit.notify_clock_domain_locked(1, true));
    c = counters_of(m, DESCRIPTOR_CLOCK_DOMAIN, 1);
    EXPECT_EQ(c.counters[0].get(), 2U);
    EXPECT_EQ(c.counters[1].get(), 1U);
    EXPECT_FALSE(m.kit.release_clock_domain_lock(2));
}

// IEEE 1722.1-2021 Clause 7.4.42: the ENTITY is answered with no counter valid (only ENTITY_SPECIFIC
// ones are defined); an AVB_INTERFACE other than 0 is answered with none; one the model lacks is not.
TEST(avb_entity_kit_counters, the_entity_and_other_interfaces_answer_no_counters)
{
    MilanKit m{std::nullopt, 0x84, true, make_clock_domains_blob()};
    EXPECT_TRUE(m.start_ready());
    EXPECT_EQ(counters_of(m, atdecc::aem::DESCRIPTOR_ENTITY, 0).counters_valid.get(), 0U);
    EXPECT_EQ(counters_of(m, atdecc::aem::DESCRIPTOR_AVB_INTERFACE, 0).counters_valid.get(), AvbInterfaceCounters::VALID);
    std::array<uint8_t, 4> body{0x00, 0x09, 0x00, 0x07};  // AVB_INTERFACE 7
    EXPECT_EQ(m.aem_command(atdecc::AEM_COMMAND_GET_COUNTERS, body).status, atdecc::AEM_STATUS_NO_SUCH_DESCRIPTOR);
}

// Milan v1.3 Table 5.1, GPTP_GM_CHANGED: with a told stack (tell_gptp), a grandmaster coming into force counts, the
// first, another, the stack's own clock, or one after none; a repeat and a loss do not.
TEST(avb_entity_kit_counters, gm_changed_follows_the_told_stacks_reports)
{
    MilanKit m{std::nullopt, 0x85, true, make_clock_domains_blob()};
    m.kit.host().tell_gptp_from_start();
    EXPECT_FALSE(m.start_ready());  // no grandmaster named yet
    auto const gm_changed = [&m] { return counters_of(m, atdecc::aem::DESCRIPTOR_AVB_INTERFACE, 0).counters[5].get(); };
    constexpr uint64_t gm_a = 0x0011'22FF'FE33'4455ULL;
    uint32_t const start = gm_changed();
    report_stack(m, stack_naming(gm_a));
    report_stack(m, stack_naming(gm_a));
    EXPECT_EQ(gm_changed(), start + 1);
    report_stack(m, stack_naming(STACK_CLOCK));
    EXPECT_EQ(gm_changed(), start + 2);
    report_stack(m, stack_naming(0));
    EXPECT_EQ(gm_changed(), start + 2);
    report_stack(m, stack_naming(STACK_CLOCK, {}, KIT_CLOCK));  // that clock again, another instance's now
    EXPECT_EQ(gm_changed(), start + 3);
}

#if defined(__linux__)
namespace {

/// A TcControl that accepts every request (the shaper's qdisc requests are ShaperQdiscs' tests').
class AcceptingTc final : public net::tc::TcControl
{
  public:
    auto replace_mqprio(int, net::tc::MqprioQdisc const&) -> Status override { return success(); }
    auto replace_cbs(int, net::tc::CbsQdisc const&) -> Status override { return success(); }
    auto replace_etf(int, net::tc::EtfQdisc const&) -> Status override { return success(); }
    auto replace_kind(int, uint32_t, std::string_view) -> Status override { return success(); }
    auto remove(int, uint32_t, uint32_t) -> Status override { return success(); }
    auto get(int, uint32_t) -> StatusValue<net::tc::QdiscInfo> override
    {
        return failure(std::make_error_code(std::errc::no_such_file_or_directory));
    }
    [[nodiscard]] auto last_message() const noexcept -> std::string const& override { return message_; }

  private:
    std::string message_{};
};

}  // namespace

// With the gate off every output is admitted; a stopped one may change format (Milan v1.2
// Section 5.4.2.7), and the shaper's class A follows the new TSpec at its next tick.
TEST(avb_entity_kit_formats, the_shaper_follows_an_admitted_streams_format)
{
    RateKit m{{}, 0x72, false, false, false, /*gate=*/false};
    EXPECT_TRUE(m.start_ready());
    AcceptingTc tc{};
    EntityShaper shaper{ShaperConfig{.interface_name = "kit-shaper0"}, m.kit, tc};
    EXPECT_TRUE(shaper.install(ShaperPort{.ifindex = 3, .driver = "igb", .tx_queues = 4, .mtu = 1500}).has_value());
    auto const before = shaper.class_a().idleslope_kbps;
    EXPECT_FALSE(shaper.class_a().placeholder);

    m.kit.talker().set_stream_stopped(0, true);
    EXPECT_EQ(
        m.aem_packet(atdecc::AEM_COMMAND_SET_STREAM_FORMAT, format_body(DESCRIPTOR_STREAM_OUTPUT, 0, base_format(48000, 8))),
        atdecc::AEM_STATUS_SUCCESS);
    shaper.tick(MilanKit::steady_ns());
    EXPECT_TRUE(shaper.class_a().idleslope_kbps > before);
    shaper.shutdown();
}
#endif

#if defined(__linux__)

namespace {

/// Records each VLAN link request as "add <name>" or "del <name>"; every one succeeds.
class VlanRecorder final : public net::vlan::VlanControl
{
  public:
    std::vector<std::string> requests;

    auto add_vlan(int /*parent_ifindex*/, std::string_view const name, uint16_t /*vid*/)
        -> StatusValue<net::vlan::LinkOwnership> override
    {
        requests.push_back("add " + std::string{name});
        return net::vlan::LinkOwnership::created;
    }
    auto remove_link(std::string_view const name) -> Status override
    {
        requests.push_back("del " + std::string{name});
        return success();
    }
    auto bring_up(std::string_view /*name*/) -> Status override { return success(); }
    [[nodiscard]] auto last_message() const noexcept -> std::string const& override { return message_; }

  private:
    std::string message_{};
};

}  // namespace

// A Milan input settled on VLAN 3 (its talker's probe answer) holds VID 3 on the NIC's filter beside the Class A
// VID 2. When an adopted Domain moves Class A onto 3, the link both use stays and 2's goes; the input's unbind
// leaves 3 to the Class A VID.

// A probe answer naming no VLAN (0) matches the Talker Advertise on any; the input joins the VLAN that
// Advertise is on (3) once it is registered, and leaves it at its unbind.

#endif  // __linux__

//
// From the upstream series: counters, tu and mr, admission, the stream port and its gates
//

using namespace statusbar;
using namespace statusbar::avb_entity;
using statusbar::ieee::Eui48;
using statusbar::ieee::Eui64;
using statusbar::nanoavb::DomainInfo;
using TimePoint = statusbar::sm::TimePoint;

namespace {

auto load_file(std::filesystem::path const& path) -> std::vector<uint8_t>
{
    std::ifstream in(path, std::ios::binary);
    return {std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>()};
}

// Talker-only descriptor blob (committed fixture; source: examples/tone.json).
auto entity_tone_bin_path() -> std::filesystem::path
{
    return std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_tone.bin";
}

/// The reactor's clock for a kit started in a test: deterministic, 1 ms a read.
struct FakeClock
{
    std::atomic<int64_t>* now_ns;
    auto operator()() noexcept -> int64_t { return now_ns->fetch_add(1'000'000LL); }
};

/// A kit over the tone blob, the way the tone generator builds its own, with
/// the collaborators the kit binds declared before it. start() brings up its
/// control plane on an interface that does not exist: every socket fails to
/// open (the handlers say so and carry on), so no frame leaves the test, and
/// the protocol handlers are fed by hand.
class KitUnderTest
{
  public:
    explicit KitUnderTest(AvbEntityAudioIOConfig config, std::optional<uint16_t> const crf_clock_source = std::nullopt)
        : config_{std::move(config)}
        , storage_{*atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{config_.descriptor_storage_blob})}
        , handler_{storage_, config_.entity_id, config_.entity_model_id, "1.0", "kit test", std::nullopt, true}
        , talker_specs_{*talker_stream_specs(storage_, 0)}
        , listener_specs_{*listener_stream_specs(storage_, 0)}
        , kit_{
              config_,
              handler_,
              talker_specs_,
              listener_specs_,
              48000,
              0,
              crf_clock_source,
              media_clock_,
              last_gptp_ns_,
              nullptr,
              std::pmr::get_default_resource()}
    {}

    auto operator->() noexcept -> AvbEntityKit* { return &kit_; }

    /// The ENTITY descriptor's entity_capabilities, as a controller reads them.
    [[nodiscard]] auto entity_capabilities() -> uint32_t
    {
        atdecc::aem::DescriptorEntity entity{};
        nanoavb::DescriptorId const id{
            .ref = {.configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_ENTITY, .descriptor_index = 0},
            .symbol = 0};
        return handler_.on_get_entity(id, entity) ? entity.entity_capabilities.get() : 0;
    }
    [[nodiscard]] auto talker_specs() const noexcept -> StreamSpecs const& { return talker_specs_; }
    /// The media clock the kit's talker timestamps from, driven by hand as the media thread would.
    [[nodiscard]] auto media_clock() noexcept -> ptpclient::MediaClockGenerator& { return media_clock_; }

    /// Bring the control plane up (or up again), as the tool does at @p now.
    [[nodiscard]] auto start(TimePoint const now) -> bool { return kit_.start(reactor_, now).has_value(); }
    [[nodiscard]] auto stop(TimePoint const now) -> bool { return kit_.stop(now).has_value(); }

  private:
    AvbEntityAudioIOConfig config_;
    itc::StopToken stop_{};
    std::atomic<int64_t> now_ns_{1};
    net::MessageReactor reactor_{stop_, FakeClock{&now_ns_}, 5};
    atdecc::aem::DescriptorStorage storage_;
    EntityIdentityDescriptorHandler handler_;
    StreamSpecs talker_specs_;
    StreamSpecs listener_specs_;
    ptpclient::MediaClockGenerator media_clock_;
    std::atomic<int64_t> last_gptp_ns_{0};
    AvbEntityKit kit_;
};

auto make_config(uint16_t const vlan_id, std::string_view const profile, bool const milan = false) -> AvbEntityAudioIOConfig
{
    AvbEntityAudioIOConfig config{};
    config.entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    config.entity_model_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    config.descriptor_storage_blob = load_file(entity_tone_bin_path());
    config.vlan_id = vlan_id;
    config.atdecc_profile = std::string{profile};
    config.milan = milan;
    config.interface_name = "no-such-interface-0";
    config.stream_address_mode = "static";  // no MAAP socket here: a MAAP test opens its port in hand
    return config;
}

using Profile = nanoavb::AemCommandHandler::Profile;

auto profile_of(KitUnderTest& kit) -> Profile
{
    return kit->host().components().aem_handler.profile();
}

/// The entity_capabilities @p kit advertises in ADP.
auto advertised_capabilities(KitUnderTest& kit) -> uint32_t
{
    return kit->host().components().adp_advertiser.adpdu().entity_capabilities.get();
}

auto milan_info_of(KitUnderTest& kit) -> std::optional<nanoavb::AemCommandHandler::MilanInfo> const&
{
    return kit->host().components().aem_handler.milan_info();
}

/// A bridge on the wire declaring a Class A Domain, its PDUs handed to the
/// kit's MSRP handler.
void bridge_declares_domain(KitUnderTest& kit, DomainInfo const& domain)
{
    std::vector<std::vector<uint8_t>> out;
    nanoavb::MsrpHandler<> bridge{
        statusbar::srp::msrp::MsrpConfig{}, nanoavb::MsrpCallbacks{.send_packet = [&out](std::span<uint8_t const> p) {
            out.emplace_back(p.begin(), p.end());
            return true;
        }}};
    bridge.set_domain(domain);
    TimePoint now{std::chrono::seconds{1}};
    (void)bridge.declare_domain(now);
    for (int round = 0; round < 6; ++round) {
        now += std::chrono::milliseconds{120};
        bridge.tick(now);
        kit->host().components().msrp_handler.tick(now);
        for (auto const& p : out) {
            kit->host().components().msrp_handler.receive_packet(p, now);
        }
        out.clear();
    }
}

}  // namespace

// A data plane beside the port follows each stream's frames: a Domain adopted from the wire (Milan v1.3
// 4.2.7.2.1) moves every stream's tag, a MAAP block (IEEE 1722-2025 Annex B) the destinations it gives.
TEST(avb_entity_kit_domain, an_adopted_domain_and_a_maap_block_are_told_as_changes_of_the_frames)
{
    KitUnderTest kit{make_config(7, "milan13")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    std::vector<uint16_t> told;
    kit->talker().set_on_frames_changed([&told](uint16_t const index) { told.push_back(index); });
    bridge_declares_domain(kit, DomainInfo{.sr_class_id = 6, .sr_class_priority = 5, .sr_class_vid = 5});
    std::vector<uint16_t> every{};
    for (auto const& spec : kit.talker_specs()) {
        every.push_back(spec.index);
    }
    EXPECT_TRUE(told == every);

    told.clear();
    std::array<uint16_t, 1> const indices{every.front()};
    Eui48 const block{0x91, 0xE0, 0xF0, 0x00, 0x56, 0x78};
    MaapAddressAcquirer::publish_block(kit->host().components(), kit->talker(), indices, block);
    EXPECT_TRUE(told == std::vector<uint16_t>{every.front()});
    MaapAddressAcquirer::publish_block(kit->host().components(), kit->talker(), indices, block);  // the same block
    EXPECT_EQ(told.size(), size_t{1});
    kit->talker().set_on_frames_changed({});
}
// IEEE 1722-2025 Annex B.3: the streams have their addresses while the block is defended; each change of
// that is told on the reactor, and the addresses of a block defended are the streams' before it is told.
TEST(avb_entity_kit_maap, ready_is_told_at_each_change_and_only_then)
{
    constexpr int64_t SEC = 1'000'000'000;
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    itc::StopToken stop{};
    std::atomic<int64_t> now_ns{1};
    net::MessageReactor reactor{stop, FakeClock{&now_ns}, 5};
    Eui48 const mac{0x02, 0x00, 0x00, 0x00, 0x00, 0x01};
    std::array<uint16_t, 1> const indices{1};
    MaapAddressAcquirer maap;
    std::vector<bool> told;
    maap.set_on_ready_changed([&told, &kit](bool const ready) {
        told.push_back(ready);
        auto const dest = kit->talker().slot_for(1)->dest_mac.to_uint64();
        bool const in_pool = dest >= avtp::MAAP_DYNAMIC_POOL_START.to_uint64() && dest <= avtp::MAAP_DYNAMIC_POOL_END.to_uint64();
        if (ready) {
            EXPECT_TRUE(in_pool);
        }
    });
    // The port opens (in the test's hands): the streams wait for the block, a change.
    HeldMaapPort port;
    port.open(maap);
    EXPECT_TRUE(maap.setup(
                        reactor,
                        "no-such-interface-0",
                        mac,
                        kit->host().components(),
                        kit->talker(),
                        indices,
                        kit->host().ctl_log(),
                        {},
                        {},
                        TimePoint{})
                    .has_value());
    EXPECT_TRUE(told == std::vector<bool>{false});
    EXPECT_FALSE(maap.ready());

    port.defend(SEC);
    EXPECT_TRUE((told == std::vector<bool>{false, true}));
    port.handler->release(20 * SEC);
    EXPECT_TRUE((told == std::vector<bool>{false, true, false}));
    EXPECT_FALSE(maap.ready());
    port.defend(30 * SEC);
    EXPECT_TRUE((told == std::vector<bool>{false, true, false, true}));

    maap.set_on_ready_changed({});
    port.handler->release(60 * SEC);
    EXPECT_EQ(told.size(), size_t{4});
}

// An entity in "maap" address mode has no address it may send to without MAAP: a MAAP socket that does not open
// fails the set-up, and nothing is gated or told. "static" is the mode that names an address.
TEST(avb_entity_kit_maap, a_maap_set_up_without_a_socket_fails)
{
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    itc::StopToken stop{};
    std::atomic<int64_t> now_ns{1};
    net::MessageReactor reactor{stop, FakeClock{&now_ns}, 5};
    std::array<uint16_t, 1> const indices{1};
    MaapAddressAcquirer maap;
    std::vector<bool> told;
    maap.set_on_ready_changed([&told](bool const ready) { told.push_back(ready); });
    auto const set_up = maap.setup(
        reactor,
        "no-such-interface-0",
        Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x01},
        kit->host().components(),
        kit->talker(),
        indices,
        kit->host().ctl_log(),
        {},
        {},
        TimePoint{});
    EXPECT_FALSE(set_up.has_value());
    EXPECT_TRUE(!set_up.has_value() && set_up.error() == std::make_error_code(std::errc::address_not_available));
    EXPECT_TRUE(told.empty());
    EXPECT_FALSE(maap.next_deadline_ns().has_value());

    // A port opener that did not open fails the set-up the same way.
    maap.set_port_opener([](std::unique_ptr<avtp::MaapHandler> /*made*/) { return false; });
    auto const refused = maap.setup(
        reactor,
        "no-such-interface-0",
        Eui48{0x02, 0x00, 0x00, 0x00, 0x00, 0x01},
        kit->host().components(),
        kit->talker(),
        indices,
        kit->host().ctl_log(),
        {},
        {},
        TimePoint{});
    EXPECT_TRUE(!refused.has_value() && refused.error() == std::make_error_code(std::errc::address_not_available));
    EXPECT_TRUE(told.empty());

    auto config = make_config(2, "classic");
    config.stream_address_mode = "maap";
    KitUnderTest maap_kit{std::move(config)};
    EXPECT_FALSE(maap_kit.start(TimePoint{std::chrono::seconds{1}}));  // the kit's start() says so
}

TEST(avb_entity_kit_counters, the_loop_wakes_for_the_end_of_an_observation_interval)
{
    // The counters' interval is at most a second (Milan v1.3 5.3.8.10), and here half of one: the
    // loop's wait is cut to what is left of it, not up to 100 ms past it.
    constexpr int64_t interval = AvbEntityKit::COUNTERS_INTERVAL_NS;
    constexpr int64_t ms = 1'000'000;
    static_assert(interval <= 1'000'000'000);
    KitUnderTest kit{make_config(2, "classic")};
    int64_t const start_ns = 5'000'000'000;
    EXPECT_EQ(kit->poll_timeout_ms(100, start_ns), 100);  // no interval begun
    kit->end_cycle(start_ns);
    EXPECT_EQ(kit->poll_timeout_ms(100, start_ns + interval - (50 * ms)), 50);
    kit->end_cycle(start_ns + interval - ms);  // not yet over
    EXPECT_EQ(kit->poll_timeout_ms(100, start_ns + interval - ms), 1);
    kit->end_cycle(start_ns + interval);  // over: the next one begins
    EXPECT_EQ(kit->poll_timeout_ms(100, start_ns + (2 * interval) - (50 * ms)), 50);
}

//
// SET_SAMPLING_RATE - IEEE 1722.1-2021 Clause 7.4.21
//

namespace {

constexpr uint64_t AAF_48K_8CH = 0x0205022002006000ULL;  // AAF 48k INT_32 8ch 6 samples/frame
constexpr uint64_t AAF_96K_8CH = 0x020702200200C000ULL;  // AAF 96k INT_32 8ch 12 samples/frame
constexpr uint64_t CRF_48K = 0x041060010000BB80ULL;
Eui64 const RATE_ENTITY{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};  // make_config's
Eui64 const RATE_CONTROLLER_A{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0xA1};
Eui64 const RATE_CONTROLLER_B{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0xB2};
Eui48 const RATE_MAC_A{0x02, 0x00, 0x00, 0x00, 0x00, 0xA1};
Eui48 const RATE_MAC_B{0x02, 0x00, 0x00, 0x00, 0x00, 0xB2};

/// A model whose AUDIO_UNIT 0 lists 48, 96 and 192 kHz, with an AAF stream input and output listing
/// their format at 48 and 96 kHz, a CRF output, and dynamic stream ports (source: entity_rates.json).
auto make_rates_config(std::string_view const profile) -> AvbEntityAudioIOConfig
{
    auto config = make_config(2, profile);
    config.descriptor_storage_blob = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_rates.bin");
    return config;
}

/// One frame the kit's AEM handler sent: where to, and the AECPDU.
struct SentFrame
{
    Eui48 dest{};
    std::vector<uint8_t> frame;

    [[nodiscard]] auto header() const -> atdecc::AemDu
    {
        atdecc::AemDu du{};
        span_load(du, std::span<uint8_t const>{frame});
        return du;
    }
    [[nodiscard]] auto body() const -> std::span<uint8_t const>
    {
        return std::span<uint8_t const>{frame}.subspan(atdecc::AemDu::LENGTH);
    }
};

/// The kit's AEM handler as two controllers see it: commands go in through process_packet(),
/// every frame it sends is kept.
struct RateControllers
{
    KitUnderTest& kit;
    std::vector<SentFrame> sent{};
    uint16_t sequence_id{0};

    explicit RateControllers(KitUnderTest& under_test)
        : kit{under_test}
    {
        kit->host().components().aem_handler.set_send_response([this](Eui48 const& dest, std::span<uint8_t const> const frame) {
            sent.push_back({.dest = dest, .frame = {frame.begin(), frame.end()}});
            return true;
        });
    }

    /// @p controller at @p mac sends AEM @p command with @p body; its response's status.
    auto command(Eui64 const& controller, Eui48 const& mac, uint16_t const command, std::span<uint8_t const> const body) -> uint8_t
    {
        atdecc::AemDu header{};
        header.init_command(command, static_cast<uint16_t>(atdecc::AemDu::AEM_DATA_LENGTH + body.size()));
        header.target_entity_id = RATE_ENTITY;
        header.controller_entity_id = controller;
        header.sequence_id = ++sequence_id;
        std::vector<uint8_t> frame(atdecc::AemDu::LENGTH + body.size());
        span_store(std::span{frame}, header);
        std::ranges::copy(body, frame.begin() + atdecc::AemDu::LENGTH);
        size_t const before = sent.size();
        (void)kit->host().components().aem_handler.process_packet(mac, frame, header.target_entity_id);
        auto const response = std::find_if(sent.begin() + static_cast<std::ptrdiff_t>(before), sent.end(), [](SentFrame const& f) {
            return !f.header().is_unsolicited();
        });
        return response != sent.end() ? response->header().status() : uint8_t{0xFF};
    }

    auto set_rate(uint32_t const rate) -> uint8_t
    {
        std::array<uint8_t, atdecc::aem::AemSamplingRatePayload::LENGTH> body{};
        span_store(
            std::span{body},
            atdecc::aem::AemSamplingRatePayload{
                .descriptor_type = atdecc::aem::DESCRIPTOR_AUDIO_UNIT, .descriptor_index = 0, .sampling_rate = rate});
        return command(RATE_CONTROLLER_A, RATE_MAC_A, atdecc::AEM_COMMAND_SET_SAMPLING_RATE, body);
    }

    /// The rate GET_SAMPLING_RATE answers for AUDIO_UNIT 0.
    auto rate() -> uint32_t
    {
        std::array<uint8_t, 4> const body{0x00, 0x02, 0x00, 0x00};
        (void)command(RATE_CONTROLLER_A, RATE_MAC_A, atdecc::AEM_COMMAND_GET_SAMPLING_RATE, body);
        atdecc::aem::AemSamplingRatePayload answer{};
        span_load(answer, sent.back().body());
        return answer.sampling_rate.get();
    }

    /// The format GET_STREAM_FORMAT answers for stream (@p type, @p index).
    auto format(uint16_t const type, uint16_t const index) -> uint64_t
    {
        std::array<uint8_t, 4> const body{0x00, static_cast<uint8_t>(type), 0x00, static_cast<uint8_t>(index)};
        (void)command(RATE_CONTROLLER_A, RATE_MAC_A, atdecc::AEM_COMMAND_GET_STREAM_FORMAT, body);
        ieee::octlet_t word{};
        span_load(word, sent.back().body().subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format)));
        return word.get();
    }

    void register_a()
    {
        (void)command(RATE_CONTROLLER_A, RATE_MAC_A, atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, {});
        sent.clear();
    }

    void register_b()
    {
        (void)command(RATE_CONTROLLER_B, RATE_MAC_B, atdecc::AEM_COMMAND_REGISTER_UNSOLICITED_NOTIFICATION, {});
        sent.clear();
    }

    /// The unsolicited @p command responses in sent to @p dest.
    [[nodiscard]] auto notifications_to(Eui48 const& dest, uint16_t const command) const -> size_t
    {
        return static_cast<size_t>(std::ranges::count_if(sent, [&](SentFrame const& f) {
            return (f.dest == dest) && f.header().is_unsolicited() && (f.header().command_code() == command);
        }));
    }

    /// The unsolicited SET_STREAM_FORMATs in sent, to @p dest or to anyone: (type, index, format).
    [[nodiscard]] auto format_notifications(std::optional<Eui48> const dest = {}) const
        -> std::vector<std::tuple<uint16_t, uint16_t, uint64_t>>
    {
        std::vector<std::tuple<uint16_t, uint16_t, uint64_t>> found;
        for (auto const& f : sent) {
            if (dest && (f.dest != *dest)) {
                continue;
            }
            if (f.header().is_unsolicited() && (f.header().command_code() == atdecc::AEM_COMMAND_SET_STREAM_FORMAT)) {
                atdecc::aem::AemStreamFormatPayload payload{};
                span_load(payload, f.body());
                ieee::octlet_t word{};
                span_load(word, f.body().subspan(offsetof(atdecc::aem::AemStreamFormatPayload, stream_format)));
                found.emplace_back(payload.descriptor_type.get(), payload.descriptor_index.get(), word.get());
            }
        }
        return found;
    }
};

/// What the entity's data plane was asked: each rate with its streams.
struct UnitRateRecorder
{
    std::vector<std::pair<uint32_t, std::vector<AvbEntityKit::RetimedFormat>>> asked{};
    uint8_t answer{atdecc::AEM_STATUS_SUCCESS};

    void install(KitUnderTest& kit)
    {
        kit->set_on_unit_rate_changed([this](uint32_t const rate, std::span<AvbEntityKit::RetimedFormat const> const streams) {
            asked.emplace_back(rate, std::vector<AvbEntityKit::RetimedFormat>{streams.begin(), streams.end()});
            return answer;
        });
    }
};

}  // namespace

// IEEE 1722-2016 Clause 4.4.4.3: a re-timed stream output's media clock restarts, so its mr
// toggles; a refused rate restarts nothing.
TEST(avb_entity_kit_rate, a_retimed_stream_output_toggles_mr)
{
    KitUnderTest kit{make_rates_config("classic")};
    RateControllers controllers{kit};
    UnitRateRecorder data_plane;
    data_plane.install(kit);
    auto& talker = kit->talker();
    auto const& aaf = kit->talker_specs().front();
    EXPECT_TRUE(talker.open_stream(aaf, {}, {}).has_value());  // as start() opens it
    auto* const slot = talker.slot_for(aaf.index);
    EXPECT_TRUE(slot != nullptr);

    data_plane.answer = atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    EXPECT_EQ(controllers.set_rate(96'000), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_FALSE(talker.next_mr(*slot));
    data_plane.answer = atdecc::AEM_STATUS_SUCCESS;
    EXPECT_EQ(controllers.set_rate(96'000), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(talker.next_mr(*slot));
}

namespace {

/// A RAW instant the kit's gate is told in the admission tests.
constexpr auto ADMIT_T0 = AvbEntityKit::RawTimePoint{std::chrono::seconds{100}};

/// The end of a reactor cycle the loop told at reactor-clock @p now_ns and @p raw on the gate's clock.
void end_cycle_at(KitUnderTest& kit, int64_t const now_ns, AvbEntityKit::RawTimePoint const raw)
{
    kit->tell_cycle_time(now_ns, raw);
    kit->end_cycle(now_ns);
}

/// Talker stream @p idx's StreamID as MSRP reports it.
auto talker_sid(KitUnderTest& kit, uint16_t const idx) -> nanoavb::StreamId
{
    nanoavb::StreamId sid{};
    auto const stream = kit->host().components().talker_stream(idx);
    EXPECT_TRUE(stream.has_value());
    sid.from_uint64(stream.has_value() ? stream->stream_id.to_uint64() : 0);
    return sid;
}

/// A controller's CONNECT_TX_COMMAND (or DISCONNECT_TX_COMMAND) for talker stream @p idx.
void acmp_tx_command(KitUnderTest& kit, uint8_t const type, uint16_t const idx)
{
    atdecc::AcmpCommandResponse cmd{};
    cmd.set_message_type(type);
    cmd.talker_entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};  // make_config's
    cmd.talker_unique_id = idx;
    cmd.listener_entity_id = Eui64{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0x11, 0x22, 0x33};
    cmd.listener_unique_id = idx;
    cmd.sequence_id = 1;
    (void)kit->host().components().acmp_talker.receive_command(cmd, TimePoint{});
}

/// Each admitted set the kit's hook is told.
struct AdmissionRecorder
{
    std::vector<std::vector<uint16_t>> told{};

    void install(KitUnderTest& kit)
    {
        kit->set_on_admission_changed(
            [this](std::span<uint16_t const> const admitted) { told.emplace_back(admitted.begin(), admitted.end()); });
    }
};

}  // namespace

// IEEE 1722.1-2021 Clause 8.2.1: a classic talker stream is admitted while it is connected and its
// Listener Ready registered; the hook hears each change of the set, not the set at install.
TEST(avb_entity_kit_admission, the_hook_follows_the_listener_and_the_acmp_connection)
{
    using V = std::vector<uint16_t>;
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    kit->notify_listener_ready(talker_sid(kit, 1), true, ADMIT_T0);
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 1);
    EXPECT_TRUE(kit->admitted_talker_streams(ADMIT_T0) == AvbEntityKit::AdmittedStreams{1});
    AdmissionRecorder first;
    first.install(kit);
    EXPECT_TRUE(first.told.empty());  // the set in force at install is not told

    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 2);
    EXPECT_TRUE(first.told.empty());  // connected, no Listener Ready: no change
    kit->notify_listener_ready(talker_sid(kit, 2), true, ADMIT_T0);
    EXPECT_TRUE((first.told == std::vector<V>{V{1, 2}}));
    EXPECT_TRUE(kit->talker_should_transmit(2, ADMIT_T0));

    AdmissionRecorder second;
    second.install(kit);  // replaces the first
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_DISCONNECT_TX_COMMAND, 1);
    EXPECT_TRUE(second.told == std::vector<V>{V{2}});
    EXPECT_EQ(first.told.size(), size_t{1});
    EXPECT_FALSE(kit->talker_should_transmit(1, ADMIT_T0));
    kit->set_on_admission_changed({});
}

namespace {

/// A bridge that speaks MSRP to a kit, and the loop that drives the kit's reactor as these tests see
/// it: each cycle the kit is told the pair of clocks, then handed what the bridge sent.
struct BridgeOverMsrp
{
    KitUnderTest& kit;
    TimePoint now{std::chrono::seconds{2}};
    std::vector<std::vector<uint8_t>> out{};
    nanoavb::MsrpHandler<> bridge{
        statusbar::srp::msrp::MsrpConfig{}, nanoavb::MsrpCallbacks{.send_packet = [this](std::span<uint8_t const> p) {
            out.emplace_back(p.begin(), p.end());
            return true;
        }}};

    /// The gate's clock at reactor time @p at: one hundred seconds ahead of it.
    [[nodiscard]] static auto raw_of(TimePoint const at) -> AvbEntityKit::RawTimePoint
    {
        return AvbEntityKit::RawTimePoint{at.time_since_epoch() + std::chrono::seconds{100}};
    }
    [[nodiscard]] static auto ns_of(TimePoint const at) -> int64_t
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(at.time_since_epoch()).count();
    }

    /// One reactor cycle 120 ms on: the kit told its time, the bridge's PDUs received, the timers run.
    void cycle()
    {
        now += std::chrono::milliseconds{120};
        kit->tell_cycle_time(ns_of(now), raw_of(now));
        bridge.tick(now);
        auto& msrp = kit->host().components().msrp_handler;
        for (auto const& p : std::exchange(out, {})) {
            msrp.receive_packet(p, now);
            EXPECT_EQ(msrp.malformed_pdu_count(), 0U);  // every PDU sent is read whole
        }
        msrp.tick(now);
    }

    /// Cycles until @p done or @p rounds have gone by.
    template <typename Done>
    void cycles_until(int const rounds, Done done)
    {
        for (int round = 0; (round < rounds) && (!done()); ++round) {
            cycle();
        }
    }
};

}  // namespace

// IEEE 802.1Q-2022 Clause 35.2.4.4: a Listener Ready a bridge declares over MSRP reaches the gate through
// the host, known at the instant the loop told the kit for that reactor cycle, and admits the connected
// stream.
TEST(avb_entity_kit_admission, a_listener_ready_over_msrp_admits_the_connected_stream)
{
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    uint16_t const idx = kit.talker_specs()[0].index;
    BridgeOverMsrp wire{kit};
    auto& msrp = kit->host().components().msrp_handler;
    EXPECT_TRUE(msrp.talker_advertise(kit->make_talker_srp_info(kit.talker_specs()[0]), wire.now).has_value());
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, idx);
    AdmissionRecorder recorder;
    recorder.install(kit);
    EXPECT_TRUE(wire.bridge.listener_ready(talker_sid(kit, idx), wire.now).has_value());
    wire.cycles_until(6, [&recorder] { return !recorder.told.empty(); });
    EXPECT_TRUE(recorder.told == std::vector<std::vector<uint16_t>>{{idx}});
    EXPECT_TRUE(kit->talker_should_transmit(idx, BridgeOverMsrp::raw_of(wire.now)));
    kit->set_on_admission_changed({});
}
// The kit reads no clock. A Listener Ready withdrawn over MSRP is stamped with the instant told for
// the cycle that saw it go, the grace and the admission deadline run from that instant, and a loop that
// holds the reactor clock alone is given its wait from the pair carried forward.
TEST(avb_entity_kit_admission, a_withdrawal_over_msrp_is_known_at_the_cycle_the_loop_told)
{
    using std::chrono::milliseconds;
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    uint16_t const idx = kit.talker_specs()[0].index;
    BridgeOverMsrp wire{kit};
    auto& msrp = kit->host().components().msrp_handler;
    msrp.set_suppress_leaveall(true);
    wire.bridge.set_suppress_leaveall(true);
    EXPECT_TRUE(msrp.talker_advertise(kit->make_talker_srp_info(kit.talker_specs()[0]), wire.now).has_value());
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, idx);
    EXPECT_TRUE(wire.bridge.listener_ready(talker_sid(kit, idx), wire.now).has_value());
    wire.cycles_until(6, [&] { return kit->admitted_talker_streams() == AvbEntityKit::AdmittedStreams{idx}; });
    EXPECT_TRUE(kit->admitted_talker_streams() == AvbEntityKit::AdmittedStreams{idx});
    EXPECT_FALSE(kit->admission_deadline().has_value());  // registered: no grace runs

    // The bridge withdraws. The kit's registrar lets go a LeaveTime later, in one of the cycles told.
    wire.bridge.listener_withdraw(talker_sid(kit, idx), wire.now);
    auto const before = BridgeOverMsrp::raw_of(wire.now);
    wire.cycles_until(100, [&] { return kit->admission_deadline().has_value(); });
    auto const deadline = kit->admission_deadline();
    EXPECT_TRUE(deadline.has_value());
    auto const stamped = BridgeOverMsrp::raw_of(wire.now);  // the cycle that saw it go
    EXPECT_TRUE(stamped > before);
    EXPECT_TRUE(deadline.value_or(AvbEntityKit::RawTimePoint{}) == (stamped + TalkerGate::GRACE));
    EXPECT_TRUE(kit->admitted_talker_streams() == AvbEntityKit::AdmittedStreams{idx});  // within the grace

    // 40 ms further into the cycle, by the reactor clock alone.
    int64_t const later_ns = BridgeOverMsrp::ns_of(wire.now + milliseconds{40});
    EXPECT_TRUE(kit->raw_at(later_ns) == (stamped + milliseconds{40}));
    EXPECT_TRUE(kit->poll_timeout_ms(60'000, later_ns) <= 4960);  // the deadline is 4960 ms off, or a timer sooner
    EXPECT_EQ(kit->poll_timeout_ms(60'000, later_ns), kit->poll_timeout_ms(60'000, later_ns, stamped + milliseconds{40}));
    int64_t const at_deadline_ns = BridgeOverMsrp::ns_of(wire.now) + 5'000'000'000;
    EXPECT_EQ(kit->poll_timeout_ms(60'000, at_deadline_ns), 0);  // due: no wait until end_cycle() has run

    // A cycle told at the deadline: the set asked for with no instant is the set of that cycle.
    AdmissionRecorder recorder;
    recorder.install(kit);
    kit->tell_cycle_time(at_deadline_ns, stamped + TalkerGate::GRACE);
    EXPECT_TRUE(kit->admitted_talker_streams().empty());
    kit->end_cycle(at_deadline_ns);
    EXPECT_TRUE(recorder.told == std::vector<std::vector<uint16_t>>{{}});
    EXPECT_FALSE(kit->admission_deadline().has_value());
    kit->set_on_admission_changed({});
}
// An ACMP connection is a gate input with no time of its own: the set is evaluated at the instant
// told for its cycle, so one that arrives after a grace has run out finds it over.
TEST(avb_entity_kit_admission, an_acmp_connection_is_evaluated_at_the_cycle_the_loop_told)
{
    using std::chrono::seconds;
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    auto connect_from = [&kit](uint8_t const listener) {
        atdecc::AcmpCommandResponse cmd{};
        cmd.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
        cmd.talker_entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};  // make_config's
        cmd.talker_unique_id = 1;
        cmd.listener_entity_id = Eui64{0xAA, 0xBB, 0xCC, 0xFF, 0xFE, 0x11, 0x22, listener};
        (void)kit->host().components().acmp_talker.receive_command(cmd, TimePoint{});
    };
    kit->notify_listener_ready(talker_sid(kit, 1), true, ADMIT_T0);
    connect_from(0x01);
    kit->notify_listener_ready(talker_sid(kit, 1), false, ADMIT_T0 + seconds{1});  // the grace runs to T0 + 1 s + GRACE
    AdmissionRecorder recorder;
    recorder.install(kit);

    kit->tell_cycle_time(1, ADMIT_T0 + seconds{2});  // a cycle inside the grace
    connect_from(0x02);
    EXPECT_TRUE(recorder.told.empty());
    EXPECT_EQ(kit->host().components().acmp_talker.connection_count(1), size_t{2});

    kit->tell_cycle_time(2, ADMIT_T0 + seconds{1} + TalkerGate::GRACE);  // a cycle at its end
    connect_from(0x03);
    EXPECT_TRUE(recorder.told == std::vector<std::vector<uint16_t>>{{}});
    kit->set_on_admission_changed({});
}
// Told no pair, the kit has no instant on the gate's clock: raw_at() says so, and the loop's wait is
// the control plane's alone.
TEST(avb_entity_kit_admission, a_kit_told_no_time_has_no_instant_on_the_gates_clock)
{
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(kit->raw_at(5'000'000'000) == AvbEntityKit::RawTimePoint{});
    EXPECT_FALSE(kit->admission_deadline().has_value());
    EXPECT_EQ(kit->poll_timeout_ms(7, 5'000'000'000), kit->poll_timeout_ms(7, 5'000'000'000, ADMIT_T0));
}
// Milan v1.3 Section 5.5.4.1: a Milan talker streams while its Listener is registered, with no
// connection and no grace, so the stream leaves the admitted set at the Listener's withdrawal.
TEST(avb_entity_kit_admission, a_milan_stream_closes_at_the_listener_leave)
{
    using V = std::vector<uint16_t>;
    KitUnderTest kit{make_config(2, "milan13")};
    AdmissionRecorder recorder;
    recorder.install(kit);
    kit->notify_listener_ready(talker_sid(kit, 0), true, ADMIT_T0);
    EXPECT_TRUE(recorder.told == std::vector<V>{V{0}});
    kit->notify_listener_ready(talker_sid(kit, 0), false, ADMIT_T0 + std::chrono::seconds{1});
    EXPECT_TRUE(recorder.told == (std::vector<V>{V{0}, V{}}));
    EXPECT_TRUE(kit->admitted_talker_streams(ADMIT_T0 + std::chrono::seconds{1}).empty());
    EXPECT_FALSE(kit->admission_deadline().has_value());  // no grace: nothing to wait for
    kit->set_on_admission_changed({});
}
// A classic stream's grace runs out with no MSRP or ACMP event: the kit arms its deadline at the
// grace's end, re-evaluates admission there, tells the hook, and disarms.
TEST(avb_entity_kit_admission, the_deadline_is_armed_at_the_grace_end_and_disarmed_after)
{
    using V = std::vector<uint16_t>;
    using std::chrono::nanoseconds;
    constexpr auto grace = TalkerGate::GRACE;
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 1);
    AdmissionRecorder recorder;
    recorder.install(kit);
    kit->notify_listener_ready(talker_sid(kit, 1), true, ADMIT_T0);
    EXPECT_FALSE(kit->admission_deadline().has_value());  // registered: no grace runs

    kit->notify_listener_ready(talker_sid(kit, 1), false, ADMIT_T0 + nanoseconds{10});
    auto const ends = ADMIT_T0 + nanoseconds{10} + grace;
    EXPECT_TRUE(kit->admission_deadline() == ends);
    end_cycle_at(kit, 1, ends - nanoseconds{1});
    EXPECT_TRUE(recorder.told == std::vector<V>{V{1}});  // still within the grace
    EXPECT_TRUE(kit->talker_should_transmit(1, ends - nanoseconds{1}));
    end_cycle_at(kit, 2, ends);
    EXPECT_TRUE((recorder.told == std::vector<V>{V{1}, V{}}));
    EXPECT_FALSE(kit->talker_should_transmit(1, ends));
    EXPECT_FALSE(kit->admission_deadline().has_value());
    end_cycle_at(kit, 3, ends + 10 * grace);
    EXPECT_EQ(recorder.told.size(), size_t{2});

    kit->notify_listener_ready(talker_sid(kit, 1), true, ends + 11 * grace);  // registered again: back in
    EXPECT_TRUE((recorder.told == std::vector<V>{V{1}, V{}, V{1}}));
    kit->set_on_admission_changed({});
}
// The loop does not sleep past a grace's end: its wait is cut to what is left of the deadline on
// the gate's clock, as it is for an MRP timer, and is 0 from the deadline until end_cycle() runs.
TEST(avb_entity_kit_admission, the_loop_wakes_for_the_admission_deadline)
{
    using std::chrono::milliseconds;
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 1);
    auto const control = kit->next_control_deadline_ns();
    int64_t const now_ns = control.has_value() ? *control - 1'000'000'000 : 0;  // no other deadline within 100 ms
    EXPECT_EQ(kit->poll_timeout_ms(100, now_ns, ADMIT_T0), 100);                // nothing armed
    kit->notify_listener_ready(talker_sid(kit, 1), true, ADMIT_T0);
    kit->notify_listener_ready(talker_sid(kit, 1), false, ADMIT_T0 + milliseconds{50});
    auto const ends = ADMIT_T0 + milliseconds{50} + TalkerGate::GRACE;
    EXPECT_EQ(kit->poll_timeout_ms(100, now_ns, ends - milliseconds{50}), 50);
    EXPECT_EQ(kit->poll_timeout_ms(100, now_ns, ends - milliseconds{150}), 100);
    EXPECT_EQ(kit->poll_timeout_ms(100, now_ns, ends), 0);
    end_cycle_at(kit, now_ns, ends);
    EXPECT_EQ(kit->poll_timeout_ms(100, now_ns, ends), 100);  // disarmed
}
// end_cycle() finds the gate's clock as poll_timeout_ms() does, from the pair told for the cycle
// carried forward by the reactor clock, and runs the deadline once that reaches it.
TEST(avb_entity_kit_admission, the_end_of_a_cycle_runs_the_deadline_on_the_pair_carried_forward)
{
    using std::chrono::milliseconds;
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 1);
    kit->notify_listener_ready(talker_sid(kit, 1), true, ADMIT_T0);
    kit->notify_listener_ready(talker_sid(kit, 1), false, ADMIT_T0);  // the grace runs to T0 + GRACE
    AdmissionRecorder recorder;
    recorder.install(kit);
    int64_t const told_ns = 9'000'000'000;
    kit->tell_cycle_time(told_ns, ADMIT_T0 + TalkerGate::GRACE - milliseconds{40});
    kit->end_cycle(told_ns + 39'000'000);
    EXPECT_TRUE(recorder.told.empty());  // 1 ms short of the grace's end
    EXPECT_TRUE(kit->admission_deadline().has_value());
    kit->end_cycle(told_ns + 40'000'000);
    EXPECT_TRUE(recorder.told == std::vector<std::vector<uint16_t>>{{}});
    EXPECT_FALSE(kit->admission_deadline().has_value());
    kit->set_on_admission_changed({});
}
// Two streams' graces that end apart: the timer at the first end closes that stream and arms the
// second end, where the second closes and the deadline is disarmed.
TEST(avb_entity_kit_admission, the_timer_at_one_grace_end_arms_the_next)
{
    using V = std::vector<uint16_t>;
    using std::chrono::seconds;
    constexpr auto grace = TalkerGate::GRACE;
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{seconds{1}}));
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 1);
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 2);
    kit->notify_listener_ready(talker_sid(kit, 1), true, ADMIT_T0);
    kit->notify_listener_ready(talker_sid(kit, 2), true, ADMIT_T0);
    AdmissionRecorder recorder;
    recorder.install(kit);
    kit->notify_listener_ready(talker_sid(kit, 2), false, ADMIT_T0 + seconds{2});
    kit->notify_listener_ready(talker_sid(kit, 1), false, ADMIT_T0 + seconds{3});
    EXPECT_TRUE(kit->admission_deadline() == (ADMIT_T0 + seconds{2} + grace));
    end_cycle_at(kit, 1, ADMIT_T0 + seconds{2} + grace);
    EXPECT_TRUE(recorder.told == std::vector<V>{V{1}});
    EXPECT_TRUE(kit->admission_deadline() == (ADMIT_T0 + seconds{3} + grace));
    end_cycle_at(kit, 2, ADMIT_T0 + seconds{3} + grace);
    EXPECT_TRUE((recorder.told == std::vector<V>{V{1}, V{}}));
    EXPECT_FALSE(kit->admission_deadline().has_value());
    kit->set_on_admission_changed({});
}

// An entity that forwards poll_timeout_ms() forwards end_cycle(), or its loop would wake at once
// from the admission deadline on: the runner calls end_cycle() only where it exists.
template <typename Entity>
concept EndsCycle = requires(Entity& entity) { entity.end_cycle(int64_t{}); };
static_assert(EndsCycle<AvbEntityAudioIO>);
static_assert(EndsCycle<AvbEntityToneGenerator>);

// An entity whose gate is stamped from an MSRP hook is told the reactor cycle's time by its loop
// (entity_reactor_clock): the kit's two entities forward it to the kit.
template <typename Entity>
concept ToldCycleTime = requires(Entity& entity) { entity.tell_cycle_time(int64_t{}, AvbEntityKit::RawTimePoint{}); };
static_assert(ToldCycleTime<AvbEntityAudioIO>);
static_assert(ToldCycleTime<AvbEntityToneGenerator>);

// The same loop tells the local real-time clock once, before the entity starts (entity_reactor_clock): the
// kit's two entities forward that too.
template <typename Entity>
concept ToldRealtime = requires(Entity& entity) { entity.tell_realtime(int64_t{}); };
static_assert(ToldRealtime<AvbEntityAudioIO>);
static_assert(ToldRealtime<AvbEntityToneGenerator>);

// With the gate off every talker stream transmits from the start: that is the set in force, so
// nothing is told until a stream leaves it, which none does.
TEST(avb_entity_kit_admission, a_kit_without_a_gate_admits_every_stream_and_tells_nothing)
{
    auto config = make_config(2, "classic");
    config.gate_talker_on_listener = false;
    KitUnderTest kit{std::move(config)};
    AdmissionRecorder recorder;
    recorder.install(kit);
    kit->notify_listener_ready(talker_sid(kit, 0), true, ADMIT_T0);
    EXPECT_EQ(kit->admitted_talker_streams(ADMIT_T0).size(), kit.talker_specs().size());
    EXPECT_TRUE(recorder.told.empty());
}

//
// Stream port
//

namespace {

/// The 802.1Q-tagged Ethernet header build_stream_frame writes ahead of each AVTPDU.
constexpr size_t TAGGED_HEADER_LENGTH = 18;
Eui48 const TEST_PORT_MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x01};

/// @p kit started at @p now on an in-process test port opened before the start: that port, or
/// nullptr when the start did not keep it.
auto start_on_test_port(KitUnderTest& kit, TimePoint const now) -> net::TestPortContext*
{
    EXPECT_TRUE(kit->stream_port().open_test({.hardware_address = TEST_PORT_MAC}).has_value());
    EXPECT_TRUE(kit.start(now));
    return kit->stream_port().test_port();
}

}  // namespace

// The host's port is the streams': the start keeps it, the talker's frames reach it tagged with
// the configured VLAN, and the stop closes it as it would one the kit opened.
// Milan v1.3 4.3.4, taken under either profile: the stream frames are spread unless stream.shaping says
// none, across one class interval per packet a wake sends, while a TX kick runs off the media tick to send
// them; a held frame reaches the wire at the kit's kick at its departure. When the media tick takes the
// kick back, nothing is held.
TEST(avb_entity_kit_stream_port, the_stream_frames_are_spread_under_either_profile_while_a_kick_runs)
{
    using RawTimePoint = TalkerStreams::RawTimePoint;
    auto const spread = [](std::string_view const profile, std::string_view const shaping, bool const kicker) {
        auto config = make_config(7, profile);
        config.stream_shaping = std::string{shaping};
        config.stream_tx_kicker = kicker;
        config.stream_tx_kick_in_rx_timer = false;
        KitUnderTest kit{config};
        EXPECT_TRUE(start_on_test_port(kit, TimePoint{std::chrono::seconds{1}}) != nullptr);
        bool const spreading = kit->talker().tx_spreading();
        EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
        return spreading;
    };
    EXPECT_TRUE(spread("milan13", "spread", true));
    EXPECT_TRUE(spread("classic", "spread", true));
    EXPECT_FALSE(spread("milan13", "none", true));
    EXPECT_TRUE(spread("classic", "anything else", true));  // warned, and spread
    EXPECT_FALSE(spread("milan13", "spread", false));       // no kick off the media tick: back to back
    // The library's own default leaves the frames be: a host written before spreading sends as it did.
    EXPECT_EQ(AvbEntityAudioIOConfig{}.stream_shaping, std::string{"none"});
    EXPECT_FALSE(spread("milan13", AvbEntityAudioIOConfig{}.stream_shaping, true));

    auto config = make_config(7, "classic");
    config.stream_shaping = "spread";
    config.stream_tx_kicker = true;
    config.packets_per_wake = 2;
    KitUnderTest kit{config};
    auto* const wire = start_on_test_port(kit, TimePoint{std::chrono::seconds{1}});
    auto* const slot = kit->talker().slot_of(StreamKind::aaf);
    EXPECT_TRUE((wire != nullptr) && (slot != nullptr));
    if ((wire == nullptr) || (slot == nullptr)) {
        return;
    }
    // Two class intervals, for the two AVTPDUs of a stream a wake sends.
    EXPECT_TRUE(kit->talker().tx_spreading_window() == (TalkerStreams::CLASS_A_INTERVAL * 2));
    RawTimePoint const wake{std::chrono::seconds{3}};
    kit->talker().tell_wake_time(wake);
    std::vector<float> const audio(size_t{slot->aaf_samples} * slot->spec.format.channels);
    kit->talker().transmit_aaf(*slot, kit->talker().presentation_for(0), slot->aaf_samples, audio);
    EXPECT_FALSE(wire->pop_tx().has_value());  // held
    (void)kit->kick_stream_tx(wake);
    EXPECT_TRUE(wire->pop_tx().has_value());
    // Each stream owes two AVTPDUs in a 250 us wake, and there is a spare: so many slots across it.
    auto const slots = static_cast<int64_t>((kit.talker_specs().size() * 2) + 1);
    auto const second = kit->talker().next_departure(0);
    EXPECT_EQ((second - wake).count(), 250'000 / slots);
    kit->kick_from_media_tick();
    EXPECT_FALSE(kit->talker().tx_spreading());
    EXPECT_TRUE(kit->talker().tx_spreading_window() == statusbar::realtime::Nanoseconds{0});
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
}

TEST(avb_entity_kit_stream_port, a_port_opened_before_the_start_carries_the_talkers_frames)
{
    KitUnderTest kit{make_config(7, "classic")};
    auto* const wire = start_on_test_port(kit, TimePoint{std::chrono::seconds{1}});
    EXPECT_TRUE(wire != nullptr);
    EXPECT_EQ(kit->stream_port().generation(), 1U);  // not opened again
    auto* const slot = kit->talker().slot_of(StreamKind::aaf);
    EXPECT_TRUE(slot != nullptr);
    if ((wire == nullptr) || (slot == nullptr)) {
        return;
    }
    std::vector<float> const audio(size_t{slot->aaf_samples} * slot->spec.format.channels);
    kit->talker().transmit_aaf(*slot, kit->talker().presentation_for(0), slot->aaf_samples, audio);
    auto const sent = wire->pop_tx();
    EXPECT_TRUE(sent.has_value());
    if (sent.has_value()) {
        std::array<uint8_t, TAGGED_HEADER_LENGTH> header{};
        EXPECT_EQ(build_stream_frame(header, slot->dest_mac, TEST_PORT_MAC, 7, 3, {}), TAGGED_HEADER_LENGTH);
        EXPECT_TRUE(std::ranges::equal(std::span<uint8_t const>{sent->frame}.first(TAGGED_HEADER_LENGTH), header));
        EXPECT_TRUE(avtp::aaf_parse_header(std::span<uint8_t const>{sent->frame}.subspan(TAGGED_HEADER_LENGTH)).has_value());
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
    EXPECT_FALSE(kit->stream_port().valid());
}

//
// AVTP tu on the wire - IEEE 1722-2016 Clause 4.4.4.7, Milan v1.3 Section 4.3.5.2
//

namespace {

/// The tu and mr of one AVTPDU captured on the wire.
struct StreamBits
{
    bool tu{false};
    bool mr{false};

    auto operator==(StreamBits const&) const -> bool = default;
};

/// The tu and mr of the AVTPDU in captured @p frame of a @p kind stream; nullopt when it holds none.
auto bits_of(StreamKind const kind, std::span<uint8_t const> const frame) -> std::optional<StreamBits>
{
    auto const pdu = frame.size() > TAGGED_HEADER_LENGTH ? frame.subspan(TAGGED_HEADER_LENGTH) : std::span<uint8_t const>{};
    switch (kind) {
        case StreamKind::am824: {
            auto const p = avtp::am824_parse_header(pdu);
            return p ? std::optional{StreamBits{.tu = p->stream_header.tu(), .mr = p->stream_header.mr()}} : std::nullopt;
        }
        case StreamKind::aaf: {
            auto const p = avtp::aaf_parse_header(pdu);
            return p ? std::optional{StreamBits{.tu = p->tu(), .mr = p->mr()}} : std::nullopt;
        }
        case StreamKind::crf: {
            auto const p = avtp::crf_parse_header(pdu);
            return p ? std::optional{StreamBits{.tu = p->tu(), .mr = p->mr()}} : std::nullopt;
        }
        case StreamKind::other:
        default:
            return std::nullopt;
    }
}

/// One AVTPDU of @p slot, sent as the media thread sends one of its kind.
void transmit_one(TalkerStreams& talker, TalkerStreamSlot& slot)
{
    constexpr uint32_t AM824_SAMPLES = 6;
    std::vector<float> const audio(size_t{avtp::Am824Pdu::MAX_SAMPLES_PER_PACKET} * slot.spec.format.channels);
    switch (slot.spec.format.kind) {
        case StreamKind::am824:
            talker.transmit_am824(slot, talker.presentation_for(0), AM824_SAMPLES, audio);
            return;
        case StreamKind::aaf:
            talker.transmit_aaf(slot, talker.presentation_for(0), slot.aaf_samples, audio);
            return;
        case StreamKind::crf:
            talker.transmit_crf(slot, 0);
            return;
        case StreamKind::other:
        default:
            return;
    }
}

using RawTimePoint = TalkerStreams::RawTimePoint;

/// The tu and mr of @p count AVTPDUs the kit's @p kind output sends in a media wake at RAW
/// instant @p wake, as captured on @p wire. The kit is asked about the stream first, as an
/// entity asks it each wake, which tells the talker the wake's instant.
auto send(KitUnderTest& kit, net::TestPortContext& wire, StreamKind const kind, size_t const count, RawTimePoint const wake)
    -> std::vector<StreamBits>
{
    std::vector<StreamBits> captured;
    auto* const slot = kit->talker().slot_of(kind);
    for (size_t i = 0; (slot != nullptr) && (i < count); ++i) {
        (void)kit->talker_should_transmit(slot->spec.index, wake);
        transmit_one(kit->talker(), *slot);
        auto const frame = wire.pop_tx();
        auto const bits = frame ? bits_of(kind, frame->frame) : std::nullopt;
        if (bits.has_value()) {
            captured.push_back(*bits);
        }
    }
    return captured;
}

/// @p count AVTPDUs of one tu and one mr.
auto all(size_t const count, bool const tu, bool const mr) -> std::vector<StreamBits>
{
    return std::vector<StreamBits>(count, StreamBits{.tu = tu, .mr = mr});
}

/// The talker's three kinds of stream, each the tone model's STREAM_OUTPUT of its kind.
constexpr std::array<StreamKind, 3> ALL_KINDS{StreamKind::am824, StreamKind::aaf, StreamKind::crf};

/// The tone kit started on a test port, its media clock anchored at a told gPTP instant (CRF needs one).
auto start_streaming(KitUnderTest& kit, TimePoint const now) -> net::TestPortContext*
{
    auto* const wire = start_on_test_port(kit, now);
    (void)kit.media_clock().advance(1'000'000'000, 1.0, 6);
    return wire;
}

/// GET_COUNTERS of the kit's STREAM_OUTPUT of @p kind, as a controller reads them.
auto output_counters(KitUnderTest& kit, StreamKind const kind) -> atdecc::aem::AemCountersPayload
{
    auto const* const slot = kit->talker().slot_of(kind);
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_GET_COUNTERS, atdecc::aem::AemGetCountersCommandPayload::LENGTH);
    header.controller_entity_id = RATE_CONTROLLER_A;
    atdecc::aem::AemGetCountersCommandPayload const asked{
        .descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT,
        .descriptor_index = slot != nullptr ? slot->spec.index : uint16_t{0xFFFF}};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const result = kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    EXPECT_EQ(result.status, atdecc::AEM_STATUS_SUCCESS);
    atdecc::aem::AemCountersPayload counters{};
    span_load(counters, std::span<uint8_t const>{out}.first(atdecc::aem::AemCountersPayload::LENGTH));
    return counters;
}

/// What GET_COUNTERS answers for the kit's @p kind output at @p bit (IEEE 1722.1-2021 Table 7-158).
auto output_counter(KitUnderTest& kit, StreamKind const kind, unsigned const bit) -> uint32_t
{
    return output_counters(kit, kind).counters.at(bit).get();
}

/// The RAW instant of the reactor cycle an Announce arrives in, as the loop tells the kit it.
constexpr RawTimePoint CYCLE{std::chrono::seconds{500}};
/// The gPTP handler's time of that Announce.
constexpr int64_t ANNOUNCE_NS = 2'000'000'000;
/// A media wake @p after the cycle the Announce arrived in.
constexpr auto wake_after(std::chrono::nanoseconds const after) -> RawTimePoint
{
    return CYCLE + after;
}
constexpr auto WINDOW = std::chrono::nanoseconds{TalkerStreams::TU_AFTER_GM_CHANGE_NS};

/// A grandmaster announced to @p kit in the reactor cycle at CYCLE, as the loop tells it; its handler.
auto announce_grandmaster(KitUnderTest& kit) -> nanoavb::GptpAnnounceHandler&
{
    auto& announces = kit->host().net_handlers()->gptp_handler();
    gptp::AnnounceMessage announce{};
    announce.init(1);
    announce.grandmaster_identity = gptp::ClockIdentity{Eui64{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55}};
    kit->tell_cycle_time(ANNOUNCE_NS, CYCLE);
    announces.observe_announce(ANNOUNCE_NS, announce);
    return announces;
}

}  // namespace

namespace {

/// Each (stream, open) the kit's gate hook is told.
struct GateRecorder
{
    std::vector<std::pair<uint16_t, bool>> told{};

    void install(KitUnderTest& kit)
    {
        kit->set_on_talker_gate_changed([this](uint16_t const idx, bool const open) { told.emplace_back(idx, open); });
    }
};

/// A controller's START_STREAMING or STOP_STREAMING (@p command) for STREAM_OUTPUT @p index: the status.
auto output_streaming_command(KitUnderTest& kit, uint16_t const command, uint16_t const index) -> uint8_t
{
    atdecc::AemDu header{};
    header.init_command(command, atdecc::aem::AemStreamingPayload::LENGTH);
    header.controller_entity_id = Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77};
    atdecc::aem::AemStreamingPayload payload{};
    payload.descriptor_type = atdecc::aem::DESCRIPTOR_STREAM_OUTPUT;
    payload.descriptor_index = index;
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return kit->host().components().aem_handler.handle_command(header, make_const_span(payload), out).status;
}

}  // namespace

// A start knows no grandmaster: every AVTPDU of each kind carries tu, and does again once the
// grandmaster announced is lost; TIMESTAMP_UNCERTAIN counts each of them.
TEST(avb_entity_kit_tu, every_kind_of_avtpdu_carries_tu_while_no_grandmaster_is_in_force)
{
    KitUnderTest kit{make_config(2, "classic")};
    auto* const wire = start_streaming(kit, TimePoint{std::chrono::seconds{1}});
    EXPECT_TRUE(wire != nullptr);
    if (wire == nullptr) {
        return;
    }
    for (auto const kind : ALL_KINDS) {
        EXPECT_TRUE(send(kit, *wire, kind, 3, wake_after(std::chrono::seconds{1})) == all(3, true, false));
    }

    auto& announces = announce_grandmaster(kit);
    announces.tick(ANNOUNCE_NS + announces.announce_receipt_timeout_ns() + 1);  // the Announces stopped
    EXPECT_FALSE(announces.has_grandmaster());
    for (auto const kind : ALL_KINDS) {
        EXPECT_TRUE(send(kit, *wire, kind, 2, wake_after(std::chrono::seconds{10})) == all(2, true, false));
        EXPECT_EQ(output_counter(kit, kind, stream_output_timestamp_uncertain_bit), 5U);
        EXPECT_EQ(output_counter(kit, kind, stream_output_frames_tx_bit), 5U);
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{3}}));
}
// Milan v1.3 Annex B.1.1: an Announce opens the 0.25 s window at the reactor cycle it arrives in;
// every AVTPDU of a wake inside it carries tu, none of a wake at its end or past it.
TEST(avb_entity_kit_tu, every_kind_of_avtpdu_carries_tu_inside_the_window_after_an_announce_and_not_past_it)
{
    using std::chrono::nanoseconds;
    KitUnderTest kit{make_config(2, "classic")};
    auto* const wire = start_streaming(kit, TimePoint{std::chrono::seconds{1}});
    EXPECT_TRUE(wire != nullptr);
    if (wire == nullptr) {
        return;
    }
    (void)announce_grandmaster(kit);
    for (auto const kind : ALL_KINDS) {
        EXPECT_TRUE(send(kit, *wire, kind, 1, wake_after(nanoseconds{0})) == all(1, true, false));
        EXPECT_TRUE(send(kit, *wire, kind, 1, wake_after(WINDOW - nanoseconds{1})) == all(1, true, false));
        EXPECT_TRUE(send(kit, *wire, kind, 1, wake_after(WINDOW)) == all(1, false, false));
        EXPECT_TRUE(send(kit, *wire, kind, 2, wake_after(std::chrono::seconds{1})) == all(2, false, false));
        EXPECT_EQ(output_counter(kit, kind, stream_output_timestamp_uncertain_bit), 2U);
        EXPECT_EQ(output_counter(kit, kind, stream_output_frames_tx_bit), 5U);
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}

//
// AVTP mr on the wire - IEEE 1722-2016 Clauses 4.4.4.3, 10.4.3
//

namespace {

/// The mr of each AVTPDU in @p captured.
auto mrs(std::vector<StreamBits> const& captured) -> std::vector<bool>
{
    std::vector<bool> out;
    std::ranges::transform(captured, std::back_inserter(out), [](StreamBits const& b) { return b.mr; });
    return out;
}

/// The mr of @p count AVTPDUs the kit's @p kind output sends in a wake past the tu window, as
/// captured on @p wire.
auto send_mr(KitUnderTest& kit, net::TestPortContext& wire, StreamKind const kind, size_t const count) -> std::vector<bool>
{
    return mrs(send(kit, wire, kind, count, wake_after(std::chrono::seconds{1})));
}

/// Runs of mr: each (count, value) in turn.
auto runs(std::initializer_list<std::pair<size_t, bool>> const parts) -> std::vector<bool>
{
    std::vector<bool> out;
    for (auto const& [count, value] : parts) {
        out.insert(out.end(), count, value);
    }
    return out;
}

/// The toggles of mr from one AVTPDU to the next in @p sent: what MEDIA_RESET counts of them.
auto toggles(std::vector<bool> const& sent) -> uint32_t
{
    uint32_t count = 0;
    for (size_t i = 1; i < sent.size(); ++i) {
        count += sent[i] != sent[i - 1] ? 1U : 0U;
    }
    return count;
}

constexpr size_t HOLD = TalkerStreams::MR_HOLD_PDUS;

/// The tone kit started on a test port with a grandmaster announced, so the AVTPDUs send_mr()
/// sends carry tu clear and a frame's bits are its mr alone.
auto start_certain(KitUnderTest& kit, TimePoint const now) -> net::TestPortContext*
{
    auto* const wire = start_streaming(kit, now);
    (void)announce_grandmaster(kit);
    return wire;
}

/// SET_CLOCK_SOURCE of clock domain 0 to @p source, as a controller asks it; the status answered.
auto set_clock_source(KitUnderTest& kit, uint16_t const source) -> uint8_t
{
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_SET_CLOCK_SOURCE, atdecc::aem::AemClockSourcePayload::LENGTH);
    header.controller_entity_id = RATE_CONTROLLER_A;
    atdecc::aem::AemClockSourcePayload const asked{
        .descriptor_type = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN, .descriptor_index = 0, .clock_source_index = source};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    return kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out).status;
}

}  // namespace

// A restart toggles mr on the next AVTPDU, which keeps it for eight; one asked inside the hold
// toggles it back on the first after. MEDIA_RESET counts the toggles the frames carry.
TEST(avb_entity_kit_mr, a_media_clock_restart_toggles_mr_on_the_wire_and_holds_it_for_eight_avtpdus)
{
    KitUnderTest kit{make_config(2, "classic")};
    auto* const wire = start_certain(kit, TimePoint{std::chrono::seconds{1}});
    EXPECT_TRUE(wire != nullptr);
    if (wire == nullptr) {
        return;
    }
    for (auto const kind : ALL_KINDS) {
        auto const index = kit->talker().slot_of(kind)->spec.index;
        auto sent = send_mr(kit, *wire, kind, 2);
        EXPECT_TRUE(kit->talker().toggle_media_clock_restart(index).has_value());
        auto const first = send_mr(kit, *wire, kind, 1);
        EXPECT_TRUE(kit->talker().toggle_media_clock_restart(index).has_value());
        auto const rest = send_mr(kit, *wire, kind, HOLD - 1 + HOLD + 1);
        sent.insert(sent.end(), first.begin(), first.end());
        sent.insert(sent.end(), rest.begin(), rest.end());
        EXPECT_TRUE(sent == runs({{2, false}, {HOLD, true}, {HOLD + 1, false}}));
        EXPECT_EQ(output_counter(kit, kind, stream_output_media_reset_bit), toggles(sent));
        EXPECT_EQ(output_counter(kit, kind, stream_output_frames_tx_bit), sent.size());
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}
// The media clock re-anchored on a gPTP timeline stepped seconds ahead restarts every stream it
// times: each kind's next AVTPDU toggles mr and holds it. One that keeps time toggles nothing.
TEST(avb_entity_kit_mr, a_stepped_re_anchor_toggles_mr_on_every_kind_of_avtpdu)
{
    KitUnderTest kit{make_config(2, "classic")};
    auto* const wire = start_certain(kit, TimePoint{std::chrono::seconds{1}});
    EXPECT_TRUE(wire != nullptr);
    if (wire == nullptr) {
        return;
    }
    for (auto const kind : ALL_KINDS) {
        EXPECT_TRUE(send_mr(kit, *wire, kind, 1) == runs({{1, false}}));  // the first AVTPDU knows the clock's steps
    }
    (void)kit.media_clock().advance(1'000'125'000, 1.0, 6);  // on time
    for (auto const kind : ALL_KINDS) {
        EXPECT_TRUE(send_mr(kit, *wire, kind, 1) == runs({{1, false}}));
    }
    (void)kit.media_clock().advance(9'000'000'000, 1.0, 6);
    EXPECT_EQ(kit.media_clock().step_count(), 1U);
    for (auto const kind : ALL_KINDS) {
        EXPECT_TRUE(send_mr(kit, *wire, kind, HOLD) == runs({{HOLD, true}}));
        EXPECT_EQ(output_counter(kit, kind, stream_output_media_reset_bit), 1U);
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}
// SET_CLOCK_SOURCE to another source of clock domain 0 restarts the media clock of the domain's
// outputs: mr toggles on each kind's next AVTPDU. The source in force named again restarts nothing.
TEST(avb_entity_kit_mr, another_clock_source_toggles_mr_on_every_kind_of_avtpdu_and_the_same_one_does_not)
{
    KitUnderTest kit{make_config(2, "classic")};
    auto* const wire = start_certain(kit, TimePoint{std::chrono::seconds{1}});
    EXPECT_TRUE(wire != nullptr);
    if (wire == nullptr) {
        return;
    }
    for (auto const kind : ALL_KINDS) {
        EXPECT_TRUE(send_mr(kit, *wire, kind, 2) == runs({{2, false}}));
    }
    EXPECT_EQ(set_clock_source(kit, 1), atdecc::AEM_STATUS_SUCCESS);
    for (auto const kind : ALL_KINDS) {
        EXPECT_TRUE(send_mr(kit, *wire, kind, HOLD) == runs({{HOLD, true}}));
    }
    EXPECT_EQ(set_clock_source(kit, 1), atdecc::AEM_STATUS_SUCCESS);
    for (auto const kind : ALL_KINDS) {
        EXPECT_TRUE(send_mr(kit, *wire, kind, 2) == runs({{2, true}}));
        EXPECT_EQ(output_counter(kit, kind, stream_output_media_reset_bit), 1U);
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}
// An accepted SET_SAMPLING_RATE re-times the AAF output, whose next AVTPDU toggles mr; the CRF
// output it does not move, and a rate the data plane refuses, toggle nothing.
TEST(avb_entity_kit_mr, an_accepted_sampling_rate_toggles_mr_on_the_retimed_output_alone)
{
    KitUnderTest kit{make_rates_config("classic")};
    auto* const wire = start_certain(kit, TimePoint{std::chrono::seconds{1}});
    EXPECT_TRUE(wire != nullptr);
    if (wire == nullptr) {
        return;
    }
    RateControllers controllers{kit};  // after the start, which gives the AEM handler its socket
    UnitRateRecorder data_plane;
    data_plane.install(kit);
    EXPECT_TRUE(send_mr(kit, *wire, StreamKind::aaf, 2) == runs({{2, false}}));
    data_plane.answer = atdecc::AEM_STATUS_STREAM_IS_RUNNING;
    EXPECT_EQ(controllers.set_rate(96'000), atdecc::AEM_STATUS_STREAM_IS_RUNNING);
    EXPECT_TRUE(send_mr(kit, *wire, StreamKind::aaf, 2) == runs({{2, false}}));
    data_plane.answer = atdecc::AEM_STATUS_SUCCESS;
    EXPECT_EQ(controllers.set_rate(96'000), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(send_mr(kit, *wire, StreamKind::aaf, HOLD) == runs({{HOLD, true}}));
    EXPECT_TRUE(send_mr(kit, *wire, StreamKind::crf, 2) == runs({{2, false}}));
    EXPECT_EQ(output_counter(kit, StreamKind::aaf, stream_output_media_reset_bit), 1U);
    EXPECT_EQ(output_counter(kit, StreamKind::crf, stream_output_media_reset_bit), 0U);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
}
// A stop ends the streams: the next start's first AVTPDUs carry mr clear, whatever the last run
// sent or asked, and MEDIA_RESET counts no toggle at the reopen.
TEST(avb_entity_kit_mr, a_stream_reopened_after_a_stop_starts_with_mr_clear)
{
    KitUnderTest kit{make_config(2, "classic")};
    auto* wire = start_certain(kit, TimePoint{std::chrono::seconds{1}});
    EXPECT_TRUE(wire != nullptr);
    if (wire == nullptr) {
        return;
    }
    for (auto const kind : ALL_KINDS) {
        auto const index = kit->talker().slot_of(kind)->spec.index;
        EXPECT_TRUE(kit->talker().toggle_media_clock_restart(index).has_value());
        EXPECT_TRUE(send_mr(kit, *wire, kind, 3) == runs({{3, true}}));
        EXPECT_TRUE(kit->talker().toggle_media_clock_restart(index).has_value());  // inside the hold: owed at the stop
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));

    wire = start_certain(kit, TimePoint{std::chrono::seconds{3}});
    EXPECT_TRUE(wire != nullptr);
    if (wire == nullptr) {
        return;
    }
    for (auto const kind : ALL_KINDS) {
        EXPECT_TRUE(send_mr(kit, *wire, kind, HOLD + 1) == runs({{HOLD + 1, false}}));
        EXPECT_EQ(output_counter(kit, kind, stream_output_media_reset_bit), 0U);
        EXPECT_EQ(output_counter(kit, kind, stream_output_frames_tx_bit), 3U + HOLD + 1);
    }
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{4}}));
}
// A classic stream streams while it is admitted and not stopped: the hook is told each edge the media
// thread's transmit_if_due() finds, STOP_STREAMING's included, which leaves the admitted set as it is.
TEST(avb_entity_kit_talker_gate, the_hook_follows_admission_and_stop_streaming)
{
    using G = std::vector<std::pair<uint16_t, bool>>;
    KitUnderTest kit{make_config(2, "classic")};
    GateRecorder recorder;
    recorder.install(kit);
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(recorder.told.empty());  // nothing admitted yet
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 1);
    kit->notify_listener_ready(talker_sid(kit, 1), true, ADMIT_T0);
    EXPECT_TRUE((recorder.told == G{{1, true}}));
    EXPECT_TRUE(kit->talker_gate_open(1));

    EXPECT_EQ(output_streaming_command(kit, atdecc::AEM_COMMAND_STOP_STREAMING, 1), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE((recorder.told == G{{1, true}, {1, false}}));
    EXPECT_TRUE(kit->admitted_talker_streams(ADMIT_T0) == AvbEntityKit::AdmittedStreams{1});  // the slot stops, not the gate
    EXPECT_EQ(output_streaming_command(kit, atdecc::AEM_COMMAND_STOP_STREAMING, 1), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_EQ(recorder.told.size(), size_t{2});  // stopped again: no change
    EXPECT_EQ(output_streaming_command(kit, atdecc::AEM_COMMAND_START_STREAMING, 1), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE((recorder.told == G{{1, true}, {1, false}, {1, true}}));
    kit->set_on_talker_gate_changed({});
}
// A grace that runs out with no event closes the gate at the admission deadline, and stop() closes
// every gate still open; a later install replaces the earlier hook.
TEST(avb_entity_kit_talker_gate, the_deadline_and_stop_close_the_gate)
{
    using G = std::vector<std::pair<uint16_t, bool>>;
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 1);
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 2);
    kit->notify_listener_ready(talker_sid(kit, 1), true, ADMIT_T0);
    kit->notify_listener_ready(talker_sid(kit, 2), true, ADMIT_T0);
    GateRecorder first;
    first.install(kit);
    EXPECT_TRUE(first.told.empty());  // the gates in force at install are not told
    EXPECT_TRUE(kit->talker_gate_open(1) && kit->talker_gate_open(2));

    kit->notify_listener_ready(talker_sid(kit, 1), false, ADMIT_T0 + std::chrono::seconds{1});
    EXPECT_TRUE(first.told.empty());  // within the grace
    end_cycle_at(kit, 1, ADMIT_T0 + std::chrono::seconds{1} + TalkerGate::GRACE);
    EXPECT_TRUE((first.told == G{{1, false}}));

    GateRecorder second;
    second.install(kit);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
    EXPECT_TRUE((second.told == G{{2, false}}));
    EXPECT_EQ(first.told.size(), size_t{1});
    EXPECT_FALSE(kit->talker_gate_open(2));
    kit->set_on_talker_gate_changed({});
}
// With the gate off every talker stream streams from start() to stop(): start() tells each one open,
// stop() each one closed.
TEST(avb_entity_kit_talker_gate, a_kit_without_a_gate_opens_every_stream_at_start_and_closes_it_at_stop)
{
    auto config = make_config(2, "classic");
    config.gate_talker_on_listener = false;
    KitUnderTest kit{std::move(config)};
    GateRecorder recorder;
    recorder.install(kit);
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    std::vector<std::pair<uint16_t, bool>> opened;
    std::vector<std::pair<uint16_t, bool>> closed;
    for (auto const& spec : kit.talker_specs()) {
        opened.emplace_back(spec.index, true);
        closed.emplace_back(spec.index, false);
    }
    EXPECT_TRUE(recorder.told == opened);
    EXPECT_TRUE(kit.stop(TimePoint{std::chrono::seconds{2}}));
    opened.insert(opened.end(), closed.begin(), closed.end());
    EXPECT_TRUE(recorder.told == opened);
    kit->set_on_talker_gate_changed({});
}

// IEEE 1722-2025 B.3.6.1: the address draw is seeded from the station's MAC address plus its local real-time
// clock. The kit reads no clock: the seed of its MAAP set-up is made of the instant its loop told it.
TEST(avb_entity_kit_maap, the_maap_seed_is_made_of_the_real_time_clock_the_kit_was_told)
{
    constexpr int64_t TOLD = 1'795'000'000'000'000'000;
    auto seed_of_a_kit_told = [](std::optional<int64_t> const realtime_ns) {
        auto config = make_config(2, "classic");
        config.stream_address_mode = "maap";
        KitUnderTest kit{std::move(config)};
        if (realtime_ns.has_value()) {
            kit->tell_realtime(*realtime_ns);
        }
        HeldMaapPort port;
        port.open(kit->maap());
        EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
        return kit->maap().seed();
    };
    uint64_t const first = seed_of_a_kit_told(TOLD);
    EXPECT_NE(first, uint64_t{0});
    EXPECT_EQ(seed_of_a_kit_told(TOLD), first);                            // the same instant: the same seed
    EXPECT_EQ(seed_of_a_kit_told(TOLD + 12345) - first, uint64_t{12345});  // the instant is in the sum
    EXPECT_EQ(seed_of_a_kit_told(std::nullopt), uint64_t{0});              // told none: the MAC address alone
}

// A set-up in "static" address mode makes no seed, told or not.
TEST(avb_entity_kit_maap, a_kit_with_static_addresses_makes_no_maap_seed)
{
    auto config = make_config(2, "classic");
    config.stream_address_mode = "static";
    KitUnderTest kit{std::move(config)};
    kit->tell_realtime(1'795'000'000'000'000'000);
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_EQ(kit->maap().seed(), uint64_t{0});
}

// IEEE 1722.1-2021 8.2.2: the listener waits 2000 ms for a CONNECT_TX_RESPONSE because the talker may first have to
// acquire its address by MAAP. While the block is not defended, the kit's IEEE talker holds the command; once it is,
// the command is answered with the MAAP address, never with the static one it held before.
TEST(avb_entity_kit_maap, a_connect_tx_waits_for_the_maap_block_and_gets_its_address)
{
    constexpr int64_t SEC = 1'000'000'000;
    auto config = make_config(2, "classic");
    config.stream_address_mode = "maap";
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto& talker = kit->host().components().acmp_talker;
    uint16_t const idx = kit.talker_specs().front().index;
    port.defend(SEC);
    port.handler->release(20 * SEC);  // the block is gone: the addresses are not the kit's to hand out
    EXPECT_FALSE(kit->maap().ready());

    atdecc::AcmpCommandResponse cmd{};
    cmd.set_message_type(atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND);
    cmd.talker_entity_id = talker.entity_id();
    cmd.talker_unique_id = idx;
    cmd.listener_entity_id = Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07};
    TimePoint const asked{std::chrono::seconds{21}};
    EXPECT_TRUE(talker.receive_command(cmd, asked));
    EXPECT_EQ(talker.held_connects(), size_t{1});
    EXPECT_EQ(talker.connection_count(idx), size_t{0});

    port.defend(30 * SEC);
    EXPECT_TRUE(port.handler->is_acquired());
    EXPECT_TRUE(kit->maap().ready());
    talker.tick(asked + std::chrono::milliseconds{100});  // the block defended inside the wait
    EXPECT_EQ(talker.held_connects(), size_t{0});
    EXPECT_EQ(talker.connection_count(idx), size_t{1});
    auto const* stream = talker.get_stream(idx);
    EXPECT_TRUE((stream != nullptr) && ((stream->stream_dest_mac.to_uint64() >> 16U) == 0x91E0F000ULL));
}

// IEEE 1722-2025 Annex B.3: in "maap" address mode a stream streams only while its block is defended. The
// gate closes when the block is lost and opens when it is defended again, as the media thread finds it.
TEST(avb_entity_kit_talker_gate, the_gate_follows_the_maap_block)
{
    constexpr int64_t SEC = 1'000'000'000;
    auto config = make_config(2, "classic");
    config.gate_talker_on_listener = false;
    config.stream_address_mode = "maap";
    KitUnderTest kit{std::move(config)};
    HeldMaapPort port;
    port.open(kit->maap());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    std::vector<std::pair<uint16_t, bool>> closed;
    std::vector<std::pair<uint16_t, bool>> opened;
    for (auto const& spec : kit.talker_specs()) {
        closed.emplace_back(spec.index, false);
        opened.emplace_back(spec.index, true);
    }
    uint16_t const idx = kit.talker_specs().front().index;
    auto agree = [&kit, idx] { return kit->talker_gate_open(idx) == kit->talker_should_transmit(idx, ADMIT_T0); };
    EXPECT_FALSE(kit->talker_gate_open(idx));  // no block defended yet
    EXPECT_TRUE(agree());
    GateRecorder recorder;
    recorder.install(kit);

    port.defend(SEC);
    EXPECT_TRUE(recorder.told == opened);
    EXPECT_TRUE(kit->talker_gate_open(idx));
    EXPECT_TRUE(agree());
    port.handler->release(20 * SEC);
    auto told = opened;
    told.insert(told.end(), closed.begin(), closed.end());
    EXPECT_TRUE(recorder.told == told);
    EXPECT_FALSE(kit->talker_gate_open(idx));
    EXPECT_TRUE(agree());
    port.defend(30 * SEC);
    told.insert(told.end(), opened.begin(), opened.end());
    EXPECT_TRUE(recorder.told == told);
    EXPECT_TRUE(kit->talker_gate_open(idx));
    EXPECT_TRUE(agree());
    kit->set_on_talker_gate_changed({});
}

// atdecc.acquire_shared: the kit hands the configured mode to the AEM handler; under the Milan
// profile an ACQUIRE_ENTITY is refused whatever the mode (Milan v1.3 5.4.2.1).
TEST(avb_entity_kit_acquire, the_configured_acquire_mode_reaches_the_handler_and_milan_grants_none)
{
    using AcquireMode = nanoavb::AemCommandHandler::AcquireMode;
    KitUnderTest by_default{make_config(2, "classic")};
    EXPECT_TRUE(by_default->host().components().aem_handler.acquire_mode() == AcquireMode::exclusive);

    auto shared_config = make_config(2, "classic");
    shared_config.acquire_shared = true;
    KitUnderTest shared{std::move(shared_config)};
    EXPECT_TRUE(shared->host().components().aem_handler.acquire_mode() == AcquireMode::shared);

    auto milan_config = make_config(2, "milan13", true);
    milan_config.acquire_shared = true;
    KitUnderTest milan{std::move(milan_config)};
    atdecc::AemDu header{};
    header.init_command(atdecc::AEM_COMMAND_ACQUIRE_ENTITY, atdecc::aem::AemAcquireEntityPayload::LENGTH);
    header.controller_entity_id = RATE_CONTROLLER_A;
    atdecc::aem::AemAcquireEntityPayload const asked{};
    std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
    auto const answered = milan->host().components().aem_handler.handle_command(header, make_const_span(asked), out);
    EXPECT_EQ(answered.status, atdecc::AEM_STATUS_NOT_SUPPORTED);
}

// atdecc.profile = "milan13-shared-acquire": the Milan profile in everything, with every ACQUIRE_ENTITY
// granted where Milan v1.3 5.4.2.1 has none answered SUCCESS: a second controller's too, which classic
// does not grant over the first's. A Milan model with no profile named, and "milan13" named, grant none.
TEST(avb_entity_kit_acquire, the_milan13_shared_acquire_profile_is_milan13_with_an_acquisition_granted)
{
    using Profile = nanoavb::AemCommandHandler::Profile;
    auto const acquire_status = [](KitUnderTest& kit, ieee::Eui64 const& controller = RATE_CONTROLLER_A) {
        atdecc::AemDu header{};
        header.init_command(atdecc::AEM_COMMAND_ACQUIRE_ENTITY, atdecc::aem::AemAcquireEntityPayload::LENGTH);
        header.controller_entity_id = controller;
        atdecc::aem::AemAcquireEntityPayload const asked{};
        std::array<uint8_t, nanoavb::MAX_AEM_RESPONSE_SIZE> out{};
        return kit->host().components().aem_handler.handle_command(header, make_const_span(asked), out).status;
    };
    KitUnderTest variant{make_config(2, "milan13-shared-acquire")};
    auto& aem = variant->host().components().aem_handler;
    EXPECT_TRUE(aem.profile() == Profile::milan13);
    EXPECT_TRUE(aem.milan_acquire());
    EXPECT_TRUE(variant->host().components().acmp_is_milan());
    EXPECT_EQ(acquire_status(variant), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(aem.is_acquired());
    EXPECT_EQ(acquire_status(variant, RATE_CONTROLLER_B), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(aem.acquiring_controller() == RATE_CONTROLLER_B);

    KitUnderTest named{make_config(2, "milan13")};
    EXPECT_FALSE(named->host().components().aem_handler.milan_acquire());
    EXPECT_EQ(acquire_status(named), atdecc::AEM_STATUS_NOT_SUPPORTED);
    KitUnderTest by_model{make_config(2, "", true)};
    EXPECT_TRUE(by_model->host().components().aem_handler.profile() == Profile::milan13);
    EXPECT_EQ(acquire_status(by_model), atdecc::AEM_STATUS_NOT_SUPPORTED);
    KitUnderTest classic{make_config(2, "classic")};
    EXPECT_FALSE(classic->host().components().aem_handler.milan_acquire());
    EXPECT_EQ(acquire_status(classic), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_NE(acquire_status(classic, RATE_CONTROLLER_B), atdecc::AEM_STATUS_SUCCESS);
}

//
// The kit's CRF media clock recovery and the host's CRF consumers
//

namespace {

/// The tone AAF model (examples/tone-aaf.json) with its CRF STREAM_INPUT 0 three times over, and its
/// INPUT_STREAM CLOCK_SOURCE 1 located at STREAM_INPUT @p located.
auto crf_inputs_blob(uint16_t const located) -> std::vector<uint8_t>
{
    auto const base = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_tone_aaf.bin");
    auto const storage = atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{base});
    auto source = *load_descriptor<atdecc::aem::DescriptorClockSource>(*storage, 0, atdecc::aem::DESCRIPTOR_CLOCK_SOURCE, 1);
    source.clock_source_location_index = located;
    nanoavb::AemBlobWriter w;
    for (uint16_t type = 0; type <= atdecc::aem::DESCRIPTOR_CONTROL_BLOCK; ++type) {
        for (uint16_t index = 0; storage->get_descriptor(0, type, index).has_value(); ++index) {
            bool const relocated = (type == atdecc::aem::DESCRIPTOR_CLOCK_SOURCE) && (index == 1);
            w.add(0, type, index, relocated ? make_const_span(source) : *storage->get_descriptor(0, type, index));
        }
    }
    for (uint16_t const index : {uint16_t{1}, uint16_t{2}}) {
        w.add(0, atdecc::aem::DESCRIPTOR_STREAM_INPUT, index, *storage->get_descriptor(0, atdecc::aem::DESCRIPTOR_STREAM_INPUT, 0));
    }
    return w.write();
}

/// A classic entity's configuration over crf_inputs_blob(@p located).
auto crf_inputs_config(uint16_t const located = 1) -> AvbEntityAudioIOConfig
{
    auto config = make_config(2, "classic");
    config.descriptor_storage_blob = crf_inputs_blob(located);
    return config;
}

/// STREAM_INPUT @p slot's clock timestamp consumer told of event @p index at @p event_ns, received at
/// @p received_ns, as the RX path tells it.
void tell_clock(ListenerStreamSlot& slot, int64_t const event_ns, uint32_t const index, int64_t const received_ns)
{
    slot.on_clock(StreamClockTimestamp{
        .event = realtime::GptpClock0::from_ns(event_ns),
        .received = realtime::GptpClock0::from_ns(received_ns),
        .index = index,
        .source = 1});
}

/// Hand STREAM_INPUT @p index's consumer of CRF timestamps, of either form, one of them, as the RX path does; false
/// with none bound.
auto feed_crf(KitUnderTest& kit, uint16_t const index) -> bool
{
    auto* const slot = kit->listener()->slot_for(index);
    if ((slot == nullptr) || ((!slot->on_crf) && (!slot->on_clock))) {
        return false;
    }
    if (slot->on_crf) {
        slot->on_crf(1'000'000'000ULL, 0, 1'000'000'000, false, 1);
    } else {
        tell_clock(*slot, 1'000'000'000, 0, 1'000'000'000);
    }
    return true;
}

}  // namespace

TEST(avb_entity_kit_crf, the_recovery_follows_the_input_the_crf_clock_source_locates_and_no_other)
{
    KitUnderTest kit{crf_inputs_config(), /*crf_clock_source=*/1};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_FALSE(feed_crf(kit, 0));
    EXPECT_FALSE(feed_crf(kit, 2));
    EXPECT_TRUE(feed_crf(kit, 1));
    EXPECT_EQ(kit->crf_recovery().estimate().samples, uint64_t{1});
}

// The kit is told each wake's gPTP time and passes it on: the kit, its talker and its listener read
// the wake it was told, none before the first, then the latest, the listener in the bare form too.
TEST(avb_entity_kit_crf, the_kit_its_talker_and_its_listener_read_the_wake_the_kit_is_told)
{
    KitUnderTest kit{crf_inputs_config(), /*crf_clock_source=*/1};
    auto* const ls = kit->listener();
    EXPECT_TRUE(ls != nullptr);
    if (ls == nullptr) {
        return;
    }
    EXPECT_FALSE(ls->last_gptp_wake().has_value());
    EXPECT_EQ(ls->current_gptp_ns(), 0);
    auto const wake = MediaGptpClock::from_ns(40'000'125'000);
    EXPECT_FALSE(kit->last_gptp_wake().has_value());
    EXPECT_FALSE(kit->talker().last_gptp_wake().has_value());
    kit->tell_gptp_wake(wake);
    EXPECT_TRUE(kit->last_gptp_wake() == wake);
    EXPECT_TRUE(kit->talker().last_gptp_wake() == wake);
    EXPECT_TRUE(ls->last_gptp_wake() == wake);
    EXPECT_EQ(ls->current_gptp_ns(), 40'000'125'000);
    kit->tell_gptp_wake(wake + std::chrono::microseconds{125});
    EXPECT_TRUE(ls->last_gptp_wake() == (wake + std::chrono::microseconds{125}));
}

namespace {

/// A sink that keeps nothing: only its address matters.
struct NamedSink : StreamRxAudioSink
{
    void on_listener_audio(uint16_t /*stream*/, StreamAudioFormat /*fmt*/, std::span<uint8_t const> /*payload*/) override {}
};

/// The default resource, counting what is asked of it.
struct CountingResource : std::pmr::memory_resource
{
    size_t asked{0};

  private:
    auto do_allocate(size_t const bytes, size_t const alignment) -> void* override
    {
        ++asked;
        return std::pmr::get_default_resource()->allocate(bytes, alignment);
    }
    void do_deallocate(void* const p, size_t const bytes, size_t const alignment) override
    {
        std::pmr::get_default_resource()->deallocate(p, bytes, alignment);
    }
    [[nodiscard]] auto do_is_equal(std::pmr::memory_resource const& other) const noexcept -> bool override
    {
        return this == &other;
    }
};

}  // namespace

// A kit made from AvbEntityKit::Params takes each member as the one it was named: the stream
// outputs and inputs, the rate, the clock source at start, the CRF clock source, the sink and the
// memory resource. It has been told no wake.
TEST(avb_entity_kit_crf, a_kit_made_from_params_takes_each_member_as_named)
{
    auto const config = crf_inputs_config();
    auto storage = *atdecc::aem::DescriptorStorage::create(std::span<uint8_t const>{config.descriptor_storage_blob});
    EntityIdentityDescriptorHandler handler{
        storage, config.entity_id, config.entity_model_id, "1.0", "kit test", std::nullopt, true};
    StreamSpecs const talkers{*talker_stream_specs(storage, 0)};
    StreamSpecs const listeners{*listener_stream_specs(storage, 0)};
    EXPECT_TRUE(talkers.size() != listeners.size());  // so one given for the other shows
    ptpclient::MediaClockGenerator media_clock;
    NamedSink sink;
    CountingResource resource;
    AvbEntityKit const kit{AvbEntityKit::Params{
        .config = config,
        .handler = handler,
        .talker_specs = talkers,
        .listener_specs = listeners,
        .sample_rate = 96'000,
        .initial_clock_source = 1,
        .crf_clock_source_index = std::optional<uint16_t>{1},
        .media_clock = media_clock,
        .audio_sink = &sink,
        .memory_resource = &resource,
    }};
    EXPECT_EQ(kit.talker_specs().size(), talkers.size());
    EXPECT_EQ(kit.listener_specs().size(), listeners.size());
    EXPECT_EQ(kit.sample_rate(), uint32_t{96'000});
    EXPECT_EQ(kit.active_clock_source(), uint16_t{1});
    EXPECT_TRUE(kit.crf_clock_source_index() == uint16_t{1});
    EXPECT_TRUE((kit.listener() != nullptr) && (kit.listener()->audio_sink() == &sink));
    EXPECT_TRUE(resource.asked > 0);
    EXPECT_FALSE(kit.last_gptp_wake().has_value());
}

// The listener takes an AVB interface's time offset as a duration and gives it back as one, and the
// bare forms read the same value. One past its limit either way, or for an interface past the last,
// is refused and changes nothing, in the bare form too.
TEST(avb_entity_kit_crf, the_listener_takes_an_interface_s_time_offset_as_a_duration_and_refuses_one_past_its_limit)
{
    using statusbar::realtime::Nanoseconds;
    KitUnderTest kit{crf_inputs_config(), /*crf_clock_source=*/1};
    auto* const ls = kit->listener();
    EXPECT_TRUE(ls != nullptr);
    if (ls == nullptr) {
        return;
    }
    EXPECT_TRUE(ls->interface_offset(0) == Nanoseconds{0});
    EXPECT_TRUE(ls->set_interface_time_offset(0, Nanoseconds{-4'200}).has_value());
    EXPECT_TRUE(ls->interface_offset(0) == Nanoseconds{-4'200});
    EXPECT_EQ(ls->interface_time_offset(0), -4'200);
    ls->set_interface_time_offset(0, 310);
    EXPECT_TRUE(ls->interface_offset(0) == Nanoseconds{310});

    for (int64_t const sign : {int64_t{1}, int64_t{-1}}) {
        Nanoseconds const most = statusbar::avb_entity::MAX_INTERFACE_TIME_OFFSET * sign;
        EXPECT_TRUE(ls->set_interface_time_offset(0, most).has_value());
        auto const refused = ls->set_interface_time_offset(0, most + Nanoseconds{sign});
        EXPECT_TRUE((!refused.has_value()) && (refused.error() == std::errc::result_out_of_range));
        ls->set_interface_time_offset(0, (most + Nanoseconds{sign}).count());
        EXPECT_TRUE(ls->interface_offset(0) == most);
    }
    auto const no_interface = ls->set_interface_time_offset(nanoavb::MAX_AVB_INTERFACES, Nanoseconds{7});
    EXPECT_TRUE((!no_interface.has_value()) && (no_interface.error() == std::errc::invalid_argument));
    EXPECT_TRUE(ls->interface_offset(nanoavb::MAX_AVB_INTERFACES) == Nanoseconds{0});
}

// Milan v1.3 4.4.2.3: the listener's media clock free-wheels while the stream's timestamps are uncertain.
// start() binds the CRF recovery's hold to the input it follows: told to hold, it goes on from a timestamp
// a second later with what it had, where with no hold timestamps that far apart start it afresh.
TEST(avb_entity_kit_crf, the_recovery_is_told_to_hold_when_its_inputs_timestamps_are_uncertain)
{
    KitUnderTest kit{crf_inputs_config(), /*crf_clock_source=*/1};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto* const slot = kit->listener()->slot_for(1);
    bool const bound = (slot != nullptr) && slot->on_clock && slot->on_timestamp_hold;
    EXPECT_TRUE(bound);
    if (!bound) {
        return;
    }
    tell_clock(*slot, 1'000'000'000, 0, 1'000'000'000);
    tell_clock(*slot, 1'002'000'000, 0, 1'002'000'000);
    slot->on_timestamp_hold();
    tell_clock(*slot, 2'002'000'000, 0, 2'002'000'000);
    EXPECT_EQ(kit->crf_recovery().estimate().samples, uint64_t{3});

    tell_clock(*slot, 3'002'000'000, 0, 3'002'000'000);  // as far again with no hold: afresh
    EXPECT_EQ(kit->crf_recovery().estimate().samples, uint64_t{1});
}

namespace {

constexpr ieee::Eui64 CRF_TALKER_STREAM{0x00, 0x1C, 0xAB, 0x00, 0x00, 0x00, 0x00, 0x09};
constexpr ieee::Eui48 CRF_GROUP{0x91, 0xE0, 0xF0, 0x00, 0x12, 0x39};

}  // namespace

// IEEE 1722-2025 4.7.4.4: "If a Clock Reference Format (CRF) stream ... is being received by a
// Talker, then any streams deriving timestamps from the CRF stream shall toggle the mr bit if a
// disruption of the CRF stream occurs or if the mr bit in the CRF stream has been toggled." The kit
// looks once a cycle at the CRF input its media clock follows and asks a restart of every stream
// output of the clock domain; a CONNECT repeated for the input's stream asks none.
TEST(avb_entity_kit_crf, a_restart_or_a_disruption_of_the_crf_stream_the_media_clock_follows_restarts_the_domains_outputs)
{
    KitUnderTest kit{crf_inputs_config(), /*crf_clock_source=*/1};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto const output = kit.talker_specs().front().index;
    auto const asked = [&kit, output] { return kit->talker().media_clock_restart_requests(output); };
    auto* const input = kit->listener()->slot_for(1);
    EXPECT_TRUE(input != nullptr);
    int64_t now_ns = 2'000'000'000;
    auto const cycle = [&kit, &now_ns] { kit->end_cycle(now_ns += 1'000'000); };

    EXPECT_EQ(set_clock_source(kit, 1), atdecc::AEM_STATUS_SUCCESS);  // the CRF source comes into force
    uint32_t const at_selection = asked();
    cycle();  // the first look takes the count
    EXPECT_EQ(asked(), at_selection);

    kit->listener()->on_listener_connected(1, CRF_TALKER_STREAM, CRF_GROUP, TimePoint{std::chrono::seconds{3}});
    EXPECT_EQ(asked(), at_selection);  // nothing before the cycle ends
    cycle();
    EXPECT_EQ(asked(), at_selection + 1);  // the input was given its stream
    cycle();
    EXPECT_EQ(asked(), at_selection + 1);  // once

    input->counters.media_reset.fetch_add(1);  // what an AVTPDU with a toggled mr counts
    cycle();
    EXPECT_EQ(asked(), at_selection + 2);

    kit->listener()->on_listener_connected(1, CRF_TALKER_STREAM, CRF_GROUP, TimePoint{std::chrono::seconds{4}});
    cycle();
    EXPECT_EQ(asked(), at_selection + 2);  // the CONNECT again: the same stream, the same clock

    kit->listener()->on_listener_disconnected(1, TimePoint{std::chrono::seconds{5}}, StreamInputLoss::released);
    cycle();
    EXPECT_EQ(asked(), at_selection + 3);  // the stream is lost
}

// While another clock source is in force the stream outputs take nothing from the CRF stream, and
// what happens to it restarts nothing. Coming back to the CRF source is the change of source's own
// restart and no second one for what the stream did meanwhile.
TEST(avb_entity_kit_crf, a_crf_stream_the_media_clock_does_not_follow_restarts_nothing)
{
    KitUnderTest kit{crf_inputs_config(), /*crf_clock_source=*/1};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto const output = kit.talker_specs().front().index;
    auto const asked = [&kit, output] { return kit->talker().media_clock_restart_requests(output); };
    auto* const input = kit->listener()->slot_for(1);
    int64_t now_ns = 2'000'000'000;
    auto const cycle = [&kit, &now_ns] { kit->end_cycle(now_ns += 1'000'000); };

    EXPECT_EQ(set_clock_source(kit, 0), atdecc::AEM_STATUS_SUCCESS);
    uint32_t const before = asked();
    cycle();
    kit->listener()->on_listener_connected(1, CRF_TALKER_STREAM, CRF_GROUP, TimePoint{std::chrono::seconds{3}});
    input->counters.media_reset.fetch_add(1);
    cycle();
    EXPECT_EQ(asked(), before);

    EXPECT_EQ(set_clock_source(kit, 1), atdecc::AEM_STATUS_SUCCESS);
    uint32_t const at_selection = asked();
    EXPECT_EQ(at_selection, before + 1);  // the change of source
    cycle();
    cycle();
    EXPECT_EQ(asked(), at_selection);
    input->counters.media_reset.fetch_add(1);
    cycle();
    EXPECT_EQ(asked(), at_selection + 1);
}

TEST(avb_entity_kit_crf, without_a_crf_clock_source_the_recovery_follows_the_first_crf_input)
{
    KitUnderTest kit{crf_inputs_config()};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(feed_crf(kit, 0));
    EXPECT_FALSE(feed_crf(kit, 1));
    EXPECT_EQ(kit->crf_recovery().estimate().samples, uint64_t{1});
}

// A CRF clock source that locates no CRF input feeds the recovery from none: media_rate() follows
// that source alone, so another input must not stand in for it.
TEST(avb_entity_kit_crf, a_crf_clock_source_at_no_crf_input_binds_the_recovery_to_none)
{
    KitUnderTest kit{crf_inputs_config(/*located=*/7), /*crf_clock_source=*/1};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    for (uint16_t index = 0; index < 3; ++index) {
        EXPECT_FALSE(feed_crf(kit, index));
    }
}

TEST(avb_entity_kit_crf, a_consumer_the_host_binds_before_start_is_kept)
{
    KitUnderTest kit{crf_inputs_config(), /*crf_clock_source=*/1};
    std::array<int, 3> host_calls{};
    for (uint16_t index = 0; index < 3; ++index) {
        kit->listener()->set_crf(index, [&host_calls, index](uint64_t, uint16_t, int64_t, bool) { ++host_calls.at(index); });
    }
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    for (uint16_t index = 0; index < 3; ++index) {
        EXPECT_TRUE(feed_crf(kit, index));
        EXPECT_EQ(host_calls.at(index), 1);
    }
    EXPECT_EQ(kit->crf_recovery().estimate().samples, uint64_t{0});
}

// The typed consumer claims an input as set_crf() does: start() binds no recovery to it.
TEST(avb_entity_kit_crf, a_typed_consumer_the_host_binds_before_start_is_kept)
{
    KitUnderTest kit{crf_inputs_config(), /*crf_clock_source=*/1};
    int host_calls = 0;
    EXPECT_TRUE(kit->listener()->set_clock_timestamps(1, [&host_calls](StreamClockTimestamp const&) { ++host_calls; }).has_value());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto* const slot = kit->listener()->slot_for(1);
    bool const kept = (slot != nullptr) && slot->on_clock && (!slot->on_crf) && (!slot->on_timestamp_hold);
    EXPECT_TRUE(kept);
    if (kept) {
        slot->on_clock(StreamClockTimestamp{.source = 1});
    }
    EXPECT_EQ(host_calls, 1);
    EXPECT_EQ(kit->crf_recovery().estimate().samples, uint64_t{0});
}

namespace {

/// A classic entity over the dual-format model (examples/dual.json): AM824, AAF and CRF inputs,
/// and clock sources Internal (0), INPUT_STREAM at the AM824 input (1) and at the CRF input (2).
auto dual_config() -> AvbEntityAudioIOConfig
{
    auto config = make_config(2, "classic");
    config.descriptor_storage_blob = load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_audio.bin");
    return config;
}

/// @p n timestamps of an AM824 talker at 48 kHz whose clock runs at @p ratio of nominal, one every
/// SYT_INTERVAL (8) samples, into STREAM_INPUT @p index's consumer of them, of either form; false for no AM824 input or with none bound.
auto feed_am824_timestamps(KitUnderTest& kit, uint16_t const index, int const n, double const ratio) -> bool
{
    auto* const slot = kit->listener()->slot_for(index);
    if ((slot == nullptr) || (!slot->am824) || ((!slot->on_media_timestamp) && (!slot->on_clock))) {
        return false;
    }
    for (int k = 0; k < n; ++k) {
        double const nominal_ns = static_cast<double>(k * 8) * 1e9 / 48'000.0;
        auto const ts = static_cast<uint64_t>(1'000'000'000LL + std::llround(nominal_ns * ratio));
        auto const received = static_cast<int64_t>(ts) - 1'000'000;
        if (slot->on_media_timestamp) {
            slot->on_media_timestamp(ts, static_cast<uint32_t>(k * 8), received, false, 1);
        } else {
            tell_clock(*slot, static_cast<int64_t>(ts), static_cast<uint32_t>(k * 8), received);
        }
    }
    return true;
}

}  // namespace

// The model's INPUT_STREAM clock source at an AM824 input is found, and start() hands that input's
// timestamps to the stream recovery, not the CRF recovery; no other input gets a consumer.
TEST(avb_entity_kit_am824_clock, the_am824_input_clock_source_feeds_the_stream_recovery)
{
    KitUnderTest kit{dual_config(), /*crf_clock_source=*/2};
    EXPECT_TRUE(kit->am824_clock_source() == std::optional<uint16_t>{1});
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_FALSE(feed_am824_timestamps(kit, 1, 1, 1.0));
    EXPECT_FALSE(feed_am824_timestamps(kit, 2, 1, 1.0));
    EXPECT_TRUE(feed_am824_timestamps(kit, 0, 40, 1.0));
    EXPECT_EQ(kit->stream_recovery().estimate().samples, uint64_t{40});
    EXPECT_EQ(kit->crf_recovery().estimate().samples, uint64_t{0});

    // The stream recovery's hold is bound to that input too (Milan v1.3 4.4.2.3), and to no other.
    EXPECT_TRUE(static_cast<bool>(kit->listener()->slot_for(0)->on_timestamp_hold));
    EXPECT_FALSE(static_cast<bool>(kit->listener()->slot_for(1)->on_timestamp_hold));
    auto const before = kit->stream_recovery().estimate();
    kit->listener()->slot_for(0)->on_timestamp_hold();
    EXPECT_EQ(kit->stream_recovery().estimate().samples, before.samples);
    EXPECT_TRUE(kit->stream_recovery().estimate().locked == before.locked);
}

TEST(avb_entity_kit_am824_clock, a_model_without_one_has_no_am824_clock_source)
{
    KitUnderTest kit{make_config(2, "classic")};  // the tone model: no stream input at all
    EXPECT_FALSE(kit->am824_clock_source().has_value());
}

// An INPUT_STREAM clock source at a CRF input is the CRF recovery's, not an AM824 clock source.
TEST(avb_entity_kit_am824_clock, an_input_stream_clock_source_at_a_crf_input_is_no_am824_clock_source)
{
    KitUnderTest kit{crf_inputs_config(), /*crf_clock_source=*/1};
    EXPECT_FALSE(kit->am824_clock_source().has_value());
}

// While the AM824 input's clock source is in force the media clock runs at the rate recovered from
// that stream; under the local clock it runs at the entity's own rate, the stream notwithstanding.
TEST(avb_entity_kit_am824_clock, the_media_clock_follows_the_am824_talker_while_its_clock_source_is_in_force)
{
    KitUnderTest kit{dual_config(), /*crf_clock_source=*/2};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    double const ratio = 1.0 + 20e-6;
    EXPECT_TRUE(feed_am824_timestamps(kit, 0, 2000, ratio));  // 333 ms of a talker 20 ppm fast
    EXPECT_TRUE(kit->stream_recovery().estimate().locked);
    EXPECT_TRUE(kit->media_rate(1.0) == 1.0);  // the local clock is the authored default
    EXPECT_EQ(set_clock_source(kit, 1), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(std::abs(kit->media_rate(1.0) - ratio) < 1e-7);
    EXPECT_EQ(set_clock_source(kit, 0), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(kit->media_rate(1.0) == 1.0);
}

// The typed media_rate() gives the entity's own rate back untouched under the local clock, and the recovered
// one, to a step of 0.058 ppb, while the AM824 clock source is in force.
TEST(avb_entity_kit_am824_clock, the_typed_media_rate_follows_as_the_ratio_does)
{
    using Rate = statusbar::ptpclient::MediaClockGenerator::Rate;
    KitUnderTest kit{dual_config(), /*crf_clock_source=*/2};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    double const ratio = 1.0 - 20e-6;
    EXPECT_TRUE(feed_am824_timestamps(kit, 0, 2000, ratio));
    auto const own = Rate::from_scaled(12'345).value_or(Rate{});
    EXPECT_TRUE((kit->media_rate(own) == own) && (kit->media_rate(Rate{}) == Rate{}));
    EXPECT_EQ(set_clock_source(kit, 1), atdecc::AEM_STATUS_SUCCESS);
    double const followed = static_cast<double>(kit->media_rate(own).scaled()) / static_cast<double>(int64_t{1} << 34);
    EXPECT_TRUE(std::abs(followed - (ratio - 1.0)) < 1e-7);
}

namespace {

/// Bind a media timestamp consumer counting into @p calls at the AM824 input (0) of @p kit, then
/// start it; false when either fails.
auto claim_am824_input_and_start(KitUnderTest& kit, int& calls) -> bool
{
    bool const claimed =
        kit->listener()->set_media_timestamps(0, [&calls](uint64_t, uint32_t, int64_t, bool, uint32_t) { ++calls; });
    return claimed && kit.start(TimePoint{std::chrono::seconds{1}});
}

}  // namespace

// A host that binds its own media timestamp consumer at the AM824 clock source's input before start()
// keeps it, as at a CRF input: the input's timestamps go to the host and the stream recovery gets none.
TEST(avb_entity_kit_am824_clock, a_consumer_the_host_binds_before_start_is_kept)
{
    KitUnderTest kit{dual_config(), /*crf_clock_source=*/2};
    int host_calls = 0;
    EXPECT_TRUE(claim_am824_input_and_start(kit, host_calls));
    EXPECT_TRUE(feed_am824_timestamps(kit, 0, 40, 1.0));
    EXPECT_EQ(host_calls, 40);
    EXPECT_EQ(kit->stream_recovery().estimate().samples, uint64_t{0});
}

TEST(avb_entity_kit_am824_clock, a_typed_consumer_the_host_binds_before_start_is_kept)
{
    KitUnderTest kit{dual_config(), /*crf_clock_source=*/2};
    EXPECT_TRUE(kit->listener()->set_clock_timestamps(0, [](StreamClockTimestamp const&) {}).has_value());
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    auto const* const slot = kit->listener()->slot_for(0);
    EXPECT_TRUE((slot != nullptr) && slot->on_clock && (!slot->on_media_timestamp) && (!slot->on_timestamp_hold));
}

// With the input the host's, the media clock is left alone under that input's clock source: the
// stream recovery holds no estimate to follow, however far off the talker runs.
TEST(avb_entity_kit_am824_clock, the_media_rate_is_left_alone_when_the_host_has_the_am824_input)
{
    KitUnderTest kit{dual_config(), /*crf_clock_source=*/2};
    int host_calls = 0;
    EXPECT_TRUE(claim_am824_input_and_start(kit, host_calls));
    EXPECT_TRUE(feed_am824_timestamps(kit, 0, 2000, 1.0 + 20e-6));
    EXPECT_EQ(set_clock_source(kit, 1), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(kit->media_rate(1.0) == 1.0);
}

// A consumer kept for an input that opens as another kind binds nowhere, and start() binds the
// stream recovery to the AM824 clock source's input as before.
TEST(avb_entity_kit_am824_clock, a_consumer_kept_for_another_input_leaves_the_recovery_bound)
{
    KitUnderTest kit{dual_config(), /*crf_clock_source=*/2};
    EXPECT_TRUE(kit->listener()->set_media_timestamps(1, [](uint64_t, uint32_t, int64_t, bool, uint32_t) {}));
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_FALSE(feed_am824_timestamps(kit, 1, 1, 1.0));
    EXPECT_TRUE(feed_am824_timestamps(kit, 0, 40, 1.0));
    EXPECT_EQ(kit->stream_recovery().estimate().samples, uint64_t{40});
}

// Two AM824 inputs, each with a clock source: each feeds a recovery of its own, and the media clock runs
// at the rate of the one in force. am824_clock_source() names the first; the others are found by index.
TEST(avb_entity_kit_am824_clock, each_am824_input_clock_source_is_followed)
{
    auto config = make_config(2, "classic");
    config.descriptor_storage_blob =
        load_file(std::filesystem::path{__FILE__}.parent_path() / "testdata" / "entity_am824_to_aaf_48k.bin");
    KitUnderTest kit{config, /*crf_clock_source=*/3};
    EXPECT_TRUE(kit->am824_clock_source() == std::optional<uint16_t>{1});
    EXPECT_TRUE(kit->is_am824_clock_source(1) && kit->is_am824_clock_source(2));
    EXPECT_FALSE(kit->is_am824_clock_source(0) || kit->is_am824_clock_source(3));
    EXPECT_TRUE(kit->stream_recovery(1) == &kit->stream_recovery());
    EXPECT_TRUE(kit->stream_recovery(3) == nullptr);
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    double const slow = 1.0 - 20e-6;
    double const fast = 1.0 + 20e-6;
    EXPECT_TRUE(feed_am824_timestamps(kit, 0, 2000, slow) && feed_am824_timestamps(kit, 1, 2000, fast));
    EXPECT_EQ(set_clock_source(kit, 2), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(std::abs(kit->media_rate(1.0) - fast) < 1e-7);
    EXPECT_EQ(set_clock_source(kit, 1), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(std::abs(kit->media_rate(1.0) - slow) < 1e-7);
    EXPECT_EQ(set_clock_source(kit, 0), atdecc::AEM_STATUS_SUCCESS);
    EXPECT_TRUE(kit->media_rate(1.0) == 1.0);
}

namespace {

/// A kit started with talker stream 1 connected and its grace running from ADMIT_T0 + 50 ms.
void start_with_a_grace_running(KitUnderTest& kit)
{
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    acmp_tx_command(kit, atdecc::ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, 1);
    kit->notify_listener_ready(talker_sid(kit, 1), true, ADMIT_T0);
    kit->notify_listener_ready(talker_sid(kit, 1), false, ADMIT_T0 + std::chrono::milliseconds{50});
}

// The kit and the entities that forward to it take the cycle calls with the reactor's clock as a time
// point, which is the form the loop calls where it exists.
template <typename Entity>
concept TakesTheCycleByTimePoint = requires(Entity& entity, Entity const& asked) {
    entity.end_cycle(TimePoint{});
    { asked.poll_timeout_ms(100, TimePoint{}) } -> std::same_as<int>;
    entity.tell_cycle_time(TimePoint{}, AvbEntityKit::RawTimePoint{});
};
static_assert(TakesTheCycleByTimePoint<AvbEntityKit>);
static_assert(TakesTheCycleByTimePoint<AvbEntityAudioIO>);
static_assert(TakesTheCycleByTimePoint<AvbEntityToneGenerator>);

}  // namespace

// Each cycle call takes the reactor's clock as a time point or as the count of nanoseconds the reactor
// hands out. Two kits driven alike, one by each form, answer alike at every step: through a counters'
// interval, the pair carried forward, and the admission deadline.
TEST(avb_entity_kit_cycle, a_kit_told_time_points_answers_as_one_told_counts)
{
    using std::chrono::milliseconds;
    constexpr int64_t ms = 1'000'000;
    KitUnderTest counted{make_config(2, "classic")};
    KitUnderTest typed{make_config(2, "classic")};
    start_with_a_grace_running(counted);
    start_with_a_grace_running(typed);
    auto const ends = ADMIT_T0 + milliseconds{50} + TalkerGate::GRACE;
    int64_t const start_ns = 9'000'000'000;
    auto const raw_start = ends - milliseconds{2000};
    counted->tell_cycle_time(start_ns, raw_start);
    typed->tell_cycle_time(reactor_time(start_ns), raw_start);
    int deadlines_seen = 0;
    for (int64_t t = start_ns; t <= (start_ns + (2500 * ms)); t += 7 * ms) {
        EXPECT_TRUE(counted->raw_at(t) == typed->raw_at(reactor_time(t)));
        EXPECT_EQ(counted->poll_timeout_ms(100, t), typed->poll_timeout_ms(100, reactor_time(t)));
        EXPECT_EQ(counted->poll_timeout_ms(100, t, raw_start), typed->poll_timeout_ms(100, reactor_time(t), raw_start));
        auto const deadline = typed->next_control_deadline();
        EXPECT_EQ(counted->next_control_deadline_ns().has_value(), deadline.has_value());
        EXPECT_EQ(counted->next_control_deadline_ns().value_or(0), deadline.has_value() ? reactor_ns(*deadline) : 0);
        deadlines_seen += deadline.has_value() ? 1 : 0;
        counted->end_cycle(t);
        typed->end_cycle(reactor_time(t));
        EXPECT_TRUE(counted->admission_deadline() == typed->admission_deadline());
        auto const raw = typed->raw_at(reactor_time(t));
        EXPECT_TRUE(counted->admitted_talker_streams(raw) == typed->admitted_talker_streams(raw));
    }
    EXPECT_TRUE(deadlines_seen > 300);                      // the counters' interval was running throughout
    EXPECT_FALSE(typed->admission_deadline().has_value());  // the grace ended inside the run, and was served
    EXPECT_TRUE(typed->admitted_talker_streams(ends).empty());
}

// The counters' interval ends COUNTERS_INTERVAL_NS after the cycle that began it, as a time point of
// the reactor's clock, and the loop's wait is cut to what is left of it.
TEST(avb_entity_kit_cycle, the_next_control_deadline_is_a_time_point_of_the_reactors_clock)
{
    KitUnderTest kit{make_config(2, "classic")};
    auto const start = reactor_time(5'000'000'000);
    auto const interval = std::chrono::nanoseconds{AvbEntityKit::COUNTERS_INTERVAL_NS};
    EXPECT_FALSE(kit->next_control_deadline().has_value());
    kit->end_cycle(start);
    EXPECT_TRUE(kit->next_control_deadline() == (start + interval));
    EXPECT_EQ(kit->poll_timeout_ms(100, start + interval - std::chrono::milliseconds{50}), 50);
    kit->end_cycle(start + interval - std::chrono::nanoseconds{1});  // not yet over
    EXPECT_TRUE(kit->next_control_deadline() == (start + interval));
    kit->end_cycle(start + interval);  // over: the next one begins
    EXPECT_TRUE(kit->next_control_deadline() == (start + (2 * interval)));
}

// The wait told a RAW instant is measured to the admission deadline from that instant; told the
// reactor's clock alone, from the pair carried forward.
TEST(avb_entity_kit_cycle, the_wait_is_measured_to_the_deadline_from_the_raw_instant_given)
{
    using std::chrono::milliseconds;
    KitUnderTest kit{make_config(2, "classic")};
    start_with_a_grace_running(kit);
    auto const ends = ADMIT_T0 + milliseconds{50} + TalkerGate::GRACE;
    auto const control = kit->next_control_deadline();
    auto const now = control.value_or(reactor_time(10'000'000'000)) - std::chrono::seconds{1};  // no other deadline within 300 ms
    kit->tell_cycle_time(now, ends - milliseconds{150});
    EXPECT_EQ(kit->poll_timeout_ms(100, now), 100);  // 150 ms short of the deadline
    EXPECT_EQ(kit->poll_timeout_ms(100, now + milliseconds{120}), 30);
    EXPECT_EQ(kit->poll_timeout_ms(100, now + milliseconds{150}), 0);
    EXPECT_EQ(kit->poll_timeout_ms(100, now, ends - milliseconds{50}), 50);
    EXPECT_EQ(kit->poll_timeout_ms(100, now + milliseconds{120}, ends - milliseconds{80}), 80);
    EXPECT_EQ(kit->poll_timeout_ms(100, now, ends), 0);
}

// The pair the loop tells as a time point is the pair raw_at() carries forward.
TEST(avb_entity_kit_cycle, the_pair_told_as_a_time_point_is_carried_forward)
{
    KitUnderTest kit{make_config(2, "classic")};
    EXPECT_TRUE(kit.start(TimePoint{std::chrono::seconds{1}}));
    EXPECT_TRUE(kit->raw_at(reactor_time(5'000'000'000)) == AvbEntityKit::RawTimePoint{});  // told no pair
    kit->tell_cycle_time(reactor_time(5'000'000'000), ADMIT_T0);
    EXPECT_TRUE(kit->raw_at(reactor_time(5'000'000'000)) == ADMIT_T0);
    EXPECT_TRUE(kit->raw_at(reactor_time(5'040'000'000)) == (ADMIT_T0 + std::chrono::milliseconds{40}));
    EXPECT_TRUE(kit->raw_at(reactor_time(4'999'000'000)) == (ADMIT_T0 - std::chrono::milliseconds{1}));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_kit_test)
