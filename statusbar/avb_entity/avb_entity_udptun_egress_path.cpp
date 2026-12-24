// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// UdptunEgressPath methods — peer datagrams -> local AVB talkers (refactor
// phase C, split out of EntityUdptunBridge; bodies preserved).

#include "statusbar/avb_entity/avb_entity_udptun_egress_path.hpp"

#include "statusbar/avb_entity/avb_entity_udptun_egress.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_format.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_transport.hpp"
#include "statusbar/buffer/span_utils.hpp"

#include <array>
#include <span>

#include <sys/socket.h>

namespace statusbar::avb_entity {

namespace {

/// @p stream_id as the primary copy has it. The recording names both copies by it, so owlm_analyze
/// groups them as one logical stream (the role tells them apart for recovery accounting).
[[nodiscard]] auto primary_form(uint64_t const stream_id) -> ieee::Eui64
{
    ieee::Eui64 sender{};
    sender.from_uint64(stream_id & ~UDPTUN_REDUN_BIT);
    return sender;
}

}  // namespace

void UdptunEgressPath::build_state()
{
    uint16_t const frames = config_.udptun_frames_per_packet > 0 ? config_.udptun_frames_per_packet : 44;
    udptun::AudioEgress<>::Config ec{};
    ec.channels = static_cast<uint16_t>(channels_);
    ec.sample_rate_hz = ClassA96k::SAMPLE_RATE;
    ec.bytes_per_sample = 4;
    ec.frames_per_packet = frames;
    ec.wcl_ns = config_.udptun_wcl_ns;
    egress_.emplace(ec);

    udptun::AafV1OverAnnexJCodec::Config dc{};
    dc.format = ClassA96k::AAF_FORMAT;
    dc.sample_rate = ClassA96k::AAF_SAMPLE_RATE;
    dc.channels = static_cast<uint16_t>(channels_);
    dc.bit_depth = ClassA96k::AAF_BIT_DEPTH;
    dc.samples_per_packet = frames;
    egress_codec_.emplace(dc);

    rxbuf_.assign(2048, 0);
    egress_pcm_.assign(static_cast<size_t>(ClassA96k::SAMPLES_PER_PACKET + 1) * channels_ * 4, 0);
    active_ = true;

    // Optional per-packet timing recorder (owlm UdpTunCsvRecord colbin schema).
    // Fully pre-allocated (never grows mid-run, so no mremap stalls the RT data
    // plane); sized by udptun.egress_colbin_max_mb (default 15 min @ 96 kHz).
    if (!config_.udptun_egress_colbin_path.empty()) {
        statusbar::colbin::WriterConfig const colbin_cfg{
            .max_capacity_bytes = config_.udptun_egress_colbin_max_bytes, .preallocate = true};
        auto w = statusbar::colbin::Writer::create(config_.udptun_egress_colbin_path, udptun::udptun_colbin_schema(), colbin_cfg);
        if (w) {
            egress_colbin_.emplace(std::move(*w));
        } else {
            if (ctl_log_) {
                ctl_log_->error(
                    "udptun: egress colbin '{}' open failed: errno {}",
                    logging::embed<40>(config_.udptun_egress_colbin_path),
                    w.error().value());
            }
        }
    }
    if (ctl_log_) {
        ctl_log_->status(
            "udptun: egress WCL {} ns  ({} frames/packet) -> local AVB talkers{}",
            config_.udptun_wcl_ns,
            frames,
            egress_colbin_ ? logging::lit("  [+colbin timing]") : logging::lit(""));
    }
}

void UdptunEgressPath::drain_rx()
{
    drain_rx([this]() noexcept { return read_tunnel_tai(realtime::Nanoseconds{config_.udptun_tai_offset_ns}); });
}

auto UdptunEgressPath::drain_ready(size_t const frame_bytes) const noexcept -> bool
{
    return (transport_.rx_fd() >= 0) && egress_.has_value() && egress_codec_.has_value() && (frame_bytes != 0);
}

auto UdptunEgressPath::receive_one() -> std::optional<size_t>
{
    ssize_t const n = ::recv(transport_.rx_fd(), rxbuf_.data(), rxbuf_.size(), MSG_DONTWAIT);
    return (n <= 0) ? std::nullopt : std::optional{static_cast<size_t>(n)};
}

void UdptunEgressPath::take_datagram(
    size_t const len, size_t const frame_bytes, std::optional<realtime::TaiClock::time_point> const received)
{
    // Count EVERY datagram (decodable audio or a bare keepalive) for the punch
    // watchdog's tunnel-liveness check -- a keepalive proves the pinhole is open.
    telemetry_.any_rx().add(1);
    auto const dec = egress_codec_->decode(std::span<uint8_t const>{rxbuf_.data(), len});
    if (!dec || dec->audio.size() < frame_bytes) {
        return;
    }
    uint16_t const nf = queue_for_playout(*dec, frame_bytes);
    count_received(*dec);
    record_timing(*dec, nf, received);
}

auto UdptunEgressPath::queue_for_playout(udptun::AafV1OverAnnexJCodec::DecodedPacket const& dec, size_t const frame_bytes)
    -> uint16_t
{
    auto const nf = static_cast<uint16_t>(dec.audio.size() / frame_bytes);
    // The sender's time for the first frame, off the wire. submit() refuses one before its epoch.
    auto const src = realtime::TaiClock::from_ns(egress_codec_->tx_gptp_ns(dec));
    (void)egress_->submit(src, dec.audio.first(static_cast<size_t>(nf) * frame_bytes), nf);
    return nf;
}

void UdptunEgressPath::count_received(udptun::AafV1OverAnnexJCodec::DecodedPacket const& dec)
{
    telemetry_.rx_packets().add(1);
    // The far talker could not vouch for this timestamp. Counted and
    // reported; the packet plays as any other.
    if (dec.pdu.tu()) {
        telemetry_.rx_uncertain().add(1);
    }
}

void UdptunEgressPath::record_timing(
    udptun::AafV1OverAnnexJCodec::DecodedPacket const& dec,
    uint16_t const nf,
    std::optional<realtime::TaiClock::time_point> const received)
{
    // Per-packet timing: latency = local rx TAI - the packet's TAI
    // presentation time. Same TAI basis (CLOCK_REALTIME + tai_offset) the
    // ingest stamps with, so both ends share one absolute timeline.
    if (!egress_colbin_ || !received.has_value()) {
        return;
    }
    auto const record = timing_record(dec, *received, nf);
    if (!record.has_value()) {
        return;
    }
    std::array<uint8_t, sizeof(udptun::UdpTunCsvRecord)> row{};
    span_store(row, *record);
    // The file is preallocated (udptun.egress_colbin_max_mb) and a row past its end is
    // refused: the recording then holds its first rows, which is the limit asked for.
    (void)egress_colbin_->write_row(row);
}

auto UdptunEgressPath::timing_record(
    udptun::AafV1OverAnnexJCodec::DecodedPacket const& dec, realtime::TaiClock::time_point const received, uint16_t const nf) const
    -> std::optional<udptun::UdpTunCsvRecord>
{
    auto const sent = realtime::Nanoseconds{egress_codec_->tx_gptp_ns(dec)};
    auto const latency = realtime::checked_subtract(received.time_since_epoch(), sent);
    if (!latency.has_value()) {
        return std::nullopt;
    }
    // Classify primary vs redundant by the REDUN_BIT (role_of()).
    uint64_t const sid_u64 = dec.pdu.stream_id().to_uint64();
    return udptun::UdpTunCsvRecord{
        .rx_gptp_ns = realtime::TaiClock::to_ns(received),
        .presentation_time_ns = sent.count(),
        .latency_ns = latency->count(),
        .sender_id = primary_form(sid_u64),
        .sequence = dec.pdu.get_sequence_num(),
        .interval_us = static_cast<uint32_t>((static_cast<uint64_t>(nf) * 1'000'000ULL) / ClassA96k::SAMPLE_RATE),
        .role = static_cast<uint8_t>(role_of(sid_u64)),
        ._pad = {},
    };
}

auto UdptunEgressPath::role_of(uint64_t const stream_id) const noexcept -> udptun::PacketRole
{
    if (!config_.udptun_redundant) {
        return udptun::PacketRole::RemoteLegacy;
    }
    return (stream_id & UDPTUN_REDUN_BIT) != 0 ? udptun::PacketRole::RemoteRedundant : udptun::PacketRole::RemotePrimary;
}

void UdptunEgressPath::fill(realtime::TaiClock::time_point const playout, size_t const samples)
{
    if (!egress_) {
        return;
    }
    size_t const frame_bytes = static_cast<size_t>(channels_) * 4;
    size_t const need = samples * frame_bytes;
    if (egress_pcm_.size() < need) {
        return;
    }
    // Count frames the egress filled with REAL audio (vs zero-fill concealment) so
    // the punch-service watchdog can tell "tunnel delivering but egress silent"
    // (stale anchor) from "tunnel genuinely idle". Media-thread only -> plain add.
    real_frames_ += egress_->playout(playout, std::span<uint8_t>{egress_pcm_}.first(need), static_cast<uint16_t>(samples));
    // Interleaved int32 (network byte order) -> float audio_buffer_. Missing
    // frames were zero-filled by playout(), so underrun becomes silence. The
    // conversion is a pure, testable seam (avb_entity_udptun_egress.hpp) that
    // takes the destination as an out-span, so this path never touches the
    // byte order itself.
    udptun_egress_deinterleave_to_float(
        std::span<uint8_t const>{egress_pcm_}.first(need), std::span<float>{audio_buffer_}, channels_, samples);
}

auto UdptunEgressPath::self_heal(int64_t const now_tai_ns, bool const allow_escalate) -> bool
{
    if (!egress_) {
        return false;
    }
    uint64_t const audio_rx = telemetry_.rx_packets().load();
    if (audio_rx != audio_rx_baseline_) {
        audio_rx_baseline_ = audio_rx;
        last_audio_ns_ = now_tai_ns;
    }
    if (real_frames_ != play_baseline_) {
        play_baseline_ = real_frames_;  // egress producing audio -> healthy
        last_play_ns_ = now_tai_ns;
        reset_streak_ = 0;  // recovered -> clear the escalation streak
    } else if ((now_tai_ns - last_audio_ns_ < 1'000'000'000LL) && (now_tai_ns - last_play_ns_ > 2'000'000'000LL)) {
        last_play_ns_ = now_tai_ns;  // grace before re-checking
        // This catches DECODED tunnel AUDIO arriving while the egress emits no real
        // audio for a sustained window -- i.e. the playout timeline is stale (the
        // punch->egress startup race that can leave a node silent until a 2nd
        // restart). Gated on real audio (the telemetry rx_packets counter, decoded)
        // not keepalives, so an idle tunnel doesn't trip it; the ~22 ms WCL startup
        // gap is far shorter than the 2 s window.
        //
        // A bare anchor reset recovers the common punch->egress startup race in
        // one shot. But if decoded audio keeps arriving and the egress STILL
        // plays nothing after several resets, the timeline itself is unworkable
        // -- e.g. the far end restarted onto a higher-latency re-punched path, so
        // transit now exceeds WCL and the read position permanently sits ahead of
        // the newest arrived packet. No anchor reset can fix that; only a fresh
        // tunnel can (a lower-latency re-punch, or the far end settling). The
        // plain stall teardown in the transport never fires here because data is
        // still flowing -- so escalate to a re-punch ourselves, which is what a
        // manual restart did by hand (observed: 1090 fruitless resets, then a
        // restart fixed it). constexpr threshold ~= reset cadence (2 s) * count.
        // RT path: never std::print here (stderr I/O can block/alloc on the media
        // thread). The transport bumps an atomic counter; print_state() surfaces
        // it off-thread.
        constexpr int kEgressResetEscalate = 3;
        if (allow_escalate && ++reset_streak_ >= kEgressResetEscalate) {
            reset_streak_ = 0;
            return true;  // transport tears down + re-punches
        }
        telemetry_.egress_reset_count().add(1);
        egress_->reset();
    }
    return false;
}

void UdptunEgressPath::commit_colbin()
{
    if (egress_colbin_) {
        // The row count is in the mapped header either way. A refused msync leaves its page
        // to the kernel's own write-back at the unmap below.
        (void)egress_colbin_->commit();
        egress_colbin_.reset();
    }
}

}  // namespace statusbar::avb_entity
