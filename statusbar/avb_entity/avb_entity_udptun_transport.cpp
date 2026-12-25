// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// UdptunTransport methods — tunnel socket establishment, the STUN punch-retry
// worker, and the media-thread install/keepalive/watchdog service (refactor
// phase C, split out of EntityUdptunBridge; bodies preserved).

#include "statusbar/avb_entity/avb_entity_udptun_transport.hpp"

#include "statusbar/avb_entity/avb_entity_udptun_egress_path.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_ingest.hpp"
#include "statusbar/net/net_util.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/status/catch_or_status.hpp"
#include "statusbar/stun/stun_rendezvous.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <utility>

#include <netinet/in.h>
#include <sys/socket.h>

namespace statusbar::avb_entity {

namespace {

/// The punch worker's nap while it waits for a window, or for the time to be told.
constexpr std::chrono::milliseconds PUNCH_NAP{200};
/// Its nap while the tunnel is up and it waits to be asked for a fresh punch.
constexpr std::chrono::milliseconds PUNCH_HOLD_NAP{250};

}  // namespace

auto UdptunTransport::open_tx_socket() -> bool
{
    auto addr = net::SocketAddress::from_string(config_.udptun_peer_host, std::to_string(config_.udptun_peer_port));
    if (!addr) {
        if (ctl_log_) {
            ctl_log_->error(
                "udptun: cannot resolve peer {}:{}", logging::embed<40>(config_.udptun_peer_host), config_.udptun_peer_port);
        }
        return false;
    }
    peer_ = *addr;
    int const fd = ::socket(peer_.family(), SOCK_DGRAM, 0);
    if (fd < 0) {
        if (ctl_log_) {
            ctl_log_->error("udptun: socket() failed");
        }
        return false;
    }
    fd_ = net::FileDescriptor{fd};
    if (auto const s = net::set_nonblocking(fd); !s) {
        if (ctl_log_) {
            ctl_log_->error("udptun: set_nonblocking failed: errno {}", s.error().value());
        }
        fd_ = net::FileDescriptor{};
        return false;
    }
    return true;
}

auto UdptunTransport::resolve_shared_peer() -> bool
{
    auto addr = net::SocketAddress::from_string(config_.udptun_peer_host, std::to_string(config_.udptun_peer_port));
    if (!addr) {
        if (ctl_log_) {
            ctl_log_->error(
                "udptun: cannot resolve peer {}:{}", logging::embed<40>(config_.udptun_peer_host), config_.udptun_peer_port);
        }
        return false;
    }
    peer_ = *addr;
    return true;
}

auto UdptunTransport::make_shared_socket() -> bool
{
    int const fd = ::socket(peer_.family(), SOCK_DGRAM, 0);
    if (fd < 0) {
        if (ctl_log_) {
            ctl_log_->error("udptun: shared socket() failed");
        }
        return false;
    }
    fd_ = net::FileDescriptor{fd};
    if (auto const s = net::set_reuse_addr(fd); !s) {
        if (ctl_log_) {
            ctl_log_->warning("udptun: set_reuse_addr failed (continuing): errno {}", s.error().value());
        }
    }
    return true;
}

auto UdptunTransport::bind_shared_socket() -> bool
{
    auto const bind_addr = (peer_.family() == AF_INET6) ? net::SocketAddress::ipv6_any(config_.udptun_listen_port)
                                                        : net::SocketAddress::ipv4_any(config_.udptun_listen_port);
    if (::bind(fd_.get(), bind_addr.sockaddr(), bind_addr.length()) != 0) {
        if (ctl_log_) {
            ctl_log_->error("udptun: shared bind :{} failed", config_.udptun_listen_port);
        }
        fd_ = net::FileDescriptor{};
        return false;
    }
    if (auto const s = net::set_nonblocking(fd_.get()); !s) {
        if (ctl_log_) {
            ctl_log_->error("udptun: set_nonblocking failed: errno {}", s.error().value());
        }
        fd_ = net::FileDescriptor{};
        return false;
    }
    return true;
}

auto UdptunTransport::open_shared_socket() -> bool
{
    if (!resolve_shared_peer() || !make_shared_socket() || !bind_shared_socket()) {
        return false;
    }
    shared_socket_ = true;
    // A DIRECT-SHARED node that is momentarily idle (no ingest audio) must still
    // send the ~1 ms keepalive to hold its NAT pinhole open, or the peer's packets
    // are dropped and the tunnel is one-directional until this node happens to
    // transmit. The STUN punch arms the service's watch at the worker's socket
    // hand-off, which never happens here: service() arms it at its first wake,
    // with the wake's instant. (The STUN-only teardown/re-punch paths in the
    // service are gated off by direct_shared_mode_.)
    direct_shared_mode_ = true;
    if (ctl_log_) {
        ctl_log_->status(
            "udptun: direct-peer shared socket :{} <-> {} (bidirectional hole-punch, no STUN)",
            config_.udptun_listen_port,
            logging::embed<48>(peer_.to_string()));
    }
    return true;
}

auto UdptunTransport::open_rx_socket() -> bool
{
    int const fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) {
        if (ctl_log_) {
            ctl_log_->error("udptun: egress socket() failed");
        }
        return false;
    }
    rx_fd_ = net::FileDescriptor{fd};
    if (auto const s = net::set_reuse_addr(fd); !s) {
        if (ctl_log_) {
            ctl_log_->warning("udptun: egress set_reuse_addr failed (continuing): errno {}", s.error().value());
        }
    }
    auto const bind_addr = net::SocketAddress::ipv4_any(config_.udptun_listen_port);
    if (::bind(fd, bind_addr.sockaddr(), bind_addr.length()) != 0) {
        if (ctl_log_) {
            ctl_log_->error("udptun: egress bind :{} failed", config_.udptun_listen_port);
        }
        rx_fd_ = net::FileDescriptor{};
        return false;
    }
    if (auto const s = net::set_nonblocking(fd); !s) {
        if (ctl_log_) {
            ctl_log_->error("udptun: egress set_nonblocking failed: errno {}", s.error().value());
        }
        rx_fd_ = net::FileDescriptor{};
        return false;
    }
    return true;
}

void UdptunTransport::send(std::span<uint8_t const> const datagram) noexcept
{
    (void)::sendto(fd_.get(), datagram.data(), datagram.size(), MSG_DONTWAIT, peer_.sockaddr(), peer_.length());
}

auto UdptunTransport::start_punch_worker() -> bool
{
    if (config_.udptun_rendezvous_server.empty()) {
        return false;
    }
    if (!config_.udptun_enable && !config_.udptun_egress) {
        if (ctl_log_) {
            ctl_log_->error("udptun: punch: rendezvous set but neither enable nor egress -- skipping");
        }
        return false;
    }
    punch_run_.publish(true);
    punch_thread_ = std::thread([this] { statusbar::run_guarded("udptun-punch", [this] { udptun_punch_loop(); }); });
    if (ctl_log_) {
        ctl_log_->status(
            "udptun: STUN punch-retry worker started ({} as {}); local AVB runs now, tunnel comes up async",
            logging::embed<40>(config_.udptun_rendezvous_server),
            logging::embed<12>(config_.udptun_rendezvous_role));
    }
    return true;
}

void UdptunTransport::stop_punch_worker()
{
    punch_run_.publish(false);
    if (punch_thread_.joinable()) {
        punch_thread_.join();
    }
}

void UdptunTransport::udptun_punch_loop()
{
    // The punch worker is its own producer thread context: log through the
    // transport's dedicated channel, never the ctl channel (SPSC contract).
    auto wlog = worker_log_channel_.logger();
    auto const inputs = punch_inputs(wlog);
    // Both peers attempt the SAME session id within each window, derived from the
    // tunnel's TAI (the window's number overwrites the id's high 8 bytes).
    // Aligning attempts to window boundaries lands both nodes in the handshake
    // together with no external orchestration, and rotating the id every window
    // avoids stale STUN-server state. The tunnel, once up, persists; the worker
    // only re-punches when the media-thread watchdog (service()) reports lost data.
    while (inputs.has_value() && punch_run_.load()) {
        auto const now = worker_tai_now();
        if (now.has_value()) {
            punch_in_window(*inputs, punch_window_at(*now), wlog);
        } else {
            std::this_thread::sleep_for(PUNCH_NAP);  // no wake has told the time yet
        }
    }
}

auto UdptunTransport::worker_tai_now() const noexcept -> std::optional<realtime::TaiClock::time_point>
{
    return told_tai_.at(realtime::read_monotonic_raw());
}

auto UdptunTransport::punch_inputs(logging::Logger& wlog) const -> std::optional<PunchInputs>
{
    PunchInputs inputs{};
    inputs.responder = (config_.udptun_rendezvous_role == "responder");
    auto const server = punch_keys_into(inputs, wlog) ? punch_server(wlog) : std::nullopt;
    if (!server.has_value()) {
        return std::nullopt;
    }
    inputs.server = *server;
    return inputs;
}

auto UdptunTransport::punch_keys_into(PunchInputs& inputs, logging::Logger& wlog) const -> bool
{
    if (!net::parse_hex_into(config_.udptun_rendezvous_session_id, std::span<uint8_t>{inputs.base.bytes})) {
        wlog.error("punch: rendezvous-session-id must be 32 hex chars");
        return false;
    }
    if (!net::parse_hex_into(config_.udptun_rendezvous_key, std::span<uint8_t>{inputs.key.data})) {
        wlog.error("punch: rendezvous-key must be 64 hex chars");
        return false;
    }
    return true;
}

auto UdptunTransport::punch_server(logging::Logger& wlog) const -> std::optional<net::SocketAddress>
{
    std::string host{};
    std::string port{};
    if (!net::split_host_port(config_.udptun_rendezvous_server, host, port)) {
        wlog.error("punch: rendezvous-server must be HOST:PORT");
        return std::nullopt;
    }
    auto server = net::SocketAddress::from_string(host, port, net::SocketDatagram);
    if (!server) {
        wlog.error("punch: cannot resolve rendezvous server '{}:{}'", logging::embed<40>(host), logging::embed<8>(port));
    }
    return server ? std::optional{*server} : std::nullopt;
}

auto UdptunTransport::punch_config(PunchInputs const& inputs, PunchWindow const& window) const -> stun::RendezvousConfig
{
    auto const sid = punch_session_id(inputs.base, window.number);
    return {
        .server_address = inputs.server,
        .session_id = sid,
        .client_eui64 = punch_client_eui(sid, inputs.responder),
        .role = inputs.responder ? stun::Role::Responder : stun::Role::Initiator,
        .shared_key = inputs.key,
        // Ephemeral local port (0), NOT udptun_listen_port. In rendezvous mode the
        // hole-punched socket is SHARED for TX+RX and the peer endpoint is learned
        // from the STUN XOR-MAPPED-ADDRESS, so the local port is immaterial to the
        // data plane. Pinning a fixed port (e.g. 17220 -- also used by the direct
        // and egress paths) invites an endpoint-dependent / reused NAT mapping whose
        // STUN-observed external port differs from the peer-facing pinhole, breaking
        // the punch. An ephemeral port gets a fresh mapping and reports the true
        // reflexive (matches the proven stun-client tool, which binds ephemeral).
        .local_port = 0,
        .local_interface = config_.interface_name,
        .timeout_ms = punch_timeout_ms(window.left),
    };
}

void UdptunTransport::punch_in_window(PunchInputs const& inputs, PunchWindow const& window, logging::Logger& wlog)
{
    auto result = stun::perform_rendezvous(punch_config(inputs, window));
    if (!punch_run_.load()) {
        return;
    }
    if (result) {
        stage_and_hold(std::move(result->socket), result->peer_reflexive_address, window.number, wlog);
    } else {
        wlog.status("punch: window {} no pair (errno {}) -- retry next window", window.number, result.error().value());
    }
    // The next attempt is at the next window's start, so both peers fire together.
    sleep_to_next_window();
}

void UdptunTransport::stage_and_hold(
    net::FileDescriptor socket, net::SocketAddress const& peer, int64_t const window, logging::Logger& wlog)
{
    // Make the hole-punched socket non-blocking here on the (non-RT) worker
    // thread, before handing it to the media thread -- so the RT path never
    // touches socket options.
    if (auto const s = net::set_nonblocking(socket.get()); !s) {
        wlog.error("punch: set_nonblocking(staged socket) failed: errno {}", s.error().value());
    }
    stage(std::move(socket), peer);
    punch_retry_.publish(false);
    wlog.status(
        "punch: paired (window {}) peer={} -- handing socket to media thread", window, logging::embed<48>(peer.to_string()));
    // Hold while the tunnel is up; the media thread sets punch_retry_
    // if RX never starts or a live stream stalls, prompting a fresh punch.
    while (punch_run_.load() && !punch_retry_.load()) {
        std::this_thread::sleep_for(PUNCH_HOLD_NAP);
    }
    punch_retry_.publish(false);
}

void UdptunTransport::stage(net::FileDescriptor socket, net::SocketAddress const& peer)
{
    std::scoped_lock const lk(stage_mutex_);
    staged_fd_ = std::move(socket);
    staged_peer_ = peer;
    staged_ready_ = true;
}

void UdptunTransport::sleep_to_next_window()
{
    // In short naps, for a responsive shutdown.
    auto const now = worker_tai_now();
    auto left = now.has_value() ? punch_window_at(*now).left : realtime::Nanoseconds{PUNCH_NAP};
    while (punch_run_.load() && (left > realtime::Nanoseconds::zero())) {
        auto const nap = std::min(left, realtime::Nanoseconds{PUNCH_NAP});
        std::this_thread::sleep_for(nap);
        left = punch_wait_after(left, nap);
    }
}

void UdptunTransport::teardown_for_repunch()
{
    telemetry_.egress_repunch_count().add(1);
    {
        std::scoped_lock const ig(tx_lock_);  // no close while the reactor may sendto
        fd_ = net::FileDescriptor{};          // close -> forces a fresh punch
    }
    shared_socket_ = false;
    rendezvous_active_ = false;
    watch_.clear();
    punch_retry_.publish(true);  // wake the worker for a fresh window punch
}

void UdptunTransport::adopt_staged_socket() noexcept
{
    fd_ = std::move(staged_fd_);
    peer_ = staged_peer_;
    staged_ready_ = false;
    // (socket was already set non-blocking by the worker before staging)
    shared_socket_ = true;
    rendezvous_active_ = true;
}

void UdptunTransport::install_staged(TunnelInstant const now)
{
    // Worker -> media handoff. Only this (media) thread ever assigns fd_ during operation.
    std::scoped_lock const lk(stage_mutex_);
    if (!staged_ready_) {
        return;
    }
    // Exclude the reactor-thread send while we swap the socket + peer.
    // Lock order stage_mutex_ -> tx_lock_ is the only site taking
    // both; the send takes only tx_lock_, staging only stage_mutex_.
    std::scoped_lock const ig(tx_lock_);
    adopt_staged_socket();
    watch_.install(now, telemetry_.any_rx().load(), /*heard=*/false);
    // Fresh tunnel: the bridge's hook re-anchors the ingest TAI and resets
    // the egress playout timeline (so a re-punch never leaves it stuck
    // emitting silence) + the egress-silence watchdog baselines.
    // No std::print on the RT media thread: the non-RT punch worker already
    // logs "paired ... peer=" just before handing the socket over.
    if (on_socket_installed_) {
        on_socket_installed_(now);
    }
}

void UdptunTransport::send_keepalive_if_due(TunnelInstant const now) noexcept
{
    // A silence_source node already streams continuously, but a node whose tunnel
    // source is a (possibly-disconnected) AVB listener sends nothing when idle -- so
    // its NAT pinhole never opens and the punch can't complete until audio happens to
    // start. Emit a tiny raw datagram (NOT through the codec, so no cross-thread
    // ingest race) straight to the peer while idle, so both pinholes open and stay
    // warm; real audio takes over seamlessly when it arrives. The far end drops the
    // bad decode but still counts it as tunnel liveness (any_rx).
    if (config_.udptun_silence_source) {
        return;
    }
    bool const streaming = udptun_source_streaming(telemetry_.last_real_ingest_instant(), now);
    if (watch_.take_keepalive(streaming, now)) {
        std::array<uint8_t, 16> const ka{};  // bare keepalive; opens/holds the NAT pinhole
        send(ka);
    }
}

void UdptunTransport::repunch_if_gone(TunnelInstant const now)
{
    // Egress-anchor self-heal (see UdptunEgressPath::self_heal): a true return
    // means several anchor resets did not recover playout while decoded audio kept
    // arriving -- escalate to a re-punch (STUN tunnel only; a DIRECT-SHARED socket
    // has no punch worker to re-create it, so self_heal never escalates there).
    bool const stale = (egress_ != nullptr) && egress_->self_heal(now, /*allow_escalate=*/!direct_shared_mode_);
    // Only the STUN tunnel tears down + re-punches when the peer is gone; DIRECT-SHARED
    // has no worker to re-punch, and its keepalive keeps the pinhole warm so it
    // re-converges on its own when the peer comes back.
    if (stale || (watch_.dead(now) && !direct_shared_mode_)) {
        teardown_for_repunch();
    }
}

void UdptunTransport::service(TunnelInstant const now)
{
    install_staged(now);
    // A direct shared socket is up from its bind and has no hand-off: its watch starts at the
    // first wake, with the peer taken as heard, so there is no first datagram to wait for.
    if (direct_shared_mode_ && !watch_.installed() && (fd_.get() >= 0)) {
        watch_.install(now, telemetry_.any_rx().load(), /*heard=*/true);
    }
    if (!watch_.installed() || (fd_.get() < 0)) {
        return;  // no active tunnel socket
    }
    send_keepalive_if_due(now);
    // Liveness is ANY received datagram (audio OR keepalive) -- the far end's packets
    // prove the punch actually opened (STUN pairing alone does not). Counting
    // keepalives keeps an idle-but-open pinhole warm, so when real audio starts it
    // flows immediately instead of waiting on a fresh punch.
    watch_.note_received(telemetry_.any_rx().load(), now);
    repunch_if_gone(now);
}

}  // namespace statusbar::avb_entity
