#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AVB Entity AM824 I/O Module
/// Defines an AVB entity with one N-channel 48 kHz input stream (listener)
/// and one N-channel 48 kHz output stream (talker) using AM824 format.
/// The entity model is loaded from a descriptor storage blob.
/// Audio flows from listener through DSP biquad filters to talker.

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_host.hpp"
#include "statusbar/avb_entity/avb_entity_host_addresses.hpp"
#include "statusbar/avb_entity/avb_entity_listener_streams.hpp"
#include "statusbar/avb_entity/avb_entity_talker_gate.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/avtp/avtp_am824_stream_input.hpp"
#include "statusbar/avtp/avtp_am824_stream_output.hpp"
#include "statusbar/dsp/dsp.hpp"
#include "statusbar/gptp/gptp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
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

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <memory_resource>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace statusbar::avb_entity {

using statusbar::failure;
using statusbar::Status;
using statusbar::StatusValue;
using statusbar::success;

/// Configuration for AVB AM824 I/O Entity
struct AvbEntityAm824IOConfig
{
    /// Entity ID (EUI-64) - unique identifier for this entity
    ieee::Eui64 entity_id{};

    /// Entity Model ID (EUI-64) - identifies the entity model/class
    ieee::Eui64 entity_model_id{};

    /// Descriptor storage blob (serialized AEM descriptors), held by the
    /// configuration: what a tool that reads the model from a file gives.
    std::vector<uint8_t> descriptor_storage_blob{};

    /// The same blob in bytes the configuration does not own, read in place
    /// and never copied. Set, it is the model and descriptor_storage_blob is
    /// not read; the bytes must outlive every entity made from this
    /// configuration (model_blob()).
    std::span<uint8_t const> descriptor_storage_view{};

    /// Network interface name (e.g., "en0" on macOS, "eth0" on Linux)
    std::string interface_name{"eth0"};

    /// The link speed (Mbit/s) and MTU of the Talker Advertise's AccumulatedLatency; 0: the
    /// interface's, read at each declaration (IEEE 802.1Q-2022 Clause 35.2.2.8.6).
    uint32_t link_mbps{0};
    uint32_t mtu{0};

    /// Destination multicast MAC address for the talker stream under
    /// stream_address_mode "static"; under "maap" it stands only until MAAP
    /// has defended an address.
    ieee::Eui48 talker_dest_mac{0x71, 0xB3, 0xD5, 0xED, 0xCF, 0x00};

    /// Where the talker's destination address comes from. Empty (the default)
    /// or "maap": the IEEE 1722-2025 Annex B dynamic pool, seeded from the
    /// interface MAC address and the real-time clock the loop told
    /// (tell_realtime), as Milan v1.3 4.3.3.1 has it; "static": talker_dest_mac.
    /// See HostTalkerAddresses.
    std::string stream_address_mode{};

    /// VLAN ID for AVB streams (default: SR Class A VLAN 2)
    uint16_t vlan_id{2};

    /// Stream packet I/O backend: rawnet (default), mmap or xdp. See
    /// AvbEntityAudioIOConfig::net_backend.
    std::string net_backend{"rawnet"};
    /// NIC queue for the xdp backend.
    uint32_t net_xdp_queue{0};

    /// DSP filter center frequency (Hz)
    double filter_freq_hz{1000.0};

    /// DSP filter gain (dB) - negative for cut, positive for boost
    double filter_gain_db{0.0};

    /// DSP filter Q factor
    double filter_q{0.707};

    /// Stream test-tone frequency (Hz) generated per channel. Default 96000/7.
    double tone_freq_hz{96000.0 / 7.0};

    /// Stream test-tone amplitude (0..1 linear).
    float tone_amplitude{0.5F};

    /// Entity name (displayed in ATDECC controllers)
    std::string entity_name{"AVB AM824 IO"};

    /// Firmware version string
    std::string firmware_version{"1.0.0"};

    /// Gate transmit on an admitted downstream (MSRP Listener Ready / Ready Failed).
    /// DEFAULT FALSE (unlike audio/stereo/tone which default true): the AM824 bench
    /// entity deliberately streams ungated so it transmits its test tone with no
    /// controller connected. False keeps should_transmit always-true, preserving the
    /// prior always-on TX behavior.
    bool gate_talker_on_listener{false};

    /// MEDIA_LOCKED detector tolerance in ns (STREAM_INPUT health counters). See
    /// AvbEntityAudioIOConfig::lock_tolerance_ns.
    uint32_t lock_tolerance_ns{5'000};

    /// Drain the AM824 stream RX on a dedicated SCHED_FIFO timer (its own isolated
    /// core) instead of the shared reactor -- see AvbEntityAudioIOConfig::stream_rx_rt_timer,
    /// on by default as there. Off = reactor path.
    bool stream_rx_rt_timer{true};
    int stream_rx_cpu_affinity{2};     ///< isolated core for the RX timer (media timer = 3)
    uint32_t stream_rx_period_us{50};  ///< RX drain tick
};

/// The entity model's blob: the view when the configuration was given one,
/// else the bytes it holds. What reads the model reads it through this.
[[nodiscard]] inline auto model_blob(AvbEntityAm824IOConfig const& config) noexcept -> std::span<uint8_t const>
{
    if (!config.descriptor_storage_view.empty()) {
        return config.descriptor_storage_view;
    }
    return std::span<uint8_t const>{config.descriptor_storage_blob};
}

/// Audio processing callback type
/// Called with interleaved N-channel samples
/// @param samples Input/output sample buffer (modified in place)
/// @param sample_count Number of sample frames (each frame contains N channel samples)
using Am824AudioProcessCallback = statusbar::sg14::inplace_function<void(std::span<float> samples, size_t sample_count), 64>;

/// AVB Entity with N-channel AM824 input/output streams and DSP processing
///
/// This class implements an AVB entity that:
/// - Loads the entity model from a descriptor storage blob
/// - Receives audio via one N-channel 48 kHz AM824 listener stream
/// - Processes audio through configurable DSP biquad filters (one per channel)
/// - Transmits processed audio via one N-channel 48 kHz AM824 talker stream
///
/// The entity uses the nanoavb supervisor state machine to coordinate:
/// - gPTP synchronization
/// - MVRP VLAN registration
/// - MSRP stream reservation
/// - ACMP connection management
/// - ADP entity discovery
///
/// Example usage:
/// @code
///   AvbEntityAm824IOConfig config{
///       .entity_id = ieee::Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07},
///       .entity_model_id = ieee::Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77},
///       .descriptor_storage_blob = load_blob_from_file("entity.blob"),
///       .interface_name = "eth0",
///       .filter_gain_db = 0.0
///   };
///
///   auto result = AvbEntityAm824IO::create(std::move(config));
///   if (!result) { /* handle error */ }
///   auto entity = std::move(*result);
///
///   // Create reactor externally
///   net::MessageReactor reactor{shutdown_flag, net::monotonic_ns};
///
///   // Start the entity, told the time: the tool reads its clock here
///   entity.start(reactor, statusbar::net::read_told_time());
///
///   // Run reactor loop
///   while (!shutdown) {
///       reactor.poll(100);
///   }
///
///   entity.stop(statusbar::net::read_told_time());
/// @endcode
class AvbEntityAm824IO
{
  public:
    using TimePoint = sm::TimePoint;

    /// Stream format constants. The entity runs at 96 kHz to match the
    /// descriptor model and the third-party devices endpoints. SR class A uses a 125 us
    /// measurement interval (8000 packets/s), so samples-per-packet is the
    /// sample rate divided by that — 96000/8000 = 12 (was 6 at 48 kHz).
    static constexpr uint32_t CLASS_A_PACKETS_PER_SEC = 8000;
    static constexpr uint32_t SAMPLE_RATE = 96000;
    static constexpr size_t SAMPLES_PER_PACKET = SAMPLE_RATE / CLASS_A_PACKETS_PER_SEC;

    /// AVTP presentation-time offset ahead of the capture/gPTP clock (2 ms).
    static constexpr uint64_t PRESENTATION_OFFSET_NS = 2'000'000;

    /// Factory method — constructs and validates the entity from configuration
    /// Parses the descriptor storage blob to determine channel count and entity model
    /// @param config Entity configuration including network, stream, and DSP settings
    /// @param memory_resource Memory resource for the per-channel DSP
    ///        buffers (biquads_ and audio_buffer_). nullptr is treated
    ///        as std::pmr::get_default_resource().
    /// @return Heap-allocated entity on success, or error code on invalid blob
    [[nodiscard]] static auto create(AvbEntityAm824IOConfig config, std::pmr::memory_resource* memory_resource = nullptr)
        -> StatusValue<std::unique_ptr<AvbEntityAm824IO>>;

    /// Destructor - stops entity if running
    ~AvbEntityAm824IO();

    // Non-copyable, non-movable (state machine callbacks capture this)
    AvbEntityAm824IO(AvbEntityAm824IO const&) = delete;
    auto operator=(AvbEntityAm824IO const&) -> AvbEntityAm824IO& = delete;
    AvbEntityAm824IO(AvbEntityAm824IO&&) = delete;
    auto operator=(AvbEntityAm824IO&&) -> AvbEntityAm824IO& = delete;

    /// Passkey that gates the public constructor: only AvbEntityAm824IO can
    /// mint one, so construction is effectively private to create() while still
    /// being reachable by std::make_unique (which cannot call a private ctor).
    class CreateKey
    {
        CreateKey() = default;
        friend class AvbEntityAm824IO;
    };

    /// Constructor — call via create(), which supplies the CreateKey. Takes the
    /// entity model by value and constructs `components_` in place
    /// (NanoAvbComponents is non-movable, so it cannot be passed pre-built).
    /// @param config       Validated configuration
    /// @param handler      The blob-backed descriptor handler the host serves through
    /// @param channels     Number of audio channels derived from descriptor blob
    AvbEntityAm824IO(
        CreateKey,
        AvbEntityAm824IOConfig config,
        EntityIdentityDescriptorHandler handler,
        size_t channels,
        std::pmr::memory_resource* memory_resource);

    /// Start the entity and add handlers to reactor
    /// @param reactor Message reactor (caller must run poll loop)
    /// @return Status indicating success or failure
    /// @param now The control-plane time the VLAN is registered at (a setup
    ///            edge: read once here unless the caller holds it)
    [[nodiscard]] auto start(net::MessageReactor& reactor, TimePoint now) -> Status;

    /// Stop the entity and clean up resources
    /// @return Status indicating success or failure
    /// @param now The control-plane time the declarations are withdrawn at
    [[nodiscard]] auto stop(TimePoint now) -> Status;

    /// Check if entity is running
    [[nodiscard]] auto is_running() const noexcept -> bool { return host_.is_running(); }

    /// Check if entity has reached Ready state (gPTP locked, VLAN registered)
    [[nodiscard]] auto is_ready() const noexcept -> bool { return host_.is_ready(); }

    /// Get current supervisor state as string
    [[nodiscard]] auto state_string() const -> std::string_view { return host_.state_string(); }

    /// What the entity's stream ports refused on the real-time data path, talker and listener
    /// (avb_entity_port_refusals.hpp). Any thread.
    [[nodiscard]] auto port_refusals() const noexcept -> PortRefusals { return port_refusals_of(talker_, &listener_); }

    /// Print current state of all state machines
    auto print_state() const -> void;

    /// The reactor cycle now being served began at the instant @p raw_now on
    /// the talker gate's clock, read by the loop when the reactor read its own
    /// (entity_reactor_clock): what a Listener Ready of this cycle is stamped
    /// with (TalkerGate::tell_time). Reactor thread.
    void tell_cycle_time(int64_t /*now_ns*/, TalkerGate::RawTimePoint const raw_now) noexcept { gate_.tell_time(raw_now); }
    void tell_cycle_time(sm::TimePoint /*now*/, TalkerGate::RawTimePoint const raw_now) noexcept { gate_.tell_time(raw_now); }

    /// The local real-time clock (nanoseconds since 1970-01-01 UTC) as the loop
    /// read it, told before start() (entity_reactor_clock does): the per-boot
    /// half of the MAAP seed (IEEE 1722-2025 B.3.6.1). Told none, the draw is
    /// seeded from the MAC address alone. Reactor thread.
    void tell_realtime(int64_t const realtime_ns) noexcept { realtime_told_ns_ = realtime_ns; }

    /// The longest the loop may wait at @p now_ns (the reactor's clock) and still
    /// send the next MAAP probe or announce on time, at most @p max_ms.
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, int64_t const now_ns) const noexcept -> int
    {
        return addresses_.poll_timeout_ms(max_ms, now_ns);
    }
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, sm::TimePoint const now) const noexcept -> int
    {
        return addresses_.poll_timeout_ms(max_ms, now);
    }

    /// The talker's addresses (MAAP or static), the talker stream, its transmit
    /// gate and the control plane, for a test (a MAAP handler it drives is wired
    /// through addresses().maap().wire_handler(handler, components(), talker())).
    [[nodiscard]] auto addresses() noexcept -> HostTalkerAddresses& { return addresses_; }
    [[nodiscard]] auto talker() noexcept -> TalkerStreams& { return talker_; }
    [[nodiscard]] auto gate() const noexcept -> TalkerGate const& { return gate_; }
    [[nodiscard]] auto host() noexcept -> AvbEntityHost& { return host_; }

    /// Handle link up event (call from external link monitor)
    /// @param time Current time point for state machine transition
    auto on_link_up(TimePoint time) -> void;

    /// Handle link down event (call from external link monitor)
    /// @param time Current time point for state machine transition
    auto on_link_down(TimePoint time) -> void;

    /// Handle gPTP announce received (called internally from gPTP handler)
    /// @param time Current time point for state machine transition
    /// @param has_grandmaster True if a gPTP grandmaster is present on the network
    auto on_gptp_announce(TimePoint time, bool has_grandmaster) -> void;

    /// Handle timeout in waiting states (call periodically)
    /// @param time Current time point for timeout evaluation
    auto on_timeout(TimePoint time) -> void;

    /// Process one audio packet period
    /// Called from PTP timer callback at packet rate (8000 Hz for 48 kHz audio)
    /// @param time Current PTP-synchronized time point for packet timestamping
    /// @p raw_now is the same wake on CLOCK_MONOTONIC_RAW (the transmit gate's
    /// grace clock), so the tick reads no clock: the media timer tells both.
    auto process_audio(TimePoint time, realtime::MonotonicRawClock::time_point raw_now) -> void;

    /// Batch-drain the AM824 RX socket, told the RX timer's wake on both clocks
    /// (@p wake_gptp stamps the frames, @p wake_raw is told to the port). Called
    /// from the tool's dedicated SCHED_FIFO RX timer when stream_rx_rt_timer is set; a
    /// no-op when the RX handler is on the reactor instead. Mirrors AvbEntityAudioIO.
    auto drain_stream_rx(realtime::GptpClock0::time_point const wake_gptp, net::RxTimePoint const wake_raw) -> size_t
    {
        return (rt_rx_handler_ != nullptr) ? listener_.drain_rx(wake_gptp, wake_raw) : 0;
    }

    /// The tool's RX timer did not start: the kept handler goes onto @p reactor,
    /// which drains RX as it does without stream_rx_rt_timer.
    void rx_to_reactor(net::MessageReactor& reactor)
    {
        if (rt_rx_handler_ != nullptr) {
            reactor.add(std::move(rt_rx_handler_));
        }
    }

    /// Set custom audio processing callback (in addition to biquad filter)
    /// @param callback Function called with interleaved N-channel samples for processing
    auto set_audio_callback(Am824AudioProcessCallback callback) -> void { audio_callback_ = std::move(callback); }

    /// Register a per-stream RX consumer (decoded floats + PTS, kit phase 2).
    /// Menu/selection: an index the model never declares stays inert.
    void set_consume(uint16_t stream_index, StreamConsumeFn fn) { listener_.set_consume(stream_index, std::move(fn)); }

    /// Reconfigure DSP filter parameters (applies to all per-channel biquad filters)
    /// @param freq_hz Filter center frequency in Hz
    /// @param gain_db Filter gain in dB (negative for cut, positive for boost)
    /// @param q Filter Q factor (bandwidth)
    auto configure_filter(double freq_hz, double gain_db, double q) -> void;

    /// Get access to NanoAVB components (for advanced use)
    [[nodiscard]] auto components() -> nanoavb::NanoAvbComponents& { return host_.components(); }
    [[nodiscard]] auto components() const -> nanoavb::NanoAvbComponents const& { return host_.components(); }

    /// Get access to network handlers (for advanced use)
    [[nodiscard]] auto net_handlers() -> nanoavb::NanoAvbNetHandlers* { return host_.net_handlers(); }

    // --- Logging (see AvbEntityHost) --------------------------------------------
    [[nodiscard]] auto ctl_log_channel() noexcept -> logging::LogChannelBase& { return host_.ctl_log_channel(); }
    [[nodiscard]] auto media_log_channel() noexcept -> logging::LogChannelBase& { return host_.media_log_channel(); }
    void set_log_verbosity(logging::LogLevel const v) noexcept { host_.set_log_verbosity(v); }

    /// Get the configuration
    [[nodiscard]] auto config() const noexcept -> AvbEntityAm824IOConfig const& { return config_; }

    /// Get the number of audio channels
    [[nodiscard]] auto channels() const noexcept -> size_t { return channels_; }

    /// The Talker Advertise this entity declares for its stream (make_talker_srp_info()).
    [[nodiscard]] auto talker_srp_info() const -> nanoavb::TalkerStreamSrpInfo { return make_talker_srp_info(); }

    /// Whether the talker stream transmits at the media wake told as @p now (TalkerGate::should_transmit):
    /// the media timer's own predicate. Any thread.
    [[nodiscard]] auto talker_should_transmit(TalkerGate::RawTimePoint const now) const noexcept -> bool
    {
        return gate_.should_transmit(0, now);
    }

  private:
    /// Attach this entity's stream-specific control-plane behavior to the host:
    /// single-stream MSRP advertise/withdraw + the ACMP talker connection log. The
    /// host owns the generic SM wiring + lifecycle.
    auto wire_stream_callbacks() -> void;

    /// Let go of the data plane start() built: the RX handler kept for an RX
    /// timer, the talker's and the listener's slots, then the port. What the
    /// next start() opens is then the whole of it, as on a first start.
    void close_streams() noexcept;

    // --- start(), one step after another ------------------------------------------
    [[nodiscard]] auto bring_up_control_plane(net::MessageReactor& reactor, TimePoint now) -> Status;
    [[nodiscard]] auto open_data_plane(net::MessageReactor& reactor) -> Status;
    [[nodiscard]] auto resolve_talker_stream() -> statusbar::tsn::StreamId;
    [[nodiscard]] auto open_stream_slots() -> Status;
    [[nodiscard]] auto am824_stream_spec() const noexcept -> StreamSpec;
    void open_stream_port();
    void attach_stream_rx(net::MessageReactor& reactor);
    void wire_data_plane_callbacks();
    void wire_talker_connections();
    [[nodiscard]] auto claim_addresses(net::MessageReactor& reactor, TimePoint now) -> Status;

    /// Declare the talker stream's MSRP Talker Advertise, once its address is
    /// its own (static, or a MAAP block defended).
    void advertise_talker_stream(TimePoint time);

    /// Build the MSRP talker reservation (TSpec) for our AM824 stream. The
    /// stream id / destination / VLAN are sourced from the ACMP-configured
    /// talker stream 0 so MSRP, ACMP, and the AVTP stream share one identity;
    /// the TSpec is derived from the 96 kHz AM824 framing.
    [[nodiscard]] auto make_talker_srp_info() const -> nanoavb::TalkerStreamSrpInfo;
    /// The ACMP-configured talker stream 0's ID (zero before ACMP has one): what a withdrawal names.
    [[nodiscard]] auto talker_stream_id() const noexcept -> nanoavb::StreamId;

    // Member order optimized to minimize struct padding
    // (config_ must precede components_ for initialization dependency)

    /// Configuration
    AvbEntityAm824IOConfig config_;

    /// Custom audio callback (optional)
    Am824AudioProcessCallback audio_callback_;

    /// The blob-backed descriptor handler the host serves the entity model
    /// through (patches the runtime ENTITY identity). Declared before host_
    /// (the host binds it).
    EntityIdentityDescriptorHandler handler_;

    /// The reusable AVB control plane: state machines + NanoAvbComponents + net
    /// handlers + lifecycle. This entity supplies only its single AM824 stream + DSP
    /// and attaches them via host_.components() + the typed hooks. Declared after
    /// handler_ (the host serves descriptors through it).
    AvbEntityHost host_;

    /// Number of audio channels (determined from descriptor blob at construction)
    size_t channels_{0};

    //
    // DSP Processing
    //

    /// Memory resource for DSP buffers below.
    std::pmr::memory_resource* mem_resource_{std::pmr::get_default_resource()};

    /// Biquad filters (one per channel)
    std::pmr::vector<dsp::BiQuad<float>> biquads_;

    /// Audio processing buffer (interleaved, channels_ samples per frame)
    std::pmr::vector<float> audio_buffer_;

    /// Per-channel sine oscillators (stream audio source). Each channel uses a
    /// distinct initial phase so no two channels are identical.
    std::pmr::vector<dsp::Oscillator<float>> oscillators_;

    //
    // Stream data plane (AVTP AM824)
    //

    /// gPTP-domain wake time published by process_audio (media-timer thread), read by
    /// the listener RX tally (reactor / RX-timer thread) as the "now" for the
    /// STREAM_INPUT LATE/EARLY classification. Declared before listener_ + talker_.
    std::atomic<int64_t> last_gptp_ns_{0};

    /// The shared RX path: owns the AM824 deserialize context, the IEEE 1722.1
    /// STREAM_INPUT health counters, and the borrowed RX socket. Counting-only here
    /// (sink=nullptr) -- this entity's process_audio generates its own tone independent
    /// of RX. Declared after config_ + host_ (components) + last_gptp_ns_.
    ListenerStreams listener_{config_.lock_tolerance_ns, host_.components(), last_gptp_ns_, nullptr};

    /// The port every stream frame goes through (backend config_.net_backend).
    /// Declared after listener_ only for layout; it is opened in start() before
    /// the talker and listener bind to it, and they never touch it after stop.
    StreamPort stream_port_{};

    /// The stream RX handler (it drains the entity's stream port). Without
    /// stream_rx_rt_timer start() moves it into the reactor; with it, it is kept
    /// HERE and drained by the tool's SCHED_FIFO RX timer via drain_stream_rx(),
    /// or handed to the reactor by rx_to_reactor() if that timer does not start.
    /// Base type so the concrete handler stays private to the .cpp.
    std::unique_ptr<net::Pollable> rt_rx_handler_{};

    /// Resolved stream destination MAC (from ACMP talker stream 0).
    ieee::Eui48 stream_dest_mac_{};

    //
    // Stream data plane TX (shared TalkerStreams + gate + media clock)
    //

    /// Media clock for TX presentation timestamps (r=1.0, gPTP-locked). Advanced once
    /// per media-timer wake in process_audio. Declared before talker_ (bound by ref).
    ptpclient::MediaClockGenerator media_clock_{};

    /// Shared TX path (96 kHz AM824 via TalkerStreamsConfig). Declared after config_/
    /// media_clock_/audio_buffer_/channels_/last_gptp_ns_/mem_resource_ (all bound by
    /// reference). TX packet count lives in the talker slot (talker_.slot_for(0)->tx_packets).
    TalkerStreams talker_{
        TalkerStreamsConfig{.sample_rate = SAMPLE_RATE, .vlan_id = config_.vlan_id, .stream_pcp = 3},
        media_clock_,
        last_gptp_ns_,
        mem_resource_};

    /// Per-stream transmit gate (MSRP Listener Ready / Ready Failed). Gating is
    /// disabled by default (gate_talker_on_listener=false) so TX stays always-on.
    /// After host_.
    TalkerGate gate_{config_.gate_talker_on_listener, host_.components()};

    /// The talker's destination address, from MAAP or static. After host_ and gate_.
    HostTalkerAddresses addresses_{host_, gate_};

    /// The local real-time clock last told (tell_realtime); unset when told none.
    std::optional<int64_t> realtime_told_ns_{};
};

}  // namespace statusbar::avb_entity
