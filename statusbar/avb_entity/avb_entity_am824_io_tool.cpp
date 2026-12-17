// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// AVB Entity AM824 I/O Tool - Runs an AVB entity with N-channel AM824 audio and DSP
//
// Usage: avb_entity_am824_io_tool [options]
//
// On Linux with hardware PTP:
//   avb_entity_am824_io_tool --ptp.driver=linuxptp --ptp.device=/dev/ptp0 --descriptor-storage=entity.bin
//
// On any platform (uses system clock):
//   avb_entity_am824_io_tool --ptp.driver=system --descriptor-storage=entity.bin
//
// This tool instantiates AvbEntityAm824IO which provides:
// - One N-channel 48 kHz AM824 listener stream (input)
// - One N-channel 48 kHz AM824 talker stream (output)
// - Configurable DSP biquad filter (peak EQ)
// - Full ATDECC support (ADP, ACMP, AECP/AEM)
// - gPTP synchronization
// - MVRP/MSRP stream reservation

#include "statusbar/avb_entity/avb_entity_am824_io.hpp"
#include "statusbar/avb_entity/avb_entity_blob_file.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_media_timer.hpp"
#include "statusbar/avb_entity/avb_entity_option_range.hpp"
#include "statusbar/avb_entity/avb_entity_reactor_clock.hpp"
#include "statusbar/avb_entity/avb_entity_service_timer.hpp"
#include "statusbar/avb_entity/avb_entity_version.hpp"
#include "statusbar/buffer/stream_utils.hpp"
#include "statusbar/config/config.hpp"
#include "statusbar/gptp/gptp_format.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_published.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/itc/itc_telemetry_counter.hpp"
#include "statusbar/logging/logging_collector.hpp"
#include "statusbar/logging/logging_sink.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/ptpclient/ptpclient.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iterator>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <system_error>
#include <vector>

namespace {

using namespace statusbar;
using TimePoint = sm::TimePoint;

//
// File loading helper
//

auto load_file(std::filesystem::path const& path) -> std::vector<uint8_t>
{
    std::ifstream file{path, std::ios::binary | std::ios::ate};
    auto const size = file ? avb_entity::blob_file_size(file.tellg()) : std::nullopt;
    if (!size.has_value()) {
        return {};
    }
    std::vector<uint8_t> data(*size);
    statusbar::stream_read(file.seekg(0), data);
    return data;
}

//
// Configuration
//

struct Config
{
    // PTP timer configuration
    ptpclient::PtpAppConfig ptp_app;

    // The first option given a value outside its range (avb_entity_option_range.hpp)
    avb_entity::OptionRangeNote option_range{};

    // The media timer's timing contract (media_timer.*)
    avb_entity::MediaTimerOptions media_timer{};

    // AVB Entity configuration
    avb_entity::AvbEntityAm824IOConfig entity{
        // entity_id unset → derived per-node from the NIC MAC at startup (so two
        // nodes don't collide); overridable with --entity.id.
        .entity_id = ieee::Eui64{},
        .entity_model_id = ieee::Eui64{0x70, 0xB3, 0xD5, 0xED, 0xCF, 0x00, 0x00, 0x00},
        // interface_name has no default — --interface is required.
        // JDKS OUI-36 multicast (NOT the 91:E0:F0 MAAP pool, which must be claimed
        // via MAAP before use); like the audio_io tool's range.
        .talker_dest_mac = {0x71, 0xB3, 0xD5, 0xED, 0xCF, 0xF1},
        .vlan_id = 2,
        .filter_freq_hz = 1000.0,
        .filter_gain_db = 0.0,  // Unity gain by default
        .filter_q = 0.707,      // Butterworth Q
        .entity_name = "AVB AM824 IO Tool",
        .firmware_version = std::string{statusbar::avb_entity::build_version},
    };

    // Descriptor storage path
    std::string descriptor_storage_path;

    // Runtime options
    bool verbose{true};
    bool dump_stats_on_exit{true};
};

//
// Argument Specifications
//

void add_entity_options(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<ieee::Eui64>(
        "entity.id", "Entity ID (EUI-64)", config.entity.entity_id, [&](auto v) { config.entity.entity_id = v; });
    specs.add<ieee::Eui64>("entity.model_id", "Entity Model ID (EUI-64)", config.entity.entity_model_id, [&](auto v) {
        config.entity.entity_model_id = v;
    });
    specs.add_device(
        "interface", "Network interface (required, e.g. eth0)", "", [&](auto v) { config.entity.interface_name = std::string{v}; });
    specs.add<std::string>("entity.name", "Entity name (shown in ATDECC controllers)", config.entity.entity_name, [&](auto v) {
        config.entity.entity_name = v;
    });
    specs.add<uint16_t>("vlan_id", "VLAN ID for AVB streams", config.entity.vlan_id, [&](auto v) { config.entity.vlan_id = v; });
    specs.add<std::string>(
        "descriptor-storage", "Path to descriptor storage .bin file (required)", config.descriptor_storage_path, [&](auto v) {
            config.descriptor_storage_path = v;
        });
}

void add_net_options(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<std::string>(
        "net.backend",
        "Stream packet I/O: rawnet (default; AF_PACKET, any platform), mmap (PACKET_MMAP rings, Linux), xdp "
        "(AF_XDP on one NIC queue, Linux) or auto (xdp, else rawnet). The ATDECC control plane keeps its own raw "
        "socket regardless.",
        config.entity.net_backend,
        [&](auto v) { config.entity.net_backend = std::string{v}; });
    specs.add<uint32_t>("net.xdp_queue", "NIC queue for net.backend=xdp (default 0)", config.entity.net_xdp_queue, [&](auto v) {
        config.entity.net_xdp_queue = v;
    });
}

void add_address_options(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<ieee::Eui48>(
        "talker.dest_mac",
        "Talker destination multicast MAC under stream.address_mode=static",
        config.entity.talker_dest_mac,
        [&](auto v) { config.entity.talker_dest_mac = v; });
    specs.add<std::string>(
        "stream.address_mode",
        "Where the talker's destination address comes from: maap (the default; the IEEE 1722-2025 Annex B pool, "
        "as Milan has it) or static (talker.dest_mac)",
        config.entity.stream_address_mode,
        [&](auto v) { config.entity.stream_address_mode = std::string{v}; });
}

void add_stream_rx_options(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<bool>(
        "stream_rx.rt_timer",
        "Drain the AM824 stream RX on a dedicated SCHED_FIFO timer (its own isolated core) instead of the shared "
        "reactor -- deterministic low-latency draining stamps ingress against a fresh gPTP wake time, eliminating "
        "spurious LATE_TIMESTAMP from reactor scheduling jitter. Default true; false = reactor. Wants a spare isolated core",
        config.entity.stream_rx_rt_timer,
        [&](auto v) { config.entity.stream_rx_rt_timer = v; });
    specs.add<int64_t>(
        "stream_rx.cpu",
        "CPU core for the RX timer thread (stream_rx.rt_timer); isolated + distinct from the media timer",
        static_cast<int64_t>(config.entity.stream_rx_cpu_affinity),
        [&](auto v) {
            config.entity.stream_rx_cpu_affinity = avb_entity::option_as<int>(config.option_range, "stream_rx.cpu", v);
        });
    specs.add<uint64_t>(
        "stream_rx.period_us",
        "RX drain tick period in microseconds (stream_rx.rt_timer). Default 50",
        static_cast<uint64_t>(config.entity.stream_rx_period_us),
        [&](auto v) { config.entity.stream_rx_period_us = static_cast<uint32_t>((v < 5) ? 5 : ((v > 1000) ? 1000 : v)); });
}

void add_stream_options(args::ArgumentSpecs& specs, Config& config)
{
    add_net_options(specs, config);
    add_address_options(specs, config);
    add_stream_rx_options(specs, config);
}

void add_filter_options(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<double>("filter.freq_hz", "Filter center frequency (Hz)", config.entity.filter_freq_hz, [&](auto v) {
        config.entity.filter_freq_hz = v;
    });
    specs.add<double>(
        "filter.gain_db", "Filter gain (dB, negative=cut, positive=boost)", config.entity.filter_gain_db, [&](auto v) {
            config.entity.filter_gain_db = v;
        });
    specs.add<double>("filter.q", "Filter Q factor", config.entity.filter_q, [&](auto v) { config.entity.filter_q = v; });
}

void add_run_options(args::ArgumentSpecs& specs, Config& config)
{
    add_filter_options(specs, config);
    avb_entity::add_media_timer_arg_specs(specs, config.media_timer);
    specs.add<bool>("verbose", "Enable verbose output", config.verbose, [&](auto v) { config.verbose = v; });
    specs.add<bool>("dump_stats_on_exit", "Dump timer statistics on exit", config.dump_stats_on_exit, [&](auto v) {
        config.dump_stats_on_exit = v;
    });
}

auto build_arg_specs(Config& config) -> args::ArgumentSpecs
{
    args::ArgumentSpecs specs;
    ptpclient::add_ptp_arg_specs(specs, config.ptp_app);
    add_entity_options(specs, config);
    add_stream_options(specs, config);
    add_run_options(specs, config);
    return specs;
}

//
// Help and Usage
//

void print_usage(char const* program_name, args::ArgumentSpecs const& specs)
{
#if defined(__linux__)
    static constexpr std::array<std::string_view, 3> examples{
        "--ptp.driver=linuxptp --ptp.device=/dev/ptp0 --descriptor-storage=entity.bin",
        "--interface=eth0 --filter.gain_db=-6 --descriptor-storage=entity.bin",
        "--ptp.driver=system --descriptor-storage=entity.bin",
    };
#else
    static constexpr std::array<std::string_view, 2> examples{
        "--interface=eth0 --filter.gain_db=-6 --descriptor-storage=entity.bin",
        "--ptp.driver=system --descriptor-storage=entity.bin",
    };
#endif
    config::default_print_usage(
        program_name,
        specs,
        "AVB Entity AM824 I/O Tool\n"
        "Runs an AVB entity with N-channel AM824 audio passthrough and DSP processing.",
        examples);

    std::print(stderr, "\nPress Ctrl-C to stop.\n");
}

//
// Configuration Display
//

void print_entity_config(Config const& config, avb_entity::AvbEntityAm824IO const& entity)
{
    std::print("AVB Entity AM824 I/O Tool\n");
    std::print("=========================\n");
    std::print("Descriptor Storage: {}\n", config.descriptor_storage_path);
    std::print("Entity ID:        {}\n", ieee::to_string(config.entity.entity_id).view());
    std::print("Entity Model ID:  {}\n", ieee::to_string(config.entity.entity_model_id).view());
    std::print("Entity Name:      {}\n", config.entity.entity_name);
    std::print("Interface:        {}\n", config.entity.interface_name);
    std::print("VLAN ID:          {}\n", config.entity.vlan_id);
    std::print("Talker Dest MAC:  {}\n", ieee::to_string(config.entity.talker_dest_mac).view());
    std::print("Channels:         {}\n", entity.channels());
    std::print("\nDSP Filter:\n");
    std::print("  Frequency:      {:.1f} Hz\n", config.entity.filter_freq_hz);
    std::print("  Gain:           {:.1f} dB\n", config.entity.filter_gain_db);
    std::print("  Q:              {:.3f}\n", config.entity.filter_q);
    std::print("\nAudio Format:\n");
    std::print("  Sample Rate:    {} Hz\n", avb_entity::AvbEntityAm824IO::SAMPLE_RATE);
    std::print("  Channels:       {}\n", entity.channels());
    std::print("  Samples/Packet: {}\n", avb_entity::AvbEntityAm824IO::SAMPLES_PER_PACKET);
}

//
// Main Loop Result
//

struct MainLoopResult
{
    int exit_code{EXIT_SUCCESS};
    stats::AtomicWakeStats::Snapshot wake_stats{};
    int64_t compensation_ns{0};
    int64_t recovery_count{0};
    int64_t missed_cycles{0};
};

//
// Main Loop with PTP Timer
//

/// The tool's main loop: the media timer (and the optional RX timer) on their
/// SCHED_FIFO threads; the reactor, the state watchdog, the grandmaster edge
/// and the telemetry on this thread.
class MainLoop
{
  public:
    MainLoop(
        net::MessageReactor& reactor_, ptpclient::PtpAppContext& ctx_, avb_entity::AvbEntityAm824IO& entity_, Config const& config_)
        : reactor{reactor_}
        , ctx{ctx_}
        , entity{entity_}
        , config{config_}
        , net_handlers{entity.net_handlers()}
        , had_grandmaster{net_handlers != nullptr ? net_handlers->gptp_handler().has_grandmaster() : false}
    {
        result.compensation_ns = ctx.compensation_ns;
        contract = avb_entity::take_media_contract(
            {.period = PACKET_PERIOD,
             .presentation_offset_ns = avb_entity::AvbEntityAm824IO::PRESENTATION_OFFSET_NS,
             .compensation = realtime::Nanoseconds{ctx.compensation_ns}},
            config.media_timer);
    }

  private:
    // Packet rate timer period: 6 samples @ 48 kHz = 125 µs
    static constexpr realtime::Nanoseconds PACKET_PERIOD{125'000};
    // What the log calls the two timers.
    static constexpr std::string_view MEDIA_TIMER_NAME{"media timer"};
    static constexpr std::string_view RX_TIMER_NAME{"stream RX timer"};
    // Watchdog timeout configuration (gPTP lock only; there is no VLAN gate).
    static constexpr auto GPTP_LOCK_TIMEOUT = std::chrono::seconds{10};

    /// One wake of the media timer, on its SCHED_FIFO thread.
    void on_wake(StatusValue<ptpclient::TimerWakeInfo> const& wake_info)
    {
        if (!wake_info) {
            timer_error_count.add(1);
            return;
        }

        // Process audio (DSP and packet handling)
        auto const tick = avb_entity::media_tick(*wake_info, contract.has_value());
        entity.process_audio(TimePoint{tick.gptp.time_since_epoch()}, tick.raw);

        last_wake_count.publish(wake_info->wake_count);
        last_wake_error_ns.publish(wake_info->error_ns());
    }

    // Create PTP timer for realtime audio packet handling
    [[nodiscard]] auto make_timer()
    {
        return avb_entity::make_entity_timer(
            ctx,
            {.contract = contract, .period = PACKET_PERIOD, .cpu = ctx.cpu_affinity},
            [this](StatusValue<ptpclient::TimerWakeInfo> const& wake_info) { on_wake(wake_info); });
    }

    // Start PTP timer; false, with the exit code set, when it will not start.
    template <typename Timer>
    [[nodiscard]] auto start_timer(Timer& timer) -> bool
    {
        auto start_result = timer.start();
        if (!start_result) {
            std::print(stderr, "Error: Failed to start timer: {}\n", start_result.error().message());
            result.exit_code = EXIT_FAILURE;
        }
        return start_result.has_value();
    }

    /// One wake of the RX timer, on its SCHED_FIFO thread.
    void on_rx_wake(StatusValue<ptpclient::TimerWakeInfo> const& wake_info)
    {
        if (!wake_info) {
            rx_timer_error_count.add(1);
            return;
        }
        size_t const n = entity.drain_stream_rx(wake_info->actual_time, wake_info->actual_raw);
        rx_frames_drained.add(n);
        rx_last_batch.publish(static_cast<int64_t>(n));
        rx_last_wake_error_ns.publish(wake_info->error_ns());
    }

    // ---- Optional dedicated RT RX timer (stream_rx.rt_timer) -------------------
    // Drain AM824 on its own SCHED_FIFO core so the reactor/control-plane can't delay
    // RX (which otherwise batch-tallies queued frames against a now-later clock and
    // reads as spurious LATE_TIMESTAMP). Stats mirror the media timer.
    [[nodiscard]] auto make_rx_timer()
    {
        return avb_entity::make_service_timer(
            ctx,
            {.name = RX_TIMER_NAME,
             .period = std::chrono::microseconds{config.entity.stream_rx_period_us},
             .presentation_offset_ns = avb_entity::AvbEntityAm824IO::PRESENTATION_OFFSET_NS,
             .cpu = config.entity.stream_rx_cpu_affinity},
            [this](StatusValue<ptpclient::TimerWakeInfo> const& wake_info) { on_rx_wake(wake_info); });
    }

    template <typename RxTimer>
    void start_rx_timer(RxTimer& rx_timer)
    {
        if (config.entity.stream_rx_rt_timer) {
            rx_timer.set_thread_name("stream-rx");
            if (auto const rs = rx_timer.start(); !rs) {
                entity.rx_to_reactor(reactor);
                std::print(
                    stderr, "Warning: stream RX timer failed to start ({}); RX returns to the reactor\n", rs.error().message());
            } else {
                std::print(
                    "Stream RX: dedicated SCHED_FIFO timer on core {} @ {} us tick\n",
                    config.entity.stream_rx_cpu_affinity,
                    config.entity.stream_rx_period_us);
            }
        }
    }

    /// From the RX timer's start to the shutdown request.
    template <typename RxTimer, typename Timer>
    void run_cycles(RxTimer& rx_timer, Timer& timer)
    {
        start_rx_timer(rx_timer);
        begin_monitoring();
        while (!realtime::is_shutdown_requested()) {
            cycle(timer, rx_timer);
        }
    }

    /// What runs between the timers' start and the first cycle, in this order.
    void begin_monitoring()
    {
        // Simulate link up on startup
        auto startup_time = statusbar::net::read_told_time();
        entity.on_link_up(startup_time);
        note_start_state();
        watch_grandmaster();
        collect_logs();
    }

    void note_start_state()
    {
        last_state_change_time = std::chrono::steady_clock::now();
        last_state = entity.state_string();
        last_telemetry_time = std::chrono::steady_clock::now();
    }

    // Wire up gPTP announce callback to update ADP advertiser
    void watch_grandmaster()
    {
        if (net_handlers != nullptr) {
            net_handlers->gptp_handler().set_callbacks(nanoavb::GptpAnnounceCallbacks{
                .grandmaster_id_changed =
                    [&entity = entity](
                        int64_t const now_ns, gptp::ClockIdentity const& grandmaster_id, gptp::AnnounceMessage const& announce) {
                        std::string gm_str;
                        gptp::format_to(std::back_inserter(gm_str), grandmaster_id);
                        std::print(
                            "gPTP: Grandmaster changed to {} (priority1={}, priority2={})\n",
                            gm_str,
                            announce.grandmaster_priority1.get(),
                            announce.grandmaster_priority2.get());

                        nanoavb::report_grandmaster(entity.components(), grandmaster_id, announce.header.domain_number.get());

                        // Notify entity state machine
                        auto const sm_now = sm::TimePoint{std::chrono::nanoseconds{now_ns}};
                        entity.on_gptp_announce(sm_now, true);
                    },
                .grandmaster_lost =
                    [&entity = entity, handlers = net_handlers](int64_t /*now_ns*/) {
                        std::print("gPTP: Grandmaster lost ({})\n", handlers->gptp_handler().grandmaster_lost_reason());
                        nanoavb::report_grandmaster(entity.components(), gptp::ClockIdentity{}, 0);
                    }});
        }
    }

    // Poll reactor for network I/O until shutdown
    // Drain the entity's SPSC log channels (ctl = reactor thread, media = RT
    // media timer) here on the main thread — the entities/libraries only ever
    // enqueue; formatting and stderr I/O happen in this loop.
    void collect_logs()
    {
        (void)log_collector.add(entity.ctl_log_channel());
        (void)log_collector.add(entity.media_log_channel());
        entity.set_log_verbosity(config.verbose ? logging::LogLevel::Debug : logging::LogLevel::Status);
    }

    /// One pass of the loop: the reactor, then what the main thread watches.
    template <typename Timer, typename RxTimer>
    void cycle(Timer& timer, RxTimer& rx_timer)
    {
        reactor_cycle();
        auto const current_state = watch_state();

        // Check for watchdog timeout in waiting states
        auto const now = std::chrono::steady_clock::now();
        poll_grandmaster_edge(TimePoint{now.time_since_epoch()});
        check_lock_timeout(current_state, now);
        print_telemetry(timer, rx_timer, now);
    }

    void reactor_cycle()
    {
        (void)log_collector.poll(log_sink);
        // At most 100 ms, and no later than the next MAAP probe or announce is due.
        (void)reactor.poll_once(entity.poll_timeout_ms(100, avb_entity::reactor_time(net::monotonic_ns())));
    }

    // Check for state changes to reset watchdog
    auto watch_state() -> std::string_view
    {
        auto const current_state = entity.state_string();
        if (current_state != last_state) {
            if (config.verbose) {
                std::print("State: {} -> {}\n", last_state, current_state);
            }
            last_state_change_time = std::chrono::steady_clock::now();
            last_state = current_state;
        }
        return current_state;
    }

    // Grandmaster edge-detect runs here on the reactor/main thread (NOT the
    // SCHED_FIFO media-timer callback) so on_gptp_announce -> the non-atomic
    // SM/MSRP stack is only ever driven from one thread. First-acquire is
    // also handled promptly by the grandmaster_id_changed reactor callback;
    // this poll additionally covers GM regained with an unchanged identity,
    // and the loss (the supervisor reports Degraded; the streams hold over).
    void poll_grandmaster_edge(TimePoint const sm_now)
    {
        if (net_handlers != nullptr) {
            bool const has_gm = net_handlers->gptp_handler().has_grandmaster();
            if (has_gm != had_grandmaster) {
                entity.on_gptp_announce(sm_now, has_gm);
            }
            had_grandmaster = has_gm;
        }
    }

    void check_lock_timeout(std::string_view const current_state, std::chrono::steady_clock::time_point const now)
    {
        auto const time_in_state = now - last_state_change_time;
        if ((current_state == "Init") && (time_in_state > GPTP_LOCK_TIMEOUT)) {
            entity.on_timeout(TimePoint{now.time_since_epoch()});
            last_state_change_time = now;
        }
    }

    // Periodic PTP-bridge / timer telemetry on the main thread, so it keeps
    // reporting even when the media timer stalls (that's the diagnostic
    // point). stderr is unbuffered → visible immediately under systemd/nohup.
    template <typename Timer, typename RxTimer>
    void print_telemetry(Timer& timer, RxTimer& rx_timer, std::chrono::steady_clock::time_point const now)
    {
        avb_entity::report_timer_evidence(MEDIA_TIMER_NAME, timer);
        avb_entity::report_timer_evidence(RX_TIMER_NAME, rx_timer);
        if (config.verbose && ctx.bridge && ((now - last_telemetry_time) >= std::chrono::seconds(1))) {
            last_telemetry_time = now;
            auto const bt = ctx.bridge->telemetry();
            std::print(
                stderr,
                "[bridge] healthy={} epoch={} samp={} rms={}ns bracket(min/mean/max)={}/{}/{}ns "
                "reject={} step={} last_step_resid={}ns overruns={} | timer recovery={} missed={}\n",
                bt.healthy,
                bt.epoch,
                bt.sample_count,
                bt.rms_residual_ns,
                bt.bracket_min_ns,
                bt.bracket_mean_ns,
                bt.bracket_max_ns,
                bt.reject_count,
                bt.step_count,
                bt.last_step_residual_ns,
                bt.regression_overruns,
                timer.recovery_count(),
                timer.missed_cycles());
            std::print(
                stderr,
                "[media] wake={} err={:+}ns state={} timer_errors={}\n",
                last_wake_count.load(),
                last_wake_error_ns.load(),
                entity.state_string(),
                timer_error_count.load());
            avb_entity::log_port_refusals(logging::console(), avb_entity::PORT_REFUSALS_IN_TELEMETRY, entity.port_refusals());
            print_rx_telemetry(rx_timer);
        }
    }

    template <typename RxTimer>
    void print_rx_telemetry(RxTimer& rx_timer)
    {
        if (config.entity.stream_rx_rt_timer) {
            std::print(
                stderr,
                "[rx-timer] wake_err={:+}ns last_batch={} frames={} recovery={} missed={} errors={}\n",
                rx_last_wake_error_ns.load(),
                rx_last_batch.load(),
                rx_frames_drained.load(),
                rx_timer.recovery_count(),
                rx_timer.missed_cycles(),
                rx_timer_error_count.load());
        }
    }

    /// The orderly stop, in this order: the RX timer, the logs, the media timer, its results, the bridge.
    template <typename Timer, typename RxTimer>
    void finish(Timer& timer, RxTimer& rx_timer)
    {
        stop_rx_timer(rx_timer);

        // Final drain: flush log entries produced during shutdown.
        (void)log_collector.poll(log_sink);

        // Stop timer and capture statistics
        timer.stop();
        if (auto const errs = timer_error_count.load(); errs > 0) {
            std::print(stderr, "Warning: media timer had {} wake error(s) (likely gPTP sync loss)\n", errs);
        }
        collect_results(timer);
        ctx.guard.stop();
    }

    template <typename RxTimer>
    void stop_rx_timer(RxTimer& rx_timer)
    {
        if (config.entity.stream_rx_rt_timer) {
            rx_timer.stop();
            std::print(
                stderr,
                "[rx-timer] final: frames_drained={} wake_errors={} recovery={} missed={}\n",
                rx_frames_drained.load(),
                rx_timer_error_count.load(),
                rx_timer.recovery_count(),
                rx_timer.missed_cycles());
            avb_entity::report_timer_record(RX_TIMER_NAME, rx_timer);
        }
    }

    template <typename Timer>
    void collect_results(Timer& timer)
    {
        result.wake_stats = timer.stats();
        result.recovery_count = timer.recovery_count();
        result.missed_cycles = timer.missed_cycles();
        avb_entity::report_timer_record(MEDIA_TIMER_NAME, timer);
    }

  public:
    /// The whole run: the timers, the cycles until shutdown is asked, the orderly stop.
    [[nodiscard]] auto run() -> MainLoopResult
    {
        auto timer = make_timer();
        if (!start_timer(timer)) {
            return result;
        }
        auto rx_timer = make_rx_timer();
        run_cycles(rx_timer, timer);
        finish(timer, rx_timer);
        return result;
    }

  private:
    net::MessageReactor& reactor;
    ptpclient::PtpAppContext& ctx;
    avb_entity::AvbEntityAm824IO& entity;
    Config const& config;

    MainLoopResult result{};

    /// What the media timer keeps; empty without one (media_timer.contract).
    std::optional<realtime::CheckedContract> contract{};

    // Track gPTP announce status
    nanoavb::NanoAvbNetHandlers* net_handlers;
    bool had_grandmaster;

    // The media-timer callback runs on a SCHED_FIFO RT thread, so it must NOT
    // std::print (alloc/throw/block) — it publishes to these lock-free itc
    // channels and the control loop surfaces them off-thread.
    itc::TelemetryCounter<int64_t> timer_error_count;
    itc::Published<int64_t> last_wake_count;
    itc::Published<int64_t> last_wake_error_ns;

    // The same for the optional RX timer.
    itc::TelemetryCounter<int64_t> rx_timer_error_count;
    itc::TelemetryCounter<uint64_t> rx_frames_drained;
    itc::Published<int64_t> rx_last_wake_error_ns;
    itc::Published<int64_t> rx_last_batch;

    // What the loop last saw of the entity; set by begin_monitoring() after the link is up.
    std::chrono::steady_clock::time_point last_state_change_time{};
    std::string_view last_state{};
    std::chrono::steady_clock::time_point last_telemetry_time{};

    logging::LogCollector<4> log_collector;
    logging::StderrSink log_sink;
};

MainLoopResult run_main_loop(
    net::MessageReactor& reactor, ptpclient::PtpAppContext& ctx, avb_entity::AvbEntityAm824IO& entity, Config const& config)
{
    return MainLoop{reactor, ctx, entity, config}.run();
}

//
// Final Status Display
//

void print_final_status(avb_entity::AvbEntityAm824IO const& entity, MainLoopResult const& result, bool dump_stats)
{
    std::print("\n=== Final Status ===\n");
    std::print("  Entity State:    {}\n", entity.state_string());
    std::print("  Timer Recovery:  {}\n", result.recovery_count);
    std::print("  Missed Cycles:   {}\n", result.missed_cycles);
    entity.print_state();
    std::print("====================\n");

    if (dump_stats) {
        std::string stats_report;
        result.wake_stats.format_report_to(std::back_inserter(stats_report), result.compensation_ns);
        std::print("{}", stats_report);
    }
}

/// The first required argument the command line did not give, nullptr when none is missing.
auto missing_argument(Config const& config) -> char const*
{
    if (config.entity.interface_name.empty()) {
        return "--interface=<iface>";
    }
    if (config.descriptor_storage_path.empty()) {
        return "--descriptor-storage=<path>";
    }
    return nullptr;
}

/// Say that required argument @p missing was not given, with the usage: the exit code.
auto report_missing_argument(char const* const missing, char const* const program, args::ArgumentSpecs const& specs) -> int
{
    std::print(stderr, "Error: {} is required\n", missing);
    print_usage(program, specs);
    return EXIT_FAILURE;
}

/// The command line read into @p config: nullopt to go on, or the exit code when the run ends
/// here (a built-in command such as --help, a bad argument, a required one missing).
auto read_command_line(int const argc, char** const argv, Config& config) -> std::optional<int>
{
    auto specs = build_arg_specs(config);
    auto cli_result = config::parse_cli_args(argc, argv, specs, print_usage, "statusbar-avb-am824-io");
    if (!cli_result) {
        return config::handled_builtin_command(cli_result) ? 0 : 1;
    }
    char const* const missing = missing_argument(config);
    if (missing == nullptr) {
        return std::nullopt;
    }
    return report_missing_argument(missing, argv[0], specs);
}

/// The node's identity defaults and the entity model into @p config: false, with the error
/// printed, when the model's file does not load.
auto prepare_entity_config(Config& config) -> bool
{
    // Per-node-unique entity_id (NIC MAC -> modified EUI-64) + hostname name,
    // unless overridden by --entity.id / --entity.name.
    avb_entity::apply_node_identity_defaults(
        config.entity.interface_name,
        config.entity.entity_id,
        config.entity.entity_name,
        ieee::Eui64{0x70, 0xB3, 0xD5, 0xED, 0xCF, 0x00, 0x00, 0x02},
        "AVB AM824 IO Tool");
    auto blob = load_file(config.descriptor_storage_path);
    if (blob.empty()) {
        std::print(stderr, "Error: Failed to load descriptor storage file: {}\n", config.descriptor_storage_path);
        return false;
    }
    config.entity.descriptor_storage_blob = std::move(blob);
    return true;
}

/// The entity's configuration and PTP's, as the tool starts.
void print_configuration(Config const& config, avb_entity::AvbEntityAm824IO const& entity)
{
    print_entity_config(config, entity);
    std::string ptp_summary;
    ptpclient::format_ptp_config_to(std::back_inserter(ptp_summary), config.ptp_app, "\nPTP Configuration");
    std::print("{}\n", ptp_summary);
}

/// PTP for the media timer, with the fallback to the system clock.
auto setup_ptp(Config& config)
{
    auto is_shutdown = [] { return realtime::is_shutdown_requested(); };
    return ptpclient::setup_ptp_app_with_fallback(config.ptp_app, is_shutdown);
}

/// Start @p entity on @p reactor, which its handlers join: false, with the error printed, when
/// it does not start.
auto start_entity(avb_entity::AvbEntityAm824IO& entity, net::MessageReactor& reactor) -> bool
{
    auto start_result = entity.start(reactor, statusbar::net::read_told_time());
    if (!start_result) {
        std::print(stderr, "Error: Failed to start entity: {}\n", start_result.error().message());
        return false;
    }
    std::print("\nEntity started. Network handlers registered.\n");
    return true;
}

/// PTP was not set up (@p error), or a shutdown was asked for meanwhile: @p entity stopped, and
/// the exit code.
auto ptp_setup_failed(avb_entity::AvbEntityAm824IO& entity, std::error_code const& error) -> int
{
    if (realtime::is_shutdown_requested()) {
        std::print("Shutdown requested during setup\n");
        (void)entity.stop(statusbar::net::read_told_time());  // it was started: stop() refuses only an entity that is not running
        return EXIT_SUCCESS;
    }
    std::print(stderr, "Error: Failed to setup PTP: {}\n", error.message());
    (void)entity.stop(statusbar::net::read_told_time());  // it was started: stop() refuses only an entity that is not running
    return EXIT_FAILURE;
}

/// Tell @p entity its link is going down, stop it, and say so.
void stop_entity(avb_entity::AvbEntityAm824IO& entity)
{
    entity.on_link_down(statusbar::net::read_told_time());
    (void)entity.stop(statusbar::net::read_told_time());  // it was started: stop() refuses only an entity that is not running
    std::print("Entity stopped.\n");
}

/// The main loop until shutdown, then @p entity stopped and its final status printed: the exit code.
auto loop_then_stop(
    net::MessageReactor& reactor, ptpclient::PtpAppContext& ctx, avb_entity::AvbEntityAm824IO& entity, Config const& config) -> int
{
    std::print("\nStarting main loop (Ctrl-C to stop)...\n\n");
    auto loop_result = run_main_loop(reactor, ctx, entity, config);
    std::print("\n\nShutting down...\n");
    stop_entity(entity);
    print_final_status(entity, loop_result, config.dump_stats_on_exit);
    return loop_result.exit_code;
}

/// @p entity on a reactor of its own: started, given PTP, run until shutdown and stopped. The
/// exit code.
auto run_entity(avb_entity::AvbEntityAm824IO& entity, Config& config) -> int
{
    itc::StopToken shutdown_flag{};
    net::MessageReactor reactor{shutdown_flag, avb_entity::entity_reactor_clock(entity), 10};
    if (!start_entity(entity, reactor)) {
        return EXIT_FAILURE;
    }
    auto ctx_result = setup_ptp(config);
    if (!ctx_result) {
        return ptp_setup_failed(entity, ctx_result.error());
    }
    return loop_then_stop(reactor, *ctx_result, entity, config);
}

/// The entity made from @p config, its configuration printed, and run: the exit code.
auto make_and_run_entity(Config& config) -> int
{
    realtime::setup_shutdown_signal_handlers();
    auto entity_result = avb_entity::AvbEntityAm824IO::create(std::move(config.entity));
    if (!entity_result) {
        std::print(stderr, "Error: Failed to create entity: {}\n", entity_result.error().message());
        return EXIT_FAILURE;
    }
    auto& entity = **entity_result;
    print_configuration(config, entity);
    return run_entity(entity, config);
}

}  // namespace

//
// Main Entry Point
//

auto main(int argc, char** argv) -> int
{
    Config config;
    if (auto const done = read_command_line(argc, argv, config)) {
        return *done;
    }
    if (avb_entity::report_option_out_of_range(config.option_range)) {
        return EXIT_FAILURE;
    }
    if (!prepare_entity_config(config)) {
        return EXIT_FAILURE;
    }
    return make_and_run_entity(config);
}
