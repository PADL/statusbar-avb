#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// NanoAVB Network Components
/// Provides network handlers for MVRP, MSRP, ATDECC, and gPTP protocols
/// with reactor integration for non-blocking I/O

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/avtp/avtp_maap_handler.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/gptp/gptp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_telemetry_counter.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/nanoavb/nanoavb_acmp.hpp"
#include "statusbar/nanoavb/nanoavb_adp.hpp"
#include "statusbar/nanoavb/nanoavb_base.hpp"
#include "statusbar/nanoavb/nanoavb_entity.hpp"
#include "statusbar/nanoavb/nanoavb_entity_model.hpp"
#include "statusbar/nanoavb/nanoavb_local_port.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/nanoavb/nanoavb_milan_acmp.hpp"
#include "statusbar/nanoavb/nanoavb_model_table.hpp"
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_rawnet.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/srp/srp_capacity.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <memory_resource>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <variant>
#include <vector>

namespace statusbar::nanoavb {

// Import protocol constants from ieee module
using ieee::protocols::ETHERTYPE_AVTP;
using ieee::protocols::ETHERTYPE_MSRP;
using ieee::protocols::ETHERTYPE_MVRP;
using ieee::protocols::MAAP_MULTICAST_MAC;
using ieee::protocols::MSRP_MULTICAST_MAC;
using ieee::protocols::MVRP_MULTICAST_MAC;

//
// The raw socket of the MVRP, MSRP and ATDECC handlers
//

/// A handler's raw socket, which a test may stand in for. With a send tap set
/// a frame goes to the tap and not to the socket, and the handler counts as
/// open: what it sends can be read with no network, for an interface that
/// does not exist.
class TappableRawnetContext
{
  public:
    /// Takes a frame in place of the socket: true when it was "sent".
    using SendTapFn = statusbar::sg14::inplace_function<bool(ieee::Eui48 const& dest, std::span<uint8_t const> payload), 32>;

    template <typename... Args>
    auto open(Args&&... args)
    {
        return raw_.open(std::forward<Args>(args)...);
    }

    template <typename... Args>
    auto recv(Args&&... args)
    {
        return raw_.recv(std::forward<Args>(args)...);
    }

    [[nodiscard]] auto send(ieee::Eui48 const* const dest, std::span<uint8_t const> const payload) -> StatusValue<ssize_t>
    {
        if (!tap_) {
            return raw_.send(dest, payload);
        }
        return tap_(*dest, payload) ? StatusValue<ssize_t>{static_cast<ssize_t>(payload.size())}
                                    : StatusValue<ssize_t>{failure(std::errc::io_error)};
    }

    [[nodiscard]] auto valid() const noexcept -> bool { return raw_.valid() || static_cast<bool>(tap_); }
    [[nodiscard]] auto fd() const noexcept -> int { return raw_.fd(); }
    void set_send_tap(SendTapFn tap) noexcept { tap_ = std::move(tap); }

  private:
    net::RawnetContext raw_{};
    SendTapFn tap_{};
};

//
// MVRP Network Handler
//

/// MVRP Network Handler - receives/sends MVRP packets via Pollable interface.
/// Handles periodic ticks for MVRP state machine.
///
/// Threading: All methods (on_ready, tick) are called from
/// the reactor's poll thread. Must not block — long operations should
/// be deferred. Must not throw — errors should be logged and dropped.
class MvrpNetHandler : public net::Pollable
{
  public:
    static constexpr int PROTOCOL_TICK_PERIOD_MS = 10;

    /// @param interface_name The network interface name
    /// @param handler Reference to the MVRP protocol handler
    MvrpNetHandler(std::string_view interface_name, MvrpHandler& handler)
        : handler_{handler}
    {
        // A constructor has nobody to hand the result to: it is kept, with the
        // error that says why, for open_status(). NanoAvbNetHandlers::add_to_reactor()
        // reads that: a handler that did not open stays off the reactor and is warned of.
        opened_ = context_.open(interface_name, ETHERTYPE_MVRP, &MVRP_MULTICAST_MAC);
    }

    /// Whether the handler can send and receive: success, or the error its socket's open gave
    /// (socket_status).
    [[nodiscard]] auto open_status() const noexcept -> Status { return socket_status(context_.valid(), opened_); }
    /// open_status() as a bool.
    [[nodiscard]] auto valid() const noexcept -> bool { return open_status().has_value(); }

    /// A test's stand-in for the socket (TappableRawnetContext).
    void set_send_tap(TappableRawnetContext::SendTapFn tap) noexcept { context_.set_send_tap(std::move(tap)); }

    /// Send a frame directly
    [[nodiscard]] auto send(ieee::Eui48 const& dest_mac, std::span<uint8_t const> payload) -> StatusValue<ssize_t>
    {
        return context_.send(&dest_mac, payload);
    }

    // -- Pollable interface --

    [[nodiscard]] auto fd() const noexcept -> int override { return context_.fd(); }

    void on_ready(int64_t now_ns) override
    {
        ieee::Eui48 src_mac{};
        ieee::Eui48 dest_mac{};
        while (true) {
            auto result = context_.recv(&src_mac, &dest_mac, payload_buf_);
            if ((!result) || (*result <= 0)) {
                break;
            }
            auto const len = static_cast<size_t>(*result);
            auto const sm_now = sm::TimePoint{std::chrono::nanoseconds{now_ns}};
            handler_.receive_packet({payload_buf_.data(), len}, sm_now);
        }
    }

    void tick(int64_t now_ns) override
    {
        auto const sm_now = sm::TimePoint{std::chrono::nanoseconds{now_ns}};
        handler_.tick(sm_now);
    }

    [[nodiscard]] auto finished() const noexcept -> bool override { return false; }

  private:
    TappableRawnetContext context_{};
    /// What the constructor's open of context_ returned (open_status).
    Status opened_{};
    MvrpHandler& handler_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
    std::array<uint8_t, 2048> payload_buf_{};
};

//
// MSRP Network Handler
//

/// MSRP Network Handler - receives/sends MSRP packets via Pollable interface.
/// Handles periodic ticks for MSRP state machine.
///
/// Threading: All methods (on_ready, tick) are called from
/// the reactor's poll thread. Must not block — long operations should
/// be deferred. Must not throw — errors should be logged and dropped.
class MsrpNetHandler : public net::Pollable
{
  public:
    static constexpr int PROTOCOL_TICK_PERIOD_MS = 10;

    /// @param interface_name The network interface name
    /// @param handler Reference to the MSRP protocol handler
    MsrpNetHandler(std::string_view interface_name, MsrpHandler<>& handler)
        : handler_{handler}
    {
        // A constructor has nobody to hand the result to: it is kept, with the
        // error that says why, for open_status(). NanoAvbNetHandlers::add_to_reactor()
        // reads that: a handler that did not open stays off the reactor and is warned of.
        opened_ = context_.open(interface_name, ETHERTYPE_MSRP, &MSRP_MULTICAST_MAC);
    }

    /// Whether the handler can send and receive: success, or the error its socket's open gave
    /// (socket_status).
    [[nodiscard]] auto open_status() const noexcept -> Status { return socket_status(context_.valid(), opened_); }
    /// open_status() as a bool.
    [[nodiscard]] auto valid() const noexcept -> bool { return open_status().has_value(); }

    /// A test's stand-in for the socket (TappableRawnetContext).
    void set_send_tap(TappableRawnetContext::SendTapFn tap) noexcept { context_.set_send_tap(std::move(tap)); }

    /// Send a frame directly
    [[nodiscard]] auto send(ieee::Eui48 const& dest_mac, std::span<uint8_t const> payload) -> StatusValue<ssize_t>
    {
        return context_.send(&dest_mac, payload);
    }

    // -- Pollable interface --

    [[nodiscard]] auto fd() const noexcept -> int override { return context_.fd(); }

    void on_ready(int64_t now_ns) override
    {
        ieee::Eui48 src_mac{};
        ieee::Eui48 dest_mac{};
        while (true) {
            auto result = context_.recv(&src_mac, &dest_mac, payload_buf_);
            if ((!result) || (*result <= 0)) {
                break;
            }
            auto const len = static_cast<size_t>(*result);
            auto const sm_now = sm::TimePoint{std::chrono::nanoseconds{now_ns}};
            handler_.receive_packet({payload_buf_.data(), len}, sm_now);
        }
    }

    void tick(int64_t now_ns) override
    {
        auto const sm_now = sm::TimePoint{std::chrono::nanoseconds{now_ns}};
        handler_.tick(sm_now);
    }

    [[nodiscard]] auto finished() const noexcept -> bool override { return false; }

  private:
    TappableRawnetContext context_{};
    /// What the constructor's open of context_ returned (open_status).
    Status opened_{};
    MsrpHandler<>& handler_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
    std::array<uint8_t, 2048> payload_buf_{};
};

//
// MAAP Network Handler
//

/// MAAP Network Handler — hosts a MaapHandler (avtp::MaapHandler) on the reactor.
/// Opens an AVTP-ethertype socket joined to the MAAP multicast group, wires the
/// MaapHandler's send callback to that socket, delivers received MAAP frames to
/// it, and drives its probe/announce timers on tick(). This is the reactor
/// slot-in for MAAP — construct one around the entity's MaapHandler and add it
/// to the reactor (opt-in; nothing adds it by default).
///
/// It owns the MaapHandler: the send callback captures `this`, receive and tick
/// drive it, and the reactor owns this port, so the two live and die together
/// and the entity keeps no pointer into either past retire(). retire() is the
/// entity's stop: Table B.7 Release! on the handler, after which the port is
/// finished() and the reactor drops it on its next pass; a frame or a tick that
/// still reaches a retired port goes nowhere.
///
/// Threading: on_ready/tick run on the reactor poll thread. Must not block/throw.
class MaapNetHandler : public net::Pollable
{
  public:
    /// @param interface_name The network interface name
    /// @param handler The MAAP protocol handler, owned from here on
    MaapNetHandler(std::string_view interface_name, std::unique_ptr<avtp::MaapHandler> handler)
        : handler_{std::move(handler)}
    {
        // A constructor has nobody to hand the result to: it is kept, with the
        // error that says why, for open_status(). The owner reads that before the
        // handler goes to the reactor: a set-up whose socket did not open fails.
        opened_ = context_.open(interface_name, ETHERTYPE_AVTP, &MAAP_MULTICAST_MAC);
        // The handler names each PDU's destination: the MAAP group for a PROBE or
        // an ANNOUNCE, the prober for a DEFEND (IEEE 1722-2025 B.2.1).
        handler_->set_send([this](ieee::Eui48 const& dest, std::span<uint8_t const> bytes) -> bool {
            return context_.send(&dest, bytes).has_value();
        });
    }

    /// Whether the handler can send and receive: success, or the error its socket's open gave
    /// (socket_status).
    [[nodiscard]] auto open_status() const noexcept -> Status { return socket_status(context_.valid(), opened_); }
    /// open_status() as a bool.
    [[nodiscard]] auto valid() const noexcept -> bool { return open_status().has_value(); }

    /// The protocol handler this port hosts.
    [[nodiscard]] auto handler() noexcept -> avtp::MaapHandler& { return *handler_; }
    [[nodiscard]] auto handler() const noexcept -> avtp::MaapHandler const& { return *handler_; }

    /// The entity is done with MAAP: Release! the range (B.3.5.2) at @p now_ns
    /// and finish, so the reactor drops this port. Nothing goes out after this.
    void retire(int64_t const now_ns) noexcept
    {
        handler_->release(now_ns);
        retired_ = true;
    }

    // -- Pollable interface --

    [[nodiscard]] auto fd() const noexcept -> int override { return context_.fd(); }

    void on_ready(int64_t now_ns) override
    {
        ieee::Eui48 src_mac{};
        ieee::Eui48 dest_mac{};
        while (true) {
            auto result = context_.recv(&src_mac, &dest_mac, payload_buf_);
            if ((!result) || (*result <= 0)) {
                break;
            }
            if (!retired_) {
                handler_->receive(src_mac, {payload_buf_.data(), static_cast<size_t>(*result)}, now_ns);
            }
        }
    }

    void tick(int64_t now_ns) override
    {
        if (!retired_) {
            handler_->tick(now_ns);
        }
    }

    /// The MaapHandler's next deadline: what the loop driving the reactor
    /// bounds its poll timeout by, so the tick that sends a PDU is not up to
    /// a whole poll period late. Nothing once retired.
    [[nodiscard]] auto next_deadline_ns() const noexcept -> std::optional<int64_t>
    {
        return retired_ ? std::nullopt : handler_->next_deadline_ns();
    }

    [[nodiscard]] auto finished() const noexcept -> bool override { return retired_; }

  private:
    net::RawnetContext context_{};
    /// What the constructor's open of context_ returned (open_status).
    Status opened_{};
    std::unique_ptr<avtp::MaapHandler> handler_;
    bool retired_{false};
    std::array<uint8_t, 2048> payload_buf_{};
};

//
// ATDECC Network Handler
//

/// ATDECC Network Handler - receives/sends ADP, ACMP, and AEM packets via Pollable interface.
/// Handles periodic ticks for ADP and ACMP state machines.
///
/// Threading: All methods (on_ready, tick) are called from
/// the reactor's poll thread. Must not block — long operations should
/// be deferred. Must not throw — errors should be logged and dropped.
class AtdeccNetHandler : public net::Pollable
{
  public:
    static constexpr int PROTOCOL_TICK_PERIOD_MS = 10;
    /// Periodic-status interval, wall clock. (Was a tick-count modulus that
    /// assumed a 10 ms tick — reactors tick ~1 kHz, which made this line spam
    /// journald ~10x/second.)
    static constexpr int64_t STATUS_INTERVAL_NS = 1'000'000'000;

    /// @param interface_name The network interface name
    /// @param adp_advertiser Reference to the ADP advertiser
    /// @param acmp_talker Reference to the ACMP talker handler
    /// @param acmp_listener Reference to the ACMP listener handler
    /// @param aem_handler Reference to the AEM command handler
    AtdeccNetHandler(
        std::string_view interface_name,
        NanoAvbAdpAdvertiser& adp_advertiser,
        NanoAvbAcmpTalker& acmp_talker,
        NanoAvbAcmpListener& acmp_listener,
        AemCommandHandler& aem_handler)
        : adp_advertiser_{adp_advertiser}
        , acmp_talker_{acmp_talker}
        , acmp_listener_{acmp_listener}
        , aem_handler_{aem_handler}
    {
        // A constructor has nobody to hand the result to: it is kept, with the
        // error that says why, for open_status(). NanoAvbNetHandlers::add_to_reactor()
        // reads that: a handler that did not open stays off the reactor and is warned of.
        opened_ = context_.open(interface_name, ETHERTYPE_AVTP, &atdecc::ATDECC_MULTICAST_MAC);
    }

    /// Whether the handler can send and receive: success, or the error its socket's open gave
    /// (socket_status).
    [[nodiscard]] auto open_status() const noexcept -> Status { return socket_status(context_.valid(), opened_); }
    /// open_status() as a bool.
    [[nodiscard]] auto valid() const noexcept -> bool { return open_status().has_value(); }

    /// A test's stand-in for the socket (TappableRawnetContext).
    void set_send_tap(TappableRawnetContext::SendTapFn tap) noexcept { context_.set_send_tap(std::move(tap)); }

    /// Send a frame from the entity: to a local controller's MAC only to that controller, never
    /// the network; a multicast also to every local controller; everything else to the network.
    [[nodiscard]] auto send(ieee::Eui48 const& dest_mac, std::span<uint8_t const> payload) -> StatusValue<ssize_t>;

    /// Attach (nullptr: detach) a local ATDECC port: its controllers' frames
    /// are dispatched as if received from the network, and send() reaches
    /// them. Forgetting a controller drops its unsolicited registration.
    void attach_local_port(AtdeccLocalPort* port);

    /// Handle @p payload from local controller @p src_mac as a received frame.
    void receive_local_frame(int64_t now_ns, ieee::Eui48 const& src_mac, std::span<uint8_t const> payload)
    {
        dispatch_frame(now_ns, src_mac, payload, true);
    }

    /// Set optional ADP discovery component for controller-side entity tracking
    void set_adp_discovery(NanoAvbAdpDiscovery* discovery) noexcept { adp_discovery_ = discovery; }

    /// Hand ACMP to the Milan v1.3 talker and listener: every ACMP PDU goes
    /// to them and not to the IEEE 1722.1 pair, the listener also hears ADP
    /// (each bound sink discovers its own talker, 5.6.4) and is ticked, and
    /// both send through this handler. The AEM handler is given the
    /// listener's sinks to answer BIND_STREAM, UNBIND_STREAM and
    /// GET_STREAM_INPUT_INFO_EX with (5.4.4.6 to 5.4.4.8). Null pointers
    /// (the default) leave ACMP with the IEEE 1722.1 pair, and those three
    /// commands NOT_IMPLEMENTED. The two objects must outlive the handler;
    /// its destructor takes back what it attached, and leaves alone what a
    /// handler made after it has attached since.
    void set_milan_acmp(NanoAvbMilanAcmpTalker* talker, NanoAvbMilanAcmpListener* listener);

    /// The Milan pair another handler of the entity runs (set_milan_acmp), to
    /// dispatch ACMP to as well: the handler of a further AVB interface hands
    /// it the commands for that interface's streams, and attaches nothing.
    void share_milan_acmp(NanoAvbMilanAcmpTalker* const talker, NanoAvbMilanAcmpListener* const listener) noexcept
    {
        milan_talker_ = talker;
        milan_listener_ = listener;
    }

    /// Says whether an ACMP PDU received here is this handler's to dispatch
    /// (NanoAvbComponents::acmp_received_on). Without one, every PDU is.
    using AcmpFilterFn = statusbar::sg14::inplace_function<bool(atdecc::AcmpCommandResponse const&), 32>;
    void set_acmp_filter(AcmpFilterFn filter) noexcept { acmp_filter_ = std::move(filter); }

    /// Sends an ACMP PDU of the Milan pair out of the interface of its stream
    /// (NanoAvbComponents::send_acmp). Without one, out of this handler.
    using AcmpRouteFn = statusbar::sg14::inplace_function<bool(atdecc::AcmpCommandResponse const&), 32>;
    void set_acmp_router(AcmpRouteFn router) noexcept { acmp_router_ = std::move(router); }

    /// Told this handler's AVB interface as it begins to dispatch an ACMP PDU it took, and nullopt
    /// once it is done (NanoAvbComponents::note_acmp_arrival).
    using AcmpArrivalFn = statusbar::sg14::inplace_function<void(std::optional<uint16_t>), 32>;
    void set_acmp_arrival(AcmpArrivalFn fn) noexcept { acmp_arrival_ = std::move(fn); }

    /// Whether a change of this entity's gPTP grandmaster or domain on this handler's AVB interface,
    /// as its own ADP states them and whoever reported it, has the Milan stream inputs that wait for
    /// their talkers given the last advertisement heard from each here, at the next tick
    /// (NanoAvbMilanAcmpListener::recheck_advertisements). Off by default: Milan v1.3 5.6.4.5.1 as
    /// written. Nothing where the IEEE listener runs.
    void set_recheck_adp_on_grandmaster_change(bool const on) noexcept { recheck_adp_on_grandmaster_change_ = on; }

    /// The entity's own controller side: @p on_aecp is offered each AECP PDU first and
    /// returns whether it handled it (an AEM response to this entity as a controller),
    /// which then goes no further; @p on_tick runs with the protocols, on whichever AVB
    /// interface this handler serves. Unset: nothing.
    struct ControllerSide
    {
        statusbar::sg14::inplace_function<bool(std::span<uint8_t const> payload, sm::TimePoint), 32> on_aecp{};
        statusbar::sg14::inplace_function<void(sm::TimePoint), 32> on_tick{};
    };
    void set_controller_side(ControllerSide side) { controller_side_ = std::move(side); }

    /// The AVB interface this handler serves (0, the default). AECP is
    /// answered on each, out of the interface it came in on
    /// (AemCommandHandler::process_packet); ACMP is dispatched where its
    /// filter says (set_acmp_filter). Interface 0's handler alone ticks the
    /// ACMP and AEM machines.
    void set_avb_interface(uint16_t const avb_interface) noexcept { avb_interface_ = avb_interface; }

    ~AtdeccNetHandler() override;
    AtdeccNetHandler(AtdeccNetHandler const&) = delete;
    auto operator=(AtdeccNetHandler const&) -> AtdeccNetHandler& = delete;
    AtdeccNetHandler(AtdeccNetHandler&&) = delete;
    auto operator=(AtdeccNetHandler&&) -> AtdeccNetHandler& = delete;

    /// Get the current tick count
    [[nodiscard]] auto tick_count() const noexcept -> int64_t { return tick_count_; }
    /// The time of the latest tick, as tick() was told it; the epoch before the first.
    [[nodiscard]] auto last_tick_time() const noexcept -> sm::TimePoint { return last_tick_time_; }

    /// Set reference to PTP wake counter for status display
    /// @param counter Pointer to the TelemetryCounter for PTP wake telemetry
    void set_ptp_wake_counter(statusbar::itc::TelemetryCounter<int64_t>* counter) noexcept { ptp_wake_count_ = counter; }

    /// Install the reactor-thread logger. The once-per-second status line is
    /// emitted (at Status level) only when a logger is set — the handler is a
    /// library and owns no output destination of its own.
    void set_logger(logging::Logger const log) noexcept { logger_ = log; }

    // -- Pollable interface --

    [[nodiscard]] auto fd() const noexcept -> int override { return context_.fd(); }

    void on_ready(int64_t now_ns) override;

    void tick(int64_t now_ns) override;

    [[nodiscard]] auto finished() const noexcept -> bool override { return false; }

    /// Give one received ATDECC frame (@p payload from the AVTP subtype
    /// octet on, sent by @p src_mac) to the protocol it belongs to. What
    /// on_ready() does with each frame it reads; public so that a frame can
    /// be handed in without a socket.
    /// @p local: from a local controller (see attach_local_port).
    void dispatch_frame(int64_t now_ns, ieee::Eui48 const& src_mac, std::span<uint8_t const> payload, bool local = false);

  private:
    /// Hand @p adp to the ADP advertiser (a local controller's discover is answered locally).
    void advertiser_receive(atdecc::AdpDu const& adp, ieee::Eui48 const& src_mac, sm::TimePoint now, bool local);
    void dispatch_acmp(std::span<uint8_t const> payload, sm::TimePoint now);
    void dispatch_aecp(ieee::Eui48 const& src_mac, std::span<uint8_t const> payload, sm::TimePoint now);
    /// See set_recheck_adp_on_grandmaster_change().
    void follow_own_gptp(sm::TimePoint now);
    /// What an ADP message means for the listener side and the registered controllers.
    void note_adp(atdecc::AdpDu const& adp, sm::TimePoint now);
    void dispatch_ieee_acmp(atdecc::AcmpCommandResponse const& pdu, sm::TimePoint now);
    /// A received ACMP PDU, to the pair that runs, when the filter says it is this handler's.
    void dispatch_acmp_pdu(atdecc::AcmpCommandResponse const& pdu, sm::TimePoint now);
    void dispatch_milan_acmp(atdecc::AcmpCommandResponse const& pdu, sm::TimePoint now);
    /// What ADP discovery holds of @p talker: its last ENTITY_AVAILABLE while
    /// it is still good, for a Milan sink a controller binds to it.
    [[nodiscard]] auto heard_advertisement_of(Eui64 const& talker) const -> std::optional<atdecc::MilanHeardAdvertisement>;
    void trace_listener_command(atdecc::AcmpCommandResponse const& pdu, bool handled) const;
    /// Take back the senders this handler gave the Milan pair, and the
    /// stream inputs it gave the AEM handler.
    void release_milan_acmp() noexcept;
    /// Give the AEM handler the Milan listener's sinks for the MVU stream input commands.
    void attach_mvu_stream_inputs();
    /// Send the GET_STREAM_INPUT_INFO_EX notifications that are due (Milan v1.3 Table 5.21).
    void notify_stream_input_changes();
    /// Send an ACMP PDU to the ACMP multicast address, in the 56-octet form.
    auto send_acmp(atdecc::AcmpCommandResponse const& pdu) -> bool;
    /// dispatch_acmp_pdu()'s second half: to the ACMP that runs.
    void dispatch_by_profile(atdecc::AcmpCommandResponse const& pdu, sm::TimePoint now);
    /// Send an ACMP PDU of the Milan pair: through the router, else out of this handler.
    auto route_acmp(atdecc::AcmpCommandResponse const& pdu) -> bool;
    void tick_protocols(sm::TimePoint now);
    /// Tick what the entity has one of, whichever interface a command came in on: ACMP and AEM.
    void tick_commands(sm::TimePoint now);
    /// Tick the ACMP machines: the IEEE talker (its held CONNECT_TX commands) and the listener that runs.
    void tick_acmp(sm::TimePoint now);
    [[nodiscard]] auto listener_connections() const -> size_t;
    void log_status();

    TappableRawnetContext context_{};
    AtdeccLocalPort* local_port_{nullptr};
    /// What the constructor's open of context_ returned (open_status).
    Status opened_{};
    NanoAvbAdpAdvertiser& adp_advertiser_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
    NanoAvbAcmpTalker& acmp_talker_;        // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
    NanoAvbAcmpListener& acmp_listener_;    // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
    AemCommandHandler& aem_handler_;        // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
    NanoAvbAdpDiscovery* adp_discovery_{nullptr};
    atdecc::MilanGptpState own_gptp_{};                  ///< what our ADP stated at the last tick (follow_own_gptp)
    bool recheck_adp_on_grandmaster_change_{false};      ///< see set_recheck_adp_on_grandmaster_change
    NanoAvbMilanAcmpTalker* milan_talker_{nullptr};      ///< see set_milan_acmp
    NanoAvbMilanAcmpListener* milan_listener_{nullptr};  ///< see set_milan_acmp
    AcmpFilterFn acmp_filter_{};                         ///< see set_acmp_filter
    AcmpRouteFn acmp_router_{};                          ///< see set_acmp_router
    AcmpArrivalFn acmp_arrival_{};                       ///< see set_acmp_arrival
    ControllerSide controller_side_{};                   ///< see set_controller_side
    uint16_t avb_interface_{0};                          ///< see set_avb_interface
    statusbar::itc::TelemetryCounter<int64_t>* ptp_wake_count_{nullptr};
    std::optional<logging::Logger> logger_{};
    int64_t tick_count_{0};
    sm::TimePoint last_tick_time_{};
    int64_t last_status_ns_{0};
    std::array<uint8_t, 2048> payload_buf_{};
};

//
// gPTP Announce Handler
//

/// Callbacks for gPTP Announce message handling
struct GptpAnnounceCallbacks
{
    /// Called when the grandmaster identity changes. The handler has already
    /// recorded the Announce, so last_announce() inside the callback is the
    /// one that named @p grandmaster_id.
    /// @param now Timestamp when the Announce message was received
    /// @param grandmaster_id The new grandmaster clock identity
    /// @param announce Reference to the full Announce message
    statusbar::sg14::
        inplace_function<void(int64_t now_ns, gptp::ClockIdentity const& grandmaster_id, gptp::AnnounceMessage const& announce), 64>
            grandmaster_id_changed;

    /// Called when no Announce has arrived for announceReceiptTimeout
    /// (IEEE 802.1AS-2020 10.7.3.2: three announce intervals, the interval
    /// the last Announce's header named): the grandmaster is lost, and
    /// has_grandmaster() is already false.
    statusbar::sg14::inplace_function<void(int64_t now_ns), 64> grandmaster_lost;
};

/// Called when GptpAnnounceHandler::path_trace() changes, to another path or to none.
using PathTraceChangedFn = statusbar::sg14::inplace_function<void(int64_t now_ns), 64>;

/// Called when GptpAnnounceHandler::grandmaster_identity() changes, to another or to none.
using GrandmasterChangedFn = statusbar::sg14::inplace_function<void(int64_t now_ns), 64>;

/// Where GptpAnnounceHandler takes the grandmaster in force from.
enum class GrandmasterSource : uint8_t
{
    announces,  ///< the gPTP Announces on the wire (the default)
    followed,   ///< what the host's own gPTP instance follows, told by follow_grandmaster()
};

/// The grandmaster this system's own gPTP instance follows, as its PARENT_DATA_SET names it
/// (IEEE 1588-2019 15.5.3.3.1): what GptpAnnounceHandler::follow_grandmaster() is told.
struct FollowedGrandmaster
{
    gptp::ClockIdentity identity{};  ///< unset: no grandmaster in force
    uint8_t domain_number{0};
    uint8_t priority1{255};
    uint8_t priority2{255};
    gptp::ClockQuality clock_quality{};
    uint16_t steps_removed{0};
};

/// The PATH_TRACE TLV of the gPTP Announce message @p announce (IEEE 802.1AS-2020 Clause
/// 10.6.3.3), read only as far as its messageLength; empty when it has none or the TLVs
/// are cut short. Identities past MAX_AS_PATH_LENGTH are dropped.
[[nodiscard]] auto parse_announce_path_trace(std::span<uint8_t const> announce) noexcept -> AsPath;

/// gPTP Announce Handler - receives gPTP Announce messages and notifies on
/// grandmaster changes and loss. Implements Pollable for use with
/// MessageReactor; its tick() is the announce receipt timeout.
///
/// grandmaster_identity() is the grandmaster in force: the one the Announces
/// name, or unset once they have stopped for announceReceiptTimeout. Every
/// report of the grandmaster, ADP's gptp_grandmaster_id and GET_AVB_INFO's
/// alike, reads this one value, so they never disagree.
///
/// The Announces on the wire include those of any other domain and those the
/// host's own gPTP instance sends, so where the host runs one (ptp4l), the
/// grandmaster it follows is the one to report (IEEE 1722.1-2021 6.2.2.16:
/// the primary PTP instance's). use_followed_grandmaster() makes it so: the
/// host then tells the handler that grandmaster with follow_grandmaster().
class GptpAnnounceHandler : public net::Pollable
{
  public:
    /// @param interface_name The network interface name
    /// @param callbacks Callback interface for grandmaster change notifications
    GptpAnnounceHandler(std::string_view interface_name, GptpAnnounceCallbacks callbacks = {})
        : callbacks_{std::move(callbacks)}
    {
        // A constructor has nobody to hand the result to: it is kept, with the
        // error that says why, for open_status(). NanoAvbNetHandlers::add_to_reactor()
        // reads that: a handler that did not open stays off the reactor and is warned of.
        opened_ = context_.open(interface_name, gptp::GPTP_ETHERTYPE, &gptp::GPTP_MULTICAST_MAC);
    }

    /// Whether the handler can send and receive: success, or the error its socket's open gave
    /// (socket_status).
    [[nodiscard]] auto open_status() const noexcept -> Status { return socket_status(context_.valid(), opened_); }
    /// open_status() as a bool.
    [[nodiscard]] auto valid() const noexcept -> bool { return open_status().has_value(); }

    /// Set or replace the callbacks
    /// @param callbacks The new callback interface
    void set_callbacks(GptpAnnounceCallbacks callbacks) { callbacks_ = std::move(callbacks); }

    /// Observe path_trace() changes. Kept apart from GptpAnnounceCallbacks, so an
    /// integrator replacing those with set_callbacks() does not silence it.
    void set_on_path_trace_changed(PathTraceChangedFn fn) { on_path_trace_changed_ = std::move(fn); }

    /// Observe grandmaster_identity() changes, after the callbacks are told. Kept apart from
    /// GptpAnnounceCallbacks for the same reason; has_grandmaster() says which change it was.
    void set_on_grandmaster_changed(GrandmasterChangedFn fn) { on_grandmaster_changed_ = std::move(fn); }

    /// The grandmaster in force: named by the Announces, unset when they have
    /// stopped for announceReceiptTimeout (or never came).
    [[nodiscard]] auto grandmaster_identity() const noexcept -> gptp::ClockIdentity { return grandmaster_identity_; }

    /// Whether a grandmaster is in force.
    [[nodiscard]] auto has_grandmaster() const noexcept -> bool { return grandmaster_identity_.is_set(); }

    /// Take the grandmaster in force from follow_grandmaster() from now on, no longer from the
    /// Announces: they still give last_announce(), and the path trace when they name that
    /// grandmaster. The announce receipt timeout no longer applies; the follower says when the
    /// grandmaster is lost. Call before the first Announce.
    void use_followed_grandmaster() noexcept { source_ = GrandmasterSource::followed; }

    /// Where grandmaster_identity() comes from.
    [[nodiscard]] auto grandmaster_source() const noexcept -> GrandmasterSource { return source_; }

    /// Why a grandmaster is lost under grandmaster_source(), for a log line: the Announces' silence, or
    /// the host's gPTP instance following none (ptp4l listening, or not answering).
    [[nodiscard]] auto grandmaster_lost_reason() const noexcept -> std::string_view
    {
        return source_ == GrandmasterSource::followed ? "the host's gPTP instance follows none"
                                                      : "no Announce for the receipt timeout";
    }

    /// Under GrandmasterSource::followed: the grandmaster @p followed names at @p now_ns is the one
    /// in force (unset: none). A change is told as an Announce's would be, the callbacks given an
    /// Announce made of @p followed, and the path trace becomes that grandmaster alone until one of
    /// its Announces carries more. Ignored under GrandmasterSource::announces.
    void follow_grandmaster(int64_t now_ns, FollowedGrandmaster const& followed);

    /// Handle one Announce received at @p now_ns, @p path_trace its PATH_TRACE
    /// (parse_announce_path_trace): record it, then tell the callbacks what changed.
    /// on_ready() calls this for every Announce the socket delivers; a test can call it directly.
    void observe_announce(int64_t now_ns, gptp::AnnounceMessage const& announce, AsPath const& path_trace = {});

    /// The last Announce's path trace (IEEE 802.1AS-2020 Clause 10.6.3.3), the grandmaster
    /// alone when it carried none; empty while no grandmaster is in force.
    [[nodiscard]] auto path_trace() const noexcept -> AsPath const& { return path_trace_; }

    /// How long after its last Announce a grandmaster is held: three times
    /// the interval that Announce's header named (logMessageInterval, clamped
    /// to the range 802.1AS allows), three seconds when none has been seen.
    [[nodiscard]] auto announce_receipt_timeout_ns() const noexcept -> int64_t;

    /// Get the time of the last announce (nanoseconds since epoch)
    [[nodiscard]] auto last_announce_time_ns() const noexcept -> int64_t { return last_announce_time_ns_; }

    /// The most recent Announce seen on the wire (grandmaster priorities,
    /// clock quality, steps removed, domain in its header), or nullptr before
    /// the first one. This is the observed gPTP state an entity without a
    /// mirrored device reports in GET_AVB_INFO.
    [[nodiscard]] auto last_announce() const noexcept -> gptp::AnnounceMessage const*
    {
        return has_announce_ ? &last_announce_ : nullptr;
    }

    // -- Pollable interface --

    [[nodiscard]] auto fd() const noexcept -> int override { return context_.fd(); }

    void on_ready(int64_t now_ns) override;

    /// The announce receipt timeout: a grandmaster whose Announces have
    /// stopped is forgotten and grandmaster_lost is called; the path trace
    /// is emptied.
    void tick(int64_t now_ns) override;

    [[nodiscard]] auto finished() const noexcept -> bool override { return false; }

  private:
    /// Follow the grandmaster @p announce names, telling grandmaster_id_changed of a change.
    void observe_grandmaster(int64_t now_ns, gptp::AnnounceMessage const& announce);

    /// Under GrandmasterSource::followed: @p announce's path trace, when it names the grandmaster in force.
    void follow_path_trace(int64_t now_ns, gptp::AnnounceMessage const& announce, AsPath const& path_trace);

    /// Tell the callbacks and the observer that @p announce's grandmaster is now in force.
    void tell_grandmaster_changed(int64_t now_ns, gptp::AnnounceMessage const& announce);

    /// Tell the callbacks and the observer that no grandmaster is in force, and empty the path trace.
    void tell_grandmaster_lost(int64_t now_ns);

    /// Make @p path the path trace, telling the observer when it differs.
    void set_path_trace(int64_t now_ns, AsPath const& path);

    net::RawnetContext context_{};
    /// What the constructor's open of context_ returned (open_status).
    Status opened_{};
    GptpAnnounceCallbacks callbacks_;
    PathTraceChangedFn on_path_trace_changed_;
    GrandmasterChangedFn on_grandmaster_changed_;
    AsPath path_trace_{};
    gptp::ClockIdentity grandmaster_identity_{};
    GrandmasterSource source_{GrandmasterSource::announces};
    int64_t last_announce_time_ns_{0};
    gptp::AnnounceMessage last_announce_{};
    bool has_announce_{false};
    std::array<uint8_t, 2048> payload_buf_{};
};

//
// NanoAVB Components Container
//

/// Holds all NanoAVB protocol handlers (without network handlers).
///
/// `aem_handler` and `adp_advertiser` hold references into `entity_model` (and
/// `aem_handler` is itself self-referential), so this type is **non-copyable
/// and non-movable**: construct it in place and never relocate it. The
/// constructor wires each handler against the *member* `entity_model`
/// (declaration order guarantees it is constructed first), keeping the
/// cross-references valid for the object's whole lifetime. Build it directly as
/// a value member (entities) or on the heap via the builder (returns a
/// unique_ptr) — never return it by value or std::move it.
///
/// ACMP comes in two implementations. acmp_talker and acmp_listener are IEEE
/// 1722.1-2021's and always present. use_milan_acmp() adds Milan v1.3's pair
/// (milan_acmp_talker, milan_acmp_listener), and from then on that pair is
/// the one the net handler feeds; the IEEE 1722.1 pair stays idle. Code that
/// only wants ACMP's picture of a stream asks talker_stream() and
/// listener_sink(), which answer from whichever pair runs.
struct NanoAvbComponents
{
    using TimePoint = sm::TimePoint;

    /// Construct all handlers, wiring AEM/ADP/ACMP against the owned
    /// `entity_model` member. Post-construction setup that needs site-specific
    /// values (talker stream config, VLAN registration, MSRP domain) is done by
    /// the caller on the constructed members.
    /// @param model                 Entity model to take ownership of.
    /// @param adp_config            ADP advertiser configuration.
    /// @param talker_max_streams    Max talker streams.
    /// @param talker_max_listeners  Max listeners per talker stream.
    /// @param listener_max_streams  Max listener streams.
    NanoAvbComponents(
        EntityModel model,
        AdpAdvertiserConfig adp_config,
        size_t talker_max_streams,
        size_t talker_max_listeners,
        size_t listener_max_streams);

    /// Symbol-aware construction: serve descriptors (and resolve their well-known
    /// symbols) through a caller-owned @p handler — typically a DescriptorStorageHandler
    /// backed by an .aem blob — instead of a parsed EntityModel. The handler MUST
    /// outlive this object. The entity descriptor (entity_id + capabilities for ADP +
    /// ACMP) is resolved from the handler at construction; the legacy `entity_model`
    /// member stays empty/unused on this path.
    NanoAvbComponents(
        AemEntityHandler& handler,
        AdpAdvertiserConfig adp_config,
        size_t talker_max_streams,
        size_t talker_max_listeners,
        size_t listener_max_streams);

    NanoAvbComponents(NanoAvbComponents const&) = delete;
    auto operator=(NanoAvbComponents const&) -> NanoAvbComponents& = delete;
    NanoAvbComponents(NanoAvbComponents&&) = delete;
    auto operator=(NanoAvbComponents&&) -> NanoAvbComponents& = delete;
    ~NanoAvbComponents() = default;

  private:
    /// Delegated-to target for the symbol-aware ctor, with the entity descriptor
    /// pre-resolved so ADP + ACMP read it without resolving from the handler thrice.
    NanoAvbComponents(
        AemEntityHandler& handler,
        DescriptorEntity const& entity,
        AdpAdvertiserConfig adp_config,
        size_t talker_max_streams,
        size_t talker_max_listeners,
        size_t listener_max_streams);

  public:
    // Declaration order matters: `entity_model` must precede the handlers that
    // reference it so it is fully constructed when they are wired.
    EntityModel entity_model;
    AemCommandHandler aem_handler;
    NanoAvbAdpAdvertiser adp_advertiser;
    NanoAvbAcmpTalker acmp_talker;
    NanoAvbAcmpListener acmp_listener;
    MvrpHandler mvrp_handler;
    MsrpHandler<> msrp_handler;
    /// Milan v1.3 connection management, null until use_milan_acmp().
    ModelPtr<NanoAvbMilanAcmpTalker> milan_acmp_talker;
    ModelPtr<NanoAvbMilanAcmpListener> milan_acmp_listener;

    void print_info() const;

    /// Get total talker connection count
    [[nodiscard]] auto talker_connection_count() const -> size_t;

    /// The protocols that run once per AVB interface: its ADP advertiser (the
    /// entity's ENTITY_ID, its own interface_index and gPTP grandmaster,
    /// IEEE 1722.1-2021 6.2.2.16-6.2.2.20), its MVRP and its MSRP, with no
    /// MVRP or MSRP between interfaces (Milan v1.3 8.3.3, 8.3.5).
    struct InterfaceProtocols
    {
        InterfaceProtocols(DescriptorEntity const& entity, AdpAdvertiserConfig const& adp_config, uint16_t avb_interface);

        NanoAvbAdpAdvertiser adp;
        MvrpHandler mvrp;
        MsrpHandler<> msrp;
    };

    /// Run the protocols of one more AVB interface, the next index: a start-up
    /// choice, before the net handlers of that interface are made. Interface 0
    /// is adp_advertiser, mvrp_handler and msrp_handler; a further one is made
    /// here, once, Milan's advertising included when use_milan_acmp() was
    /// called, and the IDENTIFY control interface 0 advertises, when it was
    /// set there first. Errors: result_out_of_range past MAX_AVB_INTERFACES.
    [[nodiscard]] auto add_avb_interface() -> StatusValue<uint16_t>;

    /// The AVB interfaces whose protocols run: 1 until add_avb_interface().
    [[nodiscard]] auto avb_interface_count() const noexcept -> size_t { return 1 + further_count_; }

    /// Sends an ATDECC PDU to a destination out of one AVB interface.
    using AtdeccSendFn = statusbar::sg14::inplace_function<bool(Eui48 const& dest, std::span<uint8_t const> pdu), 32>;

    /// The sender of AVB interface @p avb_interface's ATDECC handler, set by
    /// setup_nanoavb_callbacks(): what send_atdecc() routes to.
    void set_atdecc_sender(uint16_t avb_interface, AtdeccSendFn send) noexcept;

    /// Send @p pdu to @p dest out of AVB interface @p avb_interface (Milan v1.3
    /// 8.3.2.5: an answer leaves by the interface its command came in on).
    /// False for an interface without a sender, or a send that failed.
    [[nodiscard]] auto send_atdecc(uint16_t avb_interface, Eui48 const& dest, std::span<uint8_t const> pdu) -> bool;

    /// Which AVB interface talker stream (STREAM_OUTPUT) or listener stream
    /// (STREAM_INPUT) @p stream is on: its avb_interface_index. 0 until set,
    /// and for a stream past the table.
    void set_talker_stream_interface(uint16_t stream, uint16_t avb_interface) noexcept;
    void set_listener_stream_interface(uint16_t stream, uint16_t avb_interface) noexcept;
    [[nodiscard]] auto talker_stream_interface(uint16_t stream) const noexcept -> uint16_t;
    [[nodiscard]] auto listener_stream_interface(uint16_t stream) const noexcept -> uint16_t;

    /// Whether ACMP PDU @p pdu, received on AVB interface @p avb_interface, is
    /// that interface's to dispatch (Milan v1.3 8.3.2.5). A command to one of
    /// our talker streams, and a talker's response to one of our listener
    /// streams, are its stream's interface's. A controller's command to one of
    /// our listener streams is any interface's under the Milan profile ("the
    /// same way, no matter whether they arrive on the Primary or Secondary"),
    /// its response going back out of the interface it came in on
    /// (note_acmp_arrival); under IEEE 1722.1 it is its stream's interface's.
    /// ACMP addressed to none of ours is interface 0's.
    [[nodiscard]] auto acmp_received_on(atdecc::AcmpCommandResponse const& pdu, uint16_t avb_interface) const noexcept -> bool;
    /// acmp_received_on() for ACMP addressed to our listener: nullopt for a PDU neither a command to
    /// one of our listener streams nor a talker's response to one.
    [[nodiscard]] auto listener_acmp_received_on(atdecc::AcmpCommandResponse const& pdu, uint16_t avb_interface) const noexcept
        -> std::optional<bool>;

    /// The AVB interface ACMP PDU @p pdu, which this entity sends, goes out of:
    /// its talker stream's for a talker's response, its listener stream's for
    /// the commands and responses of a listener.
    [[nodiscard]] auto acmp_interface_for(atdecc::AcmpCommandResponse const& pdu) const noexcept -> uint16_t;

    /// The AVB interface the ACMP PDU being dispatched came in on, nullopt between two.
    void note_acmp_arrival(std::optional<uint16_t> const avb_interface) noexcept { acmp_arrival_ = avb_interface; }

    /// Send @p pdu to the ACMP multicast address, in the 56-octet Layer 2 form,
    /// out of acmp_interface_for(@p pdu); under the Milan profile, a listener's
    /// response to a controller sent while the command is dispatched goes out of
    /// the interface the command came in on (Milan v1.3 8.3.2.5).
    [[nodiscard]] auto send_acmp(atdecc::AcmpCommandResponse const& pdu) -> bool;

    /// The ADP advertiser, MVRP and MSRP of AVB interface @p avb_interface,
    /// below avb_interface_count(): interface 0's are the members above.
    [[nodiscard]] auto adp(uint16_t avb_interface) noexcept -> NanoAvbAdpAdvertiser&;
    [[nodiscard]] auto adp(uint16_t avb_interface) const noexcept -> NanoAvbAdpAdvertiser const&;
    [[nodiscard]] auto mvrp(uint16_t avb_interface) noexcept -> MvrpHandler&;
    [[nodiscard]] auto msrp(uint16_t avb_interface) noexcept -> MsrpHandler<>&;
    [[nodiscard]] auto mvrp(uint16_t avb_interface) const noexcept -> MvrpHandler const&;
    [[nodiscard]] auto msrp(uint16_t avb_interface) const noexcept -> MsrpHandler<> const&;

    /// Where use_milan_acmp() and add_avb_interface() take the room of what they make (the Milan
    /// ACMP talker and listener, a further interface's protocols): an entity's own resource, so
    /// that what it holds comes from the room it was given. Call before either; null keeps the
    /// default, new and delete.
    void set_memory_resource(std::pmr::memory_resource* resource) noexcept
    {
        resource_ = resource != nullptr ? resource : std::pmr::new_delete_resource();
    }

    /// Run Milan v1.3 connection management (section 5.5) in place of IEEE
    /// 1722.1-2021's. A start-up choice: call it before the stream outputs
    /// are configured and before the net handlers are created. The two
    /// objects are made here, once, so an entity that never asks carries
    /// two null pointers and nothing else. Calling it again does nothing.
    ///
    /// It is where an entity becomes one of the Milan profile, so its
    /// discovery follows: adp_advertiser then advertises as Milan v1.3 5.6
    /// asks (NanoAvbAdpAdvertiser::use_milan_advertise()).
    void use_milan_acmp();

    /// True once use_milan_acmp() has been called.
    [[nodiscard]] auto acmp_is_milan() const noexcept -> bool { return milan_acmp_talker != nullptr; }

    /// What the components hold, the protocols' tables among it (MemoryMap).
    void map_memory(MemoryMap& map, std::string_view at) const;

  private:
    void map_protocols(MemoryMap& map, std::string_view at) const;
    void map_further(MemoryMap& map, std::string_view at) const;

  public:
    /// ACMP's picture of one stream output: what a PROBE_TX or
    /// CONNECT_TX response and GET_STREAM_INFO carry.
    struct TalkerStream
    {
        Eui64 stream_id{};
        Eui48 stream_dest_mac{};
        uint16_t stream_vlan_id{0};
    };

    /// ACMP's picture of one stream input. connected is IEEE 1722.1's
    /// "connected" or Milan's "settled": the stream fields are the talker's.
    struct ListenerSink
    {
        bool connected{false};
        Eui64 talker_entity_id{};
        uint16_t talker_unique_id{0};
        Eui64 stream_id{};
        Eui48 stream_dest_mac{};
        uint16_t stream_vlan_id{0};
    };

    /// Set stream output @p stream_index's parameters in the ACMP talker that runs.
    [[nodiscard]] auto configure_talker_stream(uint16_t stream_index, Eui64 stream_id, Eui48 dest_mac, uint16_t vlan_id) -> Status;

    /// Stream output @p stream_index as the ACMP talker that runs has it, nullopt when there is none.
    [[nodiscard]] auto talker_stream(uint16_t stream_index) const noexcept -> std::optional<TalkerStream>;

    /// Stream input @p stream_index as the ACMP listener that runs has it, nullopt when there is none.
    [[nodiscard]] auto listener_sink(uint16_t stream_index) const noexcept -> std::optional<ListenerSink>;

  private:
    /// What a further AVB interface's ADP advertiser is made from (add_avb_interface()).
    DescriptorEntity entity_;
    AdpAdvertiserConfig adp_config_;
    /// The protocols of AVB interfaces 1.., made by add_avb_interface().
    std::array<ModelPtr<InterfaceProtocols>, MAX_AVB_INTERFACES - 1> further_{};
    /// Where use_milan_acmp() and add_avb_interface() take their room (set_memory_resource()).
    std::pmr::memory_resource* resource_{std::pmr::new_delete_resource()};
    size_t further_count_{0};
    /// @p further, the advertiser of an interface just added, advertises as interface 0's does:
    /// as Milan does when the entity is a Milan one, and naming the IDENTIFY control found.
    void advertise_as_the_first_does(NanoAvbAdpAdvertiser& further);
    std::array<AtdeccSendFn, MAX_AVB_INTERFACES> atdecc_senders_{};                  ///< see set_atdecc_sender
    std::array<uint8_t, statusbar::srp::MAX_ENTITY_STREAMS> talker_interfaces_{};    ///< see set_talker_stream_interface
    std::array<uint8_t, statusbar::srp::MAX_ENTITY_STREAMS> listener_interfaces_{};  ///< see set_listener_stream_interface
    std::optional<uint16_t> acmp_arrival_{};                                         ///< see note_acmp_arrival
};

//
// NanoAvbComponentsBuilder - Fluent builder for NanoAvbComponents
//

/// Builder for NanoAvbComponents with validation
/// Ensures all required components are configured before building
///
/// Example usage:
/// @code
///   auto result = NanoAvbComponentsBuilder{}
///       .with_entity_model(std::move(model))
///       .with_adp_config(adp_config)
///       .with_acmp_talker_streams(2, 4)
///       .with_acmp_listener_streams(2)
///       .with_default_vlan(2)
///       .with_sr_class(DomainInfo{6, 3, 2})
///       .build();
///   if (!result) { /* handle error */ }
///   auto components = std::move(*result);
/// @endcode
class NanoAvbComponentsBuilder
{
  public:
    /// Set the entity model (required)
    /// @param model The entity model to use
    auto with_entity_model(EntityModel model) -> NanoAvbComponentsBuilder&
    {
        entity_model_ = std::move(model);
        has_entity_model_ = true;
        return *this;
    }

    /// Set ADP advertiser configuration
    /// @param config The ADP advertiser configuration
    auto with_adp_config(AdpAdvertiserConfig const config) -> NanoAvbComponentsBuilder&
    {
        adp_config_ = config;
        return *this;
    }

    /// Set the number of talker streams and max listeners per stream
    /// @param max_streams Maximum number of talker streams
    /// @param max_listeners_per_stream Maximum number of listeners per stream
    auto with_acmp_talker_streams(size_t const max_streams, size_t const max_listeners_per_stream = 16) -> NanoAvbComponentsBuilder&
    {
        talker_max_streams_ = max_streams;
        talker_max_listeners_ = max_listeners_per_stream;
        return *this;
    }

    /// Set the number of listener streams
    /// @param max_streams Maximum number of listener streams
    auto with_acmp_listener_streams(size_t const max_streams) -> NanoAvbComponentsBuilder&
    {
        listener_max_streams_ = max_streams;
        return *this;
    }

    /// Set the default VLAN ID for MVRP registration
    /// @param vlan_id The VLAN ID to use (1-4094)
    auto with_default_vlan(uint16_t const vlan_id) -> NanoAvbComponentsBuilder&
    {
        default_vlan_id_ = vlan_id;
        return *this;
    }

    /// Set the SR class domain info for MSRP
    /// @param domain The SR class domain information
    auto with_sr_class(DomainInfo const domain) -> NanoAvbComponentsBuilder&
    {
        sr_domain_ = domain;
        return *this;
    }

    /// Build the components, validating all required fields are set.
    /// Returns a unique_ptr because NanoAvbComponents is non-movable (it holds
    /// internal cross-references) and so cannot be returned by value.
    /// @param now The control-plane time the default VLAN is registered at
    ///            (a setup edge: read once here unless the caller holds it).
    /// @return StatusValue containing a unique_ptr<NanoAvbComponents> or error
    [[nodiscard]] auto build(sm::TimePoint now) -> StatusValue<std::unique_ptr<NanoAvbComponents>>;

  private:
    EntityModel entity_model_{};
    bool has_entity_model_{false};

    AdpAdvertiserConfig adp_config_{};
    size_t talker_max_streams_{16};
    size_t talker_max_listeners_{16};
    size_t listener_max_streams_{16};
    uint16_t default_vlan_id_{srp::DEFAULT_SR_CLASS_A_VID};
    DomainInfo sr_domain_{
        .sr_class_id = 6,        // SR Class A
        .sr_class_priority = 3,  // Priority 3
        .sr_class_vid = srp::DEFAULT_SR_CLASS_A_VID};
};

//
// NanoAvbNetHandlers - Container for all network handlers
//

/// Holds raw pointers to NanoAVB network handlers registered with a MessageReactor.
/// Handlers are created and transferred to the reactor via add_to_reactor().
/// Raw pointers are captured before ownership transfer for continued access.
class NanoAvbNetHandlers
{
  public:
    /// @param interface_name The network interface name
    /// @param components Reference to the NanoAVB protocol components
    /// @param avb_interface The AVB interface these handlers serve, below
    ///        components.avb_interface_count(): its ADP advertiser, MVRP and
    ///        MSRP. Interface 0's ATDECC handler also serves ACMP and AECP.
    NanoAvbNetHandlers(std::string_view interface_name, NanoAvbComponents& components, uint16_t avb_interface = 0)
        : interface_name_{interface_name}
        , components_{&components}
        , avb_interface_{avb_interface}
    {}

    /// The AVB interface these handlers serve.
    [[nodiscard]] auto avb_interface() const noexcept -> uint16_t { return avb_interface_; }

    /// Also open a local ATDECC socket (nanoavb_local_port.hpp) in
    /// add_to_reactor(). Call before it. An empty path opens none.
    void set_local_port_config(AtdeccLocalPort::Config config) { local_port_config_ = std::move(config); }

    /// Create handlers, transfer ownership to reactor, and store raw pointers.
    /// joins the reactor when its raw socket or the local port opened: a local port alone still reaches it.
    /// @param reactor The message reactor to register handlers with
    void add_to_reactor(net::MessageReactor& reactor);

    /// The local ATDECC port, or nullptr (none configured, or it would not open).
    [[nodiscard]] auto local_port() noexcept -> AtdeccLocalPort* { return local_ptr_; }

    /// Close the local port and detach it from the ATDECC handler. Call while
    /// the reactor (which owns both) is alive, before destroying this.
    void close_local_port();

    /// Get the ATDECC handler (requires add_to_reactor called first)
    [[nodiscard]] auto atdecc_handler() -> AtdeccNetHandler& { return *atdecc_ptr_; }
    /// The passive ADP discovery database the ATDECC handler feeds: each entity seen, and its MAC.
    [[nodiscard]] auto adp_discovery() const noexcept -> NanoAvbAdpDiscovery const& { return discovery_; }
    [[nodiscard]] auto atdecc_handler() const -> AtdeccNetHandler const& { return *atdecc_ptr_; }

    /// Get the gPTP announce handler
    [[nodiscard]] auto gptp_handler() -> GptpAnnounceHandler& { return *gptp_ptr_; }
    [[nodiscard]] auto gptp_handler() const -> GptpAnnounceHandler const& { return *gptp_ptr_; }

    /// Get the MVRP handler
    [[nodiscard]] auto mvrp_handler() -> MvrpNetHandler& { return *mvrp_ptr_; }
    [[nodiscard]] auto mvrp_handler() const -> MvrpNetHandler const& { return *mvrp_ptr_; }

    /// Get the MSRP handler
    [[nodiscard]] auto msrp_handler() -> MsrpNetHandler& { return *msrp_ptr_; }
    [[nodiscard]] auto msrp_handler() const -> MsrpNetHandler const& { return *msrp_ptr_; }

    /// Print status of all handlers
    void print_status() const;

    /// Print a warning for each handler that failed to open, with the error its socket's open gave
    /// @param interface_name The network interface name for warning messages
    void print_warnings(std::string_view interface_name) const;

  private:
    /// The ATDECC handler with the discovery database and ACMP wired to it.
    [[nodiscard]] auto make_atdecc_handler() -> std::unique_ptr<AtdeccNetHandler>;
    /// The ATDECC handler's ACMP: the filter of its interface, and the Milan pair, held or shared.
    void wire_acmp(AtdeccNetHandler& atdecc);
    /// The ATDECC handler, in the reactor when its socket or a local port opened: tick-only
    /// without the socket, it still serves the local port and runs the ADP/ACMP/AEM timers.
    [[nodiscard]] auto place_atdecc_handler(net::MessageReactor& reactor) -> AtdeccNetHandler*;
    /// Open the configured local ATDECC port into @p reactor and attach it to @p atdecc.
    void open_local_port(net::MessageReactor& reactor, AtdeccNetHandler& atdecc);
    void wire_discovery_ageout();

    std::string interface_name_;
    NanoAvbComponents* components_;
    uint16_t avb_interface_{0};
    // Passive discovery database (adp_discovery()), owned here and fed/ticked by the AtdeccNetHandler.
    // Its ageout tears down listener sinks whose talker vanished without an explicit
    // ENTITY_DEPARTING (e.g. powered off). Must outlive the reactor's handlers.
    NanoAvbAdpDiscovery discovery_{};
    /// A handler whose socket did not open is not the reactor's: it is kept
    /// here, so the accessors above stay good for it too.
    std::unique_ptr<MvrpNetHandler> unopened_mvrp_;
    std::unique_ptr<MsrpNetHandler> unopened_msrp_;
    std::unique_ptr<AtdeccNetHandler> unopened_atdecc_;
    std::unique_ptr<GptpAnnounceHandler> unopened_gptp_;
    MvrpNetHandler* mvrp_ptr_{nullptr};
    MsrpNetHandler* msrp_ptr_{nullptr};
    AtdeccNetHandler* atdecc_ptr_{nullptr};
    GptpAnnounceHandler* gptp_ptr_{nullptr};
    AtdeccLocalPort::Config local_port_config_{};
    AtdeccLocalPort* local_ptr_{nullptr};
    std::error_code local_port_error_{};
    /// Each handler's open_status() as add_to_reactor() found it; not_connected before that.
    Status mvrp_open_{failure(std::make_error_code(std::errc::not_connected))};
    Status msrp_open_{failure(std::make_error_code(std::errc::not_connected))};
    Status atdecc_open_{failure(std::make_error_code(std::errc::not_connected))};
    Status gptp_open_{failure(std::make_error_code(std::errc::not_connected))};
};

/// Helper to create a byte span from a packed struct.
/// Thin wrapper around ::statusbar::make_const_span that returns a
/// dynamic-extent span (rather than the fixed-extent span returned
/// by the underlying helper) for callers that want the dynamic form.
/// @param obj The object to view as bytes
template <typename T>
[[nodiscard]] auto as_bytes(T const& obj) noexcept -> std::span<uint8_t const>
{
    return ::statusbar::make_const_span(obj);
}

/// Report @p grandmaster_id in @p domain as the grandmaster in force: ADP's
/// gptp_grandmaster_id follows it (with an ADP re-announce) and the registered
/// controllers get an unsolicited GET_AVB_INFO (IEEE 1722.1 7.5.2). An unset
/// identity reports that no grandmaster is in force. One function for the
/// change and the loss, so the two reports cannot drift apart. Each AVB
/// interface is its own gPTP end station (Milan v1.3 8.3.4): the report is of
/// @p avb_interface, its ADP and its AVB_INTERFACE descriptor.
void report_grandmaster(
    NanoAvbComponents& components, gptp::ClockIdentity const& grandmaster_id, uint8_t domain, uint16_t avb_interface = 0);

/// Wire up all callbacks between NanoAvbComponents and NanoAvbNetHandlers:
/// the ADP, MVRP, MSRP and gPTP of the AVB interface @p handlers serve, and on
/// interface 0's handlers ACMP and AECP too.
/// @param components The NanoAVB protocol components to wire up
/// @param handlers The network handlers to connect to the components
void setup_nanoavb_callbacks(NanoAvbComponents& components, NanoAvbNetHandlers& handlers);

}  // namespace statusbar::nanoavb
