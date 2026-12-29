#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Client Pollable that drives a registration session against a STUN
/// server. Single transaction: one client, one session_id. Owns a UDP
/// socket. What it decides is in StunClientLogic, which it tells of inbound
/// datagrams and time ticks.

#include "statusbar/net/net_address.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/replay/replay.hpp"
#include "statusbar/stun/stun_client_logic.hpp"
#include "statusbar/stun/stun_constants.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <system_error>

namespace statusbar::stun {

/// The client's socket and its random numbers, as its logic reaches them.
class StunClientOutside final : public statusbar::replay::Outside
{
  public:
    StunClientOutside(int const fd, statusbar::net::SocketAddress const& server) noexcept
        : fd_{fd}
        , server_{server}
    {}

    void random(std::span<uint8_t> out) override;
    [[nodiscard]] auto send(std::span<uint8_t const> packet) -> std::error_code override;

  private:
    int fd_;
    statusbar::net::SocketAddress server_;
};

class StunClientPollable : public statusbar::net::Pollable
{
  public:
    /// Build a client bound to a UDP wildcard address (so the kernel
    /// picks a source port the NAT will track). Returns a populated
    /// unique_ptr, or nullptr + sets `ec_out` on socket error.
    static auto create(ClientConfig config, std::error_code& ec_out) -> std::unique_ptr<StunClientPollable>;

    ~StunClientPollable() override;

    StunClientPollable(StunClientPollable const&) = delete;
    auto operator=(StunClientPollable const&) -> StunClientPollable& = delete;

    [[nodiscard]] auto fd() const noexcept -> int override { return fd_; }
    void on_ready(int64_t now_ns) override;
    void tick(int64_t now_ns) override;
    [[nodiscard]] auto finished() const noexcept -> bool override { return finished_ || logic_.finished(); }

    /// Current FSM state. Useful for tests.
    [[nodiscard]] auto state() const noexcept -> ClientDef::State { return logic_.state(); }

    /// Surrender ownership of the UDP socket. Returns the raw fd; the
    /// destructor will no longer close it. Used by perform_rendezvous so
    /// the same kernel-assigned source port (and its NAT mapping) can be
    /// reused by a downstream protocol like owlm.
    [[nodiscard]] auto release_fd() noexcept -> int
    {
        int const out = fd_;
        fd_ = -1;
        finished_ = true;
        return out;
    }

  private:
    StunClientPollable(ClientConfig config, int fd);

    /// What the logic is to reach the world through: the socket, or the recording around it.
    [[nodiscard]] auto outside_for(ClientConfig const& config) -> statusbar::replay::Outside&;
    void hand_over(std::span<uint8_t const> datagram, std::chrono::nanoseconds now);

    int fd_{-1};
    bool finished_{false};
    StunClientOutside live_;
    std::optional<statusbar::replay::RecordedOutside> recorded_{};  ///< empty unless a recording was asked for
    StunClientLogic logic_;

    std::array<uint8_t, max_message_length> rx_buf_{};
};

}  // namespace statusbar::stun
