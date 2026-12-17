#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_kit.hpp
/// @brief AvbEntityKit — the Entity Construction Kit facade (refactor phase D).
///
/// One collaborator that owns everything a blob-driven AVB entity needs
/// besides its audio: the control-plane host, the spec-shaped talker and
/// listener stream paths, the per-stream transmit gate, MAAP address
/// acquisition, CRF-input media-clock slaving, and the symbol-bound CONTROL
/// registry — plus all the wiring between them (ACMP connection callbacks,
/// MSRP advertise/withdraw, AEM GET_COUNTERS / GET_STREAM_INFO fills, the
/// stream-lifecycle storage-handler hooks, persisted listener bindings).
///
/// AvbEntityToneGenerator and AvbEntityAudioIO each carried a line-for-line
/// copy of this wiring; an entity built on the kit keeps only what is
/// genuinely its own: config parsing/validation, the DSP source, the media
/// clock, and process_audio(). The entity supplies the media clock and the
/// media-thread gPTP atomic (the kit's talker binds both) and forwards its
/// public control-plane surface here.
///
/// Threading: construction + start()/stop() + on_*() run on the main/reactor
/// side; talker_should_transmit() / media_rate() / drain_stream_rx() are the
/// media-thread (RT) calls; the CONTROL/lifecycle callbacks fire on the
/// reactor thread (see each hook).

#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_audio_mappings_file.hpp"
#include "statusbar/avb_entity/avb_entity_clock_sources.hpp"
#include "statusbar/avb_entity/avb_entity_control_values_file.hpp"
#include "statusbar/avb_entity/avb_entity_crf_clock_recovery.hpp"
#include "statusbar/avb_entity/avb_entity_entity_counters.hpp"
#include "statusbar/avb_entity/avb_entity_entity_name_file.hpp"
#include "statusbar/avb_entity/avb_entity_host.hpp"
#include "statusbar/avb_entity/avb_entity_host_sensors.hpp"
#include "statusbar/avb_entity/avb_entity_identify_led_chosen.hpp"
#include "statusbar/avb_entity/avb_entity_listener_streams.hpp"
#include "statusbar/avb_entity/avb_entity_listener_vlan.hpp"
#include "statusbar/avb_entity/avb_entity_maap.hpp"
#include "statusbar/avb_entity/avb_entity_max_transit_times_file.hpp"
#include "statusbar/avb_entity/avb_entity_milan_settings_file.hpp"
#include "statusbar/avb_entity/avb_entity_reactor_time.hpp"
#include "statusbar/avb_entity/avb_entity_required.hpp"
#include "statusbar/avb_entity/avb_entity_sampling_rates_file.hpp"
#include "statusbar/avb_entity/avb_entity_save_pacer.hpp"
#include "statusbar/avb_entity/avb_entity_state_dir.hpp"
#include "statusbar/avb_entity/avb_entity_stream_counters.hpp"
#include "statusbar/avb_entity/avb_entity_stream_formats_file.hpp"
#include "statusbar/avb_entity/avb_entity_stream_info.hpp"
#include "statusbar/avb_entity/avb_entity_stream_port.hpp"
#include "statusbar/avb_entity/avb_entity_stream_rx_sink.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_talker_advertises.hpp"
#include "statusbar/avb_entity/avb_entity_talker_gate.hpp"
#include "statusbar/avb_entity/avb_entity_talker_latency.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/avb_entity/avb_entity_talker_transit_times.hpp"
#include "statusbar/avb_entity/avb_entity_user_names_file.hpp"
#include "statusbar/avb_entity/avb_entity_wake_time.hpp"
#include "statusbar/nanoavb/nanoavb_aem_descriptor_storage_handler.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/net/net_ethernet_port.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bitset>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <list>
#include <memory>
#include <memory_resource>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace statusbar::avb_entity {

// The control-plane collaborators the kit hands its stream tables to are sized
// in nanoavb/atdecc/srp; each must hold MAX_ENTITY_STREAMS per direction.
static_assert(
    nanoavb::NanoAvbMilanAcmpTalker::MAX_STREAMS >= MAX_ENTITY_STREAMS &&
        nanoavb::NanoAvbMilanAcmpListener::MAX_STREAMS >= MAX_ENTITY_STREAMS,
    "Milan ACMP talker/listener: one entry per STREAM_OUTPUT/STREAM_INPUT");
static_assert(MAX_ENTITY_CRF_STREAMS == AvbEntityHost::MAX_CLOCK_DOMAINS, "one CRF input and one CRF output per CLOCK_DOMAIN");
static_assert(
    nanoavb::NanoAvbAcmpListener::MAX_FAST_CONNECT_GOALS >= MAX_ENTITY_STREAMS,
    "fast-connect goals and persisted listener bindings: one per STREAM_INPUT");
static_assert(
    srp::msrp::DefaultMsrpLimits::max_talker_advertise >= 2 * MAX_ENTITY_STREAMS &&
        srp::msrp::DefaultMsrpLimits::max_listeners >= 2 * MAX_ENTITY_STREAMS &&
        srp::msrp::DefaultMsrpLimits::max_talker_failed >= MAX_ENTITY_STREAMS,
    "MSRP tables (nanoavb::entity_msrp_config): room for our own declarations plus the bound peers', per direction, "
    "beside other stations' propagated advertises");

class AvbEntityKit
{
  public:
    using TimePoint = sm::TimePoint;

    /// A bound control's value-changed handler (kit phase 4): receives the
    /// SET_CONTROL current-values payload (size-validated for linear types).
    /// Return AEM_STATUS_SUCCESS to accept (the built-in stores + notifies),
    /// any other AEM_STATUS_* to reject. Reactor thread.
    using ControlChangedFn = sg14::inplace_function<uint8_t(std::span<uint8_t const> value), 64>;

    /// @p handler serves the blob's descriptors and carries the built-ins the
    /// kit's lifecycle/CONTROL hooks dispatch from. It, @p media_clock and
    /// @p last_gptp_ns are the OWNING ENTITY's — the kit binds all three, so
    /// they must outlive the kit (declare them before it).
    /// @p audio_sink receives accepted listener stream audio (nullptr = none).
    AvbEntityKit(
        AvbEntityAudioIOConfig const& config,
        nanoavb::DescriptorStorageHandler& handler,
        StreamSpecs talker_specs,
        StreamSpecs listener_specs,
        uint32_t sample_rate,
        uint16_t initial_clock_source,
        std::optional<uint16_t> crf_clock_source_index,
        ptpclient::MediaClockGenerator& media_clock,
        std::atomic<int64_t>& last_gptp_ns,
        StreamRxAudioSink* audio_sink,
        std::pmr::memory_resource* memory_resource);

    AvbEntityKit(AvbEntityKit const&) = delete;
    auto operator=(AvbEntityKit const&) -> AvbEntityKit& = delete;
    AvbEntityKit(AvbEntityKit&&) = delete;
    auto operator=(AvbEntityKit&&) -> AvbEntityKit& = delete;
    ~AvbEntityKit() = default;

    /// What a kit is made from, each named where the kit is made (`AvbEntityKit::Params{.config =
    /// ..., ...}`). Every member has to be given: one left out does not compile.
    struct Params
    {
        /// The entity's configuration. The owning entity's: the kit binds it, so it outlives the kit.
        AvbEntityAudioIOConfig const& config;
        /// Serves the blob's descriptors and carries the built-ins the kit's lifecycle/CONTROL hooks
        /// dispatch from. The owning entity's: the kit binds it, so it outlives the kit.
        nanoavb::DescriptorStorageHandler& handler;
        /// The stream outputs, in descriptor order.
        Required<StreamSpecs> talker_specs;
        /// The stream inputs, in descriptor order.
        Required<StreamSpecs> listener_specs;
        /// The media clock's nominal sample rate in Hz.
        Required<uint32_t> sample_rate;
        /// The CLOCK_DOMAIN's clock source index at start.
        Required<uint16_t> initial_clock_source;
        /// The clock source index that follows a CRF input; none where the model has no such source.
        Required<std::optional<uint16_t>> crf_clock_source_index;
        /// The entity's media clock. The owning entity's: the kit binds it, so it outlives the kit.
        ptpclient::MediaClockGenerator& media_clock;
        /// Receives accepted listener stream audio; nullptr = none.
        Required<StreamRxAudioSink*> audio_sink;
        /// What the kit's tables are held in.
        Required<std::pmr::memory_resource*> memory_resource;
    };

    /// A kit of @p params, for an entity that tells the kit each wake's gPTP time
    /// (tell_gptp_wake()): the constructor above takes a count of it instead.
    explicit AvbEntityKit(Params const& params)
        : AvbEntityKit(
              params.config,
              params.handler,
              params.talker_specs.value,
              params.listener_specs.value,
              params.sample_rate.value,
              params.initial_clock_source.value,
              params.crf_clock_source_index.value,
              params.media_clock,
              WakeTime<MediaGptpClock>::never_stored(),
              params.audio_sink.value,
              params.memory_resource.value)
    {}

    /// The media thread, first thing in each wake, before media_rate() and before anything is sent
    /// or drained in it: the wake's instant of the gPTP time the media clock runs on. The kit, its
    /// talker and its listener take it as their "now" until the next wake (the rate followed, the
    /// stamp of a captured frame, the reactor path's stream input counts). A kit made with the
    /// constructor that takes a count reads that count until this is first called.
    void tell_gptp_wake(MediaGptpClock::time_point const wake) noexcept
    {
        media_gptp_ns_.tell(wake);
        talker_->tell_gptp_wake(wake);
        if (listener_ != nullptr) {
            listener_->tell_gptp_wake(wake);
        }
    }
    /// How far past its scheduled time the tick now served began (TalkerStreams::tell_tick_lateness).
    /// The media thread, before anything is sent in it.
    void tell_tick_lateness(realtime::Nanoseconds const lateness) noexcept { talker_->tell_tick_lateness(lateness); }
    /// The wake last told (tell_gptp_wake()); nothing before the first. Safe from any thread at any
    /// time, while the media thread tells: it is one or two loads of a 64-bit atomic and takes no
    /// lock of its own (WakeTime says what a load costs). What it gives is a wake that was told, whole.
    [[nodiscard]] auto last_gptp_wake() const noexcept -> std::optional<MediaGptpClock::time_point>
    {
        return media_gptp_ns_.last();
    }

    /// Bring up the control plane and wire the whole kit: stream callbacks,
    /// MAAP (in "maap" address mode), the talker TX slots + socket (+ optional
    /// pcap capture), the listener RX slots + socket + CRF recovery feed, and
    /// persisted listener bindings. Logs any inert CONTROL registrations
    /// (menu/selection: never an error). @p now is the control-plane time the
    /// VLAN registration and the MAAP acquisition start at: a setup edge, read
    /// once here unless the caller holds it. A failure once the streams began
    /// to open leaves those opened, as their hooks were told, until stop().
    [[nodiscard]] auto start(net::MessageReactor& reactor, TimePoint now) -> Status;
    /// Stop the control plane (fails with not_connected when not running),
    /// withdrawing its declarations at @p now. Deletes the listener's VLAN link
    /// first if the kit created it (even when not running).
    [[nodiscard]] auto stop(TimePoint now) -> Status;

#if defined(__linux__)
    // --- The listener's VID on the NIC's VLAN filter (Linux) -------------------

    /// Keep the SR-class VID in use, and each other VID a settled input uses, on @p ifindex's
    /// receive VLAN filter through @p control until stop(); a no-op without stream inputs. start()
    /// calls it unless called first; @p control must outlive the kit.
    void bind_listener_vlan(net::vlan::VlanControl& control, int ifindex);
#endif

    // --- Event handlers (drive the shared SM stack) ---------------------------
    /// A link up: the control plane's Link Up and MAAP's PortOperational! (IEEE 1722-2025 B.3.5.9), ADP held
    /// until the block is defended; an unshaped port's speed and MTU read again (IEEE 802.1Q-2022 35.2.2.8.6).
    /// Idempotent while the link is up (the probe is not restarted); a Link Down, or stop(), ends that state.
    ///
    /// Each takes the AVB interface the event is of (config.further_interfaces: 1 and on); the forms without one
    /// are interface 0's. Each interface's MAAP acquirer follows its link; the AVB_INTERFACE counters, interface 0's.
    void on_link_up(uint16_t avb_interface, TimePoint time);
    void on_link_down(uint16_t avb_interface, TimePoint time);
    void on_link_up(TimePoint const time) { on_link_up(0, time); }
    void on_link_down(TimePoint const time) { on_link_down(0, time); }
    /// Whether the kit has seen a Link Up of AVB interface @p avb_interface since start(), stop() or its last
    /// Link Down: the state on_link_up() tells a repeat from a bounce by.
    [[nodiscard]] auto link_up(uint16_t const avb_interface = 0) const noexcept -> bool { return link_up_.at(avb_interface); }
    /// gPTP grandmaster @p grandmaster found or changed / lost (EntityUpkeep wires these to the Announce
    /// handler): GPTP_GM_CHANGED follows the grandmaster in force. AVTP tu follows the Announce handler
    /// itself (follow_grandmaster), or the gPTP stack when the host follows it. Reactor thread.
    void notify_grandmaster_changed(gptp::ClockIdentity const& grandmaster) { host_.notify_grandmaster_changed(grandmaster); }
    void notify_grandmaster_lost() { host_.notify_grandmaster_lost(); }
    /// The Announces' gPTP path trace changed (GET_AS_PATH). Reactor thread.
    void notify_as_path_changed() { host_.notify_as_path_changed(); }
    void on_gptp_announce(uint16_t const avb_interface, TimePoint const time, bool const has_grandmaster)
    {
        host_.on_gptp_announce(avb_interface, time, has_grandmaster);
    }
    void on_gptp_announce(TimePoint const time, bool const has_grandmaster) { on_gptp_announce(0, time, has_grandmaster); }
    void on_timeout(uint16_t const avb_interface, TimePoint const time) { host_.on_timeout(avb_interface, time); }
    void on_timeout(TimePoint const time) { on_timeout(0, time); }

    /// The gate's clock, CLOCK_MONOTONIC_RAW (TalkerGate::RawTimePoint).
    using RawTimePoint = TalkerGate::RawTimePoint;

    /// How long the loop driving the reactor may wait this cycle: @p max_ms,
    /// or less when a MAAP probe or announce, an MRP timer or the admission
    /// deadline falls due sooner, told the reactor-clock @p now_ns the loop
    /// read and the gate's clock @p raw_now. From the admission deadline on it
    /// answers 0 until end_cycle() runs: an entity that forwards this must
    /// forward end_cycle() too. Reactor thread only.
    [[nodiscard]] auto poll_timeout_ms(int max_ms, int64_t now_ns, RawTimePoint raw_now) const noexcept -> int;
    /// As above for a loop that holds the reactor clock alone: the gate's
    /// clock at @p now_ns is the pair last told (tell_cycle_time) carried
    /// forward by the reactor clock, raw_at().
    [[nodiscard]] auto poll_timeout_ms(int max_ms, int64_t now_ns) const noexcept -> int;

    /// The reactor cycle now being served began at reactor-clock @p now_ns,
    /// which was the instant @p raw_now on the gate's clock: the pair the loop
    /// read together when the reactor read its clock, before any handler of
    /// the cycle ran (entity_reactor_clock). The kit reads no clock. Each gate
    /// input of the cycle (a Listener Ready over MSRP, an ACMP connection) is
    /// known at @p raw_now, and so is the admitted set asked for with no
    /// instant. Reactor thread only.
    void tell_cycle_time(int64_t now_ns, RawTimePoint raw_now) noexcept;
    /// The reactor-clock instant of the cycle last told (tell_cycle_time): when a host tells the gPTP facts
    /// (AvbEntityHost::tell_gptp) from the reactor thread. Reactor thread only.
    [[nodiscard]] auto cycle_time_ns() const noexcept -> int64_t { return cycle_ns_; }
    /// The local real-time clock (CLOCK_REALTIME, nanoseconds since 1970-01-01 UTC) as the loop read it, told
    /// before start(): entity_reactor_clock() tells it when the reactor's clock is made. It is the per-boot half of
    /// the MAAP seed (IEEE 1722-2025 B.3.6.1) and never a timing reference. A kit told none seeds the address draw
    /// from the MAC address alone, the same on every boot. Reactor thread only.
    void tell_realtime(int64_t const realtime_ns) noexcept { realtime_told_ns_ = realtime_ns; }
    /// The speed of the link the streams of AVB interface @p avb_interface go out on, in Mbit/s, as the loop read
    /// it: told before each Link Up of that interface it tells (tell_link_speed_of). It scales the
    /// AccumulatedLatency that interface's stream outputs declare (talker_accumulated_latency_ns), and interface
    /// 0's is the class A budget's link (set_link_mbps). An interface told none takes the slowest link a stream
    /// runs on, 100 Mbit/s, so that it never declares too little. An interface the kit does not run is told
    /// nothing. Each tell is logged, with the latency the interface's stream outputs then declare. Reactor
    /// thread only.
    void tell_link_speed(uint16_t avb_interface, uint32_t mbps) noexcept;
    /// As above, of AVB interface 0.
    void tell_link_speed(uint32_t const mbps) noexcept { tell_link_speed(0, mbps); }
    /// The gate's clock at reactor-clock @p now_ns: the pair last told, carried
    /// forward by the reactor clock. The two clocks' rates differ by parts per
    /// million and a cycle lasts milliseconds, so within the cycle it is the
    /// instant to well under a microsecond. Told no pair, RawTimePoint{}.
    [[nodiscard]] auto raw_at(int64_t now_ns) const noexcept -> RawTimePoint;

    /// The earliest of the MAAP deadline, the MSRP and MVRP timers and the end
    /// of the counters' observation interval. An MRP jointimer is 200 ms, so a
    /// loop that only woke every 100 ms sent a declaration's second New, and
    /// the Join after a LeaveAll, up to 100 ms past the JoinTime.
    [[nodiscard]] auto next_control_deadline_ns() const noexcept -> std::optional<int64_t>;

    /// The observation interval of the stream counters: half a second, where
    /// Milan v1.3 Tables 5.4 and 5.6 allow a second at most. An interval is
    /// timed from the fold that ended the one before, so it lasts this and the
    /// loop's wake-up, and stays under the second.
    static constexpr int64_t COUNTERS_INTERVAL_NS = 500'000'000;
    /// The observation intervals between two unsolicited GET_COUNTERS of one
    /// descriptor. Each interval lasts COUNTERS_INTERVAL_NS at least, so this
    /// many of them are never under the second Table 5.20 asks for.
    static constexpr unsigned COUNTERS_NOTIFY_FOLDS = 2;
    static_assert((COUNTERS_INTERVAL_NS * COUNTERS_NOTIFY_FOLDS) >= 1'000'000'000);
    /// The one call the loop owes the kit each reactor cycle, after the reactor
    /// served it, at reactor-clock @p now_ns: ends the stream counters'
    /// observation interval when due (the first call starts the first; under the
    /// Milan profile every COUNTERS_NOTIFY_FOLDS-th end notifies the descriptors
    /// whose counters changed), runs the work held for after a command's response
    /// (a save, a TSpec re-declared) and, from the admission deadline on,
    /// re-evaluates admission at raw_at(@p now_ns) on the gate's clock. The loop
    /// bounds its wait by poll_timeout_ms(), which counts both deadlines. Reactor thread only.
    void end_cycle(int64_t now_ns);

    /// The cycle calls above with the reactor's clock as the time point it is: @p now is the instant
    /// the count @p now_ns of the form beside each names (reactor_time), and each answers as that form
    /// does. The loop calls these (entity_tell_cycle_time, entity_poll_timeout_ms, entity_end_cycle).
    /// Reactor thread only.
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, TimePoint const now, TalkerGate::RawTimePoint const raw_now) const noexcept
        -> int
    {
        return poll_timeout_ms(max_ms, reactor_ns(now), raw_now);
    }
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, TimePoint const now) const noexcept -> int
    {
        return poll_timeout_ms(max_ms, reactor_ns(now));
    }
    void tell_cycle_time(TimePoint const now, TalkerGate::RawTimePoint const raw_now) noexcept
    {
        tell_cycle_time(reactor_ns(now), raw_now);
    }
    [[nodiscard]] auto raw_at(TimePoint const now) const noexcept -> TalkerGate::RawTimePoint { return raw_at(reactor_ns(now)); }
    void end_cycle(TimePoint const now) { end_cycle(reactor_ns(now)); }
    /// next_control_deadline_ns() as a time point of the reactor's clock.
    [[nodiscard]] auto next_control_deadline() const noexcept -> std::optional<TimePoint>
    {
        auto const deadline_ns = next_control_deadline_ns();
        return deadline_ns.has_value() ? std::optional<TimePoint>{reactor_time(*deadline_ns)} : std::nullopt;
    }

    // --- Media-thread (RT) calls ----------------------------------------------

    /// Whether talker stream @p idx transmits at the wake told as @p now: the gate's admitted()
    /// (the reservation, with its grace) plus the MAAP address ready in "maap" mode and not
    /// STOP_STREAMING'd. The talker is told that instant too (TalkerStreams::tell_wake_time): it
    /// is the instant every AVTPDU of this wake carries its tu for, so call this before transmit_if_due().
    [[nodiscard]] auto talker_should_transmit(uint16_t const idx, RawTimePoint const now) noexcept -> bool
    {
        talker_->tell_wake_time(now);
        if (!maap_of_talker(idx).ready() || talker_->stream_stopped(idx)) {
            return false;
        }
        return gate_.should_transmit(idx, now);
    }

    /// The media-clock rate for this tick: @p base_r (the entity's own pacing —
    /// 1.0 for gPTP-locked, or its GPS tracker ratio) unless the CRF-input
    /// clock source is active AND the recovery is locked, in which case the
    /// recovered remote rate slaves this entity's media clock to the far
    /// talker's (nominal base_r until lock), trimmed so that the clock's
    /// timestamps fall on the far clock's events as well (CrfPhaseFollower;
    /// Milan v1.3 7.6.1, "frequency and phase"). Media thread: call it once
    /// per tick, before the generator's advance().
    ///
    /// An INPUT_STREAM clock source at an AM824 input (is_am824_clock_source()) is followed the same
    /// way while it is in force: the rate and phase recovered from that stream's timestamps
    /// (CrfClockRecovery::on_counted_timestamp), its samples the events. Each such source has a
    /// recovery of its own, which runs whether or not the source is in force.
    [[nodiscard]] auto media_rate(double const base_r) noexcept -> double
    {
        return followed_rate(base_r, media_gptp_ns_.load(std::memory_order_relaxed));
    }

    /// media_rate() above, typed: the rate for MediaClockGenerator::advance(). @p base itself comes back while no
    /// recovered clock is followed; a recovered rate is given to the nearest step, and one the type cannot hold
    /// (beyond 11 %, which no recovery locks to) is not followed.
    [[nodiscard]] auto media_rate(ptpclient::MediaClockGenerator::Rate const base) noexcept -> ptpclient::MediaClockGenerator::Rate
    {
        return followed_rate(base, realtime::GptpClock0::from_ns(media_gptp_ns_.load(std::memory_order_relaxed)));
    }

    /// How far the media clock's next timestamp stood from the nearest event of the CRF stream's
    /// clock at the last media_rate(), in nanoseconds, positive for a media clock that is late;
    /// unset while nothing was compared (another clock source, no lock, the CRF stream stopped).
    /// Media thread only.
    [[nodiscard]] auto crf_phase_error_ns() const noexcept -> std::optional<double> { return crf_phase_.phase_error_ns(); }

    /// The TX kick from the tool's SCHED_FIFO kicker timer (config.stream_tx_kicker)
    /// or from its RX timer's tick (config.stream_tx_kick_in_rx_timer).
    [[nodiscard]] auto kick_stream_tx(TalkerStreams::RawTimePoint const now) -> Status { return talker_->kick_tx(now); }
    /// The same from a kicker that is not told the time, as before spreading: every held frame goes now.
    [[nodiscard]] auto kick_stream_tx() -> Status { return talker_->kick_tx(); }

    /// The tool could not run the timer that was to kick: the media tick kicks
    /// again, as it does when neither option is set.
    void kick_from_media_tick()
    {
        (void)talker_->set_external_kick(false);
        talker_->set_tx_spreading(realtime::Nanoseconds{0});  // nothing left held: the media tick flushes what it commits
    }

    /// The tool could not run the RX timer start() kept the handler for: hand
    /// the handler to @p reactor so the reactor drains RX as it does by default,
    /// and, when the kick was to come from that timer, kick from the media tick.
    /// Not on a single-threaded stream port (logged): its host drains RX on the transmitting thread.
    void rx_to_reactor(net::MessageReactor& reactor);

    /// Batch-drain the stream RX socket from the tool's dedicated SCHED_FIFO RX
    /// timer (config.stream_rx_rt_timer), told its wake on both clocks. No-op
    /// when RX is on the reactor.
    auto drain_stream_rx(realtime::GptpClock0::time_point const wake_gptp, net::RxTimePoint const wake_raw) -> size_t
    {
        return ((rt_rx_handlers_[0] != nullptr) && (listener_ != nullptr)) ? listener_->drain_rx(wake_gptp, wake_raw) : 0;
    }

    // --- Per-control value handlers (kit phase 4) -----------------------------
    /// Register a handler for the CONTROL whose blob symbol code is
    /// @p symbol_code. The code is a menu, the model is the selection: an
    /// unknown symbol is recorded but inert (listed at start()); controls with
    /// no handler still get the generic store/serve built-in.
    void on_control_symbol(uint32_t symbol_code, ControlChangedFn fn);
    /// The CONTROL whose blob symbol code is @p symbol_code keeps its value across a restart. Each
    /// value a SET_CONTROL gives it is saved in the state directory (control-values), no more than
    /// once a second however fast the values come, the last of them always; and is put back at the
    /// next start as a SET_CONTROL of it would be: checked against what the model's control takes
    /// and handed to the control's handler. The code is a menu and the model the selection: a symbol
    /// the model lacks keeps nothing. Not for a control whose value is of the moment, such as
    /// IDENTIFY. Before start().
    void keep_control_value(uint32_t symbol_code);
    /// What the entity itself measured as the value of the read-only CONTROL whose blob symbol code is
    /// @p symbol_code, as a GET_CONTROL carries it: a reading, which no controller sets. It is the
    /// control's current value from now on, and when it differs from the one before, every registered
    /// controller is told with an unsolicited GET_CONTROL response (IEEE 1722.1-2021 7.5.2: "If the
    /// object, such as a CONTROL, is read only then the GET version of the response is sent"). The
    /// value may lie beyond the control's minimum and maximum: for a sensor that is the sign of
    /// trouble a controller looks for (7.3.5.13). A lock does not hold a reading back: it is no change
    /// of the entity's state by its user (Milan v1.3 5.3.4.1). The code is a menu and the model the
    /// selection: false, and nothing done, for a symbol the model lacks, a control that is not read
    /// only, or a value that is not of the control's size. Reactor thread.
    auto publish_control_value(uint32_t symbol_code, std::span<uint8_t const> value) -> bool;
    /// Whether CONTROL @p control_index is one whose value is kept across a restart.
    [[nodiscard]] auto keeps_control_value(uint16_t const control_index) const noexcept -> bool
    {
        return std::ranges::contains(kept_controls_, control_index);
    }

    // --- Talker admission (the hardware shaper's input) ------------------------

    /// Talker stream indices, in table order.
    using AdmittedStreams = sg14::inplace_vector<uint16_t, MAX_ENTITY_STREAMS>;
    /// The talker streams the gate admits at @p now (TalkerGate::admitted), in table order: a Listener
    /// Ready registered or within the grace, plus the ACMP connection where the gate needs one; every
    /// stream when the gate is off. A stream STOP_STREAMING stopped, or waiting for MAAP, stays in it.
    [[nodiscard]] auto admitted_talker_streams(RawTimePoint now) const noexcept -> AdmittedStreams;
    /// As above, at the instant of the reactor cycle last told (tell_cycle_time).
    [[nodiscard]] auto admitted_talker_streams() const noexcept -> AdmittedStreams;
    /// The hook told the admitted set each time it changes: the reactor thread calls it, at a gate
    /// input or at the admission deadline. It is not called for the set in force at install
    /// (admitted_talker_streams() has it); a later install replaces an earlier one, an empty function
    /// removes it. The span is the kit's, valid only during the call. It must not throw, install a
    /// hook or feed a gate input.
    using AdmissionChangedFn = sg14::inplace_function<void(std::span<uint16_t const> admitted), 32>;
    void set_on_admission_changed(AdmissionChangedFn fn) noexcept { on_admission_changed_ = std::move(fn); }
    /// Told each change of whether talker stream @p idx streams (slot open, MAAP ready, admitted, not stopped), on the
    /// reactor thread, start() and stop() included; not the state at install (talker_gate_open()). A later install
    /// replaces an earlier one, an empty function removes it. It must not throw, install a hook or feed a gate input.
    using TalkerGateFn = sg14::inplace_function<void(uint16_t idx, bool open), 32>;
    void set_on_talker_gate_changed(TalkerGateFn fn) noexcept { on_talker_gate_changed_ = std::move(fn); }
    /// Whether talker stream @p idx streams, as the reactor last evaluated and told it; false past the table.
    /// Reactor thread.
    [[nodiscard]] auto talker_gate_open(uint16_t const idx) const noexcept -> bool
    {
        return idx < talker_gates_.size() && talker_gates_[idx];
    }
    /// Reactor thread: an MSRP Listener Ready for @p stream_id was registered (@p ready) or withdrawn,
    /// known at the RAW instant @p now (the host's hook passes the cycle's, tell_cycle_time). Stamps
    /// the gate and the declarations, then re-evaluates admission.
    void notify_listener_ready(nanoavb::StreamId const& stream_id, bool ready, RawTimePoint now);
    /// The earliest instant the grace of a stream still admitted runs out (TalkerGate::grace_ends),
    /// armed at each evaluation of admission; nullopt while no such grace runs.
    [[nodiscard]] auto admission_deadline() const noexcept -> std::optional<RawTimePoint> { return admission_deadline_; }

    /// The channels of talker stream @p idx's format now (0 for no such stream).
    [[nodiscard]] auto talker_channels(uint16_t idx) const noexcept -> uint16_t;
    /// The kit reports signal presence: configured and Milan v1.3.
    [[nodiscard]] auto reports_signal_presence() const noexcept -> bool { return config_.signal_presence && milan_profile(); }

    // --- Talker Advertise declarations (Milan v1.3 Section 4.3.3.1) -----------

    /// Whether talker stream @p idx's Talker Advertise is declared now: the MSRP handler's,
    /// which under the Milan profile declares it only while a listener wants the stream.
    [[nodiscard]] auto talker_declared(uint16_t idx) const noexcept -> bool;
    /// Reactor thread: a PROBE_TX_COMMAND for talker stream @p idx arrived at @p now (the
    /// ACMP talker's on_probe lands here): the MSRP handler declares the stream for 15 s.
    void notify_talker_probe(uint16_t idx, TimePoint now);
    /// Reactor thread: the talker streams' MAAP addresses became valid (@p valid)
    /// or were lost to a conflict. Until valid, a Milan probe is answered
    /// TALKER_DEST_MAC_FAIL and nothing is declared.
    void notify_talker_addresses(uint16_t avb_interface, bool valid);
    // --- Presentation time offset (Milan v1.2 Section 5.3.7.6) ------------------

    /// Talker stream @p idx's presentation time offset in ns (any thread); starts
    /// at config.presentation_offset_ns, settable by a controller, persisted.
    [[nodiscard]] auto presentation_offset_ns(uint16_t const idx) const noexcept -> uint32_t
    {
        return idx < presentation_offset_ns_.size() ? presentation_offset_ns_[idx].load(std::memory_order_relaxed) : 0;
    }
    /// The entity applies a talker stream's new presentation offset (reactor thread,
    /// before the kit stores it) and answers an AEM status. Without one the kit
    /// refuses (NOT_SUPPORTED). Pass an empty function to remove it.
    using PresentationOffsetFn = sg14::inplace_function<uint8_t(uint16_t idx, uint32_t offset_ns), 32>;
    void set_on_presentation_offset_changed(PresentationOffsetFn fn) noexcept { on_presentation_offset_changed_ = std::move(fn); }

    // --- Upstream presentation time offset (IEEE 1722.1-2021 Clause 7.4.77) -----
    /// Stream input @p stream_index's talker's presentation time offset, ns (nullopt: unknown): read as its Milan sink
    /// settles and as its talker is rediscovered (TalkerTransitTimes: GET_MAX_TRANSIT_TIME, else a pre-1.3 Milan
    /// talker's GET_STREAM_INFO), unknown once it unsettles. Reactor thread.
    using UpstreamTransitFn = sg14::inplace_function<void(uint16_t stream_index, std::optional<uint64_t> max_transit_ns), 64>;
    /// Read each settled Milan sink's talker's offset and tell @p fn. Set before start(); unset (the default), nothing
    /// is read and no AECP command is sent.
    void set_on_upstream_max_transit_time(UpstreamTransitFn fn) { on_upstream_transit_ = std::move(fn); }
    /// Read settled Milan sink @p stream_index's talker's offset again, its answer told as above: a SET_MAX_TRANSIT_TIME
    /// on a running binding is not otherwise seen. Whether a read is due (false: no reader, or not settled).
    auto read_upstream_max_transit_time(uint16_t stream_index) -> bool;
    /// Where stream input @p stream_index's last told offset came from (TalkerTransitTimes::Source); nullopt while it
    /// is unknown or nothing is read. In the hook, the value it is told.
    [[nodiscard]] auto upstream_transit_source_for(uint16_t stream_index) const -> std::optional<TalkerTransitTimes::Source>;

    // --- Stream formats and the sampling rate (Milan v1.2 Section 5.4.2.7) ------
    // SET_STREAM_FORMAT goes through the entity's hook and is persisted; SET_SAMPLING_RATE
    // re-times AUDIO_UNIT 0's streams through it. The rules are in docs/AVB_ENTITY_KIT.md.

    /// The entity's data plane adopts a stream's new format before the kit does (reactor thread), answering an
    /// AEM status; one at another rate than the unit's comes unmapped unless its port converts rates (or
    /// set_output_mappings_across_rates). It refuses a rate it cannot run (docs/AVB_ENTITY_KIT.md).
    using StreamFormatFn =
        sg14::inplace_function<uint8_t(uint16_t descriptor_type, uint16_t descriptor_index, StreamFormatFields const& format), 32>;
    void set_on_stream_format_changed(StreamFormatFn fn) noexcept { on_stream_format_changed_ = std::move(fn); }
    /// A stream a SET_SAMPLING_RATE re-times: its descriptor and its format before and after.
    struct RetimedFormat
    {
        uint16_t type{0};
        uint16_t index{0};
        uint64_t from{0};
        uint64_t to{0};
    };
    using RetimedFormats = sg14::inplace_vector<RetimedFormat, 2 * MAX_ENTITY_STREAMS>;
    /// The entity's data plane moves AUDIO_UNIT 0 to @p rate and @p streams with it, all or none
    /// (reactor thread), answering an AEM status (STREAM_IS_RUNNING when a talker cannot change while it
    /// streams). Without it a rate but the one in force is NOT_SUPPORTED. The kit's own engines follow only
    /// with kit_data_plane, each stream through its format hook; else an entity on them answers NOT_SUPPORTED.
    using UnitRateFn = sg14::inplace_function<uint8_t(uint32_t rate, std::span<RetimedFormat const> streams), 32>;
    void set_on_unit_rate_changed(UnitRateFn fn) noexcept
    {
        on_unit_rate_changed_ = std::move(fn);
        // The hook moves every stream to the unit's new rate, so a mapping held stays at its unit's rate.
        host_.components().aem_handler.set_streams_follow_unit_rate(static_cast<bool>(on_unit_rate_changed_));
    }
    /// Whether a SET_SAMPLING_RATE is moving its streams through the format hook now (not while undoing).
    [[nodiscard]] auto retiming() const noexcept -> bool { return retiming_; }
    /// Whether the kit's own engines are the entity's data plane (AvbEntityAudioIOConfig::kit_data_plane):
    /// a SET_SAMPLING_RATE moves them, and dynamic ports start at their identity mappings.
    [[nodiscard]] auto kit_data_plane() const noexcept -> bool { return config_.kit_data_plane; }
    /// The link speed (Mbit/s, reactor thread; 1000 until set or told, tell_link_speed and the shaper keep it
    /// current) whose SR_BANDWIDTH_PERCENT is the talkers' class A budget: a format change that
    /// pushes every talker's TSpec bandwidth together past it, and raises it, is refused NO_RESOURCES.
    void set_link_mbps(uint32_t const mbps) noexcept { link_mbps_ = mbps; }
    /// With @p across, an output stream's mappings (static AUDIO_MAPs, or the kit's identity) also hold at
    /// another listed rate than the unit's, so SET_STREAM_FORMAT accepts it mapped (Milan v1.2 Section 5.4.2.27's
    /// rate rule is a should). Default false: such a format only unmapped. Inputs are unchanged. Before start().
    void set_output_mappings_across_rates(bool const across) noexcept { output_mappings_across_rates_ = across; }
    [[nodiscard]] auto output_mappings_across_rates() const noexcept -> bool { return output_mappings_across_rates_; }
    [[nodiscard]] auto link_mbps() const noexcept -> uint32_t { return link_mbps_; }
    /// ENTITY_LOCKED while a controller holds the lock under atdecc.profile = "milan13" (Milan v1.3
    /// Section 5.3.4.1), else nullopt: the AEM handler's local_change_refusal(). A host answers it
    /// before a change of its own (a SET_STREAM_FORMAT); request_clock_source() is never refused.
    [[nodiscard]] auto local_change_refusal() const noexcept -> std::optional<uint8_t>;
    /// An entity-name change by other than ATDECC: BAD_ARGUMENTS over 64 bytes, else as SET_NAME
    /// (empty: configured name), the handler answering local_change_refusal() first. Notified and saved;
    /// answers the AEM status. Reactor thread.
    [[nodiscard]] auto request_entity_name(std::string_view name) -> uint8_t;

    // --- Audio mappings (Milan v1.3 5.3.9.1, 5.3.10.1, 5.4.2.26 to 5.4.2.28) ---
    /// The entity's own data plane for the dynamic mappings of its stream ports, in place of the
    /// kit's (nanoavb::AudioMappingsChangedFn: all of a port's new mappings, an AEM status back).
    /// The kit's own feeds stream port input p from stream input p, any channel of the stream to
    /// any cluster channel of the port, and refuses a mapping of another stream as BAD_ARGUMENTS
    /// and any mapping of a stream port output as NOT_SUPPORTED. With either, the mappings a
    /// controller sets are saved, and the saved ones are in force again at the next start; an
    /// entity with its own data plane reads them then with audio_mappings(): the restore at start()
    /// tells no hook. Reactor thread; may be installed and cleared at any time, a rebuild of the
    /// entity's data plane included.
    /// An entity that instead gives components().aem_handler a store of its own has all of it
    /// to itself: the kit seeds no mapping into it and saves none. It installs its own hook on
    /// the handler too; with the kit's left there, the kit's listener still follows each change.
    void set_on_audio_mappings_changed(nanoavb::AudioMappingsChangedFn fn) { on_audio_mappings_changed_ = std::move(fn); }
    /// The dynamic mappings in force on stream port (@p port_type, @p port_index), in cluster
    /// order: a view, good until they next change. Reactor thread.
    [[nodiscard]] auto audio_mappings(uint16_t const port_type, uint16_t const port_index) const noexcept
        -> std::span<nanoavb::DynamicAudioMapping const>
    {
        return audio_maps_.port(port_type, port_index);
    }
    // A dynamic output port carries the kit's identity; the rules are in docs/AVB_ENTITY_KIT.md.
    /// A dynamic mappings change by other than ATDECC on STREAM_PORT_INPUT @p port_index: as a
    /// REMOVE_AUDIO_MAPPINGS of @p remove then an ADD_AUDIO_MAPPINGS of @p add, all or nothing,
    /// through the hook; local_change_refusal() first. Notified and saved. Reactor thread.
    [[nodiscard]] auto request_audio_mappings(
        uint16_t port_index,
        std::span<nanoavb::DynamicAudioMapping const> add,
        std::span<nanoavb::DynamicAudioMapping const> remove) -> uint8_t;
    /// The channels of STREAM_OUTPUT @p stream_index the model's static AUDIO_MAPs name (1 + the
    /// highest; 0: none): a SET_STREAM_FORMAT narrower than that, or at another rate than the unit's
    /// on a port that does not convert (unless set_output_mappings_across_rates), is BAD_ARGUMENTS.
    [[nodiscard]] auto output_static_map_channels(uint16_t stream_index) const -> uint16_t;
    /// The data plane cannot route STREAM_PORT_INPUT @p port_index's mappings in
    /// force: fall back to the default (unmapped if that is refused too), warned,
    /// without the hook, and saved once start() has restored the saved ones. Returns
    /// the mappings now in force.
    auto fall_back_to_default_mappings(uint16_t port_index) -> std::vector<nanoavb::DynamicAudioMapping>;
    /// Whether STREAM_PORT_INPUT @p port_index keeps dynamic mappings.
    [[nodiscard]] auto has_dynamic_input_map(uint16_t const port_index) const noexcept -> bool
    {
        return std::ranges::find(dynamic_input_ports_, port_index) != dynamic_input_ports_.end();
    }
    /// The position of @p mapping's cluster channel among STREAM_PORT_INPUT
    /// @p port_index's (its clusters' channels in order: with one channel a
    /// cluster, the cluster offset), or nullopt when it names none.
    [[nodiscard]] auto input_cluster_channel(uint16_t port_index, nanoavb::DynamicAudioMapping const& mapping) const
        -> std::optional<uint16_t>;
    /// The mappings STREAM_PORT_INPUT @p port_index starts with (see above), for the stream
    /// input's current format; none while it is at another rate than the unit's (the caller
    /// restores a port's mappings when its stream comes back to the unit's rate).
    [[nodiscard]] auto default_input_mappings(uint16_t port_index) const -> std::vector<nanoavb::DynamicAudioMapping>;
    /// Whether STREAM_PORT_OUTPUT @p port_index carries the kit's identity (no static AUDIO_MAP).
    [[nodiscard]] auto has_dynamic_output_map(uint16_t const port_index) const noexcept -> bool
    {
        return std::ranges::find(dynamic_output_ports_, port_index) != dynamic_output_ports_.end();
    }
    /// The identity a dynamic STREAM_PORT_OUTPUT @p port_index carries: as the input default,
    /// for STREAM_OUTPUT @p port_index, none while it is at another rate than the unit's.
    [[nodiscard]] auto default_output_mappings(uint16_t port_index) const -> std::vector<nanoavb::DynamicAudioMapping>;

    /// Whether STREAM_INPUT @p idx is bound (Milan) or connected (classic):
    /// its format is not to change (Milan v1.2 Section 5.4.2.7).
    /// Whether the stream (@p type, @p index) runs, for the AEM handler (set_stream_running): an input
    /// as input_running() says, an output while it is admitted to the wire and not stopped. Neither its format nor
    /// its presentation time offset is set while it does, the value in force included.
    [[nodiscard]] auto stream_running(uint16_t type, uint16_t index) const noexcept -> bool;
    [[nodiscard]] auto input_running(uint16_t idx) const noexcept -> bool;
    /// Whether STREAM_OUTPUT @p idx streams at @p now: it may transmit, or it
    /// declares with a Listener Ready (Failed) registered (Milan v1.2 Section 5.3.7.3).
    [[nodiscard]] auto output_streaming(uint16_t idx, RawTimePoint now) const noexcept -> bool;

    //
    // Clock sources and clock domain lock - IEEE 1722.1-2021 Clauses 7.4.23-24, 7.4.42
    //

    /// The entity applies SET_CLOCK_SOURCE's @p clock_source_index (one the CLOCK_DOMAIN lists) to
    /// CLOCK_DOMAIN @p clock_domain_index, reactor thread, and answers an AEM status: any but SUCCESS
    /// leaves the domain's source unchanged. Unset: accepted. Also called for a saved source at start().
    using ClockSourceFn = sg14::inplace_function<uint8_t(uint16_t clock_domain_index, uint16_t clock_source_index), 32>;
    void set_on_clock_source_changed(ClockSourceFn fn) noexcept { on_clock_source_changed_ = std::move(fn); }
    /// CLOCK_DOMAIN @p clock_domain_index's current clock source (GET_CLOCK_SOURCE's), or nullopt
    /// when the model has no such domain. Reactor thread.
    [[nodiscard]] auto clock_source(uint16_t clock_domain_index) const noexcept -> std::optional<uint16_t>
    {
        return storage_handler_.current_clock_source(
            {.configuration_index = 0,
             .descriptor_type = atdecc::aem::DESCRIPTOR_CLOCK_DOMAIN,
             .descriptor_index = clock_domain_index});
    }
    /// A clock-source change by other than ATDECC, already applied by the entity: as SET_CLOCK_SOURCE
    /// without the hook, even while locked or acquired (BAD_ARGUMENTS for a source the domain does not
    /// list). Notified and saved; answers the AEM status. Reactor thread.
    [[nodiscard]] auto request_clock_source(uint16_t clock_domain_index, uint16_t clock_source_index) -> uint8_t;
    /// CLOCK_DOMAIN @p clock_domain_index locked to its source or lost it, as the entity sees it: its
    /// LOCKED and UNLOCKED counters follow these reports from now, domain 0's no longer the media
    /// clock's (media_clock_locked). False for a domain the model lacks or past
    /// AvbEntityHost::MAX_CLOCK_DOMAINS. Reactor thread.
    [[nodiscard]] auto notify_clock_domain_locked(uint16_t clock_domain_index, bool locked) -> bool;
    /// The entity stops reporting CLOCK_DOMAIN @p clock_domain_index: domain 0 follows the media clock
    /// again; another is counted unlocked and answers no counters until it is reported again. False
    /// as notify_clock_domain_locked. Safe to call twice. Reactor thread.
    [[nodiscard]] auto release_clock_domain_lock(uint16_t clock_domain_index) -> bool;
    /// GET_COUNTERS of the ENTITY (none valid), an AVB_INTERFACE (0's counted) or a CLOCK_DOMAIN
    /// (0's, and another's while the entity reports it): their bits into @p valid, their values into
    /// @p counters; false for one the model lacks. Reactor thread.
    [[nodiscard]] auto fill_entity_counters(
        uint16_t descriptor_type, uint16_t descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& counters) const -> bool;

    /// The media clock of clock domain @p domain restarted: mr toggles on each of its open stream
    /// outputs (IEEE 1722-2025 4.7.4.4), on the next AVTPDU of each. The kit calls it when another
    /// clock source comes into force and when the CRF stream its media clock follows restarts or
    /// is disrupted (end_cycle()). An entity calls it for a restart only it can see: a data plane
    /// that receives the CRF stream itself and is told of a toggled mr. Reactor thread; from
    /// another thread, TalkerStreams::toggle_media_clock_restart() per stream.
    void restart_media_clock(uint16_t domain);

    // --- CRF-input media-clock slaving (kit phase 3c) -------------------------
    /// CLOCK_DOMAIN 0's active clock-source index (runtime SET_CLOCK_SOURCE
    /// state; the blob's authored default until a controller changes it).
    [[nodiscard]] auto active_clock_source() const noexcept -> uint16_t
    {
        return active_clock_source_.load(std::memory_order_acquire);
    }
    /// The clock-source index backed by the blob's CRF stream input, or
    /// nullopt when the model declares none (base-rate pacing only).
    [[nodiscard]] auto crf_clock_source_index() const noexcept -> std::optional<uint16_t> { return crf_clock_source_index_; }
    /// Whether CLOCK_SOURCE @p index is the CRF input's: crf_clock_source_index(), or the clock source of
    /// that input's redundant peer, which has the same effect (Milan v1.3 8.3.2.3.3): the recovery follows
    /// the pair, whichever of its streams is active (8.3.2.1.3).
    [[nodiscard]] auto is_crf_clock_source(uint16_t const index) const noexcept -> bool
    {
        return (crf_clock_source_index_ && (index == *crf_clock_source_index_)) ||
            (crf_pair_clock_source_ && (index == *crf_pair_clock_source_));
    }

    // --- What each clock source is, and which the entity runs -------------
    /// What CLOCK_SOURCE @p index of the model is; nullopt for one it lacks.
    [[nodiscard]] auto clock_source_kind(uint16_t const index) const noexcept -> std::optional<ClockSourceKind>
    {
        return index < clock_source_kinds_.size() ? std::optional{clock_source_kinds_[index]} : std::nullopt;
    }
    /// What clock domain 0's source in force is, for the entity to run its
    /// media clock by; Internal when the model does not describe it. Any thread.
    [[nodiscard]] auto active_clock_source_kind() const noexcept -> ClockSourceKind
    {
        return clock_source_kind(active_clock_source()).value_or(ClockSourceKind::Internal);
    }
    /// The entity knows how to follow the clock source whose blob symbol is
    /// @p symbol: from here on a SET_CLOCK_SOURCE to it is accepted. It is
    /// for sources of the External kind; the others run without being named.
    /// A symbol the blob lacks, or one of another descriptor, binds nothing
    /// (the menu / selection pattern). Before start().
    void run_clock_source(std::string_view symbol);
    /// Whether SET_CLOCK_SOURCE to CLOCK_SOURCE @p index is accepted: every
    /// source but one of the External kind that no run_clock_source() named.
    /// The model lists such a source and nothing here can follow it.
    [[nodiscard]] auto clock_source_runs(uint16_t const index) const noexcept -> bool
    {
        return (clock_source_kind(index) != ClockSourceKind::External) || external_clock_sources_run_.test(index);
    }
    /// The recovery start() binds to one CRF input, the one the CRF clock source locates, or the
    /// first with no CRF clock source; not where the host bound its own consumer with
    /// ListenerStreams::set_clock_timestamps() or set_crf() before start().
    [[nodiscard]] auto crf_recovery() noexcept -> CrfClockRecovery& { return crf_recovery_; }
    /// The CLOCK_SOURCE that is an INPUT_STREAM at an AM824 stream input, the first of the model's
    /// when it has more than one; nullopt for a model with none. Fixed at construction.
    [[nodiscard]] auto am824_clock_source() const noexcept -> std::optional<uint16_t>
    {
        return first_am824_clock_.located ? std::optional{first_am824_clock_.located->source} : std::nullopt;
    }
    /// Whether CLOCK_SOURCE @p index is an INPUT_STREAM at an AM824 stream input: am824_clock_source()
    /// or a further one. media_rate() follows whichever of them is in force.
    [[nodiscard]] auto is_am824_clock_source(uint16_t const index) const noexcept -> bool
    {
        return am824_clock_input(index).has_value();
    }
    /// The recovery start() binds to the AM824 input am824_clock_source() locates, unless the host
    /// bound its own consumer there with ListenerStreams::set_clock_timestamps() or
    /// set_media_timestamps(), which it may call before start() (the input need not exist yet).
    [[nodiscard]] auto stream_recovery() noexcept -> CrfClockRecovery& { return first_am824_clock_.recovery; }
    /// The same of the AM824 input that CLOCK_SOURCE @p clock_source locates; nullptr for a source
    /// that is not one (is_am824_clock_source()).
    [[nodiscard]] auto stream_recovery(uint16_t const clock_source) noexcept -> CrfClockRecovery*
    {
        auto* const clock = am824_clock_of(clock_source);
        return clock != nullptr ? &clock->recovery : nullptr;
    }

    // --- The owned collaborators (entities + tools reach through) -------------
    [[nodiscard]] auto host() noexcept -> AvbEntityHost& { return host_; }
    [[nodiscard]] auto host() const noexcept -> AvbEntityHost const& { return host_; }

    /// The VLAN AVB interface @p avb_interface's streams use now (interface 0 by default): the one its MSRP
    /// adopted, else the configured one.
    [[nodiscard]] auto current_vlan_id(uint16_t avb_interface = 0) const noexcept -> uint16_t;
    [[nodiscard]] auto talker() noexcept -> TalkerStreams& { return *talker_; }
    /// AVB interface @p avb_interface's gPTP time less the stream timeline's, in nanoseconds: to the talker,
    /// for the timestamps of the streams it sends on that interface, and to the listener, for the frames it
    /// reads there and the presentation times a redundant pair renders. The timeline is interface 0's gPTP
    /// time while interface 0's offset is left at 0; an owner with a timeline of its own tells interface
    /// 0's too, and holds the timeline through a step of the primary grandmaster by moving that offset
    /// alone (ListenerStreams::set_interface_time_offset). Refused, changing nothing, as the talker
    /// refuses it: an index past the last, or an offset past MAX_INTERFACE_TIME_OFFSET. Any thread.
    [[nodiscard]] auto set_interface_time_offset(uint16_t const avb_interface, realtime::Nanoseconds const offset) noexcept
        -> Status
    {
        Status const told = talker_->set_interface_time_offset(avb_interface, offset);
        // The listener takes what the talker takes: the two keep the same number of interfaces and the same limit.
        return (told && (listener_ != nullptr)) ? listener_->set_interface_time_offset(avb_interface, offset) : told;
    }
    /// The same in bare nanoseconds. What the typed form refuses is left out.
    void set_interface_time_offset(uint16_t const avb_interface, int64_t const offset_ns) noexcept
    {
        // Nothing to tell a caller of this form: a refused offset changes nothing, as an index past the last never did.
        (void)set_interface_time_offset(avb_interface, realtime::Nanoseconds{offset_ns});
    }
    /// Whether the inputs on AVB interface @p avb_interface may be rendered by their redundant pairs
    /// (ListenerStreams::set_interface_usable): false while the interface's time offset is not to be
    /// trusted. Nothing for an entity with no stream inputs. Any thread.
    void set_interface_usable(uint16_t const avb_interface, bool const usable) noexcept
    {
        if (listener_ != nullptr) {
            listener_->set_interface_usable(avb_interface, usable);
        }
    }
    [[nodiscard]] auto talker() const noexcept -> TalkerStreams const& { return *talker_; }
    /// What the entity's stream ports refused on the real-time data path, talker and listener
    /// (avb_entity_port_refusals.hpp). Counted there and shown by the entity's status. Any thread.
    [[nodiscard]] auto port_refusals() const noexcept -> PortRefusals { return port_refusals_of(*talker_, listener_.get()); }
    /// nullptr when the blob declares no stream inputs.
    [[nodiscard]] auto listener() noexcept -> ListenerStreams* { return listener_.get(); }
    [[nodiscard]] auto listener() const noexcept -> ListenerStreams const* { return listener_.get(); }
    [[nodiscard]] auto talker_specs() const noexcept -> StreamSpecs const& { return talker_specs_; }
    /// The MSRP Talker Advertise talker stream @p spec is declared with:
    /// identity from ACMP's picture of the stream, VLAN and priority from the
    /// SR class domain in force (configured, or adopted from the wire).
    [[nodiscard]] auto make_talker_srp_info(StreamSpec const& spec) const -> nanoavb::TalkerStreamSrpInfo;
    /// The AccumulatedLatency each stream output on AVB interface @p avb_interface declares in its Talker
    /// attribute: that port's portTcMaxLatency for the streams' class (IEEE 802.1Q-2022 35.2.2.8.6,
    /// avb_entity_talker_latency.hpp), from the link speed told of the interface, the frames of the stream
    /// outputs on it and the configured internal share.
    [[nodiscard]] auto talker_accumulated_latency_ns(uint16_t avb_interface) const noexcept -> uint32_t;
    /// As above, of AVB interface 0.
    [[nodiscard]] auto talker_accumulated_latency_ns() const noexcept -> uint32_t { return talker_accumulated_latency_ns(0); }
    /// Whether the entity answers to Milan v1.3 where it and IEEE 1722.1-2021
    /// differ: the configured atdecc_profile when there is one, else the
    /// model's (a Milan model does, any other does not).
    [[nodiscard]] auto milan_profile() const noexcept -> bool;
    /// Whether the entity is a Milan device: it answers the MVU commands (GET_MILAN_INFO first, Milan
    /// v1.3 5.4.4.1) and says so in its entity_capabilities. A Milan model is one under either profile,
    /// and any model is one under the Milan profile: Milan connection management is run by BIND_STREAM
    /// and found by GET_MILAN_INFO, so an entity that runs it and answered neither could not be used.
    [[nodiscard]] auto milan_device() const noexcept -> bool;
    [[nodiscard]] auto listener_specs() const noexcept -> StreamSpecs const& { return listener_specs_; }
    [[nodiscard]] auto sample_rate() const noexcept -> uint32_t { return sample_rate_; }
    /// The entity configuration the kit was built with (VLAN, stream PCP, ...).
    [[nodiscard]] auto config() const noexcept -> AvbEntityAudioIOConfig const& { return config_; }

    /// The MSRP TSpec advertised for talker stream @p spec, one frame per class A interval: Milan v1.3
    /// Table 4.4's frame and drift byte for a @p milan entity, else srp_max_frame_size. AM824 is no Milan
    /// format and may carry a sample over nominal: srp_max_frame_size either way. The shaper's too.
    [[nodiscard]] static auto talker_tspec(StreamSpec const& spec, bool const milan) noexcept -> TSpec
    {
        if (!milan || spec.format.kind == StreamKind::am824) {
            return TSpec{.max_frame_size = srp_max_frame_size(spec.format), .max_interval_frames = 1};
        }
        return TSpec{
            .max_frame_size = milan_srp_max_frame_size(spec.format),
            .max_interval_frames = 1,
            .clock_drift_bytes = MILAN_TSPEC_SPARE_BYTES};
    }
    /// talker_tspec under this entity's profile (milan_profile()).
    [[nodiscard]] auto talker_tspec(StreamSpec const& spec) const noexcept -> TSpec { return talker_tspec(spec, milan_profile()); }

    // --- Stream socket health (after start()) ---------------------------------
    /// Why start() could not open the stream TX socket (empty: it opened); the kit carries on
    /// without it, a control-plane-only entity.
    [[nodiscard]] auto stream_tx_error() const noexcept -> std::error_code { return stream_tx_error_; }
    /// Why start() could not open the stream RX socket (empty: it opened, or
    /// the blob declares no stream inputs).
    [[nodiscard]] auto stream_rx_error() const noexcept -> std::error_code { return stream_rx_error_; }
    /// Why the xdp backend did not open when the auto backend fell back to
    /// rawnet; empty when it did not fall back.
    [[nodiscard]] auto stream_xdp_error() const noexcept -> std::error_code { return stream_xdp_error_; }
    /// Why the stream port carries no launch time although config.stream_launch_time
    /// asked for it (the NIC, kernel or probe refused it); empty otherwise.
    [[nodiscard]] auto stream_launch_time_error() const noexcept -> std::error_code { return stream_launch_time_error_; }
    /// The stream port, for what a host reads off it (backend, xdp counters,
    /// launch-time order). Acquire its Guard off the media thread.
    [[nodiscard]] auto stream_port(uint16_t const avb_interface = 0) noexcept -> StreamPort&
    {
        return stream_ports_.at(avb_interface);
    }
    /// The MAAP acquirer of the talker streams' addresses ("maap" address mode). Reactor thread. The kit
    /// installs its set_on_ready_changed() hook, which keeps the talker gates; a caller must not replace it.
    [[nodiscard]] auto maap(uint16_t const avb_interface = 0) noexcept -> MaapAddressAcquirer& { return maaps_.at(avb_interface); }
    [[nodiscard]] auto stream_port() const noexcept -> StreamPort const& { return stream_ports_[0]; }

    /// What the kit holds: the host, the stream paths, the per-stream tables (MemoryMap).
    void map_memory(nanoavb::MemoryMap& map, std::string_view at) const;

  private:
    /// Attach the stream behaviour to the host: MSRP advertise/withdraw (and the gate's listener feed),
    /// the ACMP talker log and listener connect/disconnect, the AEM GET_COUNTERS and GET_STREAM_INFO
    /// fills.
    void wire_stream_callbacks();
    /// The constructor's first step: the host runs on each of config.further_interfaces too, and each
    /// stream's ACMP goes by the interface its spec names (route_streams_by_interface). A failure is
    /// kept for start() to report (check_avb_interfaces).
    void add_further_interfaces(std::pmr::memory_resource* memory_resource);
    /// The clock source of the CRF input's redundant peer, which is_crf_clock_source() counts as the CRF's.
    void adopt_crf_pair_clock_source();
    /// The listener streams, room for the model's inputs from @p memory_resource; none for a model with none.
    void make_listener_streams(
        std::atomic<int64_t>& last_gptp_ns, StreamRxAudioSink* audio_sink, std::pmr::memory_resource* memory_resource);
    void route_streams_by_interface();
    /// Each interface's MSRP keeps a Talker Advertise record for every talker stream routed to it
    /// (MsrpHandler::keep_talker_records), and a Talker Advertise and a Talker Failed record for every
    /// stream input (keep_input_records). route_streams_by_interface() calls it.
    void keep_stream_records();
    /// Each interface's MVRP keeps a VLAN record for the VLAN of the entity's SR class Domain
    /// (MvrpHandler::keep_vlan_records). route_streams_by_interface() calls it.
    void keep_vlan_records();
    /// start() refuses an entity that could not add its interfaces, whose further interface is the
    /// first one again (check_distinct_interfaces), or whose model puts a stream on an AVB_INTERFACE no
    /// network interface is configured for: invalid_argument, said in the log.
    [[nodiscard]] auto check_avb_interfaces() -> Status;
    /// start() refuses talker specs that are not numbered from 0 with none left out, naming in the log
    /// the first index that is missing: invalid_argument. The host has one talker stream for each spec
    /// and seed_talker_streams() addresses it by the spec's index, so a spec past the last slot (an
    /// index left out, or one given twice) would be a stream with no stream ID and no destination.
    [[nodiscard]] auto check_talker_stream_indexes() -> Status;
    /// What start() checks of the model before anything is brought up: check_avb_interfaces(), then
    /// check_talker_stream_indexes().
    [[nodiscard]] auto check_model() -> Status;
    /// Milan v1.3 8.3.1: a further AVB interface on the network interface of AVB_INTERFACE 0, or with its
    /// MAC address, is refused. A MAC neither told nor readable (no such interface) is not compared.
    [[nodiscard]] auto check_distinct_interfaces() -> Status;
    /// AVB interface @p avb_interface's MAC where it is known: the one the configuration tells, else its NIC's.
    [[nodiscard]] auto known_interface_mac(uint16_t avb_interface) const -> std::optional<ieee::Eui48>;
    /// The MSRP of the AVB interface talker stream @p index is on (interface 0 for one the kit lacks).
    [[nodiscard]] auto talker_msrp(uint16_t index) noexcept -> nanoavb::MsrpHandler<>&;
    [[nodiscard]] auto talker_msrp(uint16_t index) const noexcept -> nanoavb::MsrpHandler<> const&;
    /// The MSRP of the talker stream whose StreamID is @p stream_id, interface 0's for none of them.
    [[nodiscard]] auto msrp_of_stream_id(nanoavb::StreamId const& stream_id) noexcept -> nanoavb::MsrpHandler<>&;
    /// The MAAP acquirer of the interface talker stream @p idx is on. Any thread (ready()).
    [[nodiscard]] auto maap_of_talker(uint16_t const idx) const noexcept -> MaapAddressAcquirer const&
    {
        return maaps_.at(host_.components().talker_stream_interface(idx));
    }
    /// The network interface of AVB interface @p avb_interface.
    [[nodiscard]] auto interface_name(uint16_t avb_interface) const noexcept -> std::string_view;
    /// The talker streams on AVB interface @p avb_interface, in table order.
    [[nodiscard]] auto talker_indices_on(uint16_t avb_interface) const -> sg14::inplace_vector<uint16_t, MAX_ENTITY_STREAMS>;
    /// The MAAP acquisition of the addresses of the streams on AVB interface @p avb_interface (none
    /// without streams there), its range file its own (maap_range_file).
    [[nodiscard]] auto setup_maap_on(uint16_t avb_interface, net::MessageReactor& reactor, TimePoint now) -> Status;
    /// Interface 0's range file as configured (or in the state directory); a further interface's, that
    /// name with "." and the interface's index after it.
    [[nodiscard]] auto maap_range_file(uint16_t avb_interface) -> std::string;
    /// open_stream_port() for AVB interface @p avb_interface.
    void open_stream_port_on(uint16_t avb_interface);
    /// The base of the stream IDs and MAAP of AVB interface @p avb_interface: its NIC's MAC (told,
    /// else read), else the entity id's high octets.
    [[nodiscard]] auto stream_base_mac(uint16_t avb_interface) const -> ieee::Eui48;
    /// Whether the entity runs a redundant pair of streams (Milan v1.3 8.2): on two AVB interfaces,
    /// a stream of its model names a redundant peer. GET_MILAN_INFO says REDUNDANCY then.
    [[nodiscard]] auto runs_redundant_streams() const noexcept -> bool;
    /// What every start puts back on each AVB interface's SRP: the configured Domain, valid stream
    /// addresses, the VID in force.
    void restore_srp_state(TimePoint now);

    /// AVB interface @p avb_interface's SRP handler's Class A Domain in force changed: adopted from the
    /// wire, or back to the configured one after a startup or Link Up (Milan
    /// v1.3 4.2.7.2.1). Move that interface's stream frames, MVRP and GET_AVB_INFO to it: each network
    /// has its own Domain (8.3.5).
    void follow_domain(uint16_t avb_interface, nanoavb::DomainInfo const& domain, TimePoint now);
    /// The NIC's receive VLAN filter holds @p vid in place of the Class A VID it held (interface 0).
    void follow_class_a_filter(uint16_t vid);

    /// Move the data plane, ACMP's stream picture and the Talker Advertises
    /// to @p domain's VLAN and priority (the follow_domain half that is the
    /// streams'; MVRP and GET_AVB_INFO are the caller's).
    /// MVRP of each AVB interface moves from @p old_vlan to @p new_vlan; the inputs' VIDs stay registered.
    void move_vlan_registrations(uint16_t avb_interface, uint16_t old_vlan, uint16_t new_vlan, TimePoint now);
    void move_talker_streams_to(uint16_t avb_interface, nanoavb::DomainInfo const& domain, TimePoint now);

    /// The MRP timers of both SRP handlers: Milan v1.3 Table 4.3's under the
    /// Milan profile, IEEE 802.1Q Table 10-7's otherwise.
    void apply_mrp_timers(bool milan);
    /// Give the AEM handler the GET_MILAN_INFO answer a Milan model makes, or
    /// none for any other model.
    void install_milan_info();
    /// Say in the ENTITY descriptor and in ADP what a Milan PAAD-AE is held
    /// to say of itself (Milan v1.3 5.3.3.1, 5.6.2).
    void advertise_milan_capabilities();
    /// The features_flags of GET_MILAN_INFO: the configuration's, with MVU_BINDING set under
    /// the Milan profile and clear under any other, and signal presence when reported.
    [[nodiscard]] auto milan_features_flags() const noexcept -> uint32_t;
    /// The CLOCK_DOMAINs the model has, at most AemCommandHandler::MAX_CLOCK_DOMAINS.
    [[nodiscard]] auto clock_domain_count() const -> size_t;
    /// @p text as a Milan version word, or @p fallback (logged against the
    /// configuration key @p key) when it is not dotted numbers.
    [[nodiscard]] auto milan_version_or(std::string const& text, uint32_t fallback, std::string_view key) -> uint32_t;
    /// Let go of the data plane start() built: the RX handler kept for an RX
    /// timer, the talker's and the listener's slots, then the port. What the
    /// next start() opens is then the whole of it, as on a first start.
    void close_streams() noexcept;
    /// What this start alone holds let go at stop(): its Link Up seen, its upstream offsets' reader.
    void end_start() noexcept;

    // --- AVB_INTERFACE and CLOCK_DOMAIN counters (Milan v1.3 5.4.2.25) -------
    /// The link went @p up, as the Link Up or Link Down the kit takes says: LINK_UP or LINK_DOWN.
    void count_link(bool up) noexcept;
    /// A grandmaster change, from interface 0's Announce handler or the gPTP stack's reports
    /// (notify_talker_of_transition): GPTP_GM_CHANGED when one is in force.
    void count_grandmaster(bool in_force) noexcept;
    /// Whether CLOCK_DOMAIN 0's media clock is locked now: while the CRF input is the clock source
    /// in force, whether that input is locked on its stream; otherwise whether a grandmaster is in
    /// force, the gPTP time the media clock is made on.
    [[nodiscard]] auto media_clock_locked() const -> bool;
    /// LOCKED or UNLOCKED when the media clock's state changed since the last cycle, unless the
    /// entity reports domain 0's lock (notify_clock_domain_locked).
    void count_media_clock();
    /// CLOCK_DOMAIN @p index is @p locked: a change is counted, and notified with the next counters.
    void count_clock_domain(uint16_t index, bool locked) noexcept;
    /// Whether CLOCK_DOMAIN @p index is in the model and within AvbEntityHost::MAX_CLOCK_DOMAINS.
    [[nodiscard]] auto has_counted_clock_domain(uint16_t index) const -> bool;
    /// The AVB interface's and the clock domains' counters, notified when they changed (Milan v1.3
    /// Table 5.20, as the stream counters are: under the Milan profile, once a second at most).
    void notify_entity_counters();
    /// Stream @p index's identity (ACMP), VLAN and priority (the domain in force) into @p info.
    void fill_talker_srp_identity(uint16_t index, nanoavb::TalkerStreamSrpInfo& info) const;
    /// Hand MSRP of AVB interface @p avb_interface the talker streams on it, once their addresses are final.
    void advertise_talker_streams(uint16_t avb_interface, TimePoint time);
    /// The same on each AVB interface whose streams are up (AvbEntityHost::streams_up).
    void advertise_talker_streams(TimePoint time);
    void withdraw_talker_streams(uint16_t avb_interface, TimePoint time);
    void withdraw_talker_streams(TimePoint time);
    /// Hand talker stream @p spec's parameters to the MSRP handler again at @p now (a changed
    /// TSpec, address or VLAN): it re-declares a declared stream, a waiting one stays waiting.
    void readvertise_talker(StreamSpec const& spec, TimePoint now);
    /// Before a probe declares talker @p idx: its parameters as they are now, unless it is declared.
    void refresh_waiting_talker(uint16_t idx, TimePoint now);
    /// SET_STREAM_INFO / SET_MAX_TRANSIT_TIME's offset @p offset_ns for talker @p idx: put in force
    /// (apply_presentation_offset), said in the log and saved. Its AEM status.
    [[nodiscard]] auto change_presentation_offset(uint16_t idx, uint32_t offset_ns) -> uint8_t;
    /// @p offset_ns put in force for talker stream @p idx: through on_presentation_offset_changed_
    /// where the entity installed it, else by the kit's own talker (shift_presentation). The offset
    /// is the stream's from then on when the status is SUCCESS.
    [[nodiscard]] auto apply_presentation_offset(uint16_t idx, uint32_t offset_ns) -> uint8_t;
    /// apply_presentation_offset() to @p idx and, for one of a redundant pair, to its peer too, both or
    /// neither (Milan v1.3 8.3.2.3.2), the peer's change notified after the response.
    [[nodiscard]] auto apply_pair_presentation_offset(uint16_t idx, uint32_t offset_ns) -> uint8_t;
    /// The SET_MAX_TRANSIT_TIME notification of stream output @p idx's offset now.
    void notify_presentation_offset(uint16_t idx);
    /// The kit's own way: the talker shifts the stream's timestamps by the difference from the
    /// configured offset, which the media clock carries. STREAM_IS_RUNNING while the stream is on
    /// the wire (Milan v1.3 5.4.2.30), BAD_ARGUMENTS past 0x7FFFFFFF.
    [[nodiscard]] auto shift_presentation(uint16_t idx, uint32_t offset_ns) -> uint8_t;
    /// The offsets controllers set, written to the file max-transit-times.
    void save_presentation_offsets();
    /// At a start: the offsets saved before the last stop are in force again.
    void restore_presentation_offsets();
    /// The AEM presentation offset store (SET_STREAM_INFO, SET and GET_MAX_TRANSIT_TIME).
    void wire_presentation_offsets();
    /// Which ACMP runs: IEEE 1722.1-2021's, or under the Milan profile Milan v1.3's
    /// (NanoAvbComponents::use_milan_acmp), with the transmit gate to match.
    void apply_acmp_profile(bool milan);
    /// What an ACQUIRE_ENTITY gets: exclusive or shared (config acquire_shared), and under the Milan
    /// profile none at all unless the profile is its variant that grants one (milan_grants_acquire).
    void apply_acquire_mode();
    /// The ACMP third of the stream callbacks, for whichever ACMP the components run.
    void wire_acmp_callbacks();
    /// IEEE 1722.1 ACMP: probes, the talker connection log, the listener's connect and disconnect.
    void wire_ieee_acmp_callbacks();
    /// Milan ACMP: what its talker and its listener ask of SRP, MAAP, gPTP and the AEM lock.
    void wire_milan_talker_callbacks();
    void wire_milan_listener_callbacks();
    /// The Milan listener's settle and its giving up of the SRP parameters, onto the stream
    /// inputs, with the Talker attribute each sink probed and its VLAN joined.
    void wire_milan_listener_connections(nanoavb::NanoAvbMilanAcmpListener& listener);
    /// What a sink with the SRP parameters @p srp follows in SRP.
    [[nodiscard]] static auto probed_talker(atdecc::MilanSrpParameters const& srp) noexcept -> nanoavb::TalkerMatch;
    /// Stream output @p stream_index has a destination address that is its to use (Milan v1.3
    /// 4.3.3.1, 5.5.4.1 step 3): MAAP has it and the SRP of the stream's interface has seen no conflict.
    [[nodiscard]] auto talker_addresses_valid(uint16_t stream_index) const noexcept -> bool;
    /// talker_addresses_valid() and stream output @p stream_index has a non-zero destination: else the
    /// Milan talker answers a probe TALKER_DEST_MAC_FAIL (Milan v1.3 Section 5.5.4.1 step 3).
    [[nodiscard]] auto talker_dest_mac_valid(uint16_t stream_index) const -> bool;
    /// REGISTERING_FAILED for stream output @p stream_index (Milan v1.3 Table 5.23).
    [[nodiscard]] auto talker_registering_failed(uint16_t stream_index) const -> bool;
    /// The entity is locked by a controller other than @p controller.
    [[nodiscard]] auto locked_out(ieee::Eui64 const& controller) const noexcept -> bool;
    /// This entity's gPTP grandmaster and domain on AVB interface @p avb_interface, as its own ADP there
    /// reports them.
    [[nodiscard]] auto own_gptp_state(uint16_t avb_interface) const noexcept -> atdecc::MilanGptpState;
    /// The Talker attribute SRP registers that matches @p srp (Milan v1.3 5.3.8.8).
    [[nodiscard]] auto talker_registration_for(atdecc::MilanSrpParameters const& srp) const -> atdecc::MilanTalkerRegistration;
    /// Stream input @p index as Milan v1.3 Table 5.8 reads it: its sink's binding and SRP
    /// parameters and the matching Talker attribute the port registers. nullopt for an entity
    /// whose connection management is not Milan's, and for an input it has no sink for.
    [[nodiscard]] auto milan_sink_stream_info(uint16_t index) const -> std::optional<MilanSinkStreamInfo>;
    /// Milan v1.3 Table 5.20: a GET_STREAM_INFO notification for each stream input whose stream
    /// ID, destination address, VLAN, accumulated latency, Talker attribute registration, failure
    /// code or bridge, connected state or started/stopped state is not what it was at the last
    /// call. The first call only looks. end_cycle() calls it; nothing is done for an entity whose
    /// connection management is not Milan's.
    void tell_changed_input_info();
    /// tell_changed_input_info() for stream input @p index.
    void tell_input_info_if_changed(uint16_t index);
    /// The same for the stream outputs (Milan v1.3 Table 5.20: the declaration state of the Talker
    /// attribute, the registration state of the Listener attribute, the stream's id, address and
    /// VLAN). The first call only looks; nothing is done for an entity whose connection management
    /// is not Milan's.
    void tell_changed_output_info();
    /// tell_changed_input_info(), then tell_changed_output_info(): end_cycle() calls it.
    void tell_changed_stream_info();
    /// A GET_STREAM_INFO notification for stream @p index of descriptor @p type when what
    /// told_stream_info() finds is not @p told, which then takes it; none while @p told is unset.
    void tell_stream_info_if_changed(uint16_t type, uint16_t index, std::optional<atdecc::aem::AemStreamInfoPayload>& told);
    /// The GET_STREAM_INFO answer of stream @p index of descriptor @p type without the format,
    /// which SET_STREAM_FORMAT notifies for itself; nullopt for a stream the entity has not.
    [[nodiscard]] auto told_stream_info(uint16_t type, uint16_t index) -> std::optional<atdecc::aem::AemStreamInfoPayload>;
    /// Stream output @p index as Milan v1.3 Table 5.9 reads it, from MSRP's state for its stream;
    /// nullopt for an entity whose connection management is not Milan's, or an index that is no
    /// stream output.
    [[nodiscard]] auto milan_source_stream_info(uint16_t index) const -> std::optional<MilanSourceStreamInfo>;
    /// What tell_changed_input_info() compares for stream input @p index: its GET_STREAM_INFO
    /// answer without the format, which SET_STREAM_FORMAT notifies for itself.
    [[nodiscard]] auto told_input_info(uint16_t index) -> std::optional<atdecc::aem::AemStreamInfoPayload>;
    /// A GET_STREAM_INFO notification for stream input @p index now, noted so that
    /// tell_changed_input_info() does not send what it says a second time.
    void notify_input_info(uint16_t index);
    /// A Milan sink's binding changed: the counters of an input bound or unbound, the stopped
    /// states (Milan v1.3 Sections 5.3.8.7, 5.3.8.10), and a save.
    void follow_milan_bindings();
    /// follow_input_bound() for every stream input.
    void follow_inputs_bound();
    /// Milan input @p index bound or unbound since last seen: its counters zeroed, or its lock let go.
    void follow_input_bound(uint16_t index);
    /// START_STREAMING or STOP_STREAMING was accepted for a stream.
    [[nodiscard]] auto on_streaming_changed(uint16_t type, uint16_t index, bool streaming) -> uint8_t;
    /// START_STREAMING (@p stopped false) or STOP_STREAMING for STREAM_OUTPUT @p index: stopped
    /// or started under IEEE 1722.1, NOT_SUPPORTED and nothing changed under the Milan profile.
    [[nodiscard]] auto start_or_stop_output(uint16_t index, bool stopped) -> uint8_t;
    /// START_STREAMING (@p stopped false) or STOP_STREAMING for STREAM_INPUT @p index: to its
    /// Milan sink, or straight to the input under IEEE 1722.1.
    void start_or_stop_input(uint16_t index, bool stopped);
    /// Whether STREAM_INPUT @p index is to discard its frames: a Milan sink bound with the
    /// stopped state (5.3.8.7), or an IEEE 1722.1 input after STOP_STREAMING.
    [[nodiscard]] auto input_stopped(uint16_t index) const noexcept -> bool;
    /// The input's stopped state set, logged and notified (GET_STREAM_INFO), when it changes.
    void set_input_stopped(uint16_t index, bool stopped);
    /// Every stream input given the stopped state input_stopped() says.
    void apply_input_stopped_states();
    /// A start is a power cycle to a Milan sink (Milan v1.3 5.5.1.4).
    void restart_milan_sinks(TimePoint now);
    /// The gate and the listener log through the control plane's logger.
    void log_to_control_plane();
    /// The file a kind of saved state goes in: @p named when the configuration names one; else,
    /// when @p wanted, the file @p name of the entity's state directory; else empty.
    [[nodiscard]] auto state_file(std::string const& named, std::string_view name, bool wanted) -> std::string;
    /// The entity's own state directory, made at the first call that needs it; empty when the
    /// machine has no state directory or it may not be written, which one status line then says.
    /// The entity's own state directory, made at the first call that needs
    /// it; empty when the machine has no state directory or it may not be
    /// written, which one status line then says.
    [[nodiscard]] auto entity_state_dir() -> std::string const&;
    /// Make the files of the entity's state directory this model's, before any is read: another
    /// model's are set aside (settle_entity_state_for_model). Nothing to do with no directory yet.
    void settle_state_for_model();
    /// Say in the log what settle_state_for_model() found, when it is worth a line.
    void note_state_model(StatusValue<EntityStateModel> const& settled);
    /// Say in a status line how many files set aside the model took a copy of, when it took any.
    void note_carried_over(size_t carried_over);
    /// A settled Milan input's VID joins MVRP and the NIC's VLAN filter at @p now (refcounted;
    /// the Class A VID is the host's), and leaves both when the last such input goes.
    void join_sink_vlan(uint16_t vid, TimePoint now);
    void leave_sink_vlan(uint16_t vid, TimePoint now);
    /// The talker spec index for @p stream_id, or nullopt.
    [[nodiscard]] auto talker_index_of(nanoavb::StreamId const& stream_id) const noexcept -> std::optional<uint16_t>;
    /// Talker stream @p idx's IEEE 1722.1 ACMP connection count to the gate, then admission re-read.
    void publish_talker_connections(uint16_t idx);
    [[nodiscard]] auto is_talker_index(uint16_t idx) const noexcept -> bool;
    [[nodiscard]] auto setup_maap_addresses(net::MessageReactor& reactor, TimePoint now) -> Status;
    /// The presentation offset a talker stream starts with.
    [[nodiscard]] auto default_presentation_offset_ns() const noexcept -> uint32_t;
    /// Recompute the admitted set at @p now after a gate input changed, or at the admission
    /// deadline; tell on_admission_changed_ when it differs from the one last told.
    void notify_admission(RawTimePoint now);
    /// Arm the admission deadline at the earliest grace end after @p now (none: disarmed).
    void arm_admission_deadline(RawTimePoint now) noexcept;
    /// At or past the admission deadline (@p now on the gate's clock), re-evaluate admission, so a
    /// grace that runs out with no MSRP or ACMP event still leaves the set and is told to the hook.
    /// Before it, nothing. end_cycle() calls it.
    void on_admission_timer(RawTimePoint now);
    /// Evaluate each talker stream's gate (evaluate_talker_gate()); tell on_talker_gate_changed_ each that moved.
    void notify_talker_gates() noexcept;
    /// Whether talker stream @p idx streams by the reactor's state: slot open, MAAP ready, admitted, not stopped.
    [[nodiscard]] auto evaluate_talker_gate(uint16_t idx) const noexcept -> bool;
    [[nodiscard]] auto static_dest_mac_for(StreamKind kind) const noexcept -> ieee::Eui48;
    /// The descriptor storage handler's CONTROL, streaming and clock source hooks.
    void install_storage_hooks();
    /// SET_CLOCK_SOURCE asked for @p source in clock domain @p domain. NOT_SUPPORTED, and nothing
    /// changed, for a source of domain 0 the entity cannot run (clock_source_runs()). Otherwise
    /// SUCCESS: domain 0's active source is @p source, its streams' media clock restarted when
    /// that is another, and the choice is saved.
    [[nodiscard]] auto change_clock_source(uint16_t domain, uint16_t source) -> uint8_t;
    /// The file the clock domains' chosen sources are saved in (Milan v1.3 5.3.11.1), empty when
    /// the machine has no state directory. To save, @p make the entity's own directory when it is
    /// not there; to load, only name the file.
    [[nodiscard]] auto clock_sources_file(bool make) -> std::string;
    /// Save every clock domain's source in force, clock domain @p domain's as @p source: the one
    /// a SET_CLOCK_SOURCE being answered is about to put in force.
    void save_clock_sources(uint16_t domain, uint16_t source);
    /// The clock sources saved before the last stop, back in force.
    void restore_clock_sources();

    // --- The entity name a controller set (Milan v1.3 5.3.13) ----------------
    /// The file the entity name is saved in, empty when the machine has no state directory;
    /// @p make as for clock_sources_file().
    [[nodiscard]] auto entity_name_file(bool make) -> std::string;
    /// A SET_NAME gave the entity the name @p name: it is saved, and accepted whether the save
    /// worked or not (an error line says when it did not).
    [[nodiscard]] auto save_entity_name(atdecc::aem::AtdeccString const& name) -> uint8_t;
    /// At a start: every later SET_NAME of the entity name is saved, and the name saved before
    /// the last stop, if any, is the entity's again.
    void restore_entity_name();
    /// The file of kind @p kind (entity_state_file) in the entity's state directory, empty when
    /// the machine has none. To save, @p make the entity's own directory when it is not there;
    /// to load, only name the file.
    [[nodiscard]] auto state_kind_file(std::string_view kind, bool make) -> std::string;

    // --- The group name and the object names a controller set (Milan v1.3 5.3.13) ---
    /// At a start: the names of 5.3.13 can be set with SET_NAME from here on, each change is
    /// saved, and the names saved before the last stop are in force again.
    void restore_user_names();
    /// @p saved put back into the descriptors; a status line counts the names of objects the
    /// model no longer has.
    void apply_user_names(SavedUserNames const& saved);
    /// The group name and every object name that is not the authored one, written to the file.
    void save_user_names();

    // --- The sampling rate a controller set (Milan v1.3 5.3.5.1) ---------------
    /// What follows a rate change the data plane took: a CRF stream followed is counted in events
    /// of @p rate, and the rate is saved.
    void follow_unit_rate(uint32_t rate);
    /// AUDIO_UNIT 0's rate @p rate written to the file sampling-rates.
    void save_sampling_rate(uint32_t rate);
    /// During a start, once the streams are open and before the saved input formats go back: the
    /// rate saved before the last stop is put in force as a SET_SAMPLING_RATE of it would be,
    /// through the entity's unit rate hook. No controller is registered yet, so none is told. An
    /// entity with no such hook keeps its one rate, and a status line says a saved rate was left.
    void restore_sampling_rates();
    /// One saved rate put back, with its status line.
    void restore_sampling_rate(SavedSamplingRate const& saved);

    // --- What the Milan vendor unique commands set (Milan v1.3 5.4.4.2, 5.4.4.4) ---
    /// At a start: each SET_SYSTEM_UNIQUE_ID and SET_MEDIA_CLOCK_REFERENCE_INFO that changes a
    /// setting is saved from here on, and the settings saved before the last stop are in force again.
    void restore_milan_settings();
    /// Each change of one of them is saved from here on.
    void watch_milan_settings();
    /// @p saved put back into the AEM handler; a status line counts the clock domains it did not take.
    void apply_milan_settings(SavedMilanSettings const& saved);
    /// The system unique id and every clock domain's settings that are not the defaults, written
    /// to the file milan-settings.
    void save_milan_settings();
    /// What the file should hold now.
    [[nodiscard]] auto milan_settings_to_keep() const -> SavedMilanSettings;

    // --- The Talker Advertises of the last run (IEEE 802.1Q 35.2.2.8) -------
    /// The file the stream outputs' declared Talker Advertises are kept in, empty when the machine
    /// has no state directory; @p make as for clock_sources_file().
    [[nodiscard]] auto talker_advertises_file(bool make) -> std::string;
    /// At a start: the MSRP handler is told what each stream output declared in the last run, so a
    /// stream whose parameters changed since is held back two LeaveAll periods from @p now.
    void restore_talker_holds(TimePoint now);
    /// Once a reactor cycle: each stream's held state to the gate, and the gate hooks told a change.
    void follow_talker_holds(RawTimePoint now);
    /// Stream @p spec's held state to the gate; whether it changed (a status line says so).
    [[nodiscard]] auto follow_talker_hold(StreamSpec const& spec) -> bool;
    /// What the status line says of a stream whose held state became @p held.
    [[nodiscard]] auto talker_hold_words(uint16_t index, nanoavb::StreamId const& stream_id, bool held) const -> logging::StrLit;
    /// About once a second: the file is written again when what it should hold has changed.
    void save_talker_advertises(int64_t now_ns);
    /// What the file should hold now: each stream's parameters as handed to MSRP, or, while a
    /// wait is running for the stream, the line the file already has for it.
    [[nodiscard]] auto talker_advertises_to_keep() const -> SavedTalkerAdvertises;
    /// What is kept for stream @p spec, nullopt for nothing.
    [[nodiscard]] auto talker_advertise_to_keep(StreamSpec const& spec) const -> std::optional<SavedTalkerAdvertise>;
    /// @p kept written to the file (when there is a state directory) and remembered as what it holds.
    void write_talker_advertises(SavedTalkerAdvertises const& kept);
    /// One saved clock source to its domain, when the model still lists it and the entity can
    /// still run it; a status line says so when not.
    void restore_clock_source(SavedClockSource const& saved);
    /// Once a reactor cycle: when the CRF stream the media clock follows restarted its media clock
    /// or was disrupted since the last look, clock domain 0's media clock restarted with it.
    void follow_crf_media_clock();
    /// ListenerStreams::crf_media_clock_events() of the CRF input the media clock follows, nullopt
    /// while it follows none: the CRF clock source is not the one in force, or locates no CRF input.
    [[nodiscard]] auto crf_media_clock_events() const -> std::optional<uint32_t>;
    /// START_STREAMING or STOP_STREAMING was accepted for a stream.
    [[nodiscard]] auto on_streaming_changed(uint16_t type, uint16_t index, bool streaming) -> uint8_t;
    /// START_STREAMING (@p stopped false) or STOP_STREAMING for STREAM_OUTPUT
    /// @p index: the talker's stream stopped or started under IEEE 1722.1,
    /// NOT_SUPPORTED and nothing changed under the Milan profile. The status
    /// of the command.
    [[nodiscard]] auto start_or_stop_output(uint16_t index, bool stopped) -> uint8_t;
    /// START_STREAMING (@p stopped false) or STOP_STREAMING for STREAM_INPUT
    /// @p index: to its Milan sink, or straight to the input under IEEE 1722.1.
    void start_or_stop_input(uint16_t index, bool stopped);
    /// Whether STREAM_INPUT @p index is to discard its frames: a Milan
    /// sink bound with the stopped state (5.3.8.7), or an IEEE 1722.1 input
    /// after STOP_STREAMING.
    [[nodiscard]] auto input_stopped(uint16_t index) const noexcept -> bool;
    /// The input's stopped state set, logged and notified (GET_STREAM_INFO), when it changes.
    void set_input_stopped(uint16_t index, bool stopped);
    /// Every stream input given the stopped state input_stopped() says.
    void apply_input_stopped_states();
    /// A Milan sink's binding changed: each input's stopped state, and its
    /// counters zeroed when it became bound.
    void follow_milan_bindings();
    void follow_inputs_bound();
    void follow_input_bound(uint16_t index);
    /// End the stream counters' observation interval once COUNTERS_INTERVAL_NS has passed since
    /// the last, at reactor-clock @p now_ns; under the Milan profile, at every COUNTERS_NOTIFY_FOLDS-th
    /// end, notify each stream descriptor whose counters changed since it was last told (GET_COUNTERS).
    /// The first call starts the first interval. end_cycle() calls it.
    /// The counters' fold when due, the CRF media clock, then the clock domain's lock, in that order.
    void follow_media_clock(int64_t now_ns);
    void poll_counters(int64_t now_ns);
    /// End the observation interval of every stream's counters, and at every
    /// COUNTERS_NOTIFY_FOLDS-th one notify those that changed.
    void fold_stream_counters();
    /// The stream outputs' and the stream inputs' halves of fold_stream_counters():
    /// each notes which descriptors' counters changed.
    void fold_output_counters();
    void fold_input_counters();
    /// Notify each stream descriptor whose counters changed since it was last
    /// told, under the Milan profile, and forget the changes under either.
    void notify_changed_counters();
    /// Whether the counters of stream descriptor @p index, noted in @p changed, are to be told now:
    /// they changed and the profile is Milan's. The note is cleared.
    [[nodiscard]] auto take_counters_change(std::array<bool, MAX_ENTITY_STREAMS>& changed, uint16_t index) const noexcept -> bool;
    /// Keep the signal presence STREAM_OUTPUT @p spec reports now, within its channels, as this
    /// fold's; true when it changed.
    [[nodiscard]] auto fold_output_presence(StreamSpec const& spec) noexcept -> bool;
    /// The channels of STREAM_OUTPUT @p index's format, 0 for an index the entity has no output for.
    [[nodiscard]] auto output_channels(uint16_t index) const noexcept -> uint16_t;
    /// SET_STREAM_FORMAT named, for a stream, a format its descriptor
    /// describes: the status of the command. A stream input takes another
    /// channel count (change_input_format); a stream output keeps the one
    /// format its serializer was made for, and any other is NOT_SUPPORTED.
    /// The storage handler's SET_STREAM_FORMAT and SET_SAMPLING_RATE hooks (the latter re-times AUDIO_UNIT 0's
    /// streams at its rate through the former, all or none: docs/AVB_ENTITY_KIT.md).
    [[nodiscard]] auto change_stream_format(uint16_t descriptor_type, uint16_t descriptor_index, uint64_t format) -> uint8_t;
    /// Whether a SET_STREAM_FORMAT of @p type re-shapes the kit's engines (kit_data_plane, and for an
    /// input the entity's format hook); else on_stream_format_changed() applies.
    [[nodiscard]] auto engines_follow_format(uint16_t type) const noexcept -> bool;
    [[nodiscard]] auto change_sampling_rate(uint16_t audio_unit, uint32_t rate) -> uint8_t;
    /// Without kit_data_plane: a stream input's format through the listener alone, saved in the
    /// stream-formats file; a stream output's is NOT_SUPPORTED (its serializer is made once).
    [[nodiscard]] auto on_stream_format_changed(uint16_t type, uint16_t index, uint64_t format) -> uint8_t;
    /// on_stream_format_changed() for a stream in no pair: an input takes another channel count, an output
    /// keeps its one format.
    [[nodiscard]] auto change_one_format(uint16_t type, uint16_t index, uint64_t format) -> uint8_t;
    /// For one of a redundant pair (Milan v1.3 8.3.2.3.1): both streams take @p format or neither does, the
    /// peer's change notified after the response.
    [[nodiscard]] auto change_pair_format(uint16_t type, uint16_t index, uint16_t peer, uint64_t format) -> uint8_t;
    [[nodiscard]] auto change_both_formats(uint16_t type, uint16_t index, uint16_t peer, uint64_t format) -> uint8_t;
    void finish_pair_format(uint16_t type, uint16_t index, uint16_t peer, uint64_t format);
    /// The redundant peer of stream @p index of descriptor @p type (Milan v1.3 8.2.5); nullopt for none.
    [[nodiscard]] auto redundant_peer_of(uint16_t type, uint16_t index) const noexcept -> std::optional<uint16_t>;
    /// STREAM_INPUT @p index to @p format: STREAM_IS_RUNNING while the input
    /// runs (input_running), NOT_SUPPORTED for a format the listener cannot
    /// be brought to; else the listener takes it and the inputs' formats
    /// are saved.
    [[nodiscard]] auto change_input_format(uint16_t index, uint64_t format) -> uint8_t;
    /// The format in force of stream (@p type, @p index), 0 without one.
    [[nodiscard]] auto current_stream_format(uint16_t type, uint16_t index) const -> uint64_t;
    /// The stream-formats file of the entity's state directory, the directory made with @p make; empty without one.
    /// The GET_STREAM_INFO answer for a stream: the talker's or the
    /// listener's picture of it, with the format now in force. False for a
    /// stream the entity does not have.
    [[nodiscard]] auto stream_info(uint16_t type, uint16_t index, atdecc::aem::AemStreamInfoPayload& out) -> bool;
    /// stream_info() of STREAM_OUTPUT @p index: the latency field by the layout the response goes
    /// out in, and no destination address claimed while an IEEE 1722.1 talker's is being probed.
    [[nodiscard]] auto output_stream_info(uint16_t index, atdecc::aem::AemStreamInfoPayload& out) -> bool;
    /// The current format of a stream as its descriptor has it; 0 for a stream the model does not have.
    [[nodiscard]] auto current_stream_format(uint16_t type, uint16_t index) -> uint64_t;
    /// The file the streams' current formats are saved in (Milan v1.3
    /// 5.3.7.1, 5.3.8.1), empty when the machine has no state directory.
    /// To save, @p make the entity's own directory when it is not there;
    /// to load, only name the file.
    [[nodiscard]] auto stream_formats_file(bool make) -> std::string;
    /// Every input's format, @p index's at @p format, saved (Milan v1.3 Section 5.3.8.1).
    /// Save every stream input's current format, STREAM_INPUT @p index
    /// having @p format: its descriptor takes that once the command's hook
    /// has returned.
    void save_input_formats(uint16_t index, uint64_t format);
    /// The saved input formats, each kept only when the listener and the model still accept it.
    /// The formats saved before the last stop, back to the stream inputs.
    void restore_input_formats();
    void restore_input_format(SavedStreamFormat const& saved);
    /// AUDIO_UNIT 0's idle audio streams at @p from, each at @p rate; else NOT_SUPPORTED (one on a port that
    /// converts no rates cannot follow, Milan v1.3 Section 5.4.2.13) or NO_RESOURCES (the class A budget).
    [[nodiscard]] auto retimed_formats(uint32_t from, uint32_t rate) const -> std::expected<RetimedFormats, uint8_t>;
    /// Stream @p index of the direction (@p output) added to @p out at @p rate when its format in force is
    /// at @p from in AUDIO_UNIT 0's domain; NOT_SUPPORTED when it lists no such format, STREAM_IS_RUNNING
    /// for a running input. The UnitRateFn decides for an output.
    [[nodiscard]] auto add_retimed(bool output, uint16_t index, uint32_t from, uint32_t rate, RetimedFormats& out) const -> uint8_t;
    /// The format in force of that stream when SET_SAMPLING_RATE from @p from moves it; else nullopt.
    [[nodiscard]] auto retimed_from(bool output, uint16_t index, uint32_t from) const -> std::optional<uint64_t>;
    /// @p word at @p rate when the stream lists it and may change; else the refusal's status.
    [[nodiscard]] auto retimed_to(bool output, uint16_t index, uint64_t word, uint32_t rate) const
        -> std::expected<uint64_t, uint8_t>;
    /// With kit_data_plane: stream @p spec added to @p out when the kit's engines follow; else as there.
    [[nodiscard]] auto add_own_retimed(bool output, StreamSpec const& spec, uint32_t from, uint32_t rate, RetimedFormats& out) const
        -> uint8_t;
    /// Stream @p spec's format at @p rate when it is idle and its descriptor lists it; else nullopt.
    [[nodiscard]] auto following_format(bool output, StreamSpec const& spec, uint32_t rate) const -> std::optional<uint64_t>;
    /// Whether that stream is AUDIO_UNIT 0's: in its clock domain, whichever port carries it.
    [[nodiscard]] auto in_unit_zero(bool output, uint16_t index) const noexcept -> bool;
    /// The rate of the unit holding that stream: AUDIO_UNIT 0's in force, else the one the kit was built with.
    [[nodiscard]] auto unit_rate_of(bool output, uint16_t index) const noexcept -> uint32_t;
    /// The data plane (on_unit_rate_changed_), then @p retimed in force with the unit at @p rate, the output
    /// mappings refreshed once; a refusal leaves both as they were.
    [[nodiscard]] auto retime_streams(uint32_t rate, RetimedFormats const& retimed) -> uint8_t;
    /// Without kit_data_plane: @p retimed in force in the descriptors alone, notified after the response.
    [[nodiscard]] auto retime_descriptors(uint32_t rate, RetimedFormats const& retimed) -> uint8_t;
    /// With kit_data_plane: the unit at @p rate, @p retimed through the kit's engines (retime_all), the output
    /// mappings refreshed, notified after the response.
    [[nodiscard]] auto retime_engines(uint32_t rate, RetimedFormats const& retimed) -> uint8_t;
    /// The queued format notifications sent once the command is answered, its controller left out
    /// (at once outside a command).
    void notify_after_response();
    /// Each of @p retimed at its new format, their notifications queued; a refusal puts the unit back at
    /// @p before and those changed back at their formats, and answers its status.
    [[nodiscard]] auto retime_all(uint32_t before, RetimedFormats const& retimed) -> uint8_t;
    /// The first @p changed of @p retimed back at their formats, then the data plane back at @p before.
    void undo_retimed(uint32_t before, RetimedFormats const& retimed, size_t changed);
    /// Stream format @p word as a SET_STREAM_FORMAT applies it (the handler's checks, change_stream_format()).
    [[nodiscard]] auto set_stream_word(uint16_t type, uint16_t index, uint64_t word) -> uint8_t;
    /// The re-timed streams' SET_STREAM_FORMAT notifications, to every registered controller.
    void flush_format_notifications();
    /// Re-shape the TX (@p output) or RX slot for @p spec.
    [[nodiscard]] auto reshape_stream(bool output, StreamSpec const& spec) -> Status;
    /// Whether the talkers fit the class A budget (see set_link_mbps) with STREAM_OUTPUT
    /// @p index at format @p word; a change that lowers the total always does.
    [[nodiscard]] auto talkers_fit(uint16_t index, uint64_t word) const noexcept -> bool;
    /// As talkers_fit() with every STREAM_OUTPUT of @p changed at its new format.
    [[nodiscard]] auto talkers_fit(std::span<RetimedFormat const> changed) const noexcept -> bool;
    /// Whether a map on a port that converts no rates names stream @p index of the direction (@p output): a static
    /// AUDIO_MAP, or an input's dynamic mapping; the kit's own output identity does not count.
    [[nodiscard]] auto stream_mapped(bool output, uint16_t index) const -> bool;
    /// Whether the identity the kit installed on a dynamic output port that converts no rates maps STREAM_OUTPUT
    /// @p index: a re-time that would leave the stream behind would unmap it under its stream.
    [[nodiscard]] auto identity_installed(uint16_t index) const -> bool;
    /// Whether stream port (@p port_type, @p port_index) sets ASYNC_ or SYNC_SAMPLE_RATE_CONV (Milan v1.3 Section 5.3.3.7).
    [[nodiscard]] auto port_converts(uint16_t port_type, uint16_t port_index) const -> bool;
    /// Whether stream @p index of that direction must stay at the unit's rate: mapped, and not an output
    /// under set_output_mappings_across_rates().
    [[nodiscard]] auto held_at_unit_rate(bool output, uint16_t index) const -> bool;
    /// The channels of stream @p stream_index the static AUDIO_MAPs of @p port_type's ports name (with
    /// @p unconverted_only, of the ports that convert no rates).
    [[nodiscard]] auto static_map_channels(uint16_t port_type, uint16_t stream_index, bool unconverted_only) const -> uint16_t;
    /// Stream @p port_index's channels in order onto port (@p port_type, @p port_index)'s cluster
    /// channels in order, as far as both go; none for a stream identity_spec() leaves out.
    [[nodiscard]] auto identity_mappings(uint16_t port_type, uint16_t port_index) const
        -> std::vector<nanoavb::DynamicAudioMapping>;
    /// The spec of the stream port (@p port_type, @p port_index)'s identity names; nullptr when it has none or it is
    /// at another rate than the unit's, unless the port converts or an output under set_output_mappings_across_rates.
    [[nodiscard]] auto identity_spec(uint16_t port_type, uint16_t port_index) const -> StreamSpec const*;
    /// Every dynamic output port onto its identity for the formats now in force.
    void refresh_output_mappings();
    /// Control-plane time @p time as the reactor's ns (the hooks are told the reactor's clock).
    [[nodiscard]] static auto steady_ns_of(TimePoint const time) noexcept -> int64_t
    {
        return std::chrono::duration_cast<std::chrono::nanoseconds>(time.time_since_epoch()).count();
    }
    /// The group an input pre-joins at start: the first talker output's of its audio kind, else none
    /// (the loopback topology listens on its own output group).
    [[nodiscard]] auto static_rx_group(StreamSpec const& spec) const noexcept -> ieee::Eui48;
    /// crf_recovery() to opened input @p spec when it is crf_recovery_input() and the host bound none.
    void bind_crf_recovery(StreamSpec const& spec);
    /// The recovery of the AM824 clock source that locates opened input @p spec to it, when there is
    /// one and the host bound none.
    void bind_stream_recovery(StreamSpec const& spec);
    /// The model's INPUT_STREAM clock sources at AM824 stream inputs into first_am824_clock_ and
    /// further_am824_clocks_. Constructor.
    void adopt_am824_clock_sources();
    /// The stream input whose lock is the media clock's (media_clock_locked()): the CRF input or the
    /// AM824 input whose clock source is in force; nullopt under any other source.
    [[nodiscard]] auto followed_input() const -> std::optional<uint16_t>;
    /// The STREAM_INPUT the CRF clock source locates when it is of the InputStream kind; nullopt
    /// otherwise, and with no CRF clock source.
    [[nodiscard]] auto crf_clock_source_input() const -> std::optional<uint16_t>;
    /// The CRF STREAM_INPUT crf_recovery() follows: the one an InputStream CRF clock source locates,
    /// none when that is no CRF input, and the first CRF input with no CRF clock source.
    [[nodiscard]] auto crf_recovery_input() const -> std::optional<uint16_t>;
    /// Whether stream input @p input (none: false) has locked onto its stream.
    [[nodiscard]] auto input_locked(std::optional<uint16_t> input) const -> bool;
    /// After a kind change, leave each input's pre-joined group that changed and join the new one.
    void rejoin_static_rx_groups();

    //
    // Construction phases
    //

    /// GET_MILAN_INFO's features and the outputs' signal presence (construction).
    void configure_milan();
    /// The IDENTIFY control shown on the configured LED (identify_led), when one is named.
    void show_identify_on_led();
    /// The IDENTIFY control went on or off: the LED follows, and the log says so.
    void on_identify_changed(bool identifying);
    /// The talker streams' ACMP identities, address validity and presentation offsets.
    void configure_talker_streams();
    /// The AEM and SRP behaviour the configured atdecc_profile selects (classic or milan13).
    void configure_profile();
    /// MVRP/MSRP for the configured Class A VLAN, and following a Domain's VID.
    void configure_class_a_domain();
    /// AVTP tu of AVB interface 0's streams after a gPTP stack's @p transition (IEEE 1722-2016 Clause
    /// 4.4.4.7): the usual window for a change, set while none is named, clear while this entity is the
    /// grandmaster; GPTP_GM_CHANGED counts a change and this entity becoming the grandmaster.
    /// The constructor's hooks: the storage handler's, then the audio mappings'.
    void install_hooks();
    /// What a start puts back for the stream inputs, in the order each needs the one before:
    /// the unit's rate, the inputs' formats, the ports' audio mappings.
    void restore_input_state();
    /// The host takes the grandmaster from ptp4l, or from the Announces, as gptp_grandmaster_source says.
    void follow_configured_grandmaster();
    /// The upstream offsets' readers, one for each AVB interface's ATDECC handler of this start, when
    /// set_on_upstream_max_transit_time() asks.
    void attach_transit_times();
    /// AVB interface @p avb_interface's reader made and served by its ATDECC handler; none without its handlers.
    void attach_transit_times_on(uint16_t avb_interface);
    /// The reader of the AVB interface stream input @p stream_index is on; nullptr with none.
    [[nodiscard]] auto transit_times_of(uint16_t stream_index) const -> TalkerTransitTimes*;
    /// A reader that sends through @p handlers' ATDECC handler and finds a talker's MAC in their discovery database.
    [[nodiscard]] auto make_transit_times(nanoavb::NanoAvbNetHandlers& handlers) -> std::unique_ptr<TalkerTransitTimes>;
    /// @p atdecc offers @p reader its AEM responses and ticks it.
    static void serve_transit_times(nanoavb::AtdeccNetHandler& atdecc, TalkerTransitTimes& reader);
    /// The binding of Milan sink @p stream_index while it is settled, or @p settling; nullptr otherwise.
    [[nodiscard]] auto settled_binding(uint16_t stream_index, bool settling) const -> atdecc::MilanBinding const*;
    /// The reader asked for Milan sink @p stream_index: @p settling, or settled with its talker rediscovered.
    auto ask_transit_time(uint16_t stream_index, bool settling) -> bool;
    /// The talker told whether AVB interface @p avb_interface's Announces name a grandmaster in force
    /// (@p in_force), as of the cycle's instant; none is lose_announced_grandmaster().
    void notify_talker_of_grandmaster(uint16_t avb_interface, bool in_force) noexcept;
    /// AVTP tu of AVB interface @p avb_interface's streams after its Announces timed out: on interface 0,
    /// clear at once when this entity is now its own grandmaster (its time base does not step); else set
    /// until a grandmaster is found.
    void lose_announced_grandmaster(uint16_t avb_interface);
    /// The storage handler's, the dynamic mappings' and the Milan talker's and listener's hooks.
    void wire_controller_hooks();
    void wire_storage_hooks();
    void wire_dynamic_mappings();
    /// The model's dynamic ports found, and the AEM handler told the output identity is the kit's to drop.
    void install_dynamic_maps();
    /// The ports of @p port_type with dynamic mappings (no AUDIO_MAP), in index order.
    [[nodiscard]] auto dynamic_ports(uint16_t port_type) const -> std::vector<uint16_t>;
    /// Give the AEM handler the store of the dynamic mappings and the hook each change of them
    /// goes through (change_audio_mappings).
    void watch_audio_mappings();
    /// A port's new mappings to the data plane, the entity's or the kit's; saved once in force.
    [[nodiscard]] auto change_audio_mappings(
        uint16_t port_type, uint16_t port_index, std::span<nanoavb::DynamicAudioMapping const> mappings) -> uint8_t;
    /// The kit's data plane for them: the listener hands stream input @p port_index on as they say.
    [[nodiscard]] auto route_port_mappings(
        uint16_t port_type, uint16_t port_index, std::span<nanoavb::DynamicAudioMapping const> mappings) -> uint8_t;
    /// The listener's channel table for stream input @p port_index, from its port's @p mappings.
    void follow_input_mappings(uint16_t port_index, std::span<nanoavb::DynamicAudioMapping const> mappings);
    /// @p fn(port_type, port_index) for each stream port of the configuration that has dynamic mappings.
    template <typename Fn>
    void for_each_dynamic_port(Fn const& fn) const;
    /// Whether the AEM handler's store of dynamic mappings is still the kit's. An entity that gave
    /// the handler its own (set_dynamic_audio_maps on components().aem_handler) keeps its
    /// mappings itself: the kit then seeds none and saves none.
    [[nodiscard]] auto keeps_audio_mappings() const noexcept -> bool;
    /// At a start, once the stream inputs have their formats: every dynamic port has the mappings
    /// saved for it, or those it has before a controller sets any (first_port_mappings). Nothing
    /// for an entity that keeps its mappings itself.
    void restore_audio_mappings();
    /// restore_audio_mappings() for the kit's own store.
    void restore_kept_audio_mappings();
    /// One port's, from @p saved when it names the port, and the listener's table for it.
    void restore_port_mappings(uint16_t port_type, uint16_t port_index, SavedAudioMappings const& saved);
    /// The port's mappings into the AEM handler's store: @p kept (the saved ones, nullptr when
    /// the file does not name the port) when they still hold, else its first ones.
    void seed_port_mappings(uint16_t port_type, uint16_t port_index, std::vector<nanoavb::DynamicAudioMapping> const* kept);
    /// A stream port input's cluster channels in order from the channels of the stream input of
    /// its index in order, as many as both have; a dynamic stream port output's, the kit's identity.
    /// its index in order, as many as both have; none for a stream port output.
    [[nodiscard]] auto first_port_mappings(uint16_t port_type, uint16_t port_index) const -> PortMappings;
    /// Every dynamic port's mappings to the file audio-mappings, port (@p port_type,
    /// @p port_index) with @p mappings, which the store takes only after the hook returns.
    void save_audio_mappings(uint16_t port_type, uint16_t port_index, std::span<nanoavb::DynamicAudioMapping const> mappings);
    /// A copy of the mappings the port holds now.
    [[nodiscard]] auto held_mappings(uint16_t port_type, uint16_t port_index) const -> std::vector<nanoavb::DynamicAudioMapping>;
    /// The AEM GET_COUNTERS and GET_STREAM_INFO fills.
    void wire_aecp_queries();
    /// The GET_STREAM_INFO answer for a stream: the talker's or the
    /// listener's picture of it, with the format now in force. False for a
    /// stream the entity does not have.
    [[nodiscard]] auto stream_info(uint16_t type, uint16_t index, atdecc::aem::AemStreamInfoPayload& out) -> bool;
    /// stream_info() of STREAM_OUTPUT @p index: the latency field by the layout the response goes
    /// out in, and no destination address claimed while an IEEE 1722.1 talker's is being probed.
    [[nodiscard]] auto output_stream_info(uint16_t index, atdecc::aem::AemStreamInfoPayload& out) -> bool;
    /// One saved format to its input, when the model still describes it
    /// and the listener takes it; else the input stays as authored, and a
    /// status line says so.
    void restore_input_format(SavedStreamFormat const& saved);

    //
    // Stream formats and mappings
    //

    /// Stream @p port_index's @p channels onto @p port's cluster channels in order, as far as both go.
    [[nodiscard]] auto cluster_identity_mappings(
        uint16_t port_index, atdecc::aem::DescriptorStreamPort const& port, uint16_t channels) const
        -> std::vector<nanoavb::DynamicAudioMapping>;
    /// change_stream_format() for a known stream whose format changes: checks, installs, announces.
    [[nodiscard]] auto reformat_stream(uint16_t type, StreamSpec& spec, StreamSpec const& updated) -> uint8_t;
    /// The AEM status refusing @p spec's change to @p updated (Milan v1.2 Section 5.4.2.7); SUCCESS if none.
    [[nodiscard]] auto stream_format_refusal(bool output, StreamSpec const& spec, StreamSpec const& updated) const -> uint8_t;
    /// Whether the port maps let a stream adopt @p updated (Milan v1.2 Section 5.4.2.27).
    [[nodiscard]] auto mappings_allow_format(bool output, StreamSpec const& updated) const -> bool;
    /// Reshape the stream path, then the entity's data plane; either refusing undoes both.
    [[nodiscard]] auto install_stream_format(uint16_t type, bool output, StreamSpec& spec, StreamSpec const& updated) -> uint8_t;
    /// After a format change: the runtime format, the output identity map, the log and the TSpec.
    void announce_stream_format(uint16_t type, uint64_t before, StreamSpec const& updated);

    //
    // Declarations and registrations
    //

    /// End the stream counters' observation interval once COUNTERS_INTERVAL_NS has passed since
    /// the last, at reactor-clock @p now_ns; under the Milan profile, at every COUNTERS_NOTIFY_FOLDS-th
    /// end, notify each stream descriptor whose counters changed since it was last told (GET_COUNTERS).
    /// The first call starts the first interval. end_cycle() calls it.
    /// The counters' fold when due, the CRF media clock, then the clock domain's lock, in that order.
    void follow_media_clock(int64_t now_ns);
    void poll_counters(int64_t now_ns);
    /// End the observation interval of every stream's counters, and at every
    /// COUNTERS_NOTIFY_FOLDS-th one notify those that changed.
    void fold_stream_counters();
    /// The stream outputs' and the stream inputs' halves of fold_stream_counters():
    /// each notes which descriptors' counters changed.
    void fold_output_counters();
    void fold_input_counters();
    /// Notify each stream descriptor whose counters changed since it was last
    /// told, under the Milan profile, and forget the changes under either.
    void notify_changed_counters();
    /// Whether the counters of stream descriptor @p index, noted in @p changed, are to be told now:
    /// they changed and the profile is Milan's. The note is cleared.
    [[nodiscard]] auto take_counters_change(std::array<bool, MAX_ENTITY_STREAMS>& changed, uint16_t index) const noexcept -> bool;
    /// Keep the signal presence STREAM_OUTPUT @p spec reports now, within its channels, as this
    /// fold's; true when it changed.
    [[nodiscard]] auto fold_output_presence(StreamSpec const& spec) noexcept -> bool;
    /// Every talker stream gated at once (no grace): its Talker Advertise was withdrawn.
    void notify_all_talkers_withdrawn();

    //
    // start() and stop() phases
    //

    /// The stream port's configuration on @p backend, from the kit's.
    [[nodiscard]] auto stream_port_config(std::string_view backend) const -> StreamPortConfig;
    /// The control plane up, its stream callbacks wired, the declarations started.
    [[nodiscard]] auto start_control(net::MessageReactor& reactor, TimePoint now) -> Status;
    // start()'s steps, in order.
    [[nodiscard]] auto bring_up_control_plane(net::MessageReactor& reactor, TimePoint now) -> Status;
    /// What every start puts back: the configured Domain, valid stream
    /// addresses, the stream callbacks, the VID, and Milan sinks at startup.
    void restore_control_state(TimePoint now);
    /// A SET_CONTROL of CONTROL @p control_index the storage handler took: its bound handler's
    /// verdict (SUCCESS with none), and a kept control's new value noted for saving.
    [[nodiscard]] auto control_changed(uint16_t control_index, std::span<uint8_t const> value) -> uint8_t;
    /// The kept controls' values saved when a change of one waits and the pacer's second is over.
    void save_control_values_if_due(int64_t now_ns);
    /// Every kept control a controller has set, to control-values in the state directory.
    void save_control_values();
    /// The CONTROL of the model whose blob symbol code is @p symbol_code, nullopt when it has none.
    [[nodiscard]] auto control_of_symbol(uint32_t symbol_code) const -> std::optional<uint16_t>;
    /// @p value as the measured value of the read-only CONTROL @p control_index, the registered
    /// controllers told when it changed (publish_control_value). False when it was refused.
    auto publish_measured(uint16_t control_index, std::span<uint8_t const> value) -> bool;
    /// One unsolicited GET_CONTROL response of CONTROL @p control_index with the values @p value.
    void tell_measured_control(uint16_t control_index, std::span<uint8_t const> value);
    /// The items of a reading, INT16 each, one after another as a GET_CONTROL carries them.
    using Readings = sg14::inplace_vector<uint8_t, MAX_SAVED_CONTROL_VALUE_OCTETS>;
    static constexpr size_t READING_ITEM_OCTETS = sizeof(int16_t);
    /// A CONTROL of the model that shows a reading, and the power of ten its units carry: the scale
    /// its items are written in (-1 for tenths).
    struct ReadingControl
    {
        uint16_t index{0};
        int8_t multiplier{0};
    };
    /// The current items of the reading CONTROL @p control_index: what was measured last, or else
    /// what the model authors.
    [[nodiscard]] auto current_readings(uint16_t control_index) const -> Readings;
    /// @p value as item @p item of @p readings.
    static void put_reading(Readings& readings, size_t item, int16_t value);
    /// @p readings as the measured values of CONTROL @p control_index: the registered controllers
    /// are told once, of all its items, when any of them changed. The control's descriptor is served
    /// with the u bit of its value type set while not @p every_item_read (IEEE 1722.1-2021 7.3.6.1:
    /// the value "is not known or does not yet exist"), and without it once every item was.
    void publish_readings(uint16_t control_index, Readings const& readings, bool every_item_read);
    /// What end_cycle() does for the controls: a kept value saved when its save is due, and the host's
    /// sensors read when a reading is.
    void follow_controls(int64_t now_ns);
    /// The host's sensors read and shown when a reading is due (config sensors_period_ms): each
    /// reading the model has a control for, and no other. end_cycle() calls it.
    void poll_host_sensors(int64_t now_ns);
    /// The model's controls for the host's readings, by their symbols, and the sensors the
    /// configuration names.
    void find_host_sensor_controls();
    /// The CONTROL of @p symbol when the model has one that shows readings (shows_readings): an
    /// array of INT16 items. A reading is put in no other.
    [[nodiscard]] auto reading_control(std::string_view symbol) const -> std::optional<ReadingControl>;
    void publish_temperatures();
    /// The temperatures of the sensors the configuration names as the items of @p readings, in the
    /// scale of @p multiplier. The number of items read.
    [[nodiscard]] auto take_temperatures(Readings& readings, int8_t multiplier) const -> size_t;
    void publish_cpu_usage();
    /// The usage of each CPU between the readings @p before and @p now of its times, as its item of
    /// @p readings in the scale of @p multiplier. The number of items read.
    [[nodiscard]] static auto take_cpu_usages(
        Readings& readings, CpuTimesByNumber const& before, CpuTimesByNumber const& now, int8_t multiplier) -> size_t;
    /// The saved control values back in force (keep_control_value), each as a SET_CONTROL of it.
    void restore_control_values();
    void restore_control_value(SavedControlValue const& saved);
    /// The first part of a stop: what waits to be saved, then the streams and their gates.
    void stop_data_plane();
    /// What the state directory kept of the last run and a start reads back: the clock sources,
    /// and the Talker Advertises a changed stream has to wait out.
    void restore_saved_state(TimePoint now);
    void restart_milan_sinks(TimePoint now);
    /// The gate and the listener log through the control plane's logger.
    void log_to_control_plane();
    /// The talker's tu on each AVB interface follows the grandmaster of that interface's Announce
    /// handler of this start, none at first.
    void follow_grandmaster();
    /// The same of AVB interface @p avb_interface alone.
    void follow_grandmaster_of(uint16_t avb_interface);
    /// Where the TX kick runs, as the configuration says and the port allows, and the frames spread with it.
    void choose_tx_kick();
    /// The stream frames spread (stream_shaping), when the TX kick runs off the media tick
    /// (@p kicked_elsewhere): they wait for their departures in the talker's hold.
    void spread_stream_frames(bool kicked_elsewhere);
    /// AVB interface 1's grandmaster from its own ptp4l (gptp_ptp4l_uds_1), for an entity on two interfaces.
    void follow_interface_1_ptp4l();
    /// The socket of AVB interface 1's ptp4l: gptp_ptp4l_uds_1, "auto" made the gptp@ instance's.
    [[nodiscard]] auto interface_1_ptp4l_uds() const -> std::string;
    /// The host takes the grandmaster from ptp4l, or from the Announces, as gptp_grandmaster_source says.
    void follow_configured_grandmaster();
    /// The upstream offsets' readers, one for each AVB interface's ATDECC handler of this start, when
    /// set_on_upstream_max_transit_time() asks.
    void attach_transit_times();
    /// AVB interface @p avb_interface's reader made and served by its ATDECC handler; none without its handlers.
    void attach_transit_times_on(uint16_t avb_interface);
    /// The reader of the AVB interface stream input @p stream_index is on; nullptr with none.
    [[nodiscard]] auto transit_times_of(uint16_t stream_index) const -> TalkerTransitTimes*;
    /// The reader asked for Milan sink @p stream_index: @p settling, or settled with its talker rediscovered.
    auto ask_transit_time(uint16_t stream_index, bool settling) -> bool;
    /// What follows the control plane's start, in order: the reader, the saved control state, the grandmaster.
    void attach_control_plane(TimePoint now);
    /// Loggers, the local ATDECC socket and the saved settings, before the control plane starts.
    void prepare_control_plane();
    /// config_.default_mcr_priorities onto the MVU handler's clock domains (Milan v1.3 Section 7.6.1.1).
    void apply_default_mcr_priorities();
    /// MAAP's addresses in "maap" mode (none offered until defended) and the declarations' timer.
    [[nodiscard]] auto start_declarations(net::MessageReactor& reactor, TimePoint now) -> Status;
    /// The TX slots, the stream port, the listener streams and the TX path, in that order.
    [[nodiscard]] auto start_data_plane(net::MessageReactor& reactor) -> Status;
    /// One TX slot per talker stream, with the identity the ACMP model carries.
    /// A reader that sends through @p handlers' ATDECC handler and finds a talker's MAC in their discovery database.
    [[nodiscard]] auto make_transit_times(nanoavb::NanoAvbNetHandlers& handlers) -> std::unique_ptr<TalkerTransitTimes>;
    /// @p atdecc offers @p reader its AEM responses and ticks it.
    static void serve_transit_times(nanoavb::AtdeccNetHandler& atdecc, TalkerTransitTimes& reader);
    /// The binding of Milan sink @p stream_index while it is settled, or @p settling; nullptr otherwise.
    [[nodiscard]] auto settled_binding(uint16_t stream_index, bool settling) const -> atdecc::MilanBinding const*;
    /// The talker told whether a grandmaster is in force on AVB interface @p avb_interface
    /// (@p in_force), as of now.
    void notify_talker_of_grandmaster(uint16_t avb_interface, bool in_force) noexcept;
    /// On config_.net_backend unless the host opened it already. Not fatal when it does not
    /// open: the entity keeps its control plane.
    void open_stream_port();
    [[nodiscard]] auto claim_stream_addresses(net::MessageReactor& reactor, TimePoint now) -> Status;
    [[nodiscard]] auto open_streams(net::MessageReactor& reactor) -> Status;
    [[nodiscard]] auto open_talker_streams() -> Status;
    /// The stream port on config_.net_backend (one the host opened before start(),
    /// a test port, is kept), the auto backend's rawnet when xdp does not open;
    /// errors recorded (stream_tx_error()).
    void open_stream_port();
    /// The stream port on config_.net_backend (StreamPort::open_resolved()), its xdp and launch-time
    /// refusals kept (stream_xdp_error(), stream_launch_time_error()).
    [[nodiscard]] auto open_configured_stream_port() -> Status;
    /// Log what open_stream_port() ended with.
    void log_stream_port();
    /// The talker's TX on the stream port, and where its kick comes from.
    void open_stream_tx();
    /// The RX slots on the stream port, the VLAN filter and the saved bindings.
    [[nodiscard]] auto start_listener_streams(net::MessageReactor& reactor) -> Status;
    [[nodiscard]] auto open_listener_streams(net::MessageReactor& reactor) -> Status;
    /// Open stream input @p spec; the group it joins from the start (zero: none).
    [[nodiscard]] auto open_listener_stream(StreamSpec const& spec) -> StatusValue<ieee::Eui48>;
    /// crf_recovery() to opened input @p spec when it is crf_recovery_input() and the host bound none.
    void bind_crf_recovery(StreamSpec const& spec);
    /// The recovery of the AM824 clock source that locates opened input @p spec to it, when there is
    /// one and the host bound none.
    void bind_stream_recovery(StreamSpec const& spec);
    /// The model's INPUT_STREAM clock sources at AM824 stream inputs into first_am824_clock_ and
    /// further_am824_clocks_. Constructor.
    void adopt_am824_clock_sources();
    /// What the constructor takes from the state directory: the files are held to this model
    /// (settle_state_for_model), then the clock sources are adopted.
    void adopt_saved_state(uint16_t initial_clock_source, std::optional<uint16_t> crf_clock_source_index);
    /// The constructor's clock sources: the authored one in force, the CRF clock source, the AM824 one.
    void adopt_clock_sources(uint16_t initial_clock_source, std::optional<uint16_t> crf_clock_source_index);
    /// The stream input whose lock is the media clock's (media_clock_locked()): the CRF input or the
    /// AM824 input whose clock source is in force; nullopt under any other source.
    [[nodiscard]] auto followed_input() const -> std::optional<uint16_t>;
    /// The STREAM_INPUT the CRF clock source locates when it is of the InputStream kind; nullopt
    /// otherwise, and with no CRF clock source.
    [[nodiscard]] auto crf_clock_source_input() const -> std::optional<uint16_t>;
    /// The CRF STREAM_INPUT crf_recovery() follows: the one an InputStream CRF clock source locates,
    /// none when that is no CRF input, and the first CRF input with no CRF clock source.
    [[nodiscard]] auto crf_recovery_input() const -> std::optional<uint16_t>;
    /// Whether stream input @p input (none: false) has locked onto its stream.
    [[nodiscard]] auto input_locked(std::optional<uint16_t> input) const -> bool;
    void attach_listener_rx(std::span<ieee::Eui48 const> rx_groups, net::MessageReactor& reactor);
    /// The listener receives on each AVB interface's stream port, @p rx_groups joined on interface 0's.
    void attach_rx_ports(std::span<ieee::Eui48 const> rx_groups, net::MessageReactor& reactor);
    /// The TX path, the diagnostics, then each talker gate open now told.
    void finish_start();
    void report_inert_controls();
    /// One RX slot per listener stream, the CRF recovery input and the static RX groups.
    [[nodiscard]] auto open_listener_streams() -> Status;
#if defined(__linux__)
    /// Bind the listener's VLAN filter control (rtnetlink), warning when it cannot.
    void open_listener_vlan_filter();
#endif

    //
    // A kit data plane's settings - Milan v1.3 Sections 5.3.5.1, 5.3.7.1, 5.3.8.1, 5.3.11.1
    //

    /// With kit_data_plane: the state directory's sampling rate, stream formats and clock sources back in force
    /// through their commands (restore_data_plane_values), and every later format change saved
    /// (save_data_plane_formats). Without it the storage handler and the listener restore them. Before the
    /// entity shows itself to the network.
    void restore_data_plane_settings();
    /// The saved rate, then the formats, then the clock sources, each through its SET command.
    void restore_data_plane_values();
    /// The state directory's file of @p kind read by @p load; empty when there is none or it cannot be
    /// read (logged, and the file then left unwritten this run: left_unread).
    template <typename Saved>
    [[nodiscard]] auto load_saved(StatusValue<Saved> (*load)(std::string const&), std::string_view kind) -> Saved;
    /// Before saved formats or rates go back (@p reshaped): the dynamic input ports emptied, which name channels
    /// of the formats in force; restore_audio_mappings() gives them their mappings again.
    void restore_formats_unmapped(bool reshaped);
    /// SET @p command of descriptor (@p type, @p index) to @p value, as a controller's; a refusal is logged.
    void apply_saved_value(uint16_t command, uint16_t type, uint16_t index, std::span<uint8_t const> value);
    void apply_saved_sampling_rates(std::span<SavedSamplingRate const> rates);
    void apply_saved_stream_formats(std::span<SavedStreamFormat const> formats);
    void apply_saved_clock_sources(std::span<SavedClockSource const> sources);
    /// Whether the file of @p kind could not be read at this start: it is not written over this run.
    [[nodiscard]] auto left_unread(std::string_view kind) const noexcept -> bool;
    /// Each stream's format away from the model's, and add_unit_formats().
    [[nodiscard]] auto data_plane_formats() const -> SavedStreamFormats;
    /// With AUDIO_UNIT 0 off its authored rate, every audio stream of it not yet in @p formats, at its format.
    void add_unit_formats(SavedStreamFormats& formats) const;
    /// With kit_data_plane: data_plane_formats() written to the stream-formats file when they differ from the
    /// last read or written (Milan v1.3 Sections 5.3.7.1, 5.3.8.1). Reactor thread.
    void save_data_plane_formats();
    // --- AVB_INTERFACE and CLOCK_DOMAIN counters (Milan v1.3 5.4.2.25) -------
    /// The link went @p up, as the Link Up or Link Down the kit takes says: LINK_UP or LINK_DOWN.
    void count_link(bool up) noexcept;
    /// A change of grandmaster interface 0's Announce handler reports: GPTP_GM_CHANGED when one is in
    /// force.
    void count_grandmaster(bool in_force) noexcept;
    /// Whether CLOCK_DOMAIN 0's media clock is locked now: while the CRF input is the clock source
    /// in force, whether that input is locked on its stream; otherwise whether a grandmaster is in
    /// force, the gPTP time the media clock is made on.
    [[nodiscard]] auto media_clock_locked() const -> bool;
    /// LOCKED or UNLOCKED when the media clock's state changed since the last cycle.
    void count_media_clock();
    /// The AVB interface's and the clock domain's counters, notified when they changed (Milan v1.3
    /// Table 5.20, as the stream counters are: under the Milan profile, once a second at most).
    void notify_entity_counters();
    /// GET_COUNTERS of AVB_INTERFACE or CLOCK_DOMAIN @p index; false for one the model lacks.
    [[nodiscard]] auto fill_entity_counters(
        uint16_t descriptor_type, uint16_t descriptor_index, uint32_t& valid, std::array<uint32_t, 32>& counters) const -> bool;
    /// Stream @p index's identity (ACMP), VLAN and priority (the domain in force) into @p info.
    void fill_talker_srp_identity(uint16_t index, nanoavb::TalkerStreamSrpInfo& info) const;
    void advertise_talker_streams(TimePoint time);
    [[nodiscard]] auto setup_maap_addresses(net::MessageReactor& reactor, TimePoint now) -> Status;

    void map_stream_paths(nanoavb::MemoryMap& map, std::string_view at) const;
    void map_per_stream(nanoavb::MemoryMap& map, std::string_view at) const;
    void map_tables(nanoavb::MemoryMap& map, std::string_view at) const;

    AvbEntityAudioIOConfig const& config_;
    StreamSpecs talker_specs_;
    /// The VLAN adopted from the wire (adopt_domain), 0 while it is the configured one.
    std::array<uint16_t, nanoavb::MAX_AVB_INTERFACES> active_vlan_ids_{};
    StreamSpecs listener_specs_;
    /// Each input's pre-joined group (static_rx_group), by listener_specs_ position, from start().
    sg14::inplace_vector<ieee::Eui48, MAX_ENTITY_STREAMS> rx_static_groups_{};
    uint32_t sample_rate_;   ///< AUDIO_UNIT 0's rate in force
    uint32_t initial_rate_;  ///< the rate the kit was built with: every other unit's
    bool retiming_{false};   ///< a rate change re-timing its streams: one mapping refresh at its end
    uint32_t link_mbps_{1000};
    bool output_mappings_across_rates_{false};  ///< set_output_mappings_across_rates()
    /// The owning entity's blob-backed descriptor handler; carries the
    /// built-ins the kit's lifecycle/CONTROL hooks dispatch from.
    nanoavb::DescriptorStorageHandler& storage_handler_;

    /// The stream ports' dynamic audio mappings: the AEM handler in host_ changes them, so they
    /// stand before it and go after it.
    nanoavb::DynamicAudioMaps audio_maps_{};
    nanoavb::AudioMappingsChangedFn on_audio_mappings_changed_{};
    /// restore_audio_mappings() has run: the ports had their first mappings once.
    bool first_mappings_given_{false};

    /// Reusable AVB control plane: talker/listener stream counts from the
    /// blob, 4 max listeners per talker stream.
    AvbEntityHost host_;
    /// AUDIO_UNIT 0 as the blob has it (its clock domain); nullopt without one.
    std::optional<atdecc::aem::DescriptorAudioUnit> unit_zero_;
    /// Another AUDIO_UNIT is in unit 0's clock domain: no stream is unit 0's alone, so its rate stays.
    bool unit_zero_shares_domain_{false};

    /// Per-stream transmit gate (MSRP listener declaration + grace). Binds config_ + components.
    TalkerGate gate_;
    /// Talker streams an AEM hook re-advertises at the next timer pass (this hook is told no time).
    std::bitset<MAX_ENTITY_STREAMS> readvertise_pending_{};
    /// What the kit's timer reaches the kit through (start(); stop()
    /// drops it and the timer finishes).
    std::shared_ptr<AvbEntityKit* const> declaration_timer_token_{};
    /// Per talker stream presentation time offset (written on the reactor,
    /// read by the data plane and GET_STREAM_INFO).
    std::array<std::atomic<uint32_t>, MAX_ENTITY_STREAMS> presentation_offset_ns_{};
    PresentationOffsetFn on_presentation_offset_changed_{};
    ClockSourceFn on_clock_source_changed_{};
    bool applying_local_clock_source_{false};  ///< request_clock_source(): the hook is not asked
    /// The STREAM_PORT_INPUTs with dynamic mappings, and the STREAM_PORT_OUTPUTs.
    std::vector<uint16_t> dynamic_input_ports_{};
    std::vector<uint16_t> dynamic_output_ports_{};
    /// @p mappings seeded on dynamic port (@p port_type, @p port_index), without the hook; the AEM
    /// status, the port as it was unless SUCCESS.
    [[nodiscard]] auto put_mappings(uint16_t port_type, uint16_t port_index, std::span<nanoavb::DynamicAudioMapping const> mappings)
        -> uint8_t;
    StreamFormatFn on_stream_format_changed_{};
    UnitRateFn on_unit_rate_changed_{};
    /// Streams (descriptor type, index) a rate change re-timed, notified after its response.
    sg14::inplace_vector<std::pair<uint16_t, uint16_t>, 2 * MAX_ENTITY_STREAMS> format_notifications_{};
    /// With kit_data_plane: what the stream-formats file holds, as last read or written.
    SavedStreamFormats saved_formats_{};
    /// With kit_data_plane: the kinds whose file could not be read at this start (left_unread).
    sg14::inplace_vector<std::string_view, 3> unread_kinds_{};
    /// The VIDs connected or settled inputs use, each with its count.
    sg14::inplace_vector<std::pair<uint16_t, uint16_t>, MAX_ENTITY_STREAMS> sink_vlans_{};
    /// The VID each settled Milan input joined (join_sink_vlan), by STREAM_INPUT; 0: none.
    std::array<uint16_t, MAX_ENTITY_STREAMS> input_vid_{};
    /// The admitted set last told (notify_admission), and the hook told it.
    AdmittedStreams admitted_{};
    AdmissionChangedFn on_admission_changed_{};
    std::optional<RawTimePoint> admission_deadline_{};  ///< see admission_deadline()
    /// The reactor-clock half of the pair last told (tell_cycle_time); the gate holds the RAW half.
    int64_t cycle_ns_{0};
    /// Each talker stream's gate as last evaluated (notify_talker_gates), and the hook told its changes.
    std::array<bool, MAX_ENTITY_STREAMS> talker_gates_{};
    TalkerGateFn on_talker_gate_changed_{};
    /// The end of the counters' observation interval (end_cycle), unset before the first.
    std::optional<int64_t> next_counters_fold_ns_{};
    /// The host's own readings (avb_entity_host_sensors.hpp): the two read-only CONTROLs of the model
    /// that show them and the sensors the temperature control's items are of, found at the first
    /// poll, and the CPU times of the reading before.
    struct HostSensorControls
    {
        std::optional<ReadingControl> temperature{};
        std::optional<ReadingControl> cpu_usage{};
        std::vector<std::string> temperature_sensors{};
        CpuTimesByNumber cpu_times{};
    };
    HostSensorControls host_sensors_{};
    /// When the host's sensors are read next (end_cycle), unset before the first reading.
    std::optional<int64_t> next_host_sensor_poll_ns_{};
    /// The intervals ended since the descriptors were last notified (fold_stream_counters).
    unsigned counters_folds_{0};
    /// The stream inputs and outputs whose counters changed since they were last notified.
    std::array<bool, MAX_ENTITY_STREAMS> input_counters_changed_{};
    std::array<bool, MAX_ENTITY_STREAMS> output_counters_changed_{};
    /// AVB_INTERFACE 0's and each CLOCK_DOMAIN's counters (Milan v1.3 5.3.6.3, 5.3.11.2), kept for the
    /// life of the kit, and whether each changed since its last notification.
    AvbInterfaceCounters interface_counters_{};
    std::array<ClockDomainCounters, AvbEntityHost::MAX_CLOCK_DOMAINS> domain_counters_{};
    bool interface_counters_changed_{false};
    std::array<bool, AvbEntityHost::MAX_CLOCK_DOMAINS> domain_counters_changed_{};
    /// The CLOCK_DOMAINs whose lock the entity reports (notify_clock_domain_locked).
    std::array<bool, AvbEntityHost::MAX_CLOCK_DOMAINS> domain_lock_reported_{};
    /// Each stream input as tell_changed_input_info() last found it; unset before its first look.
    std::array<std::optional<atdecc::aem::AemStreamInfoPayload>, MAX_ENTITY_STREAMS> input_info_told_{};
    /// Each stream output as tell_changed_output_info() last found it; unset before its first look.
    std::array<std::optional<atdecc::aem::AemStreamInfoPayload>, MAX_ENTITY_STREAMS> output_info_told_{};
    /// Each Milan stream input's bound state as last followed (follow_input_bound).
    std::array<bool, MAX_ENTITY_STREAMS> input_bound_{};
    /// Each stream output's Milan counters, by observation interval (reactor thread).
    std::array<StreamOutputIntervals, MAX_ENTITY_STREAMS> output_counters_{};
    /// Each stream output's signal presence within its channels as of the last fold, to tell a
    /// change (TalkerStreams::signal_presence).
    std::array<std::optional<uint64_t>, MAX_ENTITY_STREAMS> output_presence_{};
    /// entity_state_dir()'s answer once asked for; unset before.
    std::optional<std::string> entity_state_dir_{};

    /// The port every stream frame of each AVB interface goes through, backend from
    /// config_.net_backend or opened by the host (stream_port()). Declared before the talker, the listener and the
    /// RX handler, which hold them by reference. One array of them all: an array of none would still
    /// take a port's room in some standard libraries, and a build for one interface keeps no second.
    std::array<StreamPort, nanoavb::MAX_AVB_INTERFACES> stream_ports_{};

    /// Stream TX path: spec-shaped serializer slots + TX counters + capture
    /// recorder on stream_port_. Binds the ENTITY's media clock + gPTP atomic.
    nanoavb::ModelPtr<TalkerStreams> talker_;

    /// Stream RX path (only allocated when the blob declares stream inputs).
    nanoavb::ModelPtr<ListenerStreams> listener_{};

    /// The stream RX socket handler when config.stream_rx_rt_timer keeps it
    /// out of the reactor (drained via drain_stream_rx()).
    /// Each AVB interface's, kept the same way and drained with the others by drain_stream_rx().
    std::array<std::unique_ptr<net::Pollable>, nanoavb::MAX_AVB_INTERFACES> rt_rx_handlers_{};

    /// What opening the stream TX / RX sockets failed with (see stream_tx_error()).
    std::error_code stream_tx_error_{};
    std::error_code stream_rx_error_{};
    std::error_code stream_xdp_error_{};
    std::error_code stream_launch_time_error_{};

    /// MAAP dynamic-address acquisition (active only in "maap"
    /// stream_address_mode; ready() defaults true for static MACs).
    std::array<MaapAddressAcquirer, nanoavb::MAX_AVB_INTERFACES> maaps_{};
    UpstreamTransitFn on_upstream_transit_{};  ///< set_on_upstream_max_transit_time()
    /// This start's, by AVB interface: each one's senders on its interface's handler.
    std::array<std::unique_ptr<TalkerTransitTimes>, nanoavb::MAX_AVB_INTERFACES> transit_times_{};
    std::array<bool, nanoavb::MAX_AVB_INTERFACES> link_up_{};  ///< see link_up()
    /// Why the host could not run on config.further_interfaces (add_further_interfaces); empty when it can.
    std::error_code interfaces_error_{};

    /// CRF-input media-clock recovery: fed by the CRF stream input's
    /// timestamps on the RX/reactor thread; consulted by media_rate() on the
    /// media thread when the CRF clock source is active.
    CrfClockRecovery crf_recovery_;
    /// The LED that shows the IDENTIFY control, when the configuration names one (identify_led).
    std::optional<IdentifyLed> identify_led_{};
    /// Holds the media clock on the CRF stream's phase while media_rate() follows it. Media thread only.
    CrfPhaseFollower crf_phase_{};
    /// An INPUT_STREAM clock source at an AM824 input, and the input.
    struct Am824ClockSource
    {
        uint16_t source;
        uint16_t input;
    };
    /// One such source's media clock: recovered from the input's timestamps on the RX thread, and the
    /// follower that holds the media clock on its phase while the source is in force (media thread).
    struct Am824Clock
    {
        explicit Am824Clock(uint32_t const sample_rate, std::optional<Am824ClockSource> const at = std::nullopt)
            : located{at}
            , recovery{CrfClockRecovery::Config{.event_rate_hz = sample_rate}}
        {}
        std::optional<Am824ClockSource> located;  ///< fixed at construction
        CrfClockRecovery recovery;
        CrfPhaseFollower phase{};
    };
    /// The clock of am824_clock_source(), its place unset for a model with none, and those of the
    /// model's further ones. The list is made in the constructor and not changed after.
    Am824Clock first_am824_clock_;
    std::pmr::list<Am824Clock> further_am824_clocks_;
    /// The one of them that CLOCK_SOURCE @p source is, nullptr for none. Media and reactor threads.
    [[nodiscard]] auto am824_clock_of(uint16_t const source) noexcept -> Am824Clock*
    {
        auto const is_it = [source](Am824Clock const& clock) { return clock.located && (clock.located->source == source); };
        if (is_it(first_am824_clock_)) {
            return &first_am824_clock_;
        }
        auto const further = std::ranges::find_if(further_am824_clocks_, is_it);
        return further != further_am824_clocks_.end() ? &*further : nullptr;
    }
    /// media_rate(), in either form of the rate and of the tick's gPTP time @p tick (CrfPhaseFollower::rate).
    template <typename Rate, typename Time>
    [[nodiscard]] auto followed_rate(Rate const base, Time const tick) noexcept -> Rate
    {
        auto const active = active_clock_source_.load(std::memory_order_acquire);
        if (is_crf_clock_source(active)) {
            return crf_phase_.rate(crf_recovery_.estimate(), base, media_clock_, tick);
        }
        if (auto* const clock = am824_clock_of(active); clock != nullptr) {
            return clock->phase.rate(clock->recovery.estimate(), base, media_clock_, tick);
        }
        return base;
    }
    /// The AM824 STREAM_INPUT that CLOCK_SOURCE @p source locates; nullopt when it is none of them.
    [[nodiscard]] auto am824_clock_input(uint16_t source) const noexcept -> std::optional<uint16_t>;
    /// The one of them located at STREAM_INPUT @p input, the first when several are; nullptr for none.
    [[nodiscard]] auto am824_clock_at(uint16_t input) noexcept -> Am824Clock*;
    /// The media clock generator and the gPTP time of its last tick, as the constructor was
    /// handed them: what crf_phase_ compares the CRF stream's timestamps with.
    ptpclient::MediaClockGenerator const& media_clock_;
    WakeTime<MediaGptpClock> media_gptp_ns_;
    /// The CLOCK_DOMAIN's active clock-source index. Written by the
    /// SET_CLOCK_SOURCE apply callback (reactor thread), read per tick by
    /// the media thread.
    std::atomic<uint16_t> active_clock_source_{0};
    std::optional<uint16_t> crf_clock_source_index_{};
    /// The clock source of the CRF input's redundant peer (is_crf_clock_source()). Fixed at construction.
    std::optional<uint16_t> crf_pair_clock_source_{};
    /// What each CLOCK_SOURCE of the model is, by descriptor index. Fixed at construction.
    ClockSourceKinds clock_source_kinds_;
    /// The External clock sources run_clock_source() named, by descriptor index.
    std::bitset<MAX_CLOCK_SOURCES> external_clock_sources_run_{};
    /// crf_media_clock_events() at the last cycle's look; nullopt while the media clock followed no CRF input.
    std::optional<uint32_t> crf_media_clock_events_seen_{};
    /// The local real-time clock last told (tell_realtime); unset when told none.
    std::optional<int64_t> realtime_told_ns_{};
    /// Each AVB interface's link speed last told (tell_link_speed), in Mbit/s; unset when told none.
    std::array<std::optional<uint32_t>, nanoavb::MAX_AVB_INTERFACES> link_mbps_told_{};
    /// The TSpec frame size stream output @p spec is declared with.
    [[nodiscard]] auto talker_max_frame_size(StreamSpec const& spec) const noexcept -> uint16_t;

    /// What the talker-advertises file holds: read at the start, then what was last written.
    SavedTalkerAdvertises kept_talker_advertises_{};
    /// The stream outputs have been handed to MSRP with their final addresses in this run.
    bool talker_streams_handed_{false};
    /// When save_talker_advertises() next looks (reactor cycle time, ns).
    int64_t talker_advertises_look_ns_{0};

#if defined(__linux__)
    /// The listener's VIDs on the NIC's VLAN filter: start()'s own client
    /// (when no other control was bound), declared before the table whose
    /// links it deletes on destruction.
    std::unique_ptr<net::vlan::VlanLinkClient> vlan_client_{};
    /// Every VID the listener receives on, refcounted: the Class A VID's hold, and one per settled input.
    VlanFilterTable<MAX_ENTITY_STREAMS + 1> vlan_filters_{host_.ctl_log()};
    uint16_t class_a_filtered_{0};  ///< the Class A VID vlan_filters_ holds for the SR class
#endif

    /// Symbol-bound control handlers (kit phase 4): resolved bindings carry
    /// the CONTROL descriptor index; unresolved ones stay inert (diag at start).
    struct ControlBinding
    {
        uint32_t symbol{0};
        uint16_t control_index{0};
        bool resolved{false};
        ControlChangedFn fn{};
    };
    /// Room for a frequency, a gain and a mute control of each of eight tones
    /// (avb_entity_tone_controls.hpp) and eight more.
    static constexpr size_t MAX_CONTROL_BINDINGS = 32;
    sg14::inplace_vector<ControlBinding, MAX_CONTROL_BINDINGS> control_bindings_{};
    /// The CONTROL descriptor indexes whose values are kept across a restart (keep_control_value).
    sg14::inplace_vector<uint16_t, MAX_SAVED_CONTROL_VALUES> kept_controls_{};
    /// A kept control's value is written to the state directory at most once in this long.
    static constexpr int64_t CONTROL_VALUES_SAVE_PERIOD_NS = 1'000'000'000;
    SavePacer control_values_pacer_{CONTROL_VALUES_SAVE_PERIOD_NS};
};

/// Whether this build reads the host's sensors for the model's temperature and CPU usage CONTROLs:
/// true for STATUSBAR_HOST_SENSORS=procfs, false for none, which marks those CONTROLs unknown.
[[nodiscard]] auto host_sensors_are_read() noexcept -> bool;

}  // namespace statusbar::avb_entity
