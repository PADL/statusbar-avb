#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AVB Entity Audio I/O Module (dual-format)
/// Defines an AVB entity with TWO talker stream sources and TWO listener stream
/// sinks, each N-channel 96 kHz:
///   - stream 0: AM824 (IEC 61883-6, MBLA 24-in-32)
///   - stream 1: AAF (IEEE 1722 AVTP Audio Format, 32-bit PCM)
/// Both streams share one audio engine (a sine tone for each channel), one AVTP
/// transmit socket, and one stream RX port that dispatches by AVTP subtype.
/// The entity model is loaded from a descriptor storage blob that declares two
/// stream inputs and two stream outputs.

// The local stream data plane, the WAN tunnel, the media-clock rate tracker and
// the transmit gate are each their own collaborator now (god-object phases 0-4);
// this coordinator includes those collaborator headers (which re-export the avtp /
// udptun / colbin / stun / itc / ptpclient internals they own) plus only what it
// uses directly: the ATDECC/nanoavb control plane, the tones, the AAF reframer, the media
// clock, and the reactor/clock/status glue.
#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/avb_entity/avb_entity_aaf_reframe.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_audio_plan.hpp"
#include "statusbar/avb_entity/avb_entity_crf_clock_recovery.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_host.hpp"
#include "statusbar/avb_entity/avb_entity_kit.hpp"
#include "statusbar/avb_entity/avb_entity_listener_streams.hpp"
#include "statusbar/avb_entity/avb_entity_maap.hpp"
#include "statusbar/avb_entity/avb_entity_media_rate.hpp"
#include "statusbar/avb_entity/avb_entity_talker_gate.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/avb_entity/avb_entity_tone_controls.hpp"
#include "statusbar/avb_entity/avb_entity_tone_set.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_bridge.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_clock.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/avtp/avtp_maap_handler.hpp"
#include "statusbar/gptp/gptp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_atomic_triple_buffer.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/nanoavb/nanoavb_aem_descriptor_storage_handler.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_rawnet.hpp"
#include "statusbar/ptpclient/ptpclient.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/tsn/tsn.hpp"
#include "statusbar/udptun/udptun_system_clock_reference.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace statusbar::avb_entity {

using statusbar::failure;
using statusbar::Status;
using statusbar::StatusValue;
using statusbar::success;

/// Audio processing callback type. Called with interleaved N-channel samples.
using AudioProcessCallback = statusbar::sg14::inplace_function<void(std::span<float> samples, size_t sample_count), 64>;

/// AVB Entity with dual-format (AM824 + AAF) N-channel audio streams.
///
/// The entity runs AM824, AAF (int32 PCM) and CRF streams, and its model says
/// which of them it has and at which index: the model it ships with
/// (examples/dual.json) has all three each way, and a model with no AM824
/// stream (examples/audio-aaf.json, and examples/audio-tones-aaf.json with a
/// frequency, a gain and a mute CONTROL for each tone and a second AAF input
/// with static mappings) makes an AAF and CRF entity. An AM824
/// talker transmits to am824_talker_dest_mac and an AAF one to
/// aaf_talker_dest_mac. The single stream RX port joins the multicast groups
/// and dispatches received frames by stream_id. The audio talkers carry the
/// same per-channel sine source (distinct phase per channel) so the two
/// formats are directly comparable on the wire. The tones are made eight
/// at a time by one oscillator of two vectors of four floats, and a model
/// may give each tone a frequency, a gain and a mute CONTROL, which a controller
/// sets while the tone plays (avb_entity_tone_controls.hpp). Coordination (gPTP, MVRP,
/// MSRP, ACMP, ADP) reuses the nanoavb supervisor stack exactly as the
/// single-format AM824 entity does.
class AvbEntityAudioIO
{
  public:
    using TimePoint = sm::TimePoint;

    /// Stream format constants — the shared Class-A 96 kHz format (one
    /// definition, avb_entity_udptun_format.hpp: the inter-site tunnel carries
    /// this entity's audio, so the two formats are literally one fact).
    static constexpr uint32_t CLASS_A_PACKETS_PER_SEC = ClassA96k::CLASS_A_PACKETS_PER_SEC;
    static constexpr uint32_t SAMPLE_RATE = ClassA96k::SAMPLE_RATE;
    static constexpr size_t SAMPLES_PER_PACKET = ClassA96k::SAMPLES_PER_PACKET;

    /// CRF (media-clock reference) base frequency. Milan mandates a 48 kHz CRF
    /// media clock; 48 kHz AND 96 kHz clients both lock to it. Our audio runs at
    /// SAMPLE_RATE (96 kHz), so each CRF timestamp covers SAMPLE_RATE/CRF_BASE_FREQUENCY
    /// (= 2) audio samples -- the on-wire timestamp values stay spaced at
    /// 1/CRF_BASE_FREQUENCY s. Must divide SAMPLE_RATE evenly.
    static constexpr uint32_t CRF_BASE_FREQUENCY = AUDIO_CRF_BASE_FREQUENCY;
    static_assert((SAMPLE_RATE % CRF_BASE_FREQUENCY) == 0, "CRF base must divide the audio sample rate");

    /// Tunnel stream_id redundancy constants (canonical definition + full
    /// rationale: avb_entity_udptun_format.hpp; re-exported for the tests that
    /// pin the invariants through the entity API).
    static constexpr uint64_t UDPTUN_REDUN_BIT = avb_entity::UDPTUN_REDUN_BIT;
    static constexpr uint64_t OWLM_PAIR_MASK_MIDBYTES = avb_entity::OWLM_PAIR_MASK_MIDBYTES;

    /// AAF stream wire format: 32-bit signed PCM at 96 kHz (shared ClassA96k).
    static constexpr avtp::AafFormat AAF_FORMAT = ClassA96k::AAF_FORMAT;
    static constexpr avtp::AafSampleRate AAF_SAMPLE_RATE = ClassA96k::AAF_SAMPLE_RATE;
    static constexpr uint8_t AAF_BIT_DEPTH = ClassA96k::AAF_BIT_DEPTH;

    /// Stream descriptor indices in the model the entity ships with (examples/dual.json).
    /// The entity itself takes each stream's index from its model.
    static constexpr uint16_t AM824_STREAM_INDEX = 0;
    static constexpr uint16_t AAF_STREAM_INDEX = 1;
    static constexpr uint16_t CRF_STREAM_INDEX = 2;  // media-clock (no audio, no listener sink)
    /// STREAM_INPUT index of the CRF media-clock input in that model (kit phase 3c).
    static constexpr uint16_t CRF_INPUT_STREAM_INDEX = 2;

    /// Factory method — constructs and validates the entity from configuration.
    /// Parses the descriptor storage blob (which must declare >=2 stream inputs
    /// and >=2 stream outputs) to determine channel count and entity model.
    [[nodiscard]] static auto create(AvbEntityAudioIOConfig config, std::pmr::memory_resource* memory_resource = nullptr)
        -> StatusValue<std::unique_ptr<AvbEntityAudioIO>>;

    ~AvbEntityAudioIO();

    AvbEntityAudioIO(AvbEntityAudioIO const&) = delete;
    auto operator=(AvbEntityAudioIO const&) -> AvbEntityAudioIO& = delete;
    AvbEntityAudioIO(AvbEntityAudioIO&&) = delete;
    auto operator=(AvbEntityAudioIO&&) -> AvbEntityAudioIO& = delete;

    /// Passkey gating the public constructor (see AvbEntityAm824IO::CreateKey).
    class CreateKey
    {
        CreateKey() = default;
        friend class AvbEntityAudioIO;
    };

    AvbEntityAudioIO(
        CreateKey,
        AvbEntityAudioIOConfig config,
        EntityIdentityDescriptorHandler handler,
        StreamSpecs talker_specs,
        StreamSpecs listener_specs,
        uint16_t initial_clock_source,
        std::optional<uint16_t> crf_clock_source_index,
        size_t channels,
        std::pmr::memory_resource* memory_resource);

    /// The CLOCK_DOMAIN's active clock-source index (blob default until a
    /// controller SET_CLOCK_SOURCE changes it).
    [[nodiscard]] auto active_clock_source() const noexcept -> uint16_t { return kit_.active_clock_source(); }
    /// The clock-source index backed by the CRF stream input, when the model
    /// declares one (INPUT_STREAM located at STREAM_INPUT CRF_INPUT_STREAM_INDEX).
    [[nodiscard]] auto crf_clock_source_index() const noexcept -> std::optional<uint16_t> { return kit_.crf_clock_source_index(); }
    /// The CRF-input media-clock recovery (rate/phase of the remote clock).
    [[nodiscard]] auto crf_recovery() noexcept -> CrfClockRecovery& { return kit_.crf_recovery(); }

    /// Start the entity and add handlers to reactor
    /// @param now The control-plane time the VLAN is registered at (a setup
    ///            edge: read once here unless the caller holds it)
    [[nodiscard]] auto start(net::MessageReactor& reactor, TimePoint now) -> Status;

    /// Stop the entity and clean up resources
    /// @param now The control-plane time the declarations are withdrawn at
    [[nodiscard]] auto stop(TimePoint now) -> Status;

    [[nodiscard]] auto is_running() const noexcept -> bool { return kit_.host().is_running(); }
    [[nodiscard]] auto is_ready() const noexcept -> bool { return kit_.host().is_ready(); }
    /// See AvbEntityKit::poll_timeout_ms.
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, int64_t const now_ns) const noexcept -> int
    {
        return kit_.poll_timeout_ms(max_ms, now_ns);
    }
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, sm::TimePoint const now) const noexcept -> int
    {
        return kit_.poll_timeout_ms(max_ms, now);
    }
    /// See AvbEntityKit::end_cycle.
    void end_cycle(int64_t const now_ns) { kit_.end_cycle(now_ns); }
    void end_cycle(sm::TimePoint const now) { kit_.end_cycle(now); }
    /// See AvbEntityKit::tell_cycle_time.
    void tell_cycle_time(int64_t const now_ns, AvbEntityKit::RawTimePoint const raw_now) noexcept
    {
        kit_.tell_cycle_time(now_ns, raw_now);
    }
    void tell_cycle_time(sm::TimePoint const now, AvbEntityKit::RawTimePoint const raw_now) noexcept
    {
        kit_.tell_cycle_time(now, raw_now);
    }
    /// See AvbEntityKit::tell_realtime.
    void tell_realtime(int64_t const realtime_ns) noexcept { kit_.tell_realtime(realtime_ns); }
    /// See AvbEntityKit::tell_link_speed.
    void tell_link_speed(uint32_t const mbps) noexcept { kit_.tell_link_speed(mbps); }
    void tell_link_speed(uint16_t const avb_interface, uint32_t const mbps) noexcept { kit_.tell_link_speed(avb_interface, mbps); }
    /// The entity's state: that of the AVB interface that has come furthest (AvbEntityHost::entity_state_string).
    [[nodiscard]] auto state_string() const -> std::string_view { return kit_.host().entity_state_string(); }
    /// What the entity's stream ports refused on the real-time data path (AvbEntityKit::port_refusals).
    [[nodiscard]] auto port_refusals() const noexcept -> PortRefusals { return kit_.port_refusals(); }
    auto print_state() const -> void;
    /// The listener RX path (its per-input counters and margin histograms), or nullptr.
    [[nodiscard]] auto listener_streams() const noexcept -> ListenerStreams const* { return kit_.listener(); }
    /// The stream inputs as this entity opens them at start().
    [[nodiscard]] auto listener_specs() const noexcept -> StreamSpecs const& { return kit_.listener_specs(); }

    auto on_link_up(TimePoint time) -> void { kit_.on_link_up(time); }
    auto on_link_down(TimePoint time) -> void { kit_.on_link_down(time); }
    auto on_gptp_announce(TimePoint time, bool has_grandmaster) -> void { kit_.on_gptp_announce(time, has_grandmaster); }
    auto on_timeout(TimePoint time) -> void { kit_.on_timeout(time); }
    // The same of AVB interface @p i (config.further_interfaces), for the main loop (avb_entity_interface_watch.hpp).
    [[nodiscard]] auto avb_interface_count() const -> size_t { return kit_.host().avb_interface_count(); }
    auto on_link_up(uint16_t const i, TimePoint const time) -> void { kit_.on_link_up(i, time); }
    auto on_link_down(uint16_t const i, TimePoint const time) -> void { kit_.on_link_down(i, time); }
    auto on_gptp_announce(uint16_t const i, TimePoint const time, bool const has_grandmaster) -> void
    {
        kit_.on_gptp_announce(i, time, has_grandmaster);
    }
    auto on_timeout(uint16_t const i, TimePoint const time) -> void { kit_.on_timeout(i, time); }
    [[nodiscard]] auto state_string(uint16_t const i) const -> std::string_view { return kit_.host().state_string(i); }
    [[nodiscard]] auto net_handlers(uint16_t const i) -> nanoavb::NanoAvbNetHandlers* { return kit_.host().net_handlers(i); }
    /// Interface @p i's gPTP time less interface 0's, for the timestamps of the streams on it (AvbEntityKit).
    [[nodiscard]] auto set_interface_time_offset(uint16_t const i, realtime::Nanoseconds const offset) noexcept -> Status
    {
        return kit_.set_interface_time_offset(i, offset);
    }
    /// The same in bare nanoseconds. What the typed form refuses is left out.
    void set_interface_time_offset(uint16_t const i, int64_t const offset_ns) noexcept
    {
        kit_.set_interface_time_offset(i, offset_ns);
    }
    /// Whether interface @p i's inputs may be rendered by their redundant pairs (AvbEntityKit).
    void set_interface_usable(uint16_t const i, bool const usable) noexcept { kit_.set_interface_usable(i, usable); }
    /// The TX kick told the time, @p now, the kicking timer's wake: the held stream frames due by then go
    /// (AvbEntityKit::kick_stream_tx). kick_stream_tx() with no time sends every one held.
    void kick_stream_tx(TalkerStreams::RawTimePoint const now) { kit_.kick_stream_tx(now); }

    /// Process one audio packet period (called from PTP timer at 8000 Hz):
    /// generate audio once, then transmit both an AM824 and an AAF packet.
    /// @p raw_now is the same wake on CLOCK_MONOTONIC_RAW (the transmit gate's
    /// grace clock), so the tick reads no clock: the media timer tells both.
    auto process_audio(TimePoint time, realtime::MonotonicRawClock::time_point raw_now) -> void;

    /// The quality of the media timer's clock link (the PHC bridge the
    /// timer waits on), told by the runner before each process_audio. The
    /// gPTP time process_audio is told comes through that link, so its
    /// error counts toward every limit on a time made from it. An entity
    /// never told of a link accounts for none. Media thread.
    void on_link_quality(realtime::ClockQuality const& link) noexcept { link_.tell(link); }
    /// How far past its scheduled time the media tick about to be served began: told by the runner
    /// before process_audio() where the media timer keeps a timing contract. Media thread.
    void on_tick_lateness(realtime::Nanoseconds const lateness) noexcept { kit_.tell_tick_lateness(lateness); }

    /// Whether talker stream `idx` (0=AM824, 1=AAF, 2=CRF) should put its AVTP
    /// stream on the wire this tick: true if gating is disabled, or ALL of this
    /// stream's own preconditions hold -- the stream is Started AND an MSRP
    /// Listener Ready / Ready Failed is registered (with grace). Each stream (CRF included)
    /// gates independently. See TalkerGate / gate_talker_on_listener.
    [[nodiscard]] auto talker_should_transmit(uint16_t const idx, realtime::MonotonicRawClock::time_point const now) noexcept
        -> bool
    {
        return kit_.talker_should_transmit(idx, now);
    }

    auto set_audio_callback(AudioProcessCallback callback) -> void { audio_callback_ = std::move(callback); }

    /// Register a per-stream RX consumer (decoded floats + PTS, kit phase 2).
    /// Menu/selection: an index the model never declares stays inert.
    void set_consume(uint16_t stream_index, StreamConsumeFn fn) { kit_.listener()->set_consume(stream_index, std::move(fn)); }
    /// set_consume() for a consumer that takes its times as avtp::Nanoseconds;
    /// kept beside a set_consume() consumer for the same stream.
    void set_consume_timed(uint16_t stream_index, StreamTimedConsumeFn fn)
    {
        kit_.listener()->set_consume_timed(stream_index, std::move(fn));
    }

    /// Every part the entity holds, the entity object first (MemoryMap; avb/docs/MEMORY_BUDGET.md).
    void map_memory(nanoavb::MemoryMap& map) const;

    /// The kit the entity is built on, for a test that opens its stream ports itself (test ports).
    [[nodiscard]] auto kit() noexcept -> AvbEntityKit& { return kit_; }
    [[nodiscard]] auto kit() const noexcept -> AvbEntityKit const& { return kit_; }
    [[nodiscard]] auto components() -> nanoavb::NanoAvbComponents& { return kit_.host().components(); }
    [[nodiscard]] auto components() const -> nanoavb::NanoAvbComponents const& { return kit_.host().components(); }
    [[nodiscard]] auto net_handlers() -> nanoavb::NanoAvbNetHandlers* { return kit_.host().net_handlers(); }

    // --- Logging (see AvbEntityHost) --------------------------------------------
    [[nodiscard]] auto ctl_log_channel() noexcept -> logging::LogChannelBase& { return kit_.host().ctl_log_channel(); }
    [[nodiscard]] auto media_log_channel() noexcept -> logging::LogChannelBase& { return kit_.host().media_log_channel(); }
    void set_log_verbosity(logging::LogLevel const v) noexcept
    {
        kit_.host().set_log_verbosity(v);
        udptun_->worker_log_channel().set_verbosity(v);
    }
    /// The inter-site tunnel's time reference, in place of the one the entity made for itself:
    /// the system clock carried on CLOCK_MONOTONIC_RAW and moved by the configured TAI offset.
    /// For a target whose hardware has a better clock. Its wire time is TAI. Before the entity
    /// starts, and never after.
    void set_tunnel_time_reference(std::unique_ptr<udptun::TimeReference> reference) noexcept
    {
        tunnel_clock_.replace(std::move(reference));
    }
    /// Wakes of the media thread in which the tunnel's time reference had no time to give: it was
    /// not ready, or its clock was on the move. Any thread.
    [[nodiscard]] auto tunnel_wakes_with_no_time() const noexcept -> uint64_t
    {
        return udptun_->telemetry().wakes_with_no_time().load();
    }
    /// Wakes of the media thread in which the tunnel's time was not vouched for: the time
    /// reference had none of its own, or one whose worst-case error was over the tunnel's limit.
    /// Any thread.
    [[nodiscard]] auto tunnel_wakes_uncertain() const noexcept -> uint64_t { return udptun_->telemetry().wakes_uncertain().load(); }
    /// Those of them in which the tunnel went by the time it held from the last one vouched for. Any thread.
    [[nodiscard]] auto tunnel_wakes_held() const noexcept -> uint64_t { return udptun_->telemetry().wakes_held().load(); }
    /// The udptun punch worker's log channel (its own producer thread).
    [[nodiscard]] auto udptun_log_channel() noexcept -> logging::LogChannelBase& { return udptun_->worker_log_channel(); }
    [[nodiscard]] auto config() const noexcept -> AvbEntityAudioIOConfig const& { return config_; }
    [[nodiscard]] auto channels() const noexcept -> size_t { return channels_; }

    /// How the model's tone controls were taken (ToneSet).
    using ToneControlCounts = avb_entity::ToneControlCounts;
    [[nodiscard]] auto tone_control_counts() const noexcept -> ToneControlCounts { return tones_.control_counts(); }
    /// Whether CONTROL @p control_index is one whose value the entity keeps across a restart: each tone
    /// control it took (AvbEntityKit::keep_control_value), and no other.
    [[nodiscard]] auto keeps_control_value(uint16_t const control_index) const noexcept -> bool
    {
        return kit_.keeps_control_value(control_index);
    }

    /// TX stream-capture (see AvbEntityAudioIOConfig::tx_pcap_path). The capture
    /// itself runs RT-safe on the media thread; the FILE write must happen off the
    /// RT path, so the non-RT main loop polls tx_pcap_ready_to_write() after each
    /// poll and calls flush_tx_pcap() once to persist the file.
    [[nodiscard]] auto tx_pcap_ready_to_write() const noexcept -> bool { return kit_.talker().tx_pcap_ready_to_write(); }
    [[nodiscard]] auto flush_tx_pcap() -> Status { return kit_.talker().flush_tx_pcap(); }
    [[nodiscard]] auto tx_pcap_frame_count() const noexcept -> size_t { return kit_.talker().tx_pcap_frame_count(); }

    /// Batch-drain the AM824/AAF RX socket, told the RX timer's wake on both clocks
    /// (@p wake_gptp stamps the frames, @p wake_raw is told to the port). Called from
    /// the tool's dedicated SCHED_FIFO RX timer when config.stream_rx_rt_timer is set
    /// (see start()); a no-op when the RX handler is on the reactor instead.
    auto drain_stream_rx(realtime::GptpClock0::time_point const wake_gptp, net::RxTimePoint const wake_raw) -> size_t
    {
        return kit_.drain_stream_rx(wake_gptp, wake_raw);
    }

    /// Kick the stream port's TX ring. Called from the tool's dedicated SCHED_FIFO
    /// kicker timer when config.stream_tx_kicker is set; the media tick then
    /// leaves the kick to it (see TalkerStreams::kick_tx).
    void kick_stream_tx() { kit_.kick_stream_tx(); }
    /// The tool's kicker timer did not start: the media tick kicks again.
    void kick_from_media_tick() { kit_.kick_from_media_tick(); }
    /// The tool's RX timer did not start: RX back onto @p reactor (see AvbEntityKit).
    void rx_to_reactor(net::MessageReactor& reactor) { kit_.rx_to_reactor(reactor); }

  private:
    /// What one wake of the media timer settles for the inter-site tunnel before its packets: the
    /// wake's time by the tunnel's time reference (no time while nothing runs by it, or while the
    /// reference has none) and whether the tunnel's source sends silence.
    struct TunnelWake
    {
        TunnelTai playout;
        bool emit_silence;
    };
    /// The tunnel's work once per wake: the punch service, the egress drain and its playout time.
    /// @p raw_now is the wake's instant, which the tunnel measures its elapsed time from.
    /// Brings the tunnel up as the configuration asks, and logs which time reference it runs by.
    void start_tunnel();
    [[nodiscard]] auto tunnel_wake(uint64_t base_now_ns, realtime::MonotonicRawClock::time_point raw_now) -> TunnelWake;
    /// Serves the tunnel's time reference and tells the tunnel the wake at @p raw_now: its instant,
    /// and its TAI by the tunnel clock when there is one. A wake with none, and one whose time
    /// the reference does not vouch for, is counted in the tunnel's telemetry.
    /// @return The wake's TAI by the tunnel clock
    auto tell_tunnel_wake(realtime::MonotonicRawClock::time_point raw_now) -> TunnelTai;
    /// The tunnel clock's counts of wakes by kind, to the telemetry.
    void publish_tunnel_clock_counts();
    /// One log line for the first wake's verdict on the tunnel's TAI, whether the reference vouches
    /// for it and whether it is the held time, and one when a later wake's differs from the last
    /// one logged: at the most one line in VOUCH_LOG_INTERVAL, so a reference whose error wavers
    /// about the limit cannot fill the log.
    void log_tunnel_vouch(TunnelTai const& now, realtime::MonotonicRawClock::time_point raw_now);
    /// What kind of time @p now is, for that line.
    [[nodiscard]] static constexpr auto tunnel_time_kind(TunnelTai const& now) noexcept -> char const*
    {
        if (!now.time.has_value()) {
            return "not given";
        }
        return now.held ? "held" : "given";
    }
    /// The earliest instant of the next such line after one logged at @p logged.
    [[nodiscard]] static constexpr auto vouch_log_after(realtime::MonotonicRawClock::time_point const logged) noexcept
        -> realtime::MonotonicRawClock::time_point
    {
        auto const next = realtime::checked_add(logged.time_since_epoch(), VOUCH_LOG_INTERVAL);
        return next.has_value() ? realtime::MonotonicRawClock::time_point{*next} : logged;
    }
    /// Packet @p p of the wake at @p base_now_ns: its audio made, given to the tunnel and transmitted.
    void process_packet(uint64_t base_now_ns, size_t p, TunnelWake const& tunnel, realtime::MonotonicRawClock::time_point raw_now);
    /// The media clock told the packet's wake @p wake_ns: how many samples the packet has, and which.
    [[nodiscard]] auto advance_media_clock(realtime::GptpClock0::time_point wake) -> ptpclient::MediaClockGenerator::Emit;
    /// Packet @p p's slot on the tunnel's TAI timeline: the egress fills the tones' buffer, the source sends.
    void tunnel_packet(TunnelWake const& tunnel, size_t p, size_t samples);
    /// The packet's audio to the audio callback and to each talker stream that is due.
    void emit_packet(
        ptpclient::MediaClockGenerator::Emit const& tick, size_t samples, realtime::MonotonicRawClock::time_point raw_now);

    /// Periodically (re)estimate the GPS frequency ratio r = switch/GPS by
    /// sampling CLOCK_REALTIME (GPS, via chrony) against the gPTP media time, and
    /// feed it to the deterministic media-clock generator. Runs on the media
    /// thread; cheap and rate-limited.
    void update_gps_ratio(MediaClockRateTracker::GptpTime gptp_now);

    /// The system clock read against the media thread's own counter, with the
    /// entity's verdict on it.
    struct SystemClockReading
    {
        realtime::UtcClock::time_point utc;
        SystemClockVerdict verdict;
    };
    /// Read the system clock and judge it against the entity's two limits
    /// (config_.max_utc_error_ns, config_.udptun_max_tai_error_ns). The
    /// operating system's report of its error is read once a second (it
    /// changes no faster); between reports the bound coasts. What is judged
    /// is the system clock's error with the media timer link's added
    /// (on_link_quality), since each pair and each TAI timestamp is made
    /// from both. Media thread.
    [[nodiscard]] auto read_system_clock() -> SystemClockReading;
    /// The system clock's quality at @p raw, its report refreshed when one
    /// is due, widened by the media timer link's error.
    [[nodiscard]] auto clock_through_link(realtime::MonotonicRawClock::time_point raw, realtime::UtcClock::time_point utc)
        -> realtime::ClockQuality;
    /// The verdict for following the clock's rate. A change of either
    /// clock's timeline restarts the filters.
    [[nodiscard]] auto follow_verdict(realtime::ClockQuality const& clock, realtime::MonotonicRawClock::time_point raw)
        -> realtime::AccuracyVerdict;
    void publish_system_clock(realtime::AccuracyVerdict const& tai);
    void log_media_clock(ptpclient::RatioEstimate const& est, MediaClockRateTracker::GptpTime gptp_now);
    /// A configured limit in nanoseconds as an accuracy: negative takes any bounded clock.
    [[nodiscard]] static constexpr auto accuracy_limit_of(int64_t const max_error_ns) noexcept -> realtime::Nanoseconds
    {
        return max_error_ns < 0 ? realtime::AccuracyLimit::ANY_BOUNDED : realtime::Nanoseconds{max_error_ns};
    }

    AvbEntityAudioIOConfig config_;
    AudioProcessCallback audio_callback_;

    size_t channels_{0};

    //
    // The audio (shared by both talker streams)
    //
    std::pmr::memory_resource* mem_resource_{std::pmr::get_default_resource()};
    /// The tones and the buffer each packet's audio is made in, shared by every talker stream.
    ToneSet tones_;

    //
    // Stream data plane (one TX socket shared by both talkers)
    //

    /// Deterministic, GPS-rate-pinned presentation-timestamp generator (shared by
    /// both talker streams -- they emit the same sample count per tick). The
    /// avtp_timestamp comes from this, not the jittery media-timer wake time, so a
    /// listener recovering its media clock from the stream stays rock-steady.
    ptpclient::MediaClockGenerator media_clock_;
    /// Pins the media-clock rate to GPS: tracks r = switch/GPS from CLOCK_REALTIME
    /// vs gPTP and maps the gPTP/PHC master clock to absolute GPS-TAI for the
    /// inter-site tunnel timeline (source pacing, ingest avtp_timestamp, egress
    /// playout all ride this single cross-site-common clock). Fed by
    /// update_gps_ratio on the media thread. See avb_entity_media_rate.hpp.
    MediaClockRateTracker rate_tracker_{};

    /// How well the system clock knows the time, from the operating system's
    /// own report, and the entity's two limits on it: for following its rate,
    /// and for vouching for a TAI timestamp made from it. Media thread only.
    realtime::UtcClockQualityTracker utc_tracker_{realtime::UtcClockQualityTracker::Config{
        .drift_bound_ppb = config_.utc_holdover_drift_ppb, .fixed_error = realtime::Nanoseconds{config_.utc_fixed_error_ns}}};
    realtime::AccuracyLimit utc_follow_limit_{accuracy_limit_of(config_.max_utc_error_ns)};
    realtime::AccuracyLimit tai_limit_{accuracy_limit_of(config_.udptun_max_tai_error_ns)};
    /// The media timer's clock link as last told (on_link_quality).
    LinkWatch link_{};
    realtime::MonotonicRawClock::time_point next_utc_report_{};
    std::optional<TunnelTai::Kind> tai_kind_logged_{};
    realtime::MonotonicRawClock::time_point next_vouch_log_{};
    static constexpr realtime::Nanoseconds VOUCH_LOG_INTERVAL{1'000'000'000};
    static constexpr realtime::Nanoseconds UTC_REPORT_INTERVAL{1'000'000'000};

    /// The inter-site tunnel's absolute time: one time reference, served and asked in the media
    /// thread's wake (tunnel_wake()). Until set_tunnel_time_reference() hands in another it is the
    /// system clock on the tunnel's TAI timeline.
    TunnelClock tunnel_clock_{
        udptun::make_system_clock_reference(udptun::SystemClockReferenceSettings{
            .holdover_drift_ppb = config_.utc_holdover_drift_ppb,
            .fixed_error = realtime::Nanoseconds{config_.utc_fixed_error_ns},
            .wire_offset = realtime::Nanoseconds{config_.udptun_tai_offset_ns}}),
        accuracy_limit_of(config_.udptun_max_tai_error_ns)};

    /// The inter-site WAN tunnel facade (transport / ingest / egress
    /// collaborators behind it; refactor phase C): the entity talks to it only
    /// through methods (start/stop, punch_service, egress drain+fill,
    /// should_emit_silence, source_tick). Declared AFTER the members it references
    /// (config_, tones_, channels_)
    /// so those bind constructed and outlive it (it destructs first). Always allocated.
    std::unique_ptr<EntityUdptunBridge> udptun_{std::make_unique<EntityUdptunBridge>(config_, tones_.buffer(), channels_)};

    /// The blob-backed descriptor handler: serves the entity model, patches
    /// the runtime ENTITY / AVB_INTERFACE identity, carries the built-ins the
    /// kit's hooks dispatch from. Declared before kit_ (the kit binds it).
    EntityIdentityDescriptorHandler handler_;

    /// The Entity Construction Kit (refactor phase D): control plane, the
    /// spec-shaped talker/listener stream paths, transmit gate, MAAP, CRF
    /// clock slaving, CONTROL registry, and all their wiring. Declared after
    /// the members it references (config_, handler_, media_clock_,
    /// mem_resource_, udptun_ = the listener's audio sink);
    /// initialized in the constructor's member-init list.
    AvbEntityKit kit_;
};

}  // namespace statusbar::avb_entity
