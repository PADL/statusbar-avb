// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AVB Entity Audio I/O Implementation (dual-format AM824 + AAF)
/// Implements AvbEntityAudioIO: blob-loaded model, shared N-channel DSP source,
/// one AM824 talker/listener (stream 0) and one AAF talker/listener (stream 1).

#include "statusbar/avb_entity/avb_entity_audio_io.hpp"

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_adp.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_audio_plan.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_refusal.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/nanoavb/nanoavb_acmp.hpp"
#include "statusbar/nanoavb/nanoavb_adp.hpp"
#include "statusbar/nanoavb/nanoavb_aem_descriptor_storage_handler.hpp"
#include "statusbar/nanoavb/nanoavb_components.hpp"
#include "statusbar/nanoavb/nanoavb_entity.hpp"
#include "statusbar/nanoavb/nanoavb_entity_model.hpp"
#include "statusbar/nanoavb/nanoavb_gptp_sm.hpp"
#include "statusbar/nanoavb/nanoavb_msrp_talker_sm.hpp"
#include "statusbar/nanoavb/nanoavb_mvrp_sm.hpp"
#include "statusbar/nanoavb/nanoavb_supervisor_sm.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_posix_util.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/catch_or_status.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <ctime>
#include <expected>
#include <memory>
#include <numbers>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <utility>

namespace statusbar::avb_entity {

using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::nanoavb;

//
// Factory method
//

namespace {

/// One stream kind's counters, for AvbEntityAudioIO::print_state().
template <typename TxSlot, typename RxSlot>
void log_stream_counters(logging::Logger log, logging::StrLit const kind, TxSlot const* tx, RxSlot const* rx)
{
    log.status(
        "{} tx={} rx={} rx_samples={} rx_bad={}",
        kind,
        tx != nullptr ? tx->tx_packets : 0,
        rx != nullptr ? rx->rx_packets.load() : 0,
        rx != nullptr ? rx->rx_samples.load() : 0,
        rx != nullptr ? rx->rx_bad.load() : 0);
}

/// The plan of @p config's entity (plan_audio_io) when this kind can run it. This kind runs at
/// AvbEntityAudioIO::SAMPLE_RATE only: its packet loop, its AM824 path and the UDP tunnel are fixed to
/// it (ClassA96k), so a model at another rate is refused with invalid_argument, not run at the wrong
/// one. The tunnel @p config asks for has to be one that can be made for the model's channels too
/// (udptun_refusal).
[[nodiscard]] auto runnable_plan(
    AvbEntityAudioIOConfig const& config, atdecc::aem::DescriptorStorage const& storage, std::pmr::memory_resource* const resource)
    -> StatusValue<AudioIoPlan>
{
    auto plan = plan_audio_io(config, storage, resource);
    if (!plan) {
        return plan;
    }
    if (plan->sample_rate_hz != AvbEntityAudioIO::SAMPLE_RATE) {
        return failure(std::make_error_code(std::errc::invalid_argument));
    }
    if (auto const refusal = udptun_refusal(config, plan->channels, plan->sample_rate_hz)) {
        return failure(std::make_error_code(*refusal));
    }
    return plan;
}

}  // namespace

auto AvbEntityAudioIO::create(AvbEntityAudioIOConfig config, std::pmr::memory_resource* memory_resource)
    -> StatusValue<std::unique_ptr<AvbEntityAudioIO>>
{
    auto storage_result = checked_audio_storage(config);
    if (!storage_result) {
        return failure(storage_result.error());
    }
    auto plan =
        runnable_plan(config, *storage_result, memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource());
    if (!plan) {
        return failure(plan.error());
    }
    auto entity = std::make_unique<AvbEntityAudioIO>(
        AvbEntityAudioIO::CreateKey{},
        std::move(config),
        std::move(plan->handler),
        plan->talker_specs,
        plan->listener_specs,
        plan->initial_clock_source,
        plan->crf_clock_source,
        plan->channels,
        memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource());
    return success(std::move(entity));
}

//
// Constructor / Destructor
//

AvbEntityAudioIO::AvbEntityAudioIO(
    CreateKey,
    AvbEntityAudioIOConfig config,
    EntityIdentityDescriptorHandler handler,
    StreamSpecs talker_specs,
    StreamSpecs listener_specs,
    uint16_t initial_clock_source,
    std::optional<uint16_t> crf_clock_source_index,
    size_t channels,
    std::pmr::memory_resource* memory_resource)
    : config_{std::move(config)}
    , channels_{channels}
    , mem_resource_{memory_resource}
    , tones_{channels, SAMPLE_RATE, SAMPLES_PER_PACKET + 1, mem_resource_}  // +1: GPS pacing may emit nominal+1
    , handler_{std::move(handler)}  // The kit owns the control plane + stream paths + their wiring; the
    // listener delivers accepted stream audio to the tunnel (StreamRxAudioSink).
    , kit_{AvbEntityKit::Params{
          .config = config_,
          .handler = handler_,
          .talker_specs = talker_specs,
          .listener_specs = listener_specs,
          .sample_rate = SAMPLE_RATE,
          .initial_clock_source = initial_clock_source,
          .crf_clock_source_index = crf_clock_source_index,
          .media_clock = media_clock_,
          .audio_sink = udptun_.get(),
          .memory_resource = mem_resource_,
      }}
{
    handler_.set_serial_number(config_.serial_number);
    tones_.start(kit_, ToneSet::Defaults{.frequency_hz = config_.tone_freq_hz, .amplitude = config_.tone_amplitude});
}

AvbEntityAudioIO::~AvbEntityAudioIO()
{
    // Destructors must not throw; catch_or_status contains any exception from
    // stop() (and compiles to a plain call under -fno-exceptions).
    (void)statusbar::catch_or_status(
        [&]() -> statusbar::Status {
            if (is_running()) {
                // Nobody tells a destructor the time: the latest the control plane was told serves.
                (void)stop(kit_.host().last_told());  // running (the line above): not running is all stop() refuses
            }
            return {};
        },
        std::errc::io_error);
}

//
// Start / Stop
//

auto AvbEntityAudioIO::start(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    udptun_->set_ctl_logger(kit_.host().ctl_log());

    // The deterministic media clock owns the presentation offset and supplies the
    // avtp_timestamp, so the stream-output contexts add ZERO extra offset -- the
    // timestamp we pass them is already the final presentation time. Assigned
    // before kit_.start() opens the TX slots (the kit's talker references it).
    media_clock_ = ptpclient::MediaClockGenerator{ptpclient::MediaClockGenerator::Config{
        .sample_rate_hz = static_cast<double>(SAMPLE_RATE), .presentation_offset_ns = effective_presentation_offset_ns(config_)}};
    rate_tracker_.configure(ptpclient::KalmanRatioTracker::Config{.meas_noise_ns = 1000.0, .jerk_psd = 1e-3});

    // Control plane + the whole stream data plane (TX/RX slots, sockets, MAAP,
    // CRF recovery feed, persisted listener bindings) -- see AvbEntityKit.
    if (auto status = kit_.start(reactor, now); !status) {
        return status;
    }

    start_tunnel();
    return success();
}

void AvbEntityAudioIO::start_tunnel()
{
    // Inter-site UDPTUN (optional; any failure is non-fatal -- the entity runs
    // its local AVB streams normally without the tunnel). The bridge selects
    // the establishment path (STUN punch worker / direct-shared / per-direction
    // direct sockets) from the config.
    udptun_->start();
    if (config_.udptun_enable || config_.udptun_egress) {
        kit_.host().ctl_log().status(
            "udptun: absolute time from the time reference '{}'", logging::embed<32>(tunnel_clock_.name()));
    }
}

auto AvbEntityAudioIO::stop(TimePoint const now) -> Status
{
    if (!is_running()) {
        return failure(std::make_error_code(std::errc::not_connected));
    }

    // Tear down our data plane, then the shared control plane (the kit's host
    // stops ADP + releases the net handlers + clears running_).
    udptun_->stop();
    return kit_.stop(now);
}

namespace {

/// The ACMP connections of @p kit's talker stream of @p kind; none when its model has no such stream.
[[nodiscard]] auto talker_connections(AvbEntityKit const& kit, StreamKind const kind) -> size_t
{
    auto const& specs = kit.talker_specs();
    auto const* const spec = std::ranges::find(specs, kind, [](StreamSpec const& s) { return s.format.kind; });
    return spec != specs.end() ? kit.host().components().acmp_talker.connection_count(spec->index) : 0;
}

/// Each stream kind's counters and what the stream ports refused, for AvbEntityAudioIO::print_state().
void log_streams(logging::Logger log, AvbEntityKit const& kit)
{
    log_stream_counters(log, "  AM824", kit.talker().slot_of(StreamKind::am824), kit.listener()->slot_of(StreamKind::am824));
    log_stream_counters(log, "  AAF", kit.talker().slot_of(StreamKind::aaf), kit.listener()->slot_of(StreamKind::aaf));
    log_port_refusals(log, PORT_REFUSALS_IN_STATE, kit.port_refusals());
}

}  // namespace

void AvbEntityAudioIO::print_state() const
{
    auto log = logging::console();
    log.status(
        "State: supervisor={} gptp={} mvrp[vlan={} declared={} registered={}] acmp[am824={} aaf={}] channels={}",
        logging::static_str(state_string()),
        logging::static_str(kit_.host().gptp_locked() ? "Locked" : "Unlocked"),
        kit_.current_vlan_id(),
        logging::static_str(kit_.host().mvrp_declares(kit_.current_vlan_id()) ? "yes" : "no"),
        logging::static_str(kit_.host().mvrp_peer_declares(kit_.current_vlan_id()) ? "yes" : "no"),
        talker_connections(kit_, StreamKind::am824),
        talker_connections(kit_, StreamKind::aaf),
        channels_);
    log_streams(log, kit_);
    log.status(
        "  egress[resets={} repunch={}] | tunnel-clock[utc_error_ns={} excursions={} tu_tx={} tu_rx={} wakes_with_no_time={} "
        "wakes_uncertain={}]",
        udptun_->telemetry().egress_reset_count().load(),
        udptun_->telemetry().egress_repunch_count().load(),
        udptun_->telemetry().utc_accuracy_ns().load(),
        udptun_->telemetry().utc_excursions().load(),
        udptun_->telemetry().tx_uncertain().load(),
        udptun_->telemetry().rx_uncertain().load(),
        udptun_->telemetry().wakes_with_no_time().load(),
        udptun_->telemetry().wakes_uncertain().load());
    log.status(
        "  tunnel-audio[wakes_held={} egress_locks={} egress_silent_frames={} ingest_away_ns={} ingest_far_steers={}]",
        udptun_->telemetry().wakes_held().load(),
        udptun_->telemetry().egress_locks().load(),
        udptun_->telemetry().egress_silent_frames().load(),
        udptun_->telemetry().ingest_away_ns().load(),
        udptun_->telemetry().ingest_far_steers().load());
    if (auto const* listener = kit_.listener(); listener != nullptr) {
        listener->print_timing();
    }
}

//
// Audio processing
//

namespace {

/// One packet's worth of gPTP time: 12 samples @ 96 kHz = 125 us.
constexpr uint64_t PACKET_INTERVAL_NS =
    (static_cast<uint64_t>(AvbEntityAudioIO::SAMPLES_PER_PACKET) * 1'000'000'000ULL) / AvbEntityAudioIO::SAMPLE_RATE;

}  // namespace

void AvbEntityAudioIO::process_audio(TimePoint time, realtime::MonotonicRawClock::time_point const raw_now)
{
    auto const base_now_ns = static_cast<uint64_t>(time.time_since_epoch().count());

    // Emit config_.packets_per_wake packets per stream this wake. Each packet
    // carries a fresh SAMPLES_PER_PACKET block (oscillators advance) and an
    // avtp_timestamp one packet interval later than the previous, so the on-wire
    // cadence (8000 x 12-sample Class A frames/s) and the listener's expected
    // 125 us timestamp step are UNCHANGED -- only the media-timer WAKE rate drops
    // by packets_per_wake, giving that many fewer deadlines to miss. The
    // burst-of-N egress is not strict Class A shaping; presentation_offset_ns
    // (>> N*125 us) absorbs it at the listener. See packets_per_wake doc.
    // Re-estimate the GPS frequency ratio that pins the media-clock rate. When
    // media_lock_to_gptp is set, r stays 1.0 (media clock == gPTP) and no pair
    // is fed to the ratio filter -- see Config::media_lock_to_gptp.
    // The system clock is judged either way: the tunnel's timestamps are made
    // from it even when the media clock does not follow it.
    update_gps_ratio(MediaGptpClock::from_ns(static_cast<int64_t>(base_now_ns)));
    auto const tunnel = tunnel_wake(base_now_ns, raw_now);
    for (size_t p = 0; p < config_.packets_per_wake; ++p) {
        process_packet(base_now_ns, p, tunnel, raw_now);
    }
}

auto AvbEntityAudioIO::tunnel_wake(uint64_t const base_now_ns, realtime::MonotonicRawClock::time_point const raw_now) -> TunnelWake
{
    if (!udptun_->wants_tunnel_time()) {
        return TunnelWake{.playout = {}, .emit_silence = false};
    }
    // The tunnel's watchdog, its keepalive and its silence gate measure elapsed time from the wake's
    // own instant, which no step of an absolute clock moves.
    auto const now = tell_tunnel_wake(raw_now);

    // Inter-site rendezvous punch-retry (media-thread half): install a freshly
    // hole-punched socket staged by the worker and watchdog the RX. Runs before
    // the drain so a just-installed socket is drained this same wake.
    if (udptun_->punch_service_active()) {
        udptun_->punch_service(raw_now);
    }
    // Inter-site egress: drained on this (media-timer) thread so AudioEgress
    // stays single-threaded.
    if (udptun_->egress_active()) {
        udptun_->egress_drain_rx(now.time);
    }

    // Inter-site ingest silence-source gate (decided once per wake): keeps the
    // tunnel TX alive only while no real AVTP audio flows -- the moment real
    // audio arrives on the reactor thread, this media thread must stand down.
    // See EntityUdptunBridge::should_emit_silence for the full contract.
    // The packet slots run by the tunnel clock's time at the wake's own instant: the egress plays
    // by it and the test sweep is paced by it. No gPTP time is in it, so a change of grandmaster
    // does not move the tunnel's audio.
    return TunnelWake{
        .playout = udptun_->wants_slot_times() ? now : TunnelTai{}, .emit_silence = udptun_->should_emit_silence(raw_now)};
}

auto AvbEntityAudioIO::tell_tunnel_wake(realtime::MonotonicRawClock::time_point const raw_now) -> TunnelTai
{
    // The tunnel's time reference is served here and the tunnel clock asked for the wake's TAI.
    // The audio the reactor takes in until the next wake is anchored to it and steered toward it,
    // and the punch worker works out its rendezvous window from it. While the reference does not
    // vouch for a time of its own, because its clock is on the move or its worst-case error is
    // over the tunnel's limit, the time is the one last vouched for, held on RAW.
    auto const now = tunnel_clock_.at_wake(raw_now);
    udptun_->tell_tunnel_time(raw_now, now);
    if (!now.certain) {
        publish_tunnel_clock_counts();
    }
    log_tunnel_vouch(now, raw_now);
    return now;
}

void AvbEntityAudioIO::log_tunnel_vouch(TunnelTai const& now, realtime::MonotonicRawClock::time_point const raw_now)
{
    auto const kind = now.kind();
    bool const news = (!tai_kind_logged_.has_value()) || (*tai_kind_logged_ != kind);
    if ((!news) || (raw_now < next_vouch_log_)) {
        return;
    }
    tai_kind_logged_ = kind;
    next_vouch_log_ = vouch_log_after(raw_now);
    // RT media thread: deferred-formatting logger.
    kit_.host().media_log().status(
        "tunnel-clock: TAI timestamps {}  time {}  limit={} ns  wakes_with_no_time={} wakes_uncertain={} wakes_held={}",
        logging::static_str(now.certain ? "vouched for (tu=0)" : "NOT vouched for (tu=1)"),
        logging::static_str(tunnel_time_kind(now)),
        config_.udptun_max_tai_error_ns,
        tunnel_clock_.wakes_with_no_time(),
        tunnel_clock_.wakes_uncertain(),
        tunnel_clock_.wakes_held());
}

void AvbEntityAudioIO::publish_tunnel_clock_counts()
{
    auto telemetry = udptun_->telemetry();
    telemetry.wakes_with_no_time().publish(tunnel_clock_.wakes_with_no_time());
    telemetry.wakes_uncertain().publish(tunnel_clock_.wakes_uncertain());
    telemetry.wakes_held().publish(tunnel_clock_.wakes_held());
}

void AvbEntityAudioIO::process_packet(
    uint64_t const base_now_ns, size_t const p, TunnelWake const& tunnel, realtime::MonotonicRawClock::time_point const raw_now)
{
    auto const tick = advance_media_clock(
        realtime::GptpClock0::from_ns(static_cast<int64_t>(base_now_ns + (static_cast<uint64_t>(p) * PACKET_INTERVAL_NS))));
    auto const samples = static_cast<size_t>(tick.samples);
    if (samples == 0) {
        return;
    }
    (void)tones_.generate(samples);  // into the buffer the tunnel may fill in its place
    tunnel_packet(tunnel, p, samples);
    emit_packet(tick, samples, raw_now);
}

auto AvbEntityAudioIO::advance_media_clock(realtime::GptpClock0::time_point const wake) -> ptpclient::MediaClockGenerator::Emit
{
    // Tell the kit and the tunnel the wake's gPTP time, so the RX thread can judge
    // LATE/EARLY_TIMESTAMP against gPTP (the reactor's own clock is monotonic, not gPTP).
    kit_.tell_gptp_wake(wake);
    udptun_->tell_gptp_wake(wake);

    // Deterministic, GPS-rate-pinned media clock: how many samples to emit
    // this tick (nominal +/- 1, paced to GPS) and the jitter-free presentation
    // timestamp of the packet's first sample. The wake time only paces the
    // count; the timestamp does NOT carry its jitter.
    // Rate source per the active CLOCK_DOMAIN selection (kit phase 3c):
    // the CRF-input clock source slaves the media clock to the recovered
    // remote rate (nominal 1.0 until the recovery locks); otherwise the
    // GPS-pinned tracker (or 1.0 when locked to gPTP) as before.
    return media_clock_.advance(wake, kit_.media_rate(rate_tracker_.rate()), static_cast<uint32_t>(SAMPLES_PER_PACKET));
}

void AvbEntityAudioIO::tunnel_packet(TunnelWake const& tunnel, size_t const p, size_t const samples)
{
    // Inter-site tunnel, this packet's slot on the TAI timeline (now + p*125us).
    // Egress: replace the oscillator content with the de-tunneled audio for
    // this presentation time (the talkers below then emit the received stream
    // instead of the test tone). Source: the test sweep or the silence filler
    // -- the pacing/gating lives in the bridge (phase C).
    // The slot's time is the tunnel clock's: the held one while the reference does not vouch for
    // its own, so the egress and the source keep to a clock through such a spell.
    auto const slot =
        tunnel.playout.later_by(realtime::Nanoseconds{static_cast<int64_t>(p) * static_cast<int64_t>(PACKET_INTERVAL_NS)});
    udptun_->egress_fill(slot, samples);  // does nothing while the egress is off
    udptun_->source_tick(slot.time, samples, tunnel.emit_silence);
}

void AvbEntityAudioIO::emit_packet(
    ptpclient::MediaClockGenerator::Emit const& tick, size_t const samples, realtime::MonotonicRawClock::time_point const raw_now)
{
    if (audio_callback_) {
        audio_callback_(std::span{tones_.buffer()}.first(samples * channels_), samples);
    }

    // Transmit both formats from the same audio with the deterministic
    // presentation timestamp of this packet's first sample. We do NOT gate on
    // the announce-based supervisor lock; process_audio() only runs while the
    // PTP bridge is healthy (the media timer fires), so we have a usable clock.
    // Gate each talker stream on a ready/connected listener (SRP): don't put
    // a stream on the wire when nobody is listening. The CRF media clock is
    // emitted whenever any audio talker is transmitting (its listeners lock
    // to it for the audio streams).
    // The gate is told this wake's RAW instant (its grace window's clock).
    // Each slot gates on ITS OWN ACMP connection + reservation and emits per
    // its kind (AM824 direct, AAF reframed, CRF decimated).
    for (auto& slot : kit_.talker().slots_) {
        kit_.talker().transmit_if_due(slot, tick, kit_.talker_should_transmit(slot.spec.index, raw_now), samples, tones_.buffer());
    }
    // The media thread logs nothing: what the port did not send goes with the next flush.
    (void)kit_.talker().flush_tx();
}

void AvbEntityAudioIO::update_gps_ratio(MediaClockRateTracker::GptpTime const gptp_now)
{
    // Sample CLOCK_REALTIME (GPS, disciplined by chrony <- the GPS grandmaster)
    // against gPTP a few times per second; the rate tracker turns the offset
    // slope into r = switch/GPS, which pins the media-clock rate. The tunnel's
    // timeline is not made here: it comes from the tunnel's time reference. Rate-limited
    // so the clock reads stay off the per-packet hot path. A pair is fed only
    // while the system clock is within the entity's limit for following it:
    // outside it r holds.
    if (!rate_tracker_.should_sample(gptp_now)) {
        return;
    }
    auto const clock = read_system_clock();
    auto const est = rate_tracker_.observe(gptp_now, clock.utc, clock.verdict, !config_.media_lock_to_gptp);
    if (est && est->valid && rate_tracker_.should_log(gptp_now)) {
        log_media_clock(*est, gptp_now);
    }
}

auto AvbEntityAudioIO::read_system_clock() -> SystemClockReading
{
    auto const raw = realtime::read_monotonic_raw();
    auto const utc = realtime::read_utc();
    auto const clock = clock_through_link(raw, utc);
    auto const tai = tai_limit_.judge(clock, raw);
    publish_system_clock(tai);
    return {.utc = utc, .verdict = SystemClockVerdict::of(follow_verdict(clock, raw), tai.usable, clock, raw)};
}

auto AvbEntityAudioIO::clock_through_link(
    realtime::MonotonicRawClock::time_point const raw, realtime::UtcClock::time_point const utc) -> realtime::ClockQuality
{
    if (raw >= next_utc_report_) {
        utc_tracker_.observe(raw, utc, realtime::read_system_clock_error());
        next_utc_report_ = raw + UTC_REPORT_INTERVAL;
    }
    // A pair is one reading of each clock and a TAI timestamp is made from
    // both: the error of the two together. An unbounded link leaves no bound.
    return utc_tracker_.quality().widened_by(link_.accuracy(raw));
}

auto AvbEntityAudioIO::follow_verdict(realtime::ClockQuality const& clock, realtime::MonotonicRawClock::time_point const raw)
    -> realtime::AccuracyVerdict
{
    auto verdict = utc_follow_limit_.judge(clock, raw);
    // What the filters learned is the offset between the two clocks: a new
    // timeline of either one makes it void.
    verdict.timeline_changed = link_.take_timeline_change() || verdict.timeline_changed;
    return verdict;
}

void AvbEntityAudioIO::publish_system_clock(realtime::AccuracyVerdict const& tai)
{
    auto telemetry = udptun_->telemetry();
    telemetry.utc_accuracy_ns().publish(tai.accuracy == realtime::UNBOUNDED_ACCURACY ? -1 : tai.accuracy.count());
    telemetry.utc_excursions().publish(tai_limit_.record().excursions);
}

void AvbEntityAudioIO::log_media_clock(ptpclient::RatioEstimate const& est, MediaClockRateTracker::GptpTime const gptp_now)
{
    // Live media-clock telemetry (rate-limited; runs on the media-timer
    // thread, so keep it to once every few seconds). Lets an operator SEE the
    // GPS-vs-switch frequency tracking and catch a clock-coupling mistake:
    //   - r is switch_rate/GPS_rate; offset-slope = (r-1) in ppm = the
    //     fractional frequency between the gPTP PHC and GPS CLOCK_REALTIME.
    //   - PHC-REALTIME is the raw instantaneous phase offset (ns).
    // A HEALTHY decoupled setup (ptp4l -> /dev/ptp0 <- switch GM; chrony ->
    // CLOCK_REALTIME <- local GPS; NO phc2sys) shows a small but NON-ZERO,
    // stable slope -- the switch GM's free-running oscillator drifting against
    // GPS. A slope pinned at ~0.000 ppm with a flat offset means the PHC and
    // CLOCK_REALTIME are coupled (e.g. phc2sys is running) and the media clock
    // is NOT actually GPS-locked -- see umbrella docs/MEDIA_CLOCK_TIMING.md.
    // RT media thread: deferred-formatting logger — never std::print here.
    kit_.host().media_log().status(
        "media-clock r(switch/GPS)={:.9f}  offset-slope={:+.3f} ppm  PHC-REALTIME={} ns  unc=+/-{:.1f} ppb  utc_error={} ns  "
        "self_corrections={}  pairs_left_out={}",
        est.r,
        est.ppm(),
        static_cast<int64_t>(est.filtered_offset_ns),
        est.freq_uncertainty_ppb,
        udptun_->telemetry().utc_accuracy_ns().load(),
        rate_tracker_.self_corrections(),
        rate_tracker_.pairs_left_out());
    rate_tracker_.mark_logged(gptp_now);
}

void AvbEntityAudioIO::map_memory(nanoavb::MemoryMap& map) const
{
    auto const at =
        map.block("", "audio entity", sizeof(*this), nanoavb::MemoryKind::fixed, "the entity object, on the global heap");
    map_configuration(map, at, config_);
    tones_.map_memory(map, map.member(at, "tone set", sizeof(tones_), nanoavb::MemoryKind::fixed));
    handler_.map_memory(map, map.member(at, "descriptor handler", sizeof(handler_), nanoavb::MemoryKind::fixed));
    kit_.map_memory(map, map.member(at, "kit", sizeof(kit_), nanoavb::MemoryKind::fixed));
    map.block(
        at, "inter-site tunnel", sizeof(EntityUdptunBridge), nanoavb::MemoryKind::fixed, "the UDP tunnel, on the global heap");
}

}  // namespace statusbar::avb_entity
