// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// EntityUdptunBridge facade methods — establishment selection + the media-
// thread source gate/pacing (refactor phase C; the tunnel data plane itself
// lives in UdptunTransport / UdptunIngestPath / UdptunEgressPath).

#include "statusbar/avb_entity/avb_entity_udptun_bridge.hpp"

#include "statusbar/avb_entity/avb_entity_udptun_ingest.hpp"

namespace statusbar::avb_entity {

void EntityUdptunBridge::start()
{
    if (!config_.udptun_rendezvous_server.empty()) {
        // Async punch-RETRY worker (the production STUN path). Build the codec/
        // buffer state up front (no socket) so the entity's local AVB runs
        // immediately; the media thread installs a hole-punched socket the moment
        // the worker stages one. (The worker validates the enable/egress config.)
        if (config_.udptun_enable) {
            ingest_.build_state();
        }
        if (config_.udptun_egress) {
            egress_.build_state();
        }
        (void)transport_.start_punch_worker();
    } else if (config_.udptun_enable && config_.udptun_egress && !config_.udptun_peer_host.empty()) {
        // Bidirectional direct peer: one shared socket so both ends transmitting
        // hole-punches both NAT pinholes without STUN.
        if (transport_.open_shared_socket()) {
            ingest_.build_state();
            egress_.build_state();
        }
    } else {
        if (config_.udptun_enable && !config_.udptun_peer_host.empty() && transport_.open_tx_socket()) {
            ingest_.build_state();
        }
        if (config_.udptun_egress && transport_.open_rx_socket()) {
            egress_.build_state();
        }
    }
}

void EntityUdptunBridge::stop()
{
    transport_.stop_punch_worker();
    egress_.commit_colbin();
}

void EntityUdptunBridge::tell_tunnel_time(realtime::TaiClock::time_point const now) noexcept
{
    auto const before = ingest_.last_tunnel_time();
    ingest_.tell_tunnel_time(now);
    // The wake before is as old as a source that stopped streaming: the thread was held up.
    bool const held_up = before.has_value() && !udptun_source_streaming(before, now);
    if (held_up && udptun_source_streaming(telemetry_.last_real_ingest(), *before)) {
        held_up_until_ = now;
    }
}

auto EntityUdptunBridge::just_held_up(realtime::TaiClock::time_point const now) const noexcept -> bool
{
    // A clock set back puts now before the hold-up's end: that is not just after it.
    return held_up_until_.has_value() && (now >= *held_up_until_) && udptun_source_streaming(held_up_until_, now);
}

auto EntityUdptunBridge::should_emit_silence(realtime::TaiClock::time_point const now) const -> bool
{
    if (!ingest_.enabled() || !config_.udptun_silence_source) {
        return false;
    }
    return !udptun_source_streaming(telemetry_.last_real_ingest(), now) && !just_held_up(now);
}

auto EntityUdptunBridge::should_emit_silence(int64_t const now_tai_ns) const -> bool
{
    if (!ingest_.enabled() || !config_.udptun_silence_source) {
        return false;  // decided without a clock
    }
    return should_emit_silence(
        (now_tai_ns != 0) ? realtime::TaiClock::from_ns(now_tai_ns)
                          : read_tunnel_tai(realtime::Nanoseconds{config_.udptun_tai_offset_ns}));
}

void EntityUdptunBridge::source_tick(
    std::optional<realtime::TaiClock::time_point> const packet, size_t const samples, bool const emit_silence)
{
    // Test-signal mode: the logarithmic sweep IS the tunnel source (silence
    // stands down; the sweep also stamps last_real_ingest so the keepalive
    // stands down too). Without a playout time this wake the sweep cannot
    // pace, so fall through to the silence filler like before.
    if (config_.sweep_enable && packet.has_value()) {
        ingest_.sweep_tick(*packet);
        return;
    }
    if (emit_silence) {
        ingest_.ingest_silence(samples);
    }
}

}  // namespace statusbar::avb_entity
