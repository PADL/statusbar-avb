// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/stun/stun_client.hpp"

#include "statusbar/net/net_socket.hpp"
#include "statusbar/secure_random/secure_random.hpp"
#include "statusbar/stun/stun_error.hpp"

#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <utility>

#include <netinet/in.h>
#include <sys/socket.h>

namespace statusbar::stun {

namespace {

[[nodiscard]] auto open_client_socket(int family, std::error_code& ec_out) -> int
{
    int const fd = ::socket(family, SOCK_DGRAM, 0);
    if (fd < 0) {
        ec_out = make_error_code(StunError::SocketCreateFailed);
        return -1;
    }
    if (auto status = statusbar::net::set_nonblocking(fd); !status) {
        ::close(fd);
        ec_out = make_error_code(StunError::SocketCreateFailed);
        return -1;
    }
    return fd;
}

}  // namespace

auto StunClientPollable::create(ClientConfig config, std::error_code& ec_out) -> std::unique_ptr<StunClientPollable>
{
    if (!config.server_address.valid()) {
        ec_out = make_error_code(StunError::NoServerAddress);
        return nullptr;
    }
    int const fd = open_client_socket(config.server_address.family(), ec_out);
    if (fd < 0) {
        return nullptr;
    }
    return std::unique_ptr<StunClientPollable>(new StunClientPollable(std::move(config), fd));
}

void StunClientOutside::random(std::span<uint8_t> const out)
{
    secure_random_bytes(out);
}

auto StunClientOutside::send(std::span<uint8_t const> const packet) -> std::error_code
{
    ssize_t const sent = ::sendto(fd_, packet.data(), packet.size(), 0, server_.sockaddr(), server_.length());
    return sent < 0 ? std::error_code{errno, std::generic_category()} : std::error_code{};
}

StunClientPollable::StunClientPollable(ClientConfig config, int const fd)
    : fd_{fd}
    , live_{fd, config.server_address}
    , logic_{config, outside_for(config)}
{}

StunClientPollable::~StunClientPollable()
{
    if (fd_ >= 0) {
        ::close(fd_);
    }
}

auto StunClientPollable::outside_for(ClientConfig const& config) -> statusbar::replay::Outside&
{
    if (config.recording == nullptr) {
        return live_;
    }
    recorded_.emplace(live_, *config.recording);
    recorded_->configured(encode_client_settings(config));
    return *recorded_;
}

void StunClientPollable::on_ready(int64_t const now_ns)
{
    while (!finished()) {
        statusbar::net::SocketAddress source{};
        source.reset_length();
        ssize_t const n = ::recvfrom(fd_, rx_buf_.data(), rx_buf_.size(), 0, source.sockaddr(), source.length_ptr());
        if (n <= 0) {
            break;
        }
        hand_over(std::span<uint8_t const>{rx_buf_}.first(static_cast<size_t>(n)), std::chrono::nanoseconds{now_ns});
    }
}

void StunClientPollable::hand_over(std::span<uint8_t const> const datagram, std::chrono::nanoseconds const now)
{
    if (recorded_) {
        recorded_->arrived(now, datagram);
    }
    logic_.arrived(datagram, now);
}

void StunClientPollable::tick(int64_t const now_ns)
{
    if (finished()) {
        return;  // the socket may be someone else's by now
    }
    std::chrono::nanoseconds const now{now_ns};
    if (recorded_) {
        recorded_->ticked(now);
    }
    logic_.tick(now);
}

}  // namespace statusbar::stun
