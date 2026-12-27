// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// UdptunEgressPath methods — peer datagrams -> local AVB talkers (refactor
// phase C, split out of EntityUdptunBridge; bodies preserved).

#include "statusbar/avb_entity/avb_entity_udptun_egress_path.hpp"

#include "statusbar/avb_entity/avb_entity_udptun_egress.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_format.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_transport.hpp"
#include "statusbar/buffer/span_utils.hpp"

#include <algorithm>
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
{  // NOLINT(statusbar-block-statements) every part of the egress's state, set in order; pre-dates the gate
    uint16_t const frames = udptun_egress_frames(config_.udptun_frames_per_packet);
    auto const ec = udptun_egress_config(
        {.channels = channels_, .frames = frames, .sample_rate_hz = ClassA96k::SAMPLE_RATE, .wcl_ns = config_.udptun_wcl_ns});
    if (!ec.has_value()) {
        // A packet no slot of the egress can hold: nothing is built and the egress stays off.
        if (ctl_log_) {
            ctl_log_->error("udptun: egress off: a packet of {} frames of {} channels does not fit a slot", frames, channels_);
        }
        return;
    }
    egress_.emplace(*ec);

    udptun::AafV1OverAnnexJCodec::Config dc{};
    dc.format = ClassA96k::AAF_FORMAT;
    dc.sample_rate = ClassA96k::AAF_SAMPLE_RATE;
    dc.channels = ec->channels;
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

void UdptunEgressPath::drain_rx(std::optional<realtime::TaiClock::time_point> const arrival)
{
    size_t const frame_bytes = static_cast<size_t>(channels_) * 4;
    if (!drain_ready(frame_bytes)) {
        return;
    }
    for (int guard = 0; guard < 512; ++guard) {  // bound the drain per tick
        auto const len = receive_one();
        if (!len.has_value()) {
            break;
        }
        take_datagram(*len, frame_bytes, arrival);
    }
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
    if ((!dec) || (dec->audio.size() < frame_bytes)) {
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
    // presentation time. Same TAI basis (the entity's time reference) the
    // ingest stamps with, so both ends share one absolute timeline.
    if ((!egress_colbin_) || (!received.has_value())) {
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

void UdptunEgressPath::fill(TunnelTai const& slot, size_t const samples)
{
    size_t const need = fill_bytes(samples);
    if (need == 0) {
        return;
    }
    bool const was_locked = egress_->locked();
    played(was_locked, read_slot(slot, need, samples), samples);
}

auto UdptunEgressPath::read_slot(TunnelTai const& slot, size_t const need, size_t const samples) -> size_t
{
    auto const out = std::span<uint8_t>{egress_pcm_}.first(need);
    if (slot.time.has_value()) {
        return egress_->playout(*slot.time, out, static_cast<uint16_t>(samples));
    }
    // Nothing to read by: silence, and the place the egress has is left as it is.
    std::fill(out.begin(), out.end(), uint8_t{0});
    return 0;
}

void UdptunEgressPath::fill(realtime::TaiClock::time_point const playout, size_t const samples)
{
    size_t const need = fill_bytes(samples);
    if (need == 0) {
        return;
    }
    bool const was_locked = egress_->locked();
    size_t const real = egress_->playout(playout, std::span<uint8_t>{egress_pcm_}.first(need), static_cast<uint16_t>(samples));
    played(was_locked, real, samples);
}

auto UdptunEgressPath::fill_bytes(size_t const samples) const noexcept -> size_t
{
    size_t const need = samples * static_cast<size_t>(channels_) * 4;
    return (egress_ && (egress_pcm_.size() >= need)) ? need : 0;
}

void UdptunEgressPath::played(bool const was_locked, size_t const real, size_t const samples)
{
    // Count frames the egress filled with REAL audio (vs zero-fill concealment) so
    // the punch-service watchdog can tell "tunnel delivering but egress silent"
    // (stale anchor) from "tunnel genuinely idle". Media-thread only -> plain add.
    real_frames_ += real;
    // What a listener hears of it: silence in a stream that was playing, and each time the
    // egress found its place.
    if (was_locked && (real < samples)) {
        telemetry_.egress_silent_frames().add(samples - real);
    }
    if ((!was_locked) && egress_->locked()) {
        telemetry_.egress_locks().add(1);
    }
    // Interleaved int32 (network byte order) -> float audio_buffer_. Missing
    // frames were zero-filled by the read, so underrun becomes silence. The
    // conversion is a pure, testable seam (avb_entity_udptun_egress.hpp) that
    // takes the destination as an out-span, so this path never touches the
    // byte order itself.
    udptun_egress_deinterleave_to_float(
        std::span<uint8_t const>{egress_pcm_}.first(samples * static_cast<size_t>(channels_) * 4),
        std::span<float>{audio_buffer_},
        channels_,
        samples);
}

auto UdptunEgressPath::self_heal(TunnelInstant const now, bool const allow_escalate) -> bool
{
    if (!egress_) {
        return false;
    }
    // RT path: nothing is printed here. A reset is counted, and print_state() shows the count
    // from another thread.
    auto const verdict = heal_.judge(now, telemetry_.rx_packets().load(), real_frames_, allow_escalate);
    if (verdict == UdptunEgressHeal::Verdict::reset) {
        telemetry_.egress_reset_count().add(1);
        egress_->reset();
    }
    return verdict == UdptunEgressHeal::Verdict::escalate;  // the transport tears down and punches again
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
