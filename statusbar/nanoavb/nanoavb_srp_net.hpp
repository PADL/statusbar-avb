#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// NanoAVB SRP network handlers: the MVRP and MSRP sockets of one interface as reactor Pollables,
/// feeding an MvrpHandler and an MsrpHandler (IEEE 802.1Q-2022 Clauses 11 and 35).

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb_srp.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_rawnet.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

namespace statusbar::nanoavb {

using ieee::protocols::ETHERTYPE_MSRP;
using ieee::protocols::ETHERTYPE_MVRP;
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

    [[nodiscard]] auto set_subtype_filter(std::span<uint8_t const> const subtypes) const noexcept -> Status
    {
        return raw_.set_subtype_filter(subtypes);
    }

    [[nodiscard]] auto valid() const noexcept -> bool { return raw_.valid() || static_cast<bool>(tap_); }
    [[nodiscard]] auto fd() const noexcept -> int { return raw_.fd(); }
    void set_send_tap(SendTapFn tap) noexcept { tap_ = std::move(tap); }

  private:
    net::RawnetContext raw_{};
    SendTapFn tap_{};
};

//
// SRP Network Handlers
//

/// The MVRP wire: its ethertype and group address (IEEE 802.1Q-2022 Clause 11).
struct MvrpWire
{
    static constexpr uint16_t ETHERTYPE = ETHERTYPE_MVRP;
    static constexpr ieee::Eui48 MULTICAST_MAC = MVRP_MULTICAST_MAC;
};

/// The MSRP wire: its ethertype and group address (IEEE 802.1Q-2022 Clause 35).
struct MsrpWire
{
    static constexpr uint16_t ETHERTYPE = ETHERTYPE_MSRP;
    static constexpr ieee::Eui48 MULTICAST_MAC = MSRP_MULTICAST_MAC;
};

/// One MRP application's socket on an interface as a reactor Pollable: each PDU to
/// @p Handler (receive_packet(span, TimePoint)), and its 10 ms tick (tick(TimePoint)).
/// Reactor thread only; never blocks or throws.
template <class Handler, class Wire>
class SrpNetHandlerT : public net::Pollable
{
  public:
    static constexpr int PROTOCOL_TICK_PERIOD_MS = 10;

    /// Opens the socket on @p interface_name (open_status() says whether it did); @p handler outlives this.
    SrpNetHandlerT(std::string_view interface_name, Handler& handler)
        : handler_{handler}
    {
        // A constructor has nobody to hand the result to: it is kept, with the
        // error that says why, for open_status(). NanoAvbNetHandlers::add_to_reactor()
        // reads that: a handler that did not open stays off the reactor and is warned of.
        opened_ = context_.open(interface_name, Wire::ETHERTYPE, &Wire::MULTICAST_MAC);
    }

    /// Whether the handler can send and receive: success, or the error its socket's open gave
    /// (socket_status).
    [[nodiscard]] auto open_status() const noexcept -> Status { return socket_status(context_.valid(), opened_); }
    /// open_status() as a bool.
    [[nodiscard]] auto valid() const noexcept -> bool { return open_status().has_value(); }

    /// A test's stand-in for the socket (TappableRawnetContext).
    void set_send_tap(TappableRawnetContext::SendTapFn tap) noexcept { context_.set_send_tap(std::move(tap)); }

    /// Send a frame to @p dest_mac.
    [[nodiscard]] auto send(ieee::Eui48 const& dest_mac, std::span<uint8_t const> payload) -> StatusValue<ssize_t>
    {
        return context_.send(&dest_mac, payload);
    }

    [[nodiscard]] auto fd() const noexcept -> int override { return context_.fd(); }

    void on_ready(int64_t now_ns) override
    {
        ieee::Eui48 src_mac{};
        ieee::Eui48 dest_mac{};
        while (true) {
            auto result = context_.recv(&src_mac, &dest_mac, payload_buf_);
            if (!result || *result <= 0) {
                break;
            }
            handler_.receive_packet(
                {payload_buf_.data(), static_cast<size_t>(*result)}, sm::TimePoint{std::chrono::nanoseconds{now_ns}});
        }
    }

    void tick(int64_t now_ns) override { handler_.tick(sm::TimePoint{std::chrono::nanoseconds{now_ns}}); }

    [[nodiscard]] auto finished() const noexcept -> bool override { return false; }

  private:
    TappableRawnetContext context_{};
    /// What the constructor's open of context_ returned (open_status).
    Status opened_{};
    Handler& handler_;  // NOLINT(cppcoreguidelines-avoid-const-or-ref-data-members)
    std::array<uint8_t, 2048> payload_buf_{};
};

template <class Handler = MvrpHandler>
using MvrpNetHandlerT = SrpNetHandlerT<Handler, MvrpWire>;
using MvrpNetHandler = MvrpNetHandlerT<>;

template <class Handler = MsrpHandler<>>
using MsrpNetHandlerT = SrpNetHandlerT<Handler, MsrpWire>;
using MsrpNetHandler = MsrpNetHandlerT<>;

}  // namespace statusbar::nanoavb
