#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AVB Entity Stereo I/O Module
/// Defines an AVB entity with one stereo 48 kHz input stream (listener)
/// and one stereo 48 kHz output stream (talker) using AM824 format.
/// Audio flows from listener through DSP biquad filters to talker.

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/avb_entity/avb_entity_host.hpp"
#include "statusbar/avb_entity/avb_entity_host_addresses.hpp"
#include "statusbar/avb_entity/avb_entity_listener_streams.hpp"
#include "statusbar/avb_entity/avb_entity_presentation_queue.hpp"
#include "statusbar/avb_entity/avb_entity_talker_gate.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/avtp/avtp_am824_stream_input.hpp"
#include "statusbar/dsp/dsp.hpp"
#include "statusbar/gptp/gptp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_message_pipe.hpp"
#include "statusbar/itc/itc_telemetry_counter.hpp"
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

/// Configuration for AVB Stereo I/O Entity
struct AvbEntityStereoIOConfig
{
    /// Entity ID (EUI-64) - unique identifier for this entity
    ieee::Eui64 entity_id{};

    /// Entity Model ID (EUI-64) - identifies the entity model/class
    ieee::Eui64 entity_model_id{};

    /// Network interface name (e.g., "en0" on macOS, "eth0" on Linux)
    std::string interface_name{"en0"};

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
    double filter_gain_db{-12.0};

    /// DSP filter Q factor
    double filter_q{2.0};

    /// Entity name (displayed in ATDECC controllers)
    std::string entity_name{"AVB Stereo IO"};

    /// Firmware version string
    std::string firmware_version{"1.0.0"};

    /// Gate transmit on an admitted downstream (MSRP Listener Ready / Ready Failed).
    /// See AvbEntityAudioIOConfig::gate_talker_on_listener. Default true.
    bool gate_talker_on_listener{true};

    /// MEDIA_LOCKED detector tolerance in ns for the STREAM_INPUT health counters.
    uint32_t lock_tolerance_ns{5'000};

    /// Drain the AM824 stream RX on a dedicated SCHED_FIFO timer (its own isolated
    /// core) instead of the shared reactor -- see AvbEntityAudioIOConfig::stream_rx_rt_timer.
    bool stream_rx_rt_timer{true};     ///< on by default: see AvbEntityAudioIOConfig::stream_rx_rt_timer
    int stream_rx_cpu_affinity{2};     ///< isolated core for the RX timer (media timer = 3)
    uint32_t stream_rx_period_us{50};  ///< RX drain tick
};

/// Audio processing callback type
/// Called with interleaved stereo samples (left, right, left, right, ...)
/// @param samples Input/output sample buffer (modified in place)
/// @param sample_count Number of stereo sample pairs
using AudioProcessCallback = statusbar::sg14::inplace_function<void(std::span<float> samples, size_t sample_count), 64>;

/// AVB Entity with stereo input/output streams and DSP processing
///
/// This class implements an AVB entity that:
/// - Receives audio via one stereo 48 kHz AM824 listener stream
/// - Processes audio through configurable DSP biquad filters
/// - Transmits processed audio via one stereo 48 kHz AM824 talker stream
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
///   AvbEntityStereoIOConfig config{
///       .entity_id = ieee::Eui64{0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07},
///       .entity_model_id = ieee::Eui64{0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77},
///       .interface_name = "en0",
///       .filter_gain_db = -12.0  // 12 dB cut at 1 kHz
///   };
///
///   AvbEntityStereoIO entity{config};
///
///   // Create reactor and PTP bridge externally
///   net::MessageReactor reactor{shutdown_flag, net::monotonic_ns};
///   auto bridge_result = ptpclient::setup_ptp_bridge(...);
///
///   // Start the entity
///   entity.start(reactor, *bridge_result);
///
///   // Run reactor loop
///   while (!shutdown) {
///       reactor.poll(100);
///   }
///
///   entity.stop(statusbar::net::read_told_time());
/// @endcode
class AvbEntityStereoIO
{
  public:
    using TimePoint = sm::TimePoint;

    /// Stream format constants
    static constexpr uint32_t SAMPLE_RATE = 48000;
    static constexpr size_t CHANNELS = 2;
    static constexpr size_t SAMPLES_PER_PACKET = 6;
    /// AVTP presentation-time offset ahead of the gPTP clock (1 ms).
    static constexpr uint64_t PRESENTATION_OFFSET_NS = 1'000'000;

    /// One received packet of interleaved stereo audio, queued for loopback playout.
    /// POD (trivially copyable) so the lock-free itc pipe carries it by value; its gPTP
    /// presentation time is the pipe's per-entry activation time, not a field here.
    struct LoopbackBlock
    {
        std::array<float, SAMPLES_PER_PACKET * CHANNELS> samples{};
    };

    /// Presentation-time compensation buffer for the RX->TX loopback: an itc SPSC
    /// Timestamped pipe. The RX thread publishes each decoded block at its gPTP
    /// presentation time; the media-timer thread pops only blocks whose presentation
    /// time has elapsed (try_consume_due), so the pipe reclocks the source stream onto
    /// the local media clock -- no FIFO, no cross-thread lock. Capacity spans the
    /// presentation window (~2 ms @ 125 us = 16 packets; 32 gives headroom).
    static constexpr size_t LOOPBACK_PIPE_CAPACITY = 32;
    using LoopbackPipe = PresentationQueue<LoopbackBlock, LOOPBACK_PIPE_CAPACITY>;

    /// Construct entity with configuration
    /// @param config Entity configuration including network, stream, and DSP settings
    explicit AvbEntityStereoIO(AvbEntityStereoIOConfig config);

    /// Destructor - stops entity if running
    ~AvbEntityStereoIO();

    // Non-copyable, non-movable (due to internal state machine references)
    AvbEntityStereoIO(AvbEntityStereoIO const&) = delete;
    auto operator=(AvbEntityStereoIO const&) -> AvbEntityStereoIO& = delete;
    AvbEntityStereoIO(AvbEntityStereoIO&&) = delete;
    auto operator=(AvbEntityStereoIO&&) -> AvbEntityStereoIO& = delete;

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
    [[nodiscard]] auto port_refusals() const noexcept -> PortRefusals { return port_refusals_of(talker_, listener_.get()); }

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

    /// Process one audio packet period on the media-timer (SCHED_FIFO) thread: pop the
    /// loopback blocks now due (their gPTP presentation time has elapsed) from the
    /// compensation pipe, run each through the DSP biquads, and transmit via TalkerStreams
    /// (gated). @p time is the media-timer wake (gPTP).
    /// @p raw_now is the same wake on CLOCK_MONOTONIC_RAW (the transmit gate's
    /// grace clock), so the tick reads no clock: the media timer tells both.
    auto process_audio(TimePoint time, realtime::MonotonicRawClock::time_point raw_now) -> void;

    /// Batch-drain the AM824 RX socket, decoding + publishing each block to the loopback
    /// pipe, told the RX timer's wake on both clocks (@p wake_gptp stamps the blocks,
    /// @p wake_raw is told to the port). Called from the tool's dedicated SCHED_FIFO RX
    /// timer when stream_rx_rt_timer is set; a no-op when RX is on the reactor instead.
    auto drain_stream_rx(realtime::GptpClock0::time_point const wake_gptp, net::RxTimePoint const wake_raw) -> size_t
    {
        return ((rt_rx_handler_ != nullptr) && (listener_ != nullptr)) ? listener_->drain_rx(wake_gptp, wake_raw) : 0;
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
    /// @param callback Function called with interleaved stereo samples for processing
    auto set_audio_callback(AudioProcessCallback callback) -> void { audio_callback_ = std::move(callback); }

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
    [[nodiscard]] auto config() const noexcept -> AvbEntityStereoIOConfig const& { return config_; }

    /// Reconfigure DSP filter parameters
    /// @param freq_hz Filter center frequency in Hz
    /// @param gain_db Filter gain in dB (negative for cut, positive for boost)
    /// @param q Filter Q factor (bandwidth)
    auto configure_filter(double freq_hz, double gain_db, double q) -> void;

    /// The Talker Advertise this entity declares for its stream (make_talker_srp_info()).
    [[nodiscard]] auto talker_srp_info() const -> nanoavb::TalkerStreamSrpInfo { return make_talker_srp_info(); }

    /// Whether the talker stream transmits at the media wake told as @p now (TalkerGate::should_transmit):
    /// the media timer's own predicate. Any thread.
    [[nodiscard]] auto talker_should_transmit(TalkerGate::RawTimePoint const now) const noexcept -> bool
    {
        return gate_.should_transmit(0, now);
    }

  private:
    /// Create the entity model with stereo I/O descriptors (hand-built in code -- the
    /// canonical STATIC example; no AEM blob needed).
    [[nodiscard]] auto create_entity_model() const -> nanoavb::EntityModel;
    /// The configuration, the AVB interface and the stream each way, added to @p model.
    static void add_descriptors(nanoavb::EntityModel& model);

    /// Let go of the data plane start() built: the RX handler kept for an RX
    /// timer, the talker's and the listener's slots, then the port. What the
    /// next start() opens is then the whole of it, as on a first start.
    void close_streams() noexcept;

    /// Attach this entity's stream-specific control-plane behavior to the host:
    /// the single-stream MSRP advertise/withdraw + the ACMP talker connection log.
    /// The host owns the generic SM wiring + lifecycle.
    auto wire_stream_callbacks() -> void;

    // --- start(), one step after another ------------------------------------------
    [[nodiscard]] auto bring_up_control_plane(net::MessageReactor& reactor, TimePoint now) -> Status;
    [[nodiscard]] auto open_data_plane(net::MessageReactor& reactor) -> Status;
    [[nodiscard]] auto resolve_talker_stream() -> statusbar::tsn::StreamId;
    [[nodiscard]] static auto am824_stream_spec() noexcept -> StreamSpec;
    [[nodiscard]] auto open_talker_slot() -> Status;
    [[nodiscard]] auto open_listener_slot() -> Status;
    /// One channel of a received packet into the loopback block; the last channel publishes it.
    void consume_rx(uint8_t ch, std::span<float const> samples, uint64_t pts);
    void open_stream_port();
    void attach_stream_rx(net::MessageReactor& reactor);
    void wire_data_plane_callbacks();
    void wire_talker_connections();
    [[nodiscard]] auto claim_addresses(net::MessageReactor& reactor, TimePoint now) -> Status;

    /// Declare the talker stream's MSRP Talker Advertise, once its address is
    /// its own (static, or a MAAP block defended).
    void advertise_talker_stream(TimePoint time);

    /// Build the MSRP talker reservation (TSpec) for our stereo AM824 stream,
    /// sourcing stream id / destination / VLAN from the ACMP-configured talker
    /// stream 0 so MSRP, ACMP, and the AVTP stream share one identity.
    [[nodiscard]] auto make_talker_srp_info() const -> nanoavb::TalkerStreamSrpInfo;
    /// The ACMP-configured talker stream 0's ID (zero before ACMP has one): what a withdrawal names.
    [[nodiscard]] auto talker_stream_id() const noexcept -> nanoavb::StreamId;

    // --- Members (declaration order carries init dependencies) ------------------
    /// Configuration (declared first: host_ + talker_ read it).
    AvbEntityStereoIOConfig config_;

    /// Custom audio callback (optional; runs after the biquads in process_audio).
    AudioProcessCallback audio_callback_;

    /// The reusable AVB control plane (SMs + NanoAvbComponents + net handlers +
    /// lifecycle). Declared after config_ (the model is built from config_).
    AvbEntityHost host_;

    /// Channel count (fixed stereo) + DSP memory resource; declared before the buffer
    /// and TalkerStreams that reference them.
    size_t channels_{CHANNELS};
    std::pmr::memory_resource* mem_resource_{std::pmr::get_default_resource()};

    /// Interleaved stereo TX scratch (TalkerStreams reads it in transmit_am824). Sized
    /// SAMPLES_PER_PACKET*CHANNELS in the constructor.
    std::pmr::vector<float> audio_buffer_{mem_resource_};

    /// gPTP wake time published by process_audio; read by the RX tally for LATE/EARLY.
    std::atomic<int64_t> last_gptp_ns_{0};

    /// Media clock for TX presentation timestamps (r=1.0, gPTP-locked -- stereo has no
    /// separate GPS media clock). Advanced once per media-timer wake.
    ptpclient::MediaClockGenerator media_clock_{};

    /// Shared TX path (48 kHz via TalkerStreamsConfig). Declared after config_/
    /// media_clock_/audio_buffer_/channels_/last_gptp_ns_/mem_resource_.
    TalkerStreams talker_{
        TalkerStreamsConfig{.sample_rate = SAMPLE_RATE, .vlan_id = config_.vlan_id, .stream_pcp = 3},
        media_clock_,
        last_gptp_ns_,
        mem_resource_};

    /// Per-stream transmit gate (MSRP Listener Ready / Ready Failed). After host_.
    TalkerGate gate_{config_.gate_talker_on_listener, host_.components()};

    /// The AM824 listener RX path (shared ListenerStreams: socket, deserialize,
    /// STREAM_INPUT health counters, MSRP listener attach). Allocated in start()
    /// (binds host_.components(), which outlives it).
    std::unique_ptr<ListenerStreams> listener_{};

    /// The port every stream frame goes through (backend config_.net_backend),
    /// opened in start() before the talker and listener bind to it.
    StreamPort stream_port_{};

    /// RX-thread scratch: the loopback block being assembled from the per-channel
    /// consume callbacks; published to the pipe on the last channel of each packet.
    LoopbackBlock rx_block_{};

    /// Presentation-time compensation buffer (RX producer -> media-timer consumer).
    LoopbackPipe loopback_pipe_{};

    /// The stream RX socket handler. Default: moved into the reactor by start(). With
    /// stream_rx_rt_timer set it is kept HERE + drained by the tool's RX timer via
    /// drain_stream_rx(). Base type so the concrete handler stays private to the .cpp.
    std::unique_ptr<net::Pollable> rt_rx_handler_{};

    /// Resolved stream destination MAC (from ACMP talker stream 0).
    ieee::Eui48 stream_dest_mac_{};

    // --- DSP -------------------------------------------------------------------
    dsp::BiQuad<float> biquad_left_{};
    dsp::BiQuad<float> biquad_right_{};

    /// The talker's destination address, from MAAP or static. After host_ and gate_.
    HostTalkerAddresses addresses_{host_, gate_};

    /// The local real-time clock last told (tell_realtime); unset when told none.
    std::optional<int64_t> realtime_told_ns_{};
};

}  // namespace statusbar::avb_entity
