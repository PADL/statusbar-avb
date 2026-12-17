#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AVB Entity Tone Generator
/// A standalone AVB talker entity whose stream topology is derived from its
/// descriptor-storage blob (Entity Construction Kit phase 1): each
/// STREAM_OUTPUT descriptor's current_format decides the stream kind — AM824
/// (IEC 61883-6 MBLA), AAF (32-bit PCM), or CRF (media clock) — so the same
/// C++ serves examples/tone.json (AM824+AAF+CRF), tone-aaf.json (AAF only),
/// tone-aaf-crf.json (AAF+CRF), or any other talker model without code
/// changes. Each of the three has a CRF media clock input beside its
/// outputs, as Milan v1.3 7.2.2 asks of an AAF Media Talker. Each audio channel carries a continuous sine tone; by default the
/// channels are the white piano keys upward from the base MIDI note.
///
/// The media clock is locked to gPTP at ratio r = 1.0 by default. When the
/// blob additionally declares a CRF STREAM_INPUT with a matching
/// INPUT_STREAM CLOCK_SOURCE (the menu/selection pattern: the code supports
/// it, the model opts in), a controller can SET_CLOCK_SOURCE onto it and the
/// media clock slaves to the recovered remote CRF rate instead — so a tone
/// generator can phase-follow another node's media clock. Audio stream
/// inputs remain unsupported (a tone generator has no audio RX path).
///
/// Built on AvbEntityKit (refactor phase D): the kit owns the control plane,
/// the spec-shaped talker/listener stream paths, the transmit gate, MAAP,
/// CRF-input clock slaving and the CONTROL registry; this class keeps only
/// what is genuinely a tone generator — blob validation, the white-key sine
/// source, the per-stream render bindings, and process_audio().

#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_kit.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/dsp/dsp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/nanoavb/nanoavb_aem_descriptor_storage_handler.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <memory_resource>
#include <optional>
#include <string_view>
#include <utility>

namespace statusbar::avb_entity {

using statusbar::failure;
using statusbar::Status;
using statusbar::StatusValue;
using statusbar::success;

/// MIDI note number of C4 (= 60); the default base for the white-key tone set.
inline constexpr uint8_t TONE_DEFAULT_BASE_MIDI_NOTE = 60;

/// Frequency (Hz, equal temperament, A4 = 440) of the `white_index`-th white
/// piano key at or above `base_midi_note`. White keys are the natural notes; the
/// semitone offsets within an octave are {0,2,4,5,7,9,11}. With base C2 (36),
/// white_index 0..7 yields C2, D2, E2, F2, G2, A2, B2, C3.
[[nodiscard]] auto white_key_frequency_hz(uint8_t base_midi_note, size_t white_index) noexcept -> double;

/// Talker-only AVB tone generator; stream kinds/count/rate from the blob.
class AvbEntityToneGenerator
{
  public:
    using TimePoint = sm::TimePoint;
    using ControlChangedFn = AvbEntityKit::ControlChangedFn;

    /// SR class A wire cadence (125 us interval = 8000 packets/s/stream). The
    /// samples-per-packet follows the blob's audio rate (12 @ 96k, 6 @ 48k).
    static constexpr uint32_t CLASS_A_PACKETS_PER_SEC = avb_entity::CLASS_A_PACKETS_PER_SEC;

    /// Audio sample rate assumed when the blob declares no audio stream (a
    /// CRF-only model still needs a media-clock rate to pace itself).
    static constexpr uint32_t DEFAULT_SAMPLE_RATE = 96000;

    /// Factory — constructs and validates the entity from configuration. Parses
    /// the descriptor-storage blob: the STREAM_OUTPUT descriptors shape the
    /// stream slots (kind/format/rate per current_format), the first stream
    /// port's AUDIO_CLUSTERs supply the channel count, and every audio stream must
    /// agree on one sample rate and that channel count (loud create-time
    /// failure instead of silent blob/C++ divergence). `base_midi_note` selects
    /// the lowest white-key tone (default C4); each channel takes the next
    /// white key up.
    [[nodiscard]] static auto create(
        AvbEntityAudioIOConfig config,
        uint8_t base_midi_note = TONE_DEFAULT_BASE_MIDI_NOTE,
        std::pmr::memory_resource* memory_resource = nullptr) -> StatusValue<std::unique_ptr<AvbEntityToneGenerator>>;

    ~AvbEntityToneGenerator();

    AvbEntityToneGenerator(AvbEntityToneGenerator const&) = delete;
    auto operator=(AvbEntityToneGenerator const&) -> AvbEntityToneGenerator& = delete;
    AvbEntityToneGenerator(AvbEntityToneGenerator&&) = delete;
    auto operator=(AvbEntityToneGenerator&&) -> AvbEntityToneGenerator& = delete;

    /// Passkey gating the public constructor (use create()).
    class CreateKey
    {
        CreateKey() = default;
        friend class AvbEntityToneGenerator;
    };

    AvbEntityToneGenerator(
        CreateKey,
        AvbEntityAudioIOConfig config,
        EntityIdentityDescriptorHandler handler,
        StreamSpecs specs,
        StreamSpecs listener_specs,
        uint16_t initial_clock_source,
        std::optional<uint16_t> crf_clock_source_index,
        uint32_t sample_rate,
        size_t channels,
        uint8_t base_midi_note,
        std::pmr::memory_resource* memory_resource);

    /// @param now The control-plane time the VLAN is registered at (a setup
    ///            edge: read once here unless the caller holds it)
    [[nodiscard]] auto start(net::MessageReactor& reactor, TimePoint now) -> Status;
    /// @param now The control-plane time the declarations are withdrawn at
    [[nodiscard]] auto stop(TimePoint now) -> Status { return kit_.stop(now); }
    /// The stream port (AvbEntityKit::stream_port); one opened before start() is kept.
    [[nodiscard]] auto stream_port() noexcept -> StreamPort& { return kit_.stream_port(); }

    [[nodiscard]] auto is_running() const noexcept -> bool { return kit_.host().is_running(); }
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
    [[nodiscard]] auto is_ready() const noexcept -> bool { return kit_.host().is_ready(); }
    /// The entity's state: that of the AVB interface that has come furthest (AvbEntityHost::entity_state_string).
    [[nodiscard]] auto state_string() const -> std::string_view { return kit_.host().entity_state_string(); }
    /// What the entity's stream ports refused on the real-time data path (AvbEntityKit::port_refusals).
    [[nodiscard]] auto port_refusals() const noexcept -> PortRefusals { return kit_.port_refusals(); }
    auto print_state() const -> void;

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
    /// The TX kick off the media tick, at @p now (AvbEntityKit::kick_stream_tx), and the media tick taking
    /// it back when the kicker will not run.
    void kick_stream_tx(TalkerStreams::RawTimePoint const now) { (void)kit_.kick_stream_tx(now); }
    void kick_from_media_tick() { kit_.kick_from_media_tick(); }

    /// Process one media-timer wake (8000 Hz): generate the per-channel tones and
    /// transmit each blob-declared stream (gated per stream).
    /// @p raw_now is the same wake on CLOCK_MONOTONIC_RAW (the transmit gate's
    /// grace clock), so the tick reads no clock: the media timer tells both.
    auto process_audio(TimePoint time, realtime::MonotonicRawClock::time_point raw_now) -> void;
    /// How far past its scheduled time the media tick about to be served began: told by the runner
    /// before process_audio() where the media timer keeps a timing contract. Media thread.
    void on_tick_lateness(realtime::Nanoseconds const lateness) noexcept { kit_.tell_tick_lateness(lateness); }

    /// Whether talker stream `idx` (a STREAM_OUTPUT descriptor index) should put
    /// its AVTP stream on the wire this tick (see AvbEntityKit).
    [[nodiscard]] auto talker_should_transmit(uint16_t const idx, realtime::MonotonicRawClock::time_point const now) noexcept
        -> bool
    {
        return kit_.talker_should_transmit(idx, now);
    }

    /// The blob-derived stream table (kind/format/rate per STREAM_OUTPUT).
    [[nodiscard]] auto stream_specs() const noexcept -> StreamSpecs const& { return kit_.talker_specs(); }
    [[nodiscard]] auto sample_rate() const noexcept -> uint32_t { return sample_rate_; }

    // --- CRF-input media-clock slaving (kit phase 3c; owned by the kit) -------
    [[nodiscard]] auto active_clock_source() const noexcept -> uint16_t { return kit_.active_clock_source(); }
    [[nodiscard]] auto crf_clock_source_index() const noexcept -> std::optional<uint16_t> { return kit_.crf_clock_source_index(); }
    [[nodiscard]] auto crf_recovery() noexcept -> CrfClockRecovery& { return kit_.crf_recovery(); }
    /// The blob-derived listener stream table (CRF inputs only).
    [[nodiscard]] auto listener_specs() const noexcept -> StreamSpecs const& { return kit_.listener_specs(); }

    // --- Per-stream TX sources (kit phase 2) -------------------------------------
    /// Register a render callback for the audio stream whose blob symbol is
    /// @p symbol (e.g. "aaf_out"). The code is a menu, the model is the
    /// selection: a registration whose symbol/index the loaded model does not
    /// declare is recorded but INERT (listed at start(), never an error), so
    /// one binary can implement every option and a minimal model activates a
    /// subset. Unbound audio streams fall back to the built-in white-key tone.
    /// Call before start(); the callback runs on the media-timer RT thread
    /// (no allocation, no blocking).
    void set_render(std::string_view symbol, StreamRenderFn fn) { set_render_symbol(symbol_code(symbol), std::move(fn)); }
    void set_render_symbol(uint32_t symbol_code, StreamRenderFn fn);
    /// Same, addressed by STREAM_OUTPUT descriptor index.
    void set_render(uint16_t stream_index, StreamRenderFn fn);

    // --- Per-control value handlers (kit phase 4; owned by the kit) -----------
    /// Register a handler for the CONTROL whose blob symbol is @p symbol.
    /// The code is a menu, the model is the selection: an unknown symbol is
    /// recorded but inert (listed at start()); controls with no handler still
    /// get the generic store/serve built-in.
    void on_control(std::string_view symbol, ControlChangedFn fn) { on_control_symbol(symbol_code(symbol), std::move(fn)); }
    void on_control_symbol(uint32_t const symbol_code, ControlChangedFn fn) { kit_.on_control_symbol(symbol_code, std::move(fn)); }

    [[nodiscard]] auto components() -> nanoavb::NanoAvbComponents& { return kit_.host().components(); }
    [[nodiscard]] auto components() const -> nanoavb::NanoAvbComponents const& { return kit_.host().components(); }
    [[nodiscard]] auto net_handlers() -> nanoavb::NanoAvbNetHandlers* { return kit_.host().net_handlers(); }

    // --- Logging (see AvbEntityHost) --------------------------------------------
    [[nodiscard]] auto ctl_log_channel() noexcept -> logging::LogChannelBase& { return kit_.host().ctl_log_channel(); }
    [[nodiscard]] auto media_log_channel() noexcept -> logging::LogChannelBase& { return kit_.host().media_log_channel(); }
    void set_log_verbosity(logging::LogLevel const v) noexcept { kit_.host().set_log_verbosity(v); }
    [[nodiscard]] auto config() const noexcept -> AvbEntityAudioIOConfig const& { return config_; }
    [[nodiscard]] auto channels() const noexcept -> size_t { return channels_; }

    /// TX stream capture (diagnostic; see AvbEntityAudioIOConfig::tx_pcap_path).
    [[nodiscard]] auto tx_pcap_ready_to_write() const noexcept -> bool { return kit_.talker().tx_pcap_ready_to_write(); }
    [[nodiscard]] auto flush_tx_pcap() -> Status { return kit_.talker().flush_tx_pcap(); }
    [[nodiscard]] auto tx_pcap_frame_count() const noexcept -> size_t { return kit_.talker().tx_pcap_frame_count(); }

  private:
    AvbEntityAudioIOConfig config_;

    uint32_t sample_rate_{DEFAULT_SAMPLE_RATE};  ///< from the blob's audio formats
    uint32_t samples_per_packet_{DEFAULT_SAMPLE_RATE / CLASS_A_PACKETS_PER_SEC};
    size_t channels_{0};

    //
    // DSP source (per-channel continuous sine), interleaved output buffer.
    //
    std::pmr::memory_resource* mem_resource_{std::pmr::get_default_resource()};
    std::pmr::vector<float> audio_buffer_;
    std::pmr::vector<dsp::Oscillator<float>> oscillators_;

    /// Deterministic presentation-timestamp generator. r is 1.0 (locked to
    /// gPTP) unless the CRF-input clock source is active and locked (see
    /// AvbEntityKit::media_rate). Declared before kit_ (the kit binds it).
    ptpclient::MediaClockGenerator media_clock_;

    /// The blob-backed descriptor handler: serves the entity model, patches
    /// the runtime ENTITY / AVB_INTERFACE identity, carries the built-ins the
    /// kit's hooks dispatch from. Declared before kit_ (the kit binds it).
    EntityIdentityDescriptorHandler handler_;

    /// The Entity Construction Kit: control plane, talker/listener stream
    /// paths, transmit gate, MAAP, CRF clock slaving, CONTROL registry.
    /// Declared after the members it references (config_, handler_,
    /// media_clock_, mem_resource_).
    AvbEntityKit kit_;

    /// Per-stream TX render bindings + their interleaved buffers, parallel to
    /// the kit's talker specs (empty function = default tone; empty buffer =
    /// non-audio slot).
    std::array<StreamRenderFn, MAX_ENTITY_STREAMS> renders_{};
    sg14::inplace_vector<std::pmr::vector<float>, MAX_ENTITY_STREAMS> render_buffers_{};
    /// Registrations that matched nothing in the model (menu/selection:
    /// inert; listed at start() for typo-finding).
    sg14::inplace_vector<uint32_t, MAX_ENTITY_STREAMS> unbound_render_symbols_{};
    sg14::inplace_vector<uint16_t, MAX_ENTITY_STREAMS> unbound_render_indices_{};
};

}  // namespace statusbar::avb_entity
