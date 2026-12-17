#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_am824_aaf_bridge.hpp
/// @brief AvbEntityAm824AafBridge — an entity that sends each AM824 input's audio out on an AAF
/// output and each AAF input's out on an AM824 output, eight channels a stream, with a CRF output
/// that carries its media clock.
///
/// The model says which routes there are. The AM824 inputs and the AAF outputs are taken in the
/// order of their stream indices, the first to the first; so are the AAF inputs and the AM824
/// outputs. A model has as many outputs of the one format as inputs of the other, one at least:
///   - examples/am824-aaf-bridge.json (dual.json's streams), 96 kHz: an input and an output of each;
///   - examples/am824-to-aaf-48k.json, 48 kHz: two AM824 inputs to two AAF outputs, sixteen channels,
///     and no way back.
/// Its clock domain has the sources:
///   - the local clock: the entity is the media clock master;
///   - an AM824 input: the media clock follows that talker's (AvbEntityKit::is_am824_clock_source());
///   - the CRF input: the media clock follows that CRF stream (AvbEntityKit::crf_clock_source_index()).
/// A controller picks one with SET_CLOCK_SOURCE; the kit saves it. The CRF output follows whichever
/// is in force, so the devices locked to it follow the entity's source in turn.
///
/// Each route is a BridgeLane: the listener's samples of each packet gathered, queued at their
/// presentation time, and handed to the talker a media tick at a time. An AAF input of fewer than
/// eight channels fills the first of the AM824 output's; the others are silent. An input on another
/// media clock than the entity's fills or drains its lane, and the lane counts those slips: two AM824
/// talkers on two clocks cannot both be followed.
///
/// The control plane, the stream paths, the clock sources and their saving are AvbEntityKit's; this
/// class is the model check, the lanes and process_audio().

#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_bridge_lane.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_kit.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <list>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace statusbar::avb_entity {

class AvbEntityAm824AafBridge
{
  public:
    using TimePoint = sm::TimePoint;

    static constexpr uint32_t CLASS_A_PACKETS_PER_SEC = 8000;
    /// The channels of each output, and the most an input carries.
    static constexpr size_t CHANNELS = BridgeLane::CHANNELS;

    /// The most routes a model may have.
    static constexpr size_t MAX_ROUTES = 4;
    /// Streams' index of a stream the model does not have.
    static constexpr uint16_t NO_STREAM = 0xFFFF;

    /// One input's way to the output that sends its audio in the other format, by stream index. Each
    /// may have a redundant copy on the other AVB interface (Milan v1.3 8.2), the secondary of its
    /// pair: an output's sends the same audio, an input's AVTPDUs are rendered through the primary's
    /// (ListenerStreams::link_pair).
    struct Route
    {
        StreamKind from;  ///< am824 (to an AAF output) or aaf (to an AM824 output)
        uint16_t input;
        uint16_t output;
        std::optional<uint16_t> input_secondary{};
        std::optional<uint16_t> output_secondary{};
    };
    using Routes = sg14::inplace_vector<Route, MAX_ROUTES>;

    /// The stream indices of the first route from each format, NO_STREAM where the model has none,
    /// and the CRF input. routes() has them all.
    struct Streams
    {
        uint16_t am824_in{NO_STREAM};
        uint16_t aaf_in{NO_STREAM};
        std::optional<uint16_t> crf_in{};
        uint16_t am824_out{NO_STREAM};
        uint16_t aaf_out{NO_STREAM};
        std::optional<uint16_t> am824_out_secondary{};
        std::optional<uint16_t> aaf_out_secondary{};
        std::optional<uint16_t> am824_in_secondary{};
        std::optional<uint16_t> aaf_in_secondary{};
        /// The CRF input's secondary: its timestamps feed the primary's recovery, its clock source
        /// is the primary's (AvbEntityKit::is_crf_clock_source()).
        std::optional<uint16_t> crf_in_secondary{};
    };

    /// An entity of the model in @p config's descriptor blob. Fails for a blob that does not parse,
    /// for a model whose AAF outputs are not as many as its AM824 inputs or whose AM824 outputs are
    /// not as many as its AAF inputs, that has no audio input or more than MAX_ROUTES, or whose audio
    /// streams do not all run at one rate a lane can carry (a whole number of samples a packet,
    /// BridgeLane::MAX_BLOCK_FRAMES at most), its outputs with CHANNELS channels. A stream, input or
    /// output, may be a redundant pair instead (the two naming each other, IEEE 1722.1-2021 Table
    /// 7-8), counted as one; its primary is the one on AVB_INTERFACE 0.
    [[nodiscard]] static auto create(AvbEntityAudioIOConfig config, std::pmr::memory_resource* memory_resource = nullptr)
        -> StatusValue<std::unique_ptr<AvbEntityAm824AafBridge>>;

    AvbEntityAm824AafBridge(AvbEntityAm824AafBridge const&) = delete;
    auto operator=(AvbEntityAm824AafBridge const&) -> AvbEntityAm824AafBridge& = delete;
    AvbEntityAm824AafBridge(AvbEntityAm824AafBridge&&) = delete;
    auto operator=(AvbEntityAm824AafBridge&&) -> AvbEntityAm824AafBridge& = delete;

    /// create() only.
    class CreateKey
    {
        friend class AvbEntityAm824AafBridge;
        CreateKey() = default;
    };

    AvbEntityAm824AafBridge(
        CreateKey,
        AvbEntityAudioIOConfig config,
        EntityIdentityDescriptorHandler handler,
        StreamSpecs talker_specs,
        StreamSpecs listener_specs,
        Routes routes,
        Streams streams,
        uint32_t sample_rate,
        uint16_t initial_clock_source,
        std::optional<uint16_t> crf_clock_source_index,
        std::pmr::memory_resource* memory_resource);
    ~AvbEntityAm824AafBridge();

    [[nodiscard]] auto start(net::MessageReactor& reactor, TimePoint now) -> Status;
    [[nodiscard]] auto stop(TimePoint now) -> Status { return kit_.stop(now); }
    [[nodiscard]] auto is_running() const noexcept -> bool { return kit_.host().is_running(); }

    [[nodiscard]] auto poll_timeout_ms(int const max_ms, int64_t const now_ns) const noexcept -> int
    {
        return kit_.poll_timeout_ms(max_ms, now_ns);
    }
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, sm::TimePoint const now) const noexcept -> int
    {
        return kit_.poll_timeout_ms(max_ms, now);
    }
    void end_cycle(int64_t const now_ns) { kit_.end_cycle(now_ns); }
    void end_cycle(sm::TimePoint const now) { kit_.end_cycle(now); }
    void tell_cycle_time(int64_t const now_ns, AvbEntityKit::RawTimePoint const raw_now) noexcept
    {
        kit_.tell_cycle_time(now_ns, raw_now);
    }
    void tell_cycle_time(sm::TimePoint const now, AvbEntityKit::RawTimePoint const raw_now) noexcept
    {
        kit_.tell_cycle_time(now, raw_now);
    }
    void tell_realtime(int64_t const realtime_ns) noexcept { kit_.tell_realtime(realtime_ns); }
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

    /// The media tick (SCHED_FIFO media thread): for each packet of the wake, the media clock
    /// advanced at the rate of the clock source in force, each lane's frames pulled, and each
    /// output sent: the audio from its route's input, CRF from the clock.
    auto process_audio(TimePoint time, realtime::MonotonicRawClock::time_point raw_now) -> void;
    /// How far past its scheduled time the media tick about to be served began: told by the runner
    /// before process_audio() where the media timer keeps a timing contract. Media thread.
    void on_tick_lateness(realtime::Nanoseconds const lateness) noexcept { kit_.tell_tick_lateness(lateness); }

    /// The stream inputs drained by the tool's SCHED_FIFO RX timer (config.stream_rx_rt_timer), told
    /// its wake on both clocks: the frames drained. RX timer thread.
    auto drain_stream_rx(realtime::GptpClock0::time_point const wake_gptp, net::RxTimePoint const wake_raw) -> size_t
    {
        return kit_.drain_stream_rx(wake_gptp, wake_raw);
    }
    /// The stream inputs back on @p reactor, for a tool whose RX timer did not start. Reactor thread.
    void rx_to_reactor(net::MessageReactor& reactor) { kit_.rx_to_reactor(reactor); }

    [[nodiscard]] auto streams() const noexcept -> Streams const& { return streams_; }
    /// Every route of the model, those from its AM824 inputs first.
    [[nodiscard]] auto routes() const noexcept -> Routes const& { return routes_; }
    /// The rate every audio stream of the model runs at.
    [[nodiscard]] auto sample_rate() const noexcept -> uint32_t { return sample_rate_; }
    /// The lane of route @p i of routes(), with its slip counters; nullptr past the last. Any thread.
    [[nodiscard]] auto lane(size_t i) const noexcept -> BridgeLane const*;
    /// The frames handed to route @p i's output at the last tick, interleaved; none past the last
    /// route. Media thread.
    [[nodiscard]] auto out_frames(size_t i) const noexcept -> std::span<float const>;
    /// The frames handed to the first AAF and to the first AM824 output at the last tick, interleaved.
    /// Media thread.
    [[nodiscard]] auto aaf_out_frames() const noexcept -> std::span<float const>
    {
        return out_frames(first_route(StreamKind::am824));
    }
    [[nodiscard]] auto am824_out_frames() const noexcept -> std::span<float const>
    {
        return out_frames(first_route(StreamKind::aaf));
    }

    /// The rate the last tick ran the media clock at (AvbEntityKit::media_rate()): 1.0 under the
    /// local clock, the recovered rate under an input's clock source. Media thread.
    [[nodiscard]] auto last_media_rate() const noexcept -> double { return media_clock_.ratio(); }

    [[nodiscard]] auto kit() noexcept -> AvbEntityKit& { return kit_; }
    [[nodiscard]] auto components() -> nanoavb::NanoAvbComponents& { return kit_.host().components(); }
    [[nodiscard]] auto components() const -> nanoavb::NanoAvbComponents const& { return kit_.host().components(); }
    [[nodiscard]] auto net_handlers() -> nanoavb::NanoAvbNetHandlers* { return kit_.host().net_handlers(); }
    [[nodiscard]] auto ctl_log_channel() noexcept -> logging::LogChannelBase& { return kit_.host().ctl_log_channel(); }
    [[nodiscard]] auto media_log_channel() noexcept -> logging::LogChannelBase& { return kit_.host().media_log_channel(); }
    void set_log_verbosity(logging::LogLevel const v) noexcept { kit_.host().set_log_verbosity(v); }
    [[nodiscard]] auto config() const noexcept -> AvbEntityAudioIOConfig const& { return config_; }

    [[nodiscard]] auto tx_pcap_ready_to_write() const noexcept -> bool { return kit_.talker().tx_pcap_ready_to_write(); }
    [[nodiscard]] auto flush_tx_pcap() -> Status { return kit_.talker().flush_tx_pcap(); }
    [[nodiscard]] auto tx_pcap_frame_count() const noexcept -> size_t { return kit_.talker().tx_pcap_frame_count(); }

  private:
    /// One packet's tick at gPTP time @p wake_ns.
    void tick(realtime::GptpClock0::time_point wake, realtime::MonotonicRawClock::time_point raw_now);
    /// The last_frames_ of each lane due by @p wake_ns into its output's buffer.
    void pull_lanes(realtime::GptpClock0::time_point wake);
    /// Each output of the tick @p tick of @p frames frames sent, if its gate is open.
    void transmit(ptpclient::MediaClockGenerator::Emit const& tick, size_t frames, realtime::MonotonicRawClock::time_point raw_now);
    /// The audio stream output @p index sends this tick: its route's, the secondary of a pair the same
    /// as its primary; none for an output of no route (CRF).
    [[nodiscard]] auto audio_for(uint16_t index) const noexcept -> std::span<float const>;
    /// The listener's channels of each route's input to its lane. Constructor.
    void connect_lanes();
    /// The index in routes() of the first route from a @p from input; their number when there is none.
    [[nodiscard]] auto first_route(StreamKind from) const noexcept -> size_t;

    /// A route's lane, and the interleaved frames of a tick for its output.
    struct RouteLane
    {
        RouteLane(Route const& of, uint32_t samples_per_packet, std::pmr::memory_resource* memory);
        Route route;
        BridgeLane lane;
        std::pmr::vector<float> out;  ///< a packet and one more (gPTP pacing)
    };

    AvbEntityAudioIOConfig config_;
    Routes routes_;
    Streams streams_;
    uint32_t sample_rate_;
    uint32_t samples_per_packet_{sample_rate_ / CLASS_A_PACKETS_PER_SEC};
    std::pmr::memory_resource* mem_resource_;

    /// One per route, in routes()'s order: made in the constructor, its members not moved after.
    std::pmr::list<RouteLane> lanes_;
    size_t last_frames_{0};

    /// Declared before kit_, which binds them.
    ptpclient::MediaClockGenerator media_clock_;
    EntityIdentityDescriptorHandler handler_;
    AvbEntityKit kit_;
};

}  // namespace statusbar::avb_entity
