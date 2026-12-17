// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/nanoavb/nanoavb_components.hpp"

#include "statusbar/atdecc/atdecc_acmp.hpp"
#include "statusbar/atdecc/atdecc_addresses.hpp"
#include "statusbar/atdecc/atdecc_adp.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/gptp/gptp_messages.hpp"
#include "statusbar/ieee/ieee_ethernet.hpp"
#include "statusbar/ieee/ieee_protocols.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/nanoavb/nanoavb_acmp.hpp"
#include "statusbar/nanoavb/nanoavb_adp.hpp"
#include "statusbar/nanoavb/nanoavb_entity.hpp"
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_rawnet.hpp"
#include "statusbar/tsn/tsn_clock_identity.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string_view>
#include <system_error>
#include <tuple>

namespace statusbar::nanoavb {

//
// GptpAnnounceHandler implementation
//

void GptpAnnounceHandler::on_ready(int64_t now_ns)
{
    using namespace statusbar::gptp;

    ieee::Eui48 src_mac{};
    ieee::Eui48 dest_mac{};

    while (true) {
        auto result = context_.recv(&src_mac, &dest_mac, payload_buf_);
        if ((!result) || (*result <= 0)) {
            break;
        }
        auto const payload = std::span<uint8_t const>{payload_buf_.data(), static_cast<size_t>(*result)};
        auto const msg = parse_gptp(payload);
        if (!msg) {
            continue;
        }

        if (auto const* announce = std::get_if<AnnounceMessage>(&*msg)) {
            observe_announce(now_ns, *announce, parse_announce_path_trace(payload));
        }
    }
}

namespace {

/// The TLVs after the Announce body of @p announce, as far as its messageLength (IEEE 802.1AS-2020
/// Clause 10.6.3.1); empty when there are none.
auto announce_tlvs(std::span<uint8_t const> const announce) noexcept -> std::span<uint8_t const>
{
    if (announce.size() < gptp::AnnounceMessage::LENGTH) {
        return {};
    }
    gptp::MessageHeader header{};
    span_load(header, announce);
    size_t const end = std::min<size_t>(announce.size(), header.message_length.get());
    return end > gptp::AnnounceMessage::LENGTH
        ? announce.subspan(gptp::AnnounceMessage::LENGTH, end - gptp::AnnounceMessage::LENGTH)
        : std::span<uint8_t const>{};
}

/// The value of the PATH_TRACE TLV among @p tlvs; empty when it is absent or a TLV runs past them.
auto path_trace_value(std::span<uint8_t const> tlvs) noexcept -> std::span<uint8_t const>
{
    while (tlvs.size() >= gptp::TlvHeader::LENGTH) {
        gptp::TlvHeader tlv{};
        span_load(tlv, tlvs);
        auto const value = tlvs.subspan(gptp::TlvHeader::LENGTH);
        if (value.size() < tlv.length_field.get()) {
            return {};
        }
        if (tlv.tlv_type.get() == gptp::TLV_TYPE_PATH_TRACE) {
            return value.first(tlv.length_field.get());
        }
        tlvs = value.subspan(tlv.length_field.get());
    }
    return {};
}

/// The path @p announce makes known: @p path_trace, or its grandmaster alone without one.
auto announced_path(gptp::AnnounceMessage const& announce, AsPath const& path_trace) -> AsPath
{
    if (!path_trace.empty()) {
        return path_trace;
    }
    AsPath path{};
    path.push_back(announce.grandmaster_identity.to_eui64());
    return path;
}

/// The systemIdentity of the grandmaster @p announce names (IEEE 802.1AS-2020 Clause 10.3.2), in the order the
/// BMCA compares it (Clause 10.3.5): the lesser is the better grandmaster.
auto system_identity(gptp::AnnounceMessage const& announce) noexcept
    -> std::tuple<uint8_t, uint8_t, uint8_t, uint16_t, uint8_t, uint64_t>
{
    auto const& quality = announce.grandmaster_clock_quality;
    return {
        announce.grandmaster_priority1.get(),
        quality.clock_class.get(),
        quality.clock_accuracy.get(),
        quality.offset_scaled_log_variance.get(),
        announce.grandmaster_priority2.get(),
        announce.grandmaster_identity.get()};
}

/// @p announce's grandmaster fields from @p followed.
void describe_grandmaster(gptp::AnnounceMessage& announce, FollowedGrandmaster const& followed) noexcept
{
    announce.grandmaster_priority1 = followed.priority1;
    announce.grandmaster_priority2 = followed.priority2;
    announce.grandmaster_clock_quality = followed.clock_quality;
    announce.grandmaster_identity = followed.identity;
}

/// The Announce @p followed describes: its domain, grandmaster and steps removed.
auto announce_of(FollowedGrandmaster const& followed) noexcept -> gptp::AnnounceMessage
{
    gptp::AnnounceMessage announce{};
    announce.init();
    announce.header.domain_number = followed.domain_number;
    announce.steps_removed = followed.steps_removed;
    describe_grandmaster(announce, followed);
    return announce;
}

}  // namespace

auto parse_announce_path_trace(std::span<uint8_t const> const announce) noexcept -> AsPath
{
    AsPath path{};
    auto const value = path_trace_value(announce_tlvs(announce));
    for (size_t at = 0; ((at + Eui64::LENGTH) <= value.size()) && (path.size() < AsPath::capacity()); at += Eui64::LENGTH) {
        span_load(path.emplace_back(), value.subspan(at));
    }
    return path;
}

void GptpAnnounceHandler::observe_announce(int64_t const now_ns, gptp::AnnounceMessage const& announce, AsPath const& path_trace)
{
    if (!announce_outranked(announce)) {
        record_announce(now_ns, announce, path_trace);
    }
}

auto GptpAnnounceHandler::announce_outranked(gptp::AnnounceMessage const& announce) const noexcept -> bool
{
    // The host's own transmissions reach the tap too: between its grandmaster and another, the better is in force,
    // as the host's instance selects it. An own Announce relaying another grandmaster is the host's choice, not a
    // contender (a failover to a worse one). Two others: the latest, as before.
    bool const own_sent = own_clock_identity_.is_set() &&
        announce.header.source_port_identity.clock_identity == own_clock_identity_ &&
        announce.grandmaster_identity == own_clock_identity_;
    bool const own_in_force = own_clock_identity_.is_set() && grandmaster_identity_ == own_clock_identity_;
    bool const contest = source_ == GrandmasterSource::announces && has_grandmaster() &&
        announce.grandmaster_identity != grandmaster_identity_ && (own_sent || own_in_force);
    return contest && system_identity(last_announce_) < system_identity(announce);
}

void GptpAnnounceHandler::record_announce(int64_t const now_ns, gptp::AnnounceMessage const& announce, AsPath const& path_trace)
{
    // Record first: a callback that asks last_announce() must be told the
    // Announce that named the grandmaster it is being told about.
    last_announce_time_ns_ = now_ns;
    last_announce_ = announce;
    has_announce_ = true;
    if (source_ == GrandmasterSource::followed) {
        follow_path_trace(now_ns, announce, path_trace);
        return;
    }
    set_path_trace(now_ns, announced_path(announce, path_trace));
    observe_grandmaster(now_ns, announce);
}

void GptpAnnounceHandler::observe_grandmaster(int64_t const now_ns, gptp::AnnounceMessage const& announce)
{
    if (announce.grandmaster_identity == grandmaster_identity_) {
        return;
    }
    grandmaster_identity_ = announce.grandmaster_identity;
    tell_grandmaster_changed(now_ns, announce);
}

void GptpAnnounceHandler::follow_path_trace(int64_t const now_ns, gptp::AnnounceMessage const& announce, AsPath const& path_trace)
{
    // Only the Announces of the grandmaster in force describe the path to it: not those of another
    // domain's, nor those of this host's own gPTP instance before it follows another clock. A path
    // the follower tells stands over theirs.
    if (!path_followed_ && has_grandmaster() && announce.grandmaster_identity == grandmaster_identity_) {
        set_path_trace(now_ns, announced_path(announce, path_trace));
    }
}

void GptpAnnounceHandler::follow_grandmaster(int64_t const now_ns, FollowedGrandmaster const& followed)
{
    if (source_ != GrandmasterSource::followed) {
        return;
    }
    path_followed_ = followed.path_trace.has_value();
    if (followed.identity != grandmaster_identity_) {
        adopt_followed(now_ns, followed);
    } else if (path_followed_ && has_grandmaster()) {
        set_path_trace(now_ns, *followed.path_trace);  // the same grandmaster by another path
    }
}

void GptpAnnounceHandler::adopt_followed(int64_t const now_ns, FollowedGrandmaster const& followed)
{
    grandmaster_identity_ = followed.identity;
    if (!grandmaster_identity_.is_set()) {
        tell_grandmaster_lost(now_ns);
        return;
    }
    auto const announce = announce_of(followed);
    set_path_trace(now_ns, followed.path_trace.value_or(announced_path(announce, AsPath{})));
    tell_grandmaster_changed(now_ns, announce);
}

void GptpAnnounceHandler::tell_grandmaster_changed(int64_t const now_ns, gptp::AnnounceMessage const& announce)
{
    if (callbacks_.grandmaster_id_changed) {
        callbacks_.grandmaster_id_changed(now_ns, grandmaster_identity_, announce);
    }
    if (on_grandmaster_changed_) {
        on_grandmaster_changed_(now_ns);
    }
}

void GptpAnnounceHandler::tell_grandmaster_lost(int64_t const now_ns)
{
    if (callbacks_.grandmaster_lost) {
        callbacks_.grandmaster_lost(now_ns);
    }
    if (on_grandmaster_changed_) {
        on_grandmaster_changed_(now_ns);
    }
    set_path_trace(now_ns, AsPath{});
}

auto GptpAnnounceHandler::announce_receipt_timeout_ns() const noexcept -> int64_t
{
    // 802.1AS-2020 10.7.3.2: announceReceiptTimeout x announceInterval, the
    // interval 2^logMessageInterval s; the default timeout is 3. 10.7.2.3
    // gives logAnnounceInterval the range -3 (125 ms) to 4 (16 s).
    constexpr int64_t ONE_SECOND_NS = 1'000'000'000;
    constexpr int64_t ANNOUNCE_RECEIPT_TIMEOUT = 3;
    int const log_interval =
        has_announce_ ? std::clamp<int>(static_cast<int8_t>(last_announce_.header.log_message_interval), -3, 4) : 0;
    int64_t const interval_ns = log_interval >= 0 ? ONE_SECOND_NS << log_interval : ONE_SECOND_NS >> -log_interval;
    return ANNOUNCE_RECEIPT_TIMEOUT * interval_ns;
}

void GptpAnnounceHandler::tick(int64_t const now_ns)
{
    // A followed grandmaster is lost when the follower says so, not by the Announces' timeout.
    if ((source_ == GrandmasterSource::followed) || (!has_grandmaster()) ||
        ((now_ns - last_announce_time_ns_) < announce_receipt_timeout_ns())) {
        return;
    }
    // The Announces have stopped: nothing is in force to follow. The last
    // Announce stays readable for the domain it was sent in.
    grandmaster_identity_ = {};
    tell_grandmaster_lost(now_ns);
}

void GptpAnnounceHandler::set_path_trace(int64_t const now_ns, AsPath const& path)
{
    if (std::ranges::equal(path, path_trace_)) {
        return;
    }
    path_trace_ = path;
    if (on_path_trace_changed_) {
        on_path_trace_changed_(now_ns);
    }
}

//
// NanoAvbComponents implementation
//

auto NanoAvbComponents::talker_connection_count() const -> size_t
{
    size_t count = 0;
    for (size_t i = 0; i < acmp_talker.max_streams(); ++i) {
        count += acmp_talker.connection_count(i);
    }
    return count;
}

void NanoAvbComponents::use_milan_acmp()
{
    if (acmp_is_milan()) {
        return;
    }
    milan_acmp_talker = make_model_ptr<NanoAvbMilanAcmpTalker>(
        resource_, acmp_talker.entity_id(), AcmpTalkerCallbacks{}, acmp_talker.max_streams());
    milan_acmp_listener = make_model_ptr<NanoAvbMilanAcmpListener>(
        resource_, acmp_listener.entity_id(), AcmpListenerCallbacks{}, acmp_listener.max_streams());
    // Milan v1.3 4.4.1: the VLANs of the settled sinks are declared by MVRP, each by the MVRP of
    // its sink's interface (8.3.5.2).
    milan_acmp_listener->set_sink_interface_of([this](uint16_t const stream) { return listener_stream_interface(stream); });
    milan_acmp_listener->set_on_sink_vlans_changed(
        [this](std::span<uint16_t const> const vlans, sm::TimePoint const now, uint16_t const avb_interface) {
            mvrp(avb_interface).set_sink_vlans(vlans, now);
        });
    // Milan v1.3 5.6: such an entity advertises with valid_time 10 and by
    // Milan's advertise state machine, on each of its AVB interfaces.
    for (uint16_t i = 0; i < avb_interface_count(); ++i) {
        adp(i).use_milan_advertise();
    }
}

auto NanoAvbComponents::configure_talker_stream(
    uint16_t const stream_index, Eui64 const stream_id, Eui48 const dest_mac, uint16_t const vlan_id) -> Status
{
    if (milan_acmp_talker != nullptr) {
        return milan_acmp_talker->configure_stream(stream_index, stream_id, dest_mac, vlan_id);
    }
    return acmp_talker.configure_stream(stream_index, stream_id, dest_mac, vlan_id);
}

namespace {

/// The three fields both talkers keep per stream output, under the same names.
template <typename Stream>
[[nodiscard]] auto talker_stream_of(Stream const* const stream) noexcept -> std::optional<NanoAvbComponents::TalkerStream>
{
    if (stream == nullptr) {
        return std::nullopt;
    }
    return NanoAvbComponents::TalkerStream{
        .stream_id = stream->stream_id, .stream_dest_mac = stream->stream_dest_mac, .stream_vlan_id = stream->stream_vlan_id};
}

[[nodiscard]] auto sink_of(atdecc::ListenerStreamInfo const& sink) noexcept -> NanoAvbComponents::ListenerSink
{
    return NanoAvbComponents::ListenerSink{
        .connected = sink.connected,
        .talker_entity_id = sink.talker_entity_id,
        .talker_unique_id = sink.talker_unique_id,
        .stream_id = sink.stream_id,
        .stream_dest_mac = sink.stream_dest_mac,
        .stream_vlan_id = sink.stream_vlan_id};
}

[[nodiscard]] auto sink_of(atdecc::MilanSink const& sink) noexcept -> NanoAvbComponents::ListenerSink
{
    auto const& ctx = sink.context();
    return NanoAvbComponents::ListenerSink{
        .connected = sink.is_settled(),
        .talker_entity_id = ctx.binding.has_value() ? ctx.binding->talker_entity_id : Eui64{},
        .talker_unique_id = ctx.binding.has_value() ? ctx.binding->talker_unique_id : uint16_t{0},
        .stream_id = ctx.srp.stream_id,
        .stream_dest_mac = ctx.srp.stream_dest_mac,
        .stream_vlan_id = ctx.srp.stream_vlan_id};
}

template <typename Sink>
[[nodiscard]] auto optional_sink_of(Sink const* const sink) noexcept -> std::optional<NanoAvbComponents::ListenerSink>
{
    return sink != nullptr ? std::optional{sink_of(*sink)} : std::nullopt;
}

}  // namespace

auto NanoAvbComponents::talker_stream(uint16_t const stream_index) const noexcept -> std::optional<TalkerStream>
{
    if (milan_acmp_talker != nullptr) {
        return talker_stream_of(milan_acmp_talker->get_stream(stream_index));
    }
    return talker_stream_of(acmp_talker.get_stream(stream_index));
}

auto NanoAvbComponents::listener_sink(uint16_t const stream_index) const noexcept -> std::optional<ListenerSink>
{
    if (milan_acmp_listener != nullptr) {
        return optional_sink_of(milan_acmp_listener->sink(stream_index));
    }
    return optional_sink_of(acmp_listener.get_stream(stream_index));
}

namespace {

/// The stream and SRP lines of the components summary (print_info).
void log_stream_components(logging::Logger log, size_t const talker_streams, size_t const listener_streams)
{
    log.status("  - NanoAvbAcmpTalker with {} streams", talker_streams);
    log.status("  - NanoAvbAcmpListener with {} streams", listener_streams);
    log.status("  - MvrpHandler");
    log.status("  - MsrpHandler");
}

}  // namespace

void NanoAvbComponents::print_info() const
{
    auto log = logging::console();
    log.status("Components initialized:");
    log.status("  - EntityModel with {} configuration(s)", entity_model.configuration_count());
    log.status("  - AemCommandHandler");
    log.status("  - NanoAvbAdpAdvertiser");
    log_stream_components(log, acmp_talker.max_streams(), acmp_listener.max_streams());
}

//
// AtdeccNetHandler implementation
//

void AtdeccNetHandler::on_ready(int64_t now_ns)
{
    ieee::Eui48 src_mac{};
    ieee::Eui48 dest_mac{};

    while (true) {
        auto result = context_.recv(&src_mac, &dest_mac, payload_buf_);
        if ((!result) || (*result <= 0)) {
            break;
        }
        auto const len = static_cast<size_t>(*result);
        dispatch_frame(now_ns, src_mac, {payload_buf_.data(), len});
    }
}

auto AtdeccNetHandler::send(ieee::Eui48 const& dest_mac, std::span<uint8_t const> payload) -> StatusValue<ssize_t>
{
    auto const sent = static_cast<ssize_t>(payload.size());
    if (AtdeccLocalPort::is_local_mac(dest_mac)) {
        // A local controller's address (known now, forgotten, or of a port
        // since closed): never the network's business.
        if (local_port_ != nullptr && local_port_->send(dest_mac, payload)) {
            return success(sent);
        }
        return failure(std::errc::host_unreachable);
    }
    if (local_port_ != nullptr && dest_mac.is_multicast()) {
        bool const local = local_port_->send(dest_mac, payload);
        if (!context_.valid()) {
            return local ? StatusValue<ssize_t>{sent} : failure(std::errc::network_unreachable);
        }
    }
    return context_.send(&dest_mac, payload);
}

void AtdeccNetHandler::attach_local_port(AtdeccLocalPort* const port)
{
    if (local_port_ != nullptr) {
        local_port_->set_receiver({});
        local_port_->set_on_client_gone({});
    }
    local_port_ = port;
    if (port == nullptr) {
        return;
    }
    port->set_receiver([this](int64_t const now_ns, ieee::Eui48 const& src_mac, std::span<uint8_t const> frame) {
        receive_local_frame(now_ns, src_mac, frame);
    });
    // A controller that has gone cannot deregister or release: drop its
    // registration (it holds a slot) and any acquisition (its MAC never comes
    // back to release it). Its entity ID may not be known to discovery.
    port->set_on_client_gone([this](ieee::Eui48 const& mac) { aem_handler_.forget_controller_at(mac); });
}

AtdeccNetHandler::~AtdeccNetHandler()
{
    // The Milan pair outlives this handler and sent through it.
    release_milan_acmp();
}

void AtdeccNetHandler::release_milan_acmp() noexcept
{
    // Only what this handler attached: a handler made later for the same
    // pair keeps its senders when this one goes.
    if (milan_talker_ != nullptr) {
        milan_talker_->detach_sender(this);
    }
    if (milan_listener_ != nullptr) {
        milan_listener_->detach_senders(this);
    }
    aem_handler_.detach_mvu_stream_inputs(this);
}

void AtdeccNetHandler::attach_mvu_stream_inputs()
{
    // Milan v1.3 5.5.3.2: a BIND_STREAM or UNBIND_STREAM is the sink's bind
    // or unbind event, whichever protocol brought it. The talker's last
    // advertisement goes with it, as with the ACMP command (dispatch_milan_acmp).
    aem_handler_.attach_mvu_stream_inputs(
        this,
        MvuStreamInputCallbacks{
            .binding_command =
                [this](atdecc::AcmpCommandResponse const& command, MvuStreamInputCallbacks::Respond const& respond) {
                    (void)milan_listener_->receive_mvu_binding_command(
                        command, aem_handler_.event_time(), respond, heard_advertisement_of(command.talker_entity_id));
                },
            .stream_input_info = [this](uint16_t const index) -> std::optional<atdecc::MvuGetStreamInputInfoExResponse> {
                auto const* const sink = milan_listener_->sink(index);
                return sink != nullptr ? std::optional{atdecc::milan_stream_input_info_ex(sink->context())} : std::nullopt;
            },
            .binding = [this](uint16_t const index) -> std::optional<atdecc::MilanBinding> {
                auto const* const sink = milan_listener_->sink(index);
                return sink != nullptr ? sink->context().binding : std::nullopt;
            }});
}

void AtdeccNetHandler::notify_stream_input_changes()
{
    // Milan v1.3 Table 5.21: a GET_STREAM_INPUT_INFO_EX notification when a
    // stream input's talker, Probing status, ACMP status or Talker
    // attribute registration changes. Looked for once a tick, after the
    // sinks' timers, so whatever changed an input (a command, a probe's
    // answer, an advertisement, SRP, a timer) is found in one place, and
    // with no command being answered every registered controller is told,
    // the one whose bind began the change too.
    milan_listener_->tell_stream_input_changes(
        [this](uint16_t const index) { (void)aem_handler_.notify_stream_input_info_ex(index); });
}

void AtdeccNetHandler::set_milan_acmp(NanoAvbMilanAcmpTalker* const talker, NanoAvbMilanAcmpListener* const listener)
{
    release_milan_acmp();
    milan_talker_ = talker;
    milan_listener_ = listener;
    if (talker != nullptr) {
        talker->attach_sender(this, [this](atdecc::AcmpCommandResponse const& pdu) { return route_acmp(pdu); });
    }
    if (listener != nullptr) {
        listener->attach_senders(
            this,
            [this](atdecc::AcmpCommandResponse const& pdu) { return route_acmp(pdu); },
            [this](atdecc::AcmpCommandResponse const& pdu) { return route_acmp(pdu); });
        attach_mvu_stream_inputs();
    }
}

auto AtdeccNetHandler::route_acmp(atdecc::AcmpCommandResponse const& pdu) -> bool
{
    return acmp_router_ ? acmp_router_(pdu) : send_acmp(pdu);
}

auto AtdeccNetHandler::send_acmp(atdecc::AcmpCommandResponse const& pdu) -> bool
{
    // The 56-octet form on Layer 2 (see setup_nanoavb_callbacks), which is
    // also the truncated ACMPDU Milan v1.3 5.5.2.2 asks for.
    std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
    return send(atdecc::ATDECC_MULTICAST_MAC, atdecc::acmp_serialize_2016(pdu, buf)).has_value();
}

void AtdeccNetHandler::tick_protocols(sm::TimePoint const now)
{
    adp_advertiser_.tick(now);
    follow_own_gptp(now);
    if (controller_side_.on_tick) {
        controller_side_.on_tick(now);  // this interface's own
    }
    if (avb_interface_ == 0) {
        tick_commands(now);  // ACMP and AEM are the entity's: ticked once, by interface 0's handler
    }
    if (adp_discovery_ != nullptr) {
        adp_discovery_->tick(now);
    }
}

void AtdeccNetHandler::tick_commands(sm::TimePoint const now)
{
    tick_acmp(now);
    aem_handler_.tick(now);  // AEM has LOCK / pending-acquire timeout checking
}

void AtdeccNetHandler::tick_acmp(sm::TimePoint const now)
{
    // The IEEE talker's timer answers the CONNECT_TX commands it holds for a MAAP address; the
    // Milan talker has none. One listener runs: the idle one's tick finds nothing due.
    acmp_talker_.tick(now);
    acmp_listener_.tick(now);
    if (milan_listener_ != nullptr) {
        milan_listener_->tick(now);
        notify_stream_input_changes();
    }
}

void AtdeccNetHandler::tick(int64_t now_ns)
{
    last_tick_time_ = sm::TimePoint{std::chrono::nanoseconds{now_ns}};
    tick_protocols(last_tick_time_);
    ++tick_count_;

    // Periodic telemetry (wall-clock gated; emitted only when a logger is set,
    // at Debug: state changes and warnings are logged where they happen).
    if (logger_.has_value() && ((now_ns - last_status_ns_) >= STATUS_INTERVAL_NS)) {
        last_status_ns_ = now_ns;
        log_status();
    }
}

void AtdeccNetHandler::log_status()
{
    int64_t const wakes = ptp_wake_count_ != nullptr ? ptp_wake_count_->load() : 0;

    // Count talker connections
    size_t talker_connections = 0;
    for (size_t i = 0; i < acmp_talker_.max_streams(); ++i) {
        talker_connections += acmp_talker_.connection_count(i);
    }

    // NOLINTNEXTLINE(bugprone-unchecked-optional-access) - tick() calls this only with a logger set
    logger_->debug(
        "ticks={} ptp_wakes={} adp={} acmp_t={} acmp_l={}",
        tick_count_,
        wakes,
        adp_advertiser_.state() != AdpAdvertiserState::Advertising ? logging::lit("Stopped")
            : adp_advertiser_.held()                               ? logging::lit("Held")
                                                                   : logging::lit("Advertising"),
        talker_connections,
        listener_connections());
}

auto AtdeccNetHandler::listener_connections() const -> size_t
{
    // Stream inputs whose CONNECT_RX completed, or under Milan those settled on their talker's stream.
    size_t count = 0;
    for (size_t i = 0; i < acmp_listener_.max_streams(); ++i) {
        auto const index = static_cast<uint16_t>(i);
        bool const milan_settled = (milan_listener_ != nullptr) && milan_listener_->is_settled(index);
        count += (acmp_listener_.is_connected(index) || milan_settled) ? 1U : 0U;
    }
    return count;
}

void AtdeccNetHandler::dispatch_frame(
    int64_t now_ns, ieee::Eui48 const& src_mac, std::span<uint8_t const> payload, bool const local)
{
    if (payload.empty()) {
        return;
    }
    // Convert nanoseconds to sm::TimePoint for protocol handlers
    auto const sm_now = sm::TimePoint{std::chrono::nanoseconds{now_ns}};

    // First byte is the AVTP subtype
    switch (payload[0]) {
        case avtp::AvtpSubtype::adp:
            dispatch_adp(src_mac, payload, sm_now, local);
            break;
        case avtp::AvtpSubtype::acmp:
            dispatch_acmp(payload, sm_now);
            break;
        case avtp::AvtpSubtype::aecp:
            dispatch_aecp(src_mac, payload, sm_now);
            break;
        default:
            // Unknown ATDECC subtype
            break;
    }
}

void AtdeccNetHandler::advertiser_receive(
    atdecc::AdpDu const& adp, ieee::Eui48 const& src_mac, sm::TimePoint const now, bool const local)
{
    // The local socket is not an AVB interface (Milan v1.2 Section 5.6.3): a local discover
    // is answered at once, to that controller alone, outside the advertise state machine.
    if (!local) {
        adp_advertiser_.receive_adpdu(adp, now);
    } else if (local_port_ != nullptr && adp_advertiser_.is_discover_for_us(adp)) {
        (void)adp_advertiser_.reply_available([&](atdecc::AdpDu const& du) { return local_port_->send(src_mac, as_bytes(du)); });
    }
}

void AtdeccNetHandler::dispatch_adp(
    ieee::Eui48 const& src_mac, std::span<uint8_t const> const payload, sm::TimePoint const now, bool const local)
{
    if (payload.size() < atdecc::AdpDu::LENGTH) {
        return;
    }
    atdecc::AdpDu adp{};
    span_load(adp, payload);
    advertiser_receive(adp, src_mac, now, local);
    if (adp_discovery_ != nullptr) {
        adp_discovery_->receive_adpdu(adp, src_mac, now);
    }
    note_adp(adp, now);
}

void AtdeccNetHandler::note_adp(atdecc::AdpDu const& adp, sm::TimePoint const now)
{
    // Milan v1.3 5.6.4: each bound sink follows its own talker's ADP, and a
    // settled sink keeps its stream when the talker departs (5.5.3.6.41). Each
    // sink hears the ADP of its own interface (8.3.2.2).
    if (milan_listener_ != nullptr) {
        milan_listener_->receive_adpdu(adp, now, avb_interface_);
    }
    if (!adp.is_entity_departing()) {
        return;
    }
    // IEEE 1722.1: a talker announcing ENTITY_DEPARTING must tear down any
    // listener sink still connected to it. ACMP alone only clears a sink on
    // an explicit controller DISCONNECT_RX, so otherwise the sink would
    // report connected (and hold its SRP reservation) forever after the
    // talker left. Under Milan this listener has no sink connected. The
    // listener is interface 0's until commands are routed by stream.
    if (avb_interface_ == 0) {
        (void)acmp_listener_.on_talker_departed(adp.entity_id, now);
    }
    // A departing controller's unsolicited registration on this interface is now stale; under
    // milan13 the handler leaves it to its controller monitor.
    (void)aem_handler_.controller_departed(adp.entity_id, avb_interface_);
}

void AtdeccNetHandler::dispatch_acmp(std::span<uint8_t const> const payload, sm::TimePoint const now)
{
    if (payload.size() < atdecc::AcmpDu::LENGTH) {
        return;
    }
    atdecc::AcmpDu acmp{};
    span_load(acmp, payload);
    dispatch_acmp_pdu(atdecc::acmp_command_response_from_pdu(acmp), now);
}

void AtdeccNetHandler::dispatch_acmp_pdu(atdecc::AcmpCommandResponse const& pdu, sm::TimePoint const now)
{
    if (acmp_filter_ && (!acmp_filter_(pdu))) {
        return;  // another interface's (Milan v1.3 8.3.2.5)
    }
    if (acmp_arrival_) {
        acmp_arrival_(avb_interface_);
    }
    dispatch_by_profile(pdu, now);
    if (acmp_arrival_) {
        acmp_arrival_(std::nullopt);
    }
}

void AtdeccNetHandler::dispatch_by_profile(atdecc::AcmpCommandResponse const& pdu, sm::TimePoint const now)
{
    // One ACMP implementation runs: the choice was made at start-up (NanoAvbComponents::use_milan_acmp).
    if ((milan_talker_ != nullptr) && (milan_listener_ != nullptr)) {
        dispatch_milan_acmp(pdu, now);
        return;
    }
    dispatch_ieee_acmp(pdu, now);
}

void AtdeccNetHandler::dispatch_milan_acmp(atdecc::AcmpCommandResponse const& pdu, sm::TimePoint const now)
{
    (void)milan_talker_->receive_command(pdu, now);
    (void)milan_listener_->receive_controller_command(pdu, now, heard_advertisement_of(pdu.talker_entity_id));
    (void)milan_listener_->receive_talker_response(pdu, now);
}

auto AtdeccNetHandler::heard_advertisement_of(Eui64 const& talker) const -> std::optional<atdecc::MilanHeardAdvertisement>
{
    auto const* const entity = adp_discovery_ != nullptr ? adp_discovery_->find_entity(talker) : nullptr;
    if (entity == nullptr) {
        return std::nullopt;
    }
    return atdecc::MilanHeardAdvertisement{.adp = entity->adpdu, .valid_until = entity->expiry_time};
}

void AtdeccNetHandler::follow_own_gptp(sm::TimePoint const now)
{
    auto const& adpdu = adp_advertiser_.adpdu();
    auto const stated =
        atdecc::MilanGptpState{.grandmaster_id = adpdu.gptp_grandmaster_id, .domain_number = adpdu.gptp_domain_number.get()};
    bool const changed = (stated.grandmaster_id != own_gptp_.grandmaster_id) || (stated.domain_number != own_gptp_.domain_number);
    own_gptp_ = stated;
    if (changed && recheck_adp_on_grandmaster_change_ && (milan_listener_ != nullptr)) {
        milan_listener_->recheck_advertisements(
            avb_interface_, [this](Eui64 const& talker) { return heard_advertisement_of(talker); }, now);
    }
}

void AtdeccNetHandler::dispatch_ieee_acmp(atdecc::AcmpCommandResponse const& pdu, sm::TimePoint const now)
{
    // Dispatch to talker (for commands addressed to us)
    (void)acmp_talker_.receive_command(pdu, now);

    // Dispatch to listener for controller commands or talker responses
    bool const listener_handled = acmp_listener_.receive_controller_command(pdu, now);
    (void)acmp_listener_.receive_talker_response(pdu, now);
    trace_listener_command(pdu, listener_handled);
}

void AtdeccNetHandler::trace_listener_command(atdecc::AcmpCommandResponse const& pdu, bool const handled) const
{
    // Diagnostic: trace listener-directed commands (CONNECT_RX=6,
    // DISCONNECT_RX=8, GET_RX_STATE=10) so a silent listener can be
    // distinguished from an unhandled one. Only for commands addressed
    // to OUR listener — the ACMP multicast carries every entity's
    // traffic, and a controller polling some OTHER listener's RX state
    // (seen ~1/s in the LA install) would otherwise flood the journal.
    auto const mt = pdu.message_type();
    if (((mt != 6) && (mt != 8) && (mt != 10)) || (pdu.listener_entity_id != acmp_listener_.entity_id())) {
        return;
    }
    logger_.value_or(logging::console())
        .status(
            "[acmp-rx] mt={} target_listener={} my_listener={} handled={} state={}",
            mt,
            logging::embed<24>(ieee::to_string(pdu.listener_entity_id).view()),
            logging::embed<24>(ieee::to_string(acmp_listener_.entity_id()).view()),
            handled ? 1 : 0,
            static_cast<int>(acmp_listener_.current_state()));
}

void AtdeccNetHandler::dispatch_aecp(ieee::Eui48 const& src_mac, std::span<uint8_t const> const payload, sm::TimePoint const now)
{
    // AECP/AEM message - process and send unicast response
    if (controller_side_.on_aecp && controller_side_.on_aecp(payload, now)) {
        return;  // a response to the entity's own controller side
    }
    auto const our_entity_id = adp_advertiser_.adpdu().entity_id;
    // Advance the handler's clock so a LOCK/ACQUIRE deadline set while
    // processing this command is relative to now, not epoch 0 (tick()
    // above then checks those deadlines each reactor tick).
    aem_handler_.set_event_time(now);
    (void)aem_handler_.process_packet(src_mac, payload, our_entity_id, avb_interface_);
}

//
// NanoAvbComponents constructor
//

// Wire each handler against the *member* `entity_model`. Member init runs in
// declaration order (entity_model first), so the references the handlers take
// point at the final, stable member — valid for the object's whole lifetime
// because NanoAvbComponents is non-movable. ACMP gets the entity id by value.
NanoAvbComponents::NanoAvbComponents(
    EntityModel model,
    AdpAdvertiserConfig const adp_config,
    size_t const talker_max_streams,
    size_t const talker_max_listeners,
    size_t const listener_max_streams)
    : entity_model{std::move(model)}
    , aem_handler{entity_model}
    , adp_advertiser{entity_model.get_entity(), AdpAdvertiserCallbacks{}, adp_config}
    , acmp_talker{entity_model.get_entity().entity_id, AcmpTalkerCallbacks{}, talker_max_streams, talker_max_listeners}
    , acmp_listener{entity_model.get_entity().entity_id, AcmpListenerCallbacks{}, listener_max_streams}
    , mvrp_handler{statusbar::srp::mvrp::MvrpConfig{}, MvrpCallbacks{}}
    , msrp_handler{entity_msrp_config(), MsrpCallbacks{}}
    , entity_{entity_model.get_entity()}
    , adp_config_{adp_config}
{}

namespace {

/// Resolve the ENTITY descriptor (config 0, index 0) from a symbol-aware handler so
/// ADP + ACMP can read entity_id/capabilities. Goes through on_get_entity so the
/// handler's runtime patches (e.g. entity_id derived from the NIC MAC) are applied.
auto resolve_entity_descriptor(AemEntityHandler& handler) -> DescriptorEntity
{
    DescriptorEntity desc{};
    (void)handler.on_get_entity(
        DescriptorId{
            .ref = {.configuration_index = 0, .descriptor_type = atdecc::aem::DESCRIPTOR_ENTITY, .descriptor_index = 0},
            .symbol = 0},
        desc);
    return desc;
}

}  // namespace

NanoAvbComponents::NanoAvbComponents(
    AemEntityHandler& handler,
    AdpAdvertiserConfig const adp_config,
    size_t const talker_max_streams,
    size_t const talker_max_listeners,
    size_t const listener_max_streams)
    : NanoAvbComponents{
          handler, resolve_entity_descriptor(handler), adp_config, talker_max_streams, talker_max_listeners, listener_max_streams}
{}

NanoAvbComponents::NanoAvbComponents(
    AemEntityHandler& handler,
    DescriptorEntity const& entity,
    AdpAdvertiserConfig const adp_config,
    size_t const talker_max_streams,
    size_t const talker_max_listeners,
    size_t const listener_max_streams)
    : entity_model{EntityModelConfig::none()}  // empty, and no room kept: the handler serves the descriptors
    , aem_handler{handler}
    , adp_advertiser{entity, AdpAdvertiserCallbacks{}, adp_config}
    , acmp_talker{entity.entity_id, AcmpTalkerCallbacks{}, talker_max_streams, talker_max_listeners}
    , acmp_listener{entity.entity_id, AcmpListenerCallbacks{}, listener_max_streams}
    , mvrp_handler{statusbar::srp::mvrp::MvrpConfig{}, MvrpCallbacks{}}
    , msrp_handler{entity_msrp_config(), MsrpCallbacks{}}
    , entity_{entity}
    , adp_config_{adp_config}
{}

NanoAvbComponents::InterfaceProtocols::InterfaceProtocols(
    DescriptorEntity const& entity, AdpAdvertiserConfig const& adp_config, uint16_t const avb_interface)
    : adp{entity, AdpAdvertiserCallbacks{}, adp_config}
    , mvrp{statusbar::srp::mvrp::MvrpConfig{}, MvrpCallbacks{}}
    , msrp{statusbar::srp::msrp::MsrpConfig{}, MsrpCallbacks{}}
{
    adp.set_interface_index(avb_interface);
}

auto NanoAvbComponents::add_avb_interface() -> StatusValue<uint16_t>
{
    if (avb_interface_count() >= MAX_AVB_INTERFACES) {
        return failure(std::errc::result_out_of_range);
    }
    auto const index = static_cast<uint16_t>(avb_interface_count());
    auto& added = further_.at(further_count_) = make_model_ptr<InterfaceProtocols>(resource_, entity_, adp_config_, index);
    advertise_as_the_first_does(added->adp);
    ++further_count_;
    return success(index);
}

void NanoAvbComponents::advertise_as_the_first_does(NanoAvbAdpAdvertiser& further)
{
    if (acmp_is_milan()) {
        further.use_milan_advertise();
    }
    // The IDENTIFY control is the entity's, found before this interface was added: every
    // interface's ADPDU names it (IEEE 1722.1-2021 6.2.2.9, 6.2.2.19).
    if (auto const identify = adp_advertiser.identify_control_index()) {
        further.set_identify_control_index(*identify);
    }
}

namespace {

/// A command to a talker (CONNECT_TX, DISCONNECT_TX, GET_TX_STATE, GET_TX_CONNECTION; Milan's PROBE_TX is a
/// CONNECT_TX), or a talker's response to one.
[[nodiscard]] constexpr auto is_talker_message(uint8_t const type) noexcept -> bool
{
    return (type <= atdecc::ACMP_MESSAGE_TYPE_GET_TX_STATE_RESPONSE) ||
        (type == atdecc::ACMP_MESSAGE_TYPE_GET_TX_CONNECTION_COMMAND) ||
        (type == atdecc::ACMP_MESSAGE_TYPE_GET_TX_CONNECTION_RESPONSE);
}

/// ACMP's commands have even message types, their responses odd.
[[nodiscard]] constexpr auto is_command(uint8_t const type) noexcept -> bool
{
    return (type & 1U) == 0;
}

/// The interface @p table names for @p stream, 0 past it.
[[nodiscard]] auto interface_in(std::span<uint8_t const> const table, uint16_t const stream) noexcept -> uint16_t
{
    return stream < table.size() ? table[stream] : uint16_t{0};
}

}  // namespace

void NanoAvbComponents::set_talker_stream_interface(uint16_t const stream, uint16_t const avb_interface) noexcept
{
    if (stream < talker_interfaces_.size()) {
        talker_interfaces_.at(stream) = static_cast<uint8_t>(avb_interface);
    }
}

void NanoAvbComponents::set_listener_stream_interface(uint16_t const stream, uint16_t const avb_interface) noexcept
{
    if (stream < listener_interfaces_.size()) {
        listener_interfaces_.at(stream) = static_cast<uint8_t>(avb_interface);
    }
}

auto NanoAvbComponents::talker_stream_interface(uint16_t const stream) const noexcept -> uint16_t
{
    return interface_in(talker_interfaces_, stream);
}

auto NanoAvbComponents::listener_stream_interface(uint16_t const stream) const noexcept -> uint16_t
{
    return interface_in(listener_interfaces_, stream);
}

auto NanoAvbComponents::acmp_received_on(atdecc::AcmpCommandResponse const& pdu, uint16_t const avb_interface) const noexcept
    -> bool
{
    auto const type = pdu.message_type();
    auto const us = acmp_talker.entity_id();
    if (is_talker_message(type) && is_command(type) && (pdu.talker_entity_id == us)) {
        return talker_stream_interface(pdu.talker_unique_id) == avb_interface;  // to one of our talker streams
    }
    if (pdu.listener_entity_id == us) {
        if (auto const taken = listener_acmp_received_on(pdu, avb_interface)) {
            return *taken;
        }
    }
    return avb_interface == 0;
}

auto NanoAvbComponents::listener_acmp_received_on(
    atdecc::AcmpCommandResponse const& pdu, uint16_t const avb_interface) const noexcept -> std::optional<bool>
{
    auto const type = pdu.message_type();
    bool const controller_command = (!is_talker_message(type)) && is_command(type);
    if (controller_command && acmp_is_milan() && (pdu.listener_unique_id < listener_interfaces_.size())) {
        return true;  // a controller's, taken on either interface
    }
    if (controller_command || (is_talker_message(type) && (!is_command(type)))) {
        return listener_stream_interface(pdu.listener_unique_id) == avb_interface;  // to one of our listener streams
    }
    return std::nullopt;
}

auto NanoAvbComponents::acmp_interface_for(atdecc::AcmpCommandResponse const& pdu) const noexcept -> uint16_t
{
    auto const type = pdu.message_type();
    return is_talker_message(type) && (!is_command(type)) ? talker_stream_interface(pdu.talker_unique_id)
                                                          : listener_stream_interface(pdu.listener_unique_id);
}

auto NanoAvbComponents::send_acmp(atdecc::AcmpCommandResponse const& pdu) -> bool
{
    // The 56-octet form on Layer 2 (see setup_nanoavb_callbacks), which is
    // also the truncated ACMPDU Milan v1.3 5.5.2.2 asks for.
    std::array<uint8_t, atdecc::AcmpDu2021::LENGTH> buf{};
    auto const type = pdu.message_type();
    bool const to_controller = acmp_arrival_.has_value() && acmp_is_milan() && (!is_talker_message(type)) && (!is_command(type));
    auto const out = to_controller ? *acmp_arrival_ : acmp_interface_for(pdu);
    return send_atdecc(out, atdecc::ATDECC_MULTICAST_MAC, atdecc::acmp_serialize_2016(pdu, buf));
}

void NanoAvbComponents::set_atdecc_sender(uint16_t const avb_interface, AtdeccSendFn send) noexcept
{
    if (avb_interface < atdecc_senders_.size()) {
        atdecc_senders_.at(avb_interface) = std::move(send);
    }
}

auto NanoAvbComponents::send_atdecc(uint16_t const avb_interface, Eui48 const& dest, std::span<uint8_t const> const pdu) -> bool
{
    return (avb_interface < atdecc_senders_.size()) && atdecc_senders_.at(avb_interface) &&
        atdecc_senders_.at(avb_interface)(dest, pdu);
}

auto NanoAvbComponents::adp(uint16_t const avb_interface) noexcept -> NanoAvbAdpAdvertiser&
{
    STATUSBAR_ASSERT(avb_interface <= further_count_);
    return avb_interface == 0 ? adp_advertiser : further_.at(avb_interface - 1U)->adp;
}

auto NanoAvbComponents::adp(uint16_t const avb_interface) const noexcept -> NanoAvbAdpAdvertiser const&
{
    STATUSBAR_ASSERT(avb_interface <= further_count_);
    return avb_interface == 0 ? adp_advertiser : further_.at(avb_interface - 1U)->adp;
}

auto NanoAvbComponents::mvrp(uint16_t const avb_interface) noexcept -> MvrpHandler&
{
    STATUSBAR_ASSERT(avb_interface <= further_count_);
    return avb_interface == 0 ? mvrp_handler : further_.at(avb_interface - 1U)->mvrp;
}

auto NanoAvbComponents::mvrp(uint16_t const avb_interface) const noexcept -> MvrpHandler const&
{
    STATUSBAR_ASSERT(avb_interface <= further_count_);
    return avb_interface == 0 ? mvrp_handler : further_.at(avb_interface - 1U)->mvrp;
}

auto NanoAvbComponents::msrp(uint16_t const avb_interface) const noexcept -> MsrpHandler<> const&
{
    STATUSBAR_ASSERT(avb_interface <= further_count_);
    return avb_interface == 0 ? msrp_handler : further_.at(avb_interface - 1U)->msrp;
}

auto NanoAvbComponents::msrp(uint16_t const avb_interface) noexcept -> MsrpHandler<>&
{
    STATUSBAR_ASSERT(avb_interface <= further_count_);
    return avb_interface == 0 ? msrp_handler : further_.at(avb_interface - 1U)->msrp;
}

//
// NanoAvbComponentsBuilder implementation
//

auto NanoAvbComponentsBuilder::build(sm::TimePoint const now) -> StatusValue<std::unique_ptr<NanoAvbComponents>>
{
    // Validate required components
    if (!has_entity_model_) {
        return failure(make_error_code(NanoAvbError::InvalidConfiguration));
    }

    // Validate VLAN ID
    if ((default_vlan_id_ == 0) || (default_vlan_id_ >= 4095)) {
        return failure(make_error_code(NanoAvbError::InvalidVlanId));
    }

    // Construct in place on the heap (non-movable type); the constructor wires
    // all internal cross-references against the owned entity model.
    auto components = std::make_unique<NanoAvbComponents>(
        std::move(entity_model_), adp_config_, talker_max_streams_, talker_max_listeners_, listener_max_streams_);

    // Post-construction setup that needs builder-supplied values.
    if (auto const declared = components->mvrp_handler.register_vlan(default_vlan_id_, now); !declared) {
        return failure(declared.error());
    }
    components->msrp_handler.set_domain(sr_domain_);

    return success(std::move(components));
}

//
// NanoAvbNetHandlers implementation
//

namespace {

/// Hand @p handler to the reactor when its socket opened and keep it in
/// @p unopened when it did not, so the pointer returned is good either way.
template <typename Handler>
auto place_handler(
    net::MessageReactor& reactor, std::unique_ptr<Handler> handler, std::unique_ptr<Handler>& unopened, Status& opened) -> Handler*
{
    Handler* const raw = handler.get();
    opened = raw->open_status();
    if (opened.has_value()) {
        reactor.add(std::move(handler));
    } else {
        unopened = std::move(handler);
    }
    return raw;
}

}  // namespace

void NanoAvbNetHandlers::wire_discovery_ageout()
{
    // Wire discovery ageout -> listener teardown. A talker that is powered off never
    // sends ENTITY_DEPARTING, so the explicit-departing path in dispatch_frame can't
    // catch it; the discovery database expires the stale entity and fires this, which
    // tears down any sink still connected to it. The AtdeccNetHandler feeds this
    // discovery received ADPDUs and ticks it. (A Milan sink times its own talker out,
    // 5.6.4.5.4; the IEEE 1722.1 listener then has no sink to tear down.)
    AdpDiscoveryCallbacks discovery_callbacks{};
    discovery_callbacks.on_entity_departing = [this](Eui64 id, sm::TimePoint now) {
        if (avb_interface_ == 0) {  // the listener is interface 0's until commands are routed by stream
            (void)components_->acmp_listener.on_talker_departed(id, now);
        }
        // Aged-out controller: its registration on this interface is stale too, and goes the same way.
        (void)components_->aem_handler.controller_departed(id, avb_interface_);
    };
    discovery_.set_callbacks(std::move(discovery_callbacks));
}

auto NanoAvbNetHandlers::make_atdecc_handler() -> std::unique_ptr<AtdeccNetHandler>
{
    auto atdecc = std::make_unique<AtdeccNetHandler>(
        interface_name_,
        components_->adp(avb_interface_),
        components_->acmp_talker,
        components_->acmp_listener,
        components_->aem_handler);
    wire_discovery_ageout();
    atdecc->set_adp_discovery(&discovery_);
    atdecc->set_avb_interface(avb_interface_);
    wire_acmp(*atdecc);
    return atdecc;
}

void NanoAvbNetHandlers::wire_acmp(AtdeccNetHandler& atdecc)
{
    atdecc.set_acmp_filter([components = components_, avb_interface = avb_interface_](atdecc::AcmpCommandResponse const& pdu) {
        return components->acmp_received_on(pdu, avb_interface);
    });
    atdecc.set_acmp_arrival([components = components_](std::optional<uint16_t> const i) { components->note_acmp_arrival(i); });
    // Null for an entity that runs IEEE 1722.1 ACMP: nothing changes for it. Interface 0's handler holds the Milan
    // pair's senders; a further one dispatches to the pair the commands for its streams.
    if (avb_interface_ == 0) {
        atdecc.set_milan_acmp(components_->milan_acmp_talker.get(), components_->milan_acmp_listener.get());
    } else {
        atdecc.share_milan_acmp(components_->milan_acmp_talker.get(), components_->milan_acmp_listener.get());
    }
}

void NanoAvbNetHandlers::add_to_reactor(net::MessageReactor& reactor)
{
    mvrp_ptr_ = place_handler(
        reactor, std::make_unique<MvrpNetHandler>(interface_name_, components_->mvrp(avb_interface_)), unopened_mvrp_, mvrp_open_);
    msrp_ptr_ = place_handler(
        reactor, std::make_unique<MsrpNetHandler>(interface_name_, components_->msrp(avb_interface_)), unopened_msrp_, msrp_open_);
    atdecc_ptr_ = place_atdecc_handler(reactor);
    gptp_ptr_ = place_handler(reactor, std::make_unique<GptpAnnounceHandler>(interface_name_), unopened_gptp_, gptp_open_);
}

auto NanoAvbNetHandlers::place_atdecc_handler(net::MessageReactor& reactor) -> AtdeccNetHandler*
{
    auto atdecc = make_atdecc_handler();
    atdecc_open_ = atdecc->open_status();
    open_local_port(reactor, *atdecc);
    AtdeccNetHandler* const raw = atdecc.get();
    if (atdecc_open_.has_value() || local_ptr_ != nullptr) {
        reactor.add(std::move(atdecc));
    } else {
        unopened_atdecc_ = std::move(atdecc);
    }
    return raw;
}

void NanoAvbNetHandlers::open_local_port(net::MessageReactor& reactor, AtdeccNetHandler& atdecc)
{
    if (local_port_config_.path.empty()) {
        return;
    }
    auto port = AtdeccLocalPort::open(local_port_config_);
    if (!port) {
        local_port_error_ = port.error();
        return;
    }
    local_ptr_ = port->get();
    atdecc.attach_local_port(local_ptr_);
    reactor.add(std::move(*port));
}

void NanoAvbNetHandlers::close_local_port()
{
    if (local_ptr_ == nullptr) {
        return;
    }
    // Closing first forgets its controllers through the entity (their
    // registrations and acquisition go); then nothing more reaches it.
    local_ptr_->close();  // finished(): the reactor drops it
    atdecc_ptr_->attach_local_port(nullptr);
    local_ptr_ = nullptr;
}

namespace {

/// "OK" or "FAIL", for the handlers' status line.
[[nodiscard]] auto ok_or_fail(Status const& opened) noexcept -> logging::StaticStr
{
    return logging::static_str(opened.has_value() ? "OK" : "FAIL");
}

/// A warning for a handler of @p protocol whose socket did not open on @p name, with why.
void warn_unopened(logging::StrLit const protocol, logging::ShortStr<16> const& name, Status const& opened)
{
    if (!opened.has_value()) {
        logging::console().warning(
            "Warning: Could not open {} socket on {}: {}", protocol, name, logging::embed<40>(opened.error().message()));
    }
}

}  // namespace

void NanoAvbNetHandlers::print_status() const
{
    logging::console().status(
        "Network handlers: MVRP={} MSRP={} ATDECC={} gPTP={}",
        ok_or_fail(mvrp_open_),
        ok_or_fail(msrp_open_),
        ok_or_fail(atdecc_open_),
        ok_or_fail(gptp_open_));
}

void NanoAvbNetHandlers::print_warnings(std::string_view interface_name) const
{
    auto const name = logging::embed<16>(interface_name);
    warn_unopened("MVRP", name, mvrp_open_);
    warn_unopened("MSRP", name, msrp_open_);
    warn_unopened("ATDECC", name, atdecc_open_);
    if (local_port_error_) {
        logging::console().warning(
            "Warning: Could not open local ATDECC socket {}: {}",
            logging::embed<24>(local_port_config_.path),
            logging::embed<32>(local_port_error_.message()));
    }
    warn_unopened("gPTP", name, gptp_open_);
}

namespace {
void setup_acmp_callbacks(NanoAvbComponents& components);
void setup_aecp_callbacks(NanoAvbComponents& components, NanoAvbNetHandlers& handlers);
void setup_srp_callbacks(NanoAvbComponents& components, NanoAvbNetHandlers& handlers);
void setup_gptp_callbacks(NanoAvbComponents& components, NanoAvbNetHandlers& handlers);
}  // namespace

void setup_nanoavb_callbacks(NanoAvbComponents& components, NanoAvbNetHandlers& handlers)
{
    // The ATDECC sender of this interface, which the AEM sends are routed to.
    components.set_atdecc_sender(handlers.avb_interface(), [&handlers](Eui48 const& dest, std::span<uint8_t const> pdu) {
        auto& atdecc = handlers.atdecc_handler();
        return atdecc.send(dest, pdu).has_value();  // a local port is reached without the socket
    });
    // ADP: send Entity Available/Departing to multicast, on the AVB interface these handlers serve.
    components.adp(handlers.avb_interface())
        .set_callbacks(AdpAdvertiserCallbacks{.send_adpdu = [&handlers](atdecc::AdpDu const& adpdu) -> bool {
            auto& atdecc = handlers.atdecc_handler();
            return atdecc.send(atdecc::ATDECC_MULTICAST_MAC, as_bytes(adpdu)).has_value();
        }});
    // The Milan pair's ACMP leaves by its stream's interface, whichever handler holds its senders.
    handlers.atdecc_handler().set_acmp_router(
        [&components](atdecc::AcmpCommandResponse const& pdu) { return components.send_acmp(pdu); });
    if (handlers.avb_interface() == 0) {  // the entity-wide ACMP and AEM senders, set once
        setup_acmp_callbacks(components);
        setup_aecp_callbacks(components, handlers);
    }
    setup_srp_callbacks(components, handlers);
    setup_gptp_callbacks(components, handlers);
}

namespace {

/// setup_nanoavb_callbacks()'s ACMP sends.
void setup_acmp_callbacks(NanoAvbComponents& components)
{
    // ACMP talker responses and listener commands and responses go to the ACMP multicast address out of their
    // stream's AVB interface (NanoAvbComponents::send_acmp). On Layer 2 they must be the 56-octet
    // (control_data_length=44) short form: real talkers and listeners silently drop the 96-octet extended PDU.
    components.acmp_talker.set_callbacks(AcmpTalkerCallbacks{
        .tx_response = [&components](atdecc::AcmpCommandResponse const& resp) { return components.send_acmp(resp); }});
    components.acmp_listener.set_callbacks(AcmpListenerCallbacks{
        .tx_command = [&components](atdecc::AcmpCommandResponse const& cmd) { return components.send_acmp(cmd); },
        .tx_response = [&components](atdecc::AcmpCommandResponse const& resp) { return components.send_acmp(resp); }});
}

/// setup_nanoavb_callbacks()'s AECP AEM sends.
void setup_aecp_callbacks(NanoAvbComponents& components, NanoAvbNetHandlers& handlers)
{
    // AECP AEM: send responses unicast to controller (unlike ADP/ACMP which use
    // multicast). Field setter, NOT set_callbacks: replacing the whole struct
    // would wipe callbacks installed before start (identify_changed,
    // get_counters, get_stream_info).
    // Each send leaves by the AVB interface the handler says it goes out of: the one its command came in on, or
    // the one its controller registered on (Milan v1.3 8.3.2.5, 8.3.2.3.5).
    components.aem_handler.set_send_response([&components](ieee::Eui48 const& dest_mac, std::span<uint8_t const> response) {
        return components.send_atdecc(components.aem_handler.sending_interface(), dest_mac, response);
    });
    components.aem_handler.set_avb_interface_count(static_cast<uint16_t>(components.avb_interface_count()));

    // Unsolicited notifications are addressed FROM us: seed the handler's entity_id
    // from the advertiser so they carry the right target even before the first
    // command (e.g. an IDENTIFY button pressed at startup). process_packet keeps it
    // current thereafter.
    components.aem_handler.set_entity_id(components.adp_advertiser.adpdu().entity_id);
}

/// setup_nanoavb_callbacks()'s MVRP and MSRP sends, on the AVB interface the handlers serve.
void setup_srp_callbacks(NanoAvbComponents& components, NanoAvbNetHandlers& handlers)
{
    // MVRP and MSRP: send packets to multicast. Field setters, NOT
    // set_callbacks: replacing the whole struct would wipe the hooks the
    // entity installed before start (on_domain_adopted, on_talker_listener),
    // and the entity would stop following the Domain it adopts.
    components.mvrp(handlers.avb_interface()).set_send_packet([&handlers](std::span<uint8_t const> packet) -> bool {
        auto& mvrp = handlers.mvrp_handler();
        if (!mvrp.valid()) {
            return false;
        }
        return mvrp.send(MVRP_MULTICAST_MAC, packet).has_value();
    });

    components.msrp(handlers.avb_interface()).set_send_packet([&handlers](std::span<uint8_t const> packet) -> bool {
        auto& msrp = handlers.msrp_handler();
        if (!msrp.valid()) {
            return false;
        }
        return msrp.send(MSRP_MULTICAST_MAC, packet).has_value();
    });
}

/// setup_nanoavb_callbacks()'s gPTP Announce and path trace callbacks.
void setup_gptp_callbacks(NanoAvbComponents& components, NanoAvbNetHandlers& handlers)
{
    // gPTP Announce: the grandmaster in force, gained, changed or lost, is
    // reported the same way to ADP and to the registered controllers.
    handlers.gptp_handler().set_callbacks(GptpAnnounceCallbacks{
        .grandmaster_id_changed =
            [&components,
             &handlers](int64_t now_ns, gptp::ClockIdentity const& grandmaster_id, gptp::AnnounceMessage const& announce) -> void {
            auto const id = grandmaster_id.span();
            logging::console().status(
                "gPTP: Grandmaster changed to {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} "
                "(priority1={}, priority2={}, steps={})",
                id[0],
                id[1],
                id[2],
                id[3],
                id[4],
                id[5],
                id[6],
                id[7],
                announce.grandmaster_priority1.get(),
                announce.grandmaster_priority2.get(),
                announce.steps_removed.get());
            report_grandmaster(components, grandmaster_id, announce.header.domain_number.get(), handlers.avb_interface());
        },
        .grandmaster_lost = [&components, &handlers](int64_t const now_ns) -> void {
            logging::console().status(
                "gPTP: Grandmaster lost ({})", logging::static_str(handlers.gptp_handler().grandmaster_lost_reason()));
            auto const* last = handlers.gptp_handler().last_announce();
            report_grandmaster(
                components,
                handlers.avb_interface() == 0 ? grandmaster_after_loss(components) : gptp::ClockIdentity{},
                last != nullptr ? last->header.domain_number.get() : 0,
                handlers.avb_interface());
        }});

    // A new path trace, or none, is an unsolicited GET_AS_PATH (IEEE 1722.1-2021 Clause 7.4.41).
    // Apart from the callbacks above, which integrators replace whole.
    handlers.gptp_handler().set_on_path_trace_changed([&components, &handlers](int64_t /*now_ns*/) -> void {
        (void)components.aem_handler.notify_as_path_changed(handlers.avb_interface());
    });
}

}  // namespace

auto grandmaster_after_loss(NanoAvbComponents const& components) -> gptp::ClockIdentity
{
    // ADP names what GET_AVB_INFO answers: the entity's own clock while it is grandmaster (Milan v1.3
    // Section 4.2.6.2.1), else none.
    auto const info = components.aem_handler.avb_info(0);
    return info.has_value() ? gptp::ClockIdentity{info->gptp_grandmaster_id.to_uint64()} : gptp::ClockIdentity{};
}

void report_grandmaster(
    NanoAvbComponents& components, gptp::ClockIdentity const& grandmaster_id, uint8_t const domain, uint16_t const avb_interface)
{
    components.adp(avb_interface).set_gptp_info(grandmaster_id, domain);
    components.adp(avb_interface).notify_entity_changed();
    // IEEE 1722.1 7.5.2: a grandmaster change is also an unsolicited
    // GET_AVB_INFO to the registered controllers (no-op until an entity wires
    // get_avb_info).
    (void)components.aem_handler.notify_avb_info_changed(avb_interface);
}

void NanoAvbComponents::map_memory(MemoryMap& map, std::string_view const at) const
{
    map_protocols(map, at);
    map_further(map, at);
    map.member(at, "parsed model store", sizeof(entity_model), MemoryKind::fixed, "empty: a handler serves the descriptors");
    map.member(
        at,
        "stream interfaces",
        sizeof(talker_interfaces_) + sizeof(listener_interfaces_),
        MemoryKind::build,
        "STATUSBAR_MAX_ENTITY_STREAMS");
    map.member(at, "ATDECC senders", sizeof(atdecc_senders_), MemoryKind::build, "STATUSBAR_MAX_AVB_INTERFACES");
}

void NanoAvbComponents::map_protocols(MemoryMap& map, std::string_view const at) const
{
    aem_handler.map_memory(map, map.member(at, "AEM command handler", sizeof(aem_handler), MemoryKind::fixed));
    acmp_talker.map_memory(map, map.member(at, "ACMP talker", sizeof(acmp_talker), MemoryKind::fixed));
    acmp_listener.map_memory(map, map.member(at, "ACMP listener", sizeof(acmp_listener), MemoryKind::fixed));
    mvrp_handler.map_memory(map, map.member(at, "MVRP", sizeof(mvrp_handler), MemoryKind::fixed));
    msrp_handler.map_memory(map, map.member(at, "MSRP", sizeof(msrp_handler), MemoryKind::fixed));
    map.member(at, "ADP advertiser", sizeof(adp_advertiser), MemoryKind::fixed);
}

void NanoAvbComponents::map_further(MemoryMap& map, std::string_view const at) const
{
    // Made from the resource set_memory_resource() gave: an entity's own.
    if (milan_acmp_talker != nullptr) {
        map.block(at, "Milan ACMP talker", sizeof(*milan_acmp_talker), MemoryKind::fixed, "the Milan profile's");
    }
    if (milan_acmp_listener != nullptr) {
        map.block(at, "Milan ACMP listener", sizeof(*milan_acmp_listener), MemoryKind::fixed, "the Milan profile's");
    }
    for (size_t i = 0; i < further_count_; ++i) {
        map.block(
            at,
            "AVB interface " + std::to_string(i + 1) + " protocols",
            sizeof(*further_.at(i)),
            MemoryKind::fixed,
            "ADP, MVRP and MSRP of a further interface");
    }
}

}  // namespace statusbar::nanoavb
