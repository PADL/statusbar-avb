#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AVB Entity Tones: the tones of an audio model, and nothing else.
///
/// An entity of the Class A audio kind, at its model's sample rate, built on AvbEntityKit, whose talker streams carry a
/// sine for each channel that the model's tone controls set (ToneSet): what the audio entity
/// (AvbEntityAudioIO) sends when it is given the same model, made the same way, without what that
/// entity carries for a host: the inter-site tunnel, the media clock rate taken from a
/// GPS-disciplined system clock, and the audio callback. Its media clock is gPTP time (r = 1, or the
/// rate a CRF input recovers when a controller selects it). Its stream inputs are connected,
/// declared and counted as the kit does. What its AAF inputs receive is added to the tones it sends
/// (InputMix), each input channel to the output channel of its number, D later than it was
/// presented (AvbEntityAudioIOConfig::input_mix_delay_ns), while the input's talker is on the same
/// media clock; with no input connected the tones go out as they are. That is where the two
/// entities part: the audio entity hands its inputs to the host. A device with no codec runs this
/// one: examples/audio-tones-aaf.json is its model.
///
/// The streams and the clock sources come from the model (AudioIoPlan), as the audio entity takes
/// them, so the same model makes the same entity.

#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_audio_plan.hpp"
#include "statusbar/avb_entity/avb_entity_input_mix.hpp"
#include "statusbar/avb_entity/avb_entity_kit.hpp"
#include "statusbar/avb_entity/avb_entity_tone_set.hpp"
#include "statusbar/itc/itc_counter.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/nanoavb/nanoavb_model_table.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string_view>

namespace statusbar::avb_entity {

class AvbEntityTones
{
  public:
    using TimePoint = sm::TimePoint;
    using ToneControlCounts = avb_entity::ToneControlCounts;

    /// One Class A packet's time: 8,000 packets a second at any of this kind's rates.
    static constexpr uint64_t PACKET_INTERVAL_NS = 1'000'000'000ULL / ClassA96k::CLASS_A_PACKETS_PER_SEC;

    /// The entity of @p config's model, its room taken from @p memory_resource (the default resource
    /// when none). invalid_argument for a CRF cadence no stream can have; the model's own refusals
    /// otherwise.
    /// The entity itself is made in room from the resource as well, so a device that gives a resource over
    /// a fixed region holds the entity there, all of it but what its configuration's strings hold.
    [[nodiscard]] static auto create(AvbEntityAudioIOConfig config, std::pmr::memory_resource* memory_resource = nullptr)
        -> StatusValue<nanoavb::ModelPtr<AvbEntityTones>>;

    ~AvbEntityTones();

    AvbEntityTones(AvbEntityTones const&) = delete;
    auto operator=(AvbEntityTones const&) -> AvbEntityTones& = delete;
    AvbEntityTones(AvbEntityTones&&) = delete;
    auto operator=(AvbEntityTones&&) -> AvbEntityTones& = delete;

    /// Passkey gating the public constructor (use create()).
    class CreateKey
    {
        CreateKey() = default;
        friend class AvbEntityTones;
    };

    AvbEntityTones(CreateKey, AvbEntityAudioIOConfig config, AudioIoPlan plan, std::pmr::memory_resource* memory_resource);

    /// Start the entity, its handlers on @p reactor, at control-plane time @p now.
    [[nodiscard]] auto start(net::MessageReactor& reactor, TimePoint now) -> Status;
    /// Stop the entity at control-plane time @p now; not_connected when it is not running.
    [[nodiscard]] auto stop(TimePoint now) -> Status;

    /// Whether a packet's frames go on the wire (now) or are made and dropped for being late
    /// (TalkerStreams::drop_late): a device that runs each packet at the first wake at or after
    /// its due time drops one it reaches too late.
    enum class PacketSend : uint8_t
    {
        now,
        drop_late,
    };

    /// One wake of the media timer at gPTP time @p time: config.packets_per_wake packets of the tones,
    /// each to every talker stream that is due. @p raw_now is the same wake on CLOCK_MONOTONIC_RAW (the
    /// transmit gate's clock), so the wake reads no clock. Media thread.
    /// @p send drop_late makes the packets and their tones, moves the media clock on and sends none
    /// of their frames.
    void process_audio(TimePoint time, realtime::MonotonicRawClock::time_point raw_now, PacketSend send = PacketSend::now);
    /// How far past its scheduled time the media tick about to be served began: told by the runner
    /// before process_audio() where the media timer keeps a timing contract. Media thread.
    void on_tick_lateness(realtime::Nanoseconds const lateness) noexcept { kit_.tell_tick_lateness(lateness); }

    /// What is told the audio of each packet: @p audio is @p frames frames, interleaved, channels()
    /// wide, and holds until the function returns. It is the audio the stream outputs carry, the
    /// tones with the inputs added, made whether or not an output is sending. Called on the media
    /// thread, so it takes no lock and no room, and does not wait.
    using OutputAudioFn = sg14::inplace_function<void(std::span<float const> audio, size_t frames), 32>;
    /// Have @p fn told every packet's audio from now on, for an output on the host beside the
    /// streams; an empty one ends it. The media thread reads the function, so it is set while the
    /// entity is stopped: a running entity answers device_or_resource_busy and keeps what it had.
    [[nodiscard]] auto set_on_output_audio(OutputAudioFn fn) noexcept -> Status;
    /// What adds a local input to each packet: @p audio is @p frames frames, interleaved, channels()
    /// wide, holding the packet's tones, and the function adds its own samples to them. Called on
    /// the media thread before the AAF inputs are added and before the output audio function is
    /// told, so the stream outputs and the local output both carry what it added. It takes no lock
    /// and no room, and does not wait.
    using LocalInputFn = sg14::inplace_function<void(std::span<float> audio, size_t frames), 32>;
    /// Have @p fn add an input on the host beside the streams to every packet from now on; an empty
    /// one ends it. What it adds past full scale is clamped to it and counted
    /// (local_input_clips()). The media thread reads the function, so it is set while the entity
    /// is stopped: a running entity answers device_or_resource_busy and keeps what it had.
    [[nodiscard]] auto set_local_input(LocalInputFn fn) noexcept -> Status;
    /// Samples the local input took past full scale, clamped to it. Any thread.
    [[nodiscard]] auto local_input_clips() const noexcept -> itc::Count
    {
        return local_input_clips_.load(std::memory_order_relaxed);
    }
    /// The gPTP time the next packet is due: when the media clock (gPTP time at r = 1, or the rate a
    /// selected CRF input recovers) has run one packet's samples past the last packet. A device that
    /// runs each packet at the time this gives, told that time, sends one packet's samples in each
    /// on the media clock's grid. nullopt before the first packet: its wake anchors the media clock.
    /// Media thread.
    [[nodiscard]] auto next_packet_due() const -> std::optional<TimePoint>;

    /// The model's sample rate (AudioIoPlan::sample_rate_hz): 48 kHz or 96 kHz for the tones models.
    [[nodiscard]] auto sample_rate_hz() const noexcept -> uint32_t { return sample_rate_hz_; }
    /// The samples of each packet at that rate: 6 at 48 kHz, 12 at 96 kHz.
    [[nodiscard]] auto samples_per_packet() const noexcept -> size_t { return samples_per_packet_; }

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
    void print_state() const;

    void on_link_up(TimePoint const time) { kit_.on_link_up(time); }
    void on_link_down(TimePoint const time) { kit_.on_link_down(time); }
    void on_gptp_announce(TimePoint const time, bool const has_grandmaster) { kit_.on_gptp_announce(time, has_grandmaster); }
    void on_timeout(TimePoint const time) { kit_.on_timeout(time); }
    // The same of AVB interface @p i, for the main loop (avb_entity_interface_watch.hpp).
    [[nodiscard]] auto avb_interface_count() const -> size_t { return kit_.host().avb_interface_count(); }
    void on_link_up(uint16_t const i, TimePoint const time) { kit_.on_link_up(i, time); }
    void on_link_down(uint16_t const i, TimePoint const time) { kit_.on_link_down(i, time); }
    void on_gptp_announce(uint16_t const i, TimePoint const time, bool const has_grandmaster)
    {
        kit_.on_gptp_announce(i, time, has_grandmaster);
    }
    void on_timeout(uint16_t const i, TimePoint const time) { kit_.on_timeout(i, time); }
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

    /// The TX kick told the time, @p now: the held stream frames due by then go (AvbEntityKit::kick_stream_tx).
    /// A refused kick is counted by the talker (TalkerStreams::port_refusals).
    void kick_stream_tx(TalkerStreams::RawTimePoint const now) { (void)kit_.kick_stream_tx(now); }
    /// Every held stream frame sent (AvbEntityKit::kick_stream_tx).
    void kick_stream_tx() { (void)kit_.kick_stream_tx(); }
    /// The kicker timer did not start: the media tick kicks again.
    void kick_from_media_tick() { kit_.kick_from_media_tick(); }
    /// Drain the stream inputs, told the RX timer's wake on both clocks (AvbEntityKit::drain_stream_rx).
    auto drain_stream_rx(realtime::GptpClock0::time_point const wake_gptp, net::RxTimePoint const wake_raw) -> size_t
    {
        return kit_.drain_stream_rx(wake_gptp, wake_raw);
    }
    /// The RX timer did not start: RX back onto @p reactor.
    void rx_to_reactor(net::MessageReactor& reactor) { kit_.rx_to_reactor(reactor); }

    /// Whether talker stream @p idx puts its stream on the wire this tick (AvbEntityKit, TalkerGate).
    [[nodiscard]] auto talker_should_transmit(uint16_t const idx, realtime::MonotonicRawClock::time_point const now) noexcept
        -> bool
    {
        return kit_.talker_should_transmit(idx, now);
    }

    /// The CLOCK_DOMAIN's active clock-source index (the model's until a controller changes it).
    [[nodiscard]] auto active_clock_source() const noexcept -> uint16_t { return kit_.active_clock_source(); }
    /// The clock-source index the CRF stream input stands behind, when the model has one.
    [[nodiscard]] auto crf_clock_source_index() const noexcept -> std::optional<uint16_t> { return kit_.crf_clock_source_index(); }

    /// How the model's tone controls were taken (ToneSet).
    [[nodiscard]] auto tone_control_counts() const noexcept -> ToneControlCounts { return tones_.control_counts(); }
    /// Whether CONTROL @p control_index is one whose value the entity keeps across a restart.
    [[nodiscard]] auto keeps_control_value(uint16_t const control_index) const noexcept -> bool
    {
        return kit_.keeps_control_value(control_index);
    }

    /// The AAF inputs' mix into the tones (its counters).
    [[nodiscard]] auto input_mix() const noexcept -> InputMix const& { return input_mix_; }

    /// The listener RX path (its per-input counters), or nullptr.
    [[nodiscard]] auto listener_streams() const noexcept -> ListenerStreams const* { return kit_.listener(); }
    /// The stream inputs as this entity opens them at start().
    [[nodiscard]] auto listener_specs() const noexcept -> StreamSpecs const& { return kit_.listener_specs(); }
    /// The stream outputs as this entity opens them at start().
    [[nodiscard]] auto talker_specs() const noexcept -> StreamSpecs const& { return kit_.talker_specs(); }

    [[nodiscard]] auto components() -> nanoavb::NanoAvbComponents& { return kit_.host().components(); }
    [[nodiscard]] auto components() const -> nanoavb::NanoAvbComponents const& { return kit_.host().components(); }
    [[nodiscard]] auto net_handlers() -> nanoavb::NanoAvbNetHandlers* { return kit_.host().net_handlers(); }
    /// The kit the entity is built on, for a test that opens its stream ports itself (test ports).
    [[nodiscard]] auto kit() noexcept -> AvbEntityKit& { return kit_; }
    [[nodiscard]] auto kit() const noexcept -> AvbEntityKit const& { return kit_; }

    // --- Logging (see AvbEntityHost) --------------------------------------------
    [[nodiscard]] auto ctl_log_channel() noexcept -> logging::LogChannelBase& { return kit_.host().ctl_log_channel(); }
    [[nodiscard]] auto media_log_channel() noexcept -> logging::LogChannelBase& { return kit_.host().media_log_channel(); }
    void set_log_verbosity(logging::LogLevel const v) noexcept { kit_.host().set_log_verbosity(v); }
    [[nodiscard]] auto config() const noexcept -> AvbEntityAudioIOConfig const& { return config_; }
    [[nodiscard]] auto channels() const noexcept -> size_t { return tones_.channels(); }

    /// TX stream capture (AvbEntityAudioIOConfig::tx_pcap_path): taken on the media thread, written
    /// by flush_tx_pcap() off it.
    [[nodiscard]] auto tx_pcap_ready_to_write() const noexcept -> bool { return kit_.talker().tx_pcap_ready_to_write(); }
    [[nodiscard]] auto flush_tx_pcap() -> Status { return kit_.talker().flush_tx_pcap(); }
    [[nodiscard]] auto tx_pcap_frame_count() const noexcept -> size_t { return kit_.talker().tx_pcap_frame_count(); }

    /// Every part the entity holds, the entity object first (MemoryMap; avb/docs/MEMORY_BUDGET.md).
    void map_memory(nanoavb::MemoryMap& map) const;

  private:
    /// Packet @p p of the wake at @p base_now_ns: its tones made and transmitted.
    void process_packet(uint64_t base_now_ns, size_t p, realtime::MonotonicRawClock::time_point raw_now);
    /// The media clock's rate (the model's) and presentation offset (the configuration's).
    [[nodiscard]] auto media_clock_config() const -> ptpclient::MediaClockGenerator::Config;
    /// Each AAF input's samples handed to the input mix as the listener decodes them.
    void connect_input_mix();
    /// The audio of the packet of @p samples frames that begins at media clock sample @p first_index:
    /// the tones, the local input added, then the AAF inputs.
    [[nodiscard]] auto packet_audio(uint64_t first_index, size_t samples) -> std::span<float const>;
    /// The local input added to the packet's tones, @p frames frames of them, in the tones' buffer,
    /// and clamped to full scale. The packet's audio.
    [[nodiscard]] auto add_local_input(size_t frames) -> std::span<float const>;
    /// The media clock told the packet's wake @p wake_ns: how many samples the packet has, and which.
    [[nodiscard]] auto advance_media_clock(realtime::GptpClock0::time_point wake) -> ptpclient::MediaClockGenerator::Emit;
    /// The packet of @p tick, its audio @p audio, on every stream output that is due.
    void transmit(
        ptpclient::MediaClockGenerator::Emit const& tick,
        std::span<float const> audio,
        realtime::MonotonicRawClock::time_point raw_now);

    AvbEntityAudioIOConfig config_;
    std::pmr::memory_resource* mem_resource_;
    /// The model's rate, and a packet's samples at it. Declared before what is sized from them.
    uint32_t sample_rate_hz_;
    size_t samples_per_packet_;
    /// The tones and the buffer each packet's audio is made in, shared by every talker stream.
    ToneSet tones_;
    /// The presentation timestamps of every talker stream, at the model's rate from creation (start()
    /// sets it again, fresh).
    ptpclient::MediaClockGenerator media_clock_;
    /// What the AAF inputs receive, added to the tones. Declared before kit_, whose listener hands it
    /// the inputs' samples.
    InputMix input_mix_;
    /// set_on_output_audio(): told each packet's audio, when there is one.
    OutputAudioFn on_output_audio_{};
    /// set_local_input(): adds to each packet's tones, when there is one.
    LocalInputFn local_input_{};
    std::atomic<itc::Count> local_input_clips_{0};
    /// The blob-backed descriptor handler. Declared before kit_, which binds it.
    EntityIdentityDescriptorHandler handler_;
    /// The control plane, the stream paths and their wiring. Declared after what it holds by reference.
    AvbEntityKit kit_;
};

}  // namespace statusbar::avb_entity
