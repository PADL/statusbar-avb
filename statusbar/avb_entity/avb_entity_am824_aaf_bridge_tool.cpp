// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// AVB Entity AM824 <-> AAF Bridge Tool
//
// Runs AvbEntityAm824AafBridge: each AM824 input's eight channels out on an AAF output, each AAF
// input's (1, 2, 4, 6 or 8) out on an AM824 output, and a CRF output carrying the media clock. The
// entity model says how many of each there are and at which rate. The media clock follows the clock
// source a controller picks: the local clock, an AM824 input or the CRF input.
//
// Usage: statusbar-avb-am824-aaf-bridge --interface=eth0
//   (the default model is the package's entity_am824_aaf_bridge.bin, built from
//    examples/am824-aaf-bridge.json)
//
// The main loop, common CLI arguments, PTP setup and telemetry come from the shared kit runner
// (avb_entity_runner.hpp); this file keeps the bridge's own pieces.

#include "statusbar/avb_entity/avb_entity_am824_aaf_bridge.hpp"
#include "statusbar/avb_entity/avb_entity_bridge_lane_report.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_runner.hpp"
#include "statusbar/avb_entity/avb_entity_version.hpp"
#include "statusbar/config/config.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/itc/itc_telemetry_counter.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/ptpclient/ptpclient.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/status/status.hpp"

#include <array>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <print>
#include <string>

namespace {

using namespace statusbar;
using Entity = avb_entity::AvbEntityAm824AafBridge;

struct Config
{
    ptpclient::PtpAppConfig ptp_app;
    avb_entity::EntityToolOptions tool;

    avb_entity::AvbEntityAudioIOConfig entity{
        // entity_model_id is left unset: each of the bridge's models reports the one
        // derived from it (derived_entity_model_id), unless --entity.model_id gives one.
        .entity_id = ieee::Eui64{},
        // JDKS OUI-36 multicast, below the tone generator's.
        .am824_talker_dest_mac = {0x71, 0xB3, 0xD5, 0xED, 0xCF, 0xF9},
        .aaf_talker_dest_mac = {0x71, 0xB3, 0xD5, 0xED, 0xCF, 0xFA},
        .crf_talker_dest_mac = {0x71, 0xB3, 0xD5, 0xED, 0xCF, 0xFB},
        // The grandmaster ptp4l follows, not whichever the Announces on the wire name.
        .gptp_grandmaster_source = "ptp4l",
        // The stream frames spread across each wake (Milan v1.3 4.3.4); the library's default leaves them be.
        .stream_shaping = "spread",
        .vlan_id = 2,
        .entity_name = "",
        .firmware_version = std::string{statusbar::avb_entity::build_version},
    };
};

/// The media tick kicks the transmit queue unless the stream frames are spread, when the RX timer's wake
/// does after its drain (kick_for_shaping, after the arguments; the TX kicker only with no RX timer); the
/// stream inputs are drained by a SCHED_FIFO RX timer
/// (stream_rx.rt_timer, on by default as in the audio-io tool), so that the reactor cannot hold a
/// received packet past its presentation time.
void tick_kicks(avb_entity::AvbEntityAudioIOConfig& entity)
{
    entity.stream_tx_kicker = false;
    entity.stream_tx_kick_in_rx_timer = false;
}

auto build_arg_specs(Config& config) -> args::ArgumentSpecs
{
    args::ArgumentSpecs specs;
    ptpclient::add_ptp_arg_specs(specs, config.ptp_app);
    avb_entity::add_common_entity_arg_specs(specs, config.entity, config.tool);
    avb_entity::add_stream_rx_arg_specs(specs, config.entity);
    tick_kicks(config.entity);
    return specs;
}

void print_usage(char const* program_name, args::ArgumentSpecs const& specs)
{
    static constexpr std::array<std::string_view, 2> examples{
        "--interface=eth0",
        "--interface=eth0 --descriptor-storage=entity_am824_to_aaf_48k.bin",
    };
    config::default_print_usage(
        program_name,
        specs,
        "AVB Entity AM824 <-> AAF Bridge\n"
        "Sends each AM824 input's eight channels out as AAF and each AAF input's out as AM824, with a CRF\n"
        "output carrying the media clock. The entity model says how many there are and at which rate: the\n"
        "default one each way at 96 kHz, entity_am824_to_aaf_48k.bin two AM824 inputs to AAF at 48 kHz.\n"
        "The media clock follows the clock source picked with SET_CLOCK_SOURCE: the local clock, an AM824\n"
        "input or the CRF input.",
        examples);
    std::print(stderr, "\nPress Ctrl-C to stop.\n");
}

void print_identity(Config const& config, avb_entity::AvbEntityAudioIOConfig const& ecfg)
{
    std::print(
        "AVB Entity AM824 <-> AAF Bridge\n"
        "===============================\n"
        "Descriptor Storage: {}\nEntity ID:        {}\nEntity Name:      {}\nInterface:        {}\nVLAN ID:          {}\n",
        config.tool.descriptor_storage_path,
        ieee::to_string(ecfg.entity_id).view(),
        ecfg.entity_name,
        ecfg.interface_name,
        ecfg.vlan_id);
}

void print_entity_config(Config const& config, Entity& entity)
{
    print_identity(config, entity.config());
    for (auto const& route : entity.routes()) {
        bool const am824 = route.from == avb_entity::StreamKind::am824;
        std::print("{} input {} -> {} output {}\n", am824 ? "AM824" : "AAF", route.input, am824 ? "AAF" : "AM824", route.output);
    }
    std::print(
        "Clock source:     {} in force (first AM824 input's: {}, CRF input's: {})\n",
        entity.kit().active_clock_source(),
        entity.kit().am824_clock_source().value_or(0xFFFF),
        entity.kit().crf_clock_source_index().value_or(0xFFFF));
    std::print("Sample Rate:      {} Hz, {} channels a stream\n", entity.sample_rate(), Entity::CHANNELS);
}

/// A configuration with the tool's default entity model, when the build names one.
auto default_config() -> Config
{
    Config config;
#ifdef STATUSBAR_AVB_DEFAULT_AM824_AAF_BRIDGE_BLOB
    config.tool.descriptor_storage_path = STATUSBAR_AVB_DEFAULT_AM824_AAF_BRIDGE_BLOB;
#endif
    return config;
}

/// The first required argument the command line did not give, nullptr when none is missing.
auto missing_argument(Config const& config) -> char const*
{
    if (config.entity.interface_name.empty()) {
        return "--interface=<iface>";
    }
    if (config.tool.descriptor_storage_path.empty()) {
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

/// The command line read into @p config: nullopt to go on, or the exit code when the run ends here.
auto read_command_line(int const argc, char** const argv, Config& config) -> std::optional<int>
{
    auto specs = build_arg_specs(config);
    auto cli_result = config::parse_cli_args(argc, argv, specs, print_usage, "statusbar-avb-am824-aaf-bridge");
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
    avb_entity::apply_node_identity_defaults(
        config.entity.interface_name,
        config.entity.entity_id,
        config.entity.entity_name,
        ieee::Eui64{0x70, 0xB3, 0xD5, 0xED, 0xCF, 0x00, 0x00, 0x04},
        "Statusbar AM824 AAF Bridge");
    auto blob = avb_entity::load_blob_file(config.tool.descriptor_storage_path);
    if (blob.empty()) {
        std::print(stderr, "Error: Failed to load descriptor storage file: {}\n", config.tool.descriptor_storage_path);
        return false;
    }
    config.entity.descriptor_storage_blob = std::move(blob);
    return true;
}

/// One wake per Class A packet interval (125 us), scaled by packets_per_wake.
auto packet_period_ns(Entity const& entity) -> int64_t
{
    return (1'000'000'000LL / Entity::CLASS_A_PACKETS_PER_SEC) * static_cast<int64_t>(entity.config().packets_per_wake);
}

/// Start @p entity on @p reactor: false, with the error printed, when it does not start.
auto start_entity(Entity& entity, net::MessageReactor& reactor) -> bool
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
auto ptp_setup_failed(Entity& entity, std::error_code const& error) -> int
{
    (void)entity.stop(statusbar::net::read_told_time());  // it was started: stop() refuses only an entity that is not running
    if (realtime::is_shutdown_requested()) {
        std::print("Shutdown requested during setup\n");
        return EXIT_SUCCESS;
    }
    std::print(stderr, "Error: Failed to setup PTP: {}\n", error.message());
    return EXIT_FAILURE;
}

/// Tell @p entity its link is going down, stop it, and say so.
void stop_entity(Entity& entity)
{
    entity.on_link_down(statusbar::net::read_told_time());
    (void)entity.stop(statusbar::net::read_told_time());  // it was started: stop() refuses only an entity that is not running
    std::print("Entity stopped.\n");
}

/// What the RX timer did, for the telemetry line.
struct RxTimerStats
{
    itc::TelemetryCounter<int64_t> errors;
    itc::TelemetryCounter<uint64_t> frames;
};

/// The RX timer's callback: the stream inputs drained at each wake.
auto drain_into(Entity& entity, RxTimerStats& stats)
{
    return [&entity, &stats](StatusValue<ptpclient::TimerWakeInfo> const& wake) {
        if (!wake) {
            stats.errors.add(1);
            return;
        }
        stats.frames.add(entity.drain_stream_rx(wake->actual_time, wake->actual_raw));
        if (entity.config().stream_tx_kick_in_rx_timer) {
            // The one timer of the shared realtime core: the drain released the port, then the stream
            // frames due by this wake go (stream.shaping).
            entity.kick_stream_tx(wake->actual_raw);
        }
    };
}

/// @p timer started when stream_rx.rt_timer asks for it; the inputs back on @p reactor if it fails.
template <typename Timer>
void start_rx_timer(Timer& timer, Entity& entity, net::MessageReactor& reactor)
{
    if (!entity.config().stream_rx_rt_timer) {
        return;
    }
    if (auto const started = timer.start(); !started) {
        entity.rx_to_reactor(reactor);  // and the media tick kicks again, where this timer was to
        std::print(stderr, "Warning: stream RX timer failed to start ({}); RX returns to the reactor\n", started.error().message());
        return;
    }
    std::print(
        "Stream RX: dedicated SCHED_FIFO timer on core {} @ {} us tick\n",
        entity.config().stream_rx_cpu_affinity,
        entity.config().stream_rx_period_us);
}

/// The RX timer and the TX kicker started as the configuration asks.
template <typename RxTimer, typename TxTimer>
void start_timers(
    RxTimer& rx_timer, TxTimer& tx_kicker, Entity& entity, net::MessageReactor& reactor, ptpclient::PtpAppContext const& ctx)
{
    rx_timer.set_lock_memory(ctx.lock_memory);
    start_rx_timer(rx_timer, entity, reactor);
    avb_entity::start_tx_kicker(tx_kicker, entity, ctx);
}

/// The lanes' slips and the RX timer's frames, once per verbose telemetry tick.
void print_telemetry(Entity const& entity, RxTimerStats const& stats)
{
    std::print(stderr, "[lanes]");
    for (size_t i = 0; i < entity.routes().size(); ++i) {
        auto const& route = entity.routes()[i];
        std::print(
            stderr,
            " {} {}->{} {} |",
            route.from == avb_entity::StreamKind::am824 ? "am824->aaf" : "aaf->am824",
            route.input,
            route.output,
            avb_entity::lane_report(*entity.lane(i)));
    }
    std::print(
        stderr,
        " rx-timer frames={} errors={} | media r={:.9f}\n",
        stats.frames.load(),
        stats.errors.load(),
        entity.last_media_rate());
}

/// The shared runner's main loop with the RX timer around it.
auto run_main_loop(net::MessageReactor& reactor, ptpclient::PtpAppContext& ctx, Entity& entity, Config const& config)
    -> avb_entity::MainLoopResult
{
    RxTimerStats stats{};
    auto rx_timer = avb_entity::make_service_timer(
        ctx,
        {.name = avb_entity::RX_TIMER_NAME,
         .period = std::chrono::microseconds{entity.config().stream_rx_period_us},
         .presentation_offset_ns = avb_entity::effective_presentation_offset_ns(entity.config()),
         .cpu = entity.config().stream_rx_cpu_affinity},
        drain_into(entity, stats));
    auto tx_kicker = avb_entity::make_tx_kicker(entity, ctx);
    start_timers(rx_timer, tx_kicker, entity, reactor, ctx);
    avb_entity::EntityRunnerHooks const hooks{
        .poll =
            [&rx_timer, &tx_kicker]() {
                avb_entity::report_timer_evidence(avb_entity::RX_TIMER_NAME, rx_timer);
                avb_entity::report_timer_evidence(avb_entity::TX_KICKER_NAME, tx_kicker);
            },
        .extra_telemetry =
            [&entity, &stats, &rx_timer, &tx_kicker]() {
                print_telemetry(entity, stats);
                avb_entity::report_timer_record(avb_entity::RX_TIMER_NAME, rx_timer);
                avb_entity::report_timer_record(avb_entity::TX_KICKER_NAME, tx_kicker);
            },
        .stop_timers =
            [&rx_timer, &tx_kicker]() {
                (void)rx_timer.stop();
                (void)tx_kicker.stop();
                avb_entity::report_timer_record(avb_entity::RX_TIMER_NAME, rx_timer);
                avb_entity::report_timer_record(avb_entity::TX_KICKER_NAME, tx_kicker);
            }};
    return avb_entity::run_entity_main_loop(reactor, ctx, entity, config.tool, packet_period_ns(entity), hooks);
}

/// The main loop until shutdown, then @p entity stopped and its final status printed: the exit code.
auto loop_then_stop(net::MessageReactor& reactor, ptpclient::PtpAppContext& ctx, Entity& entity, Config const& config) -> int
{
    std::print("\nStarting main loop (Ctrl-C to stop)...\n\n");
    auto loop_result = run_main_loop(reactor, ctx, entity, config);
    std::print("\n\nShutting down...\n");
    stop_entity(entity);
    avb_entity::print_final_status(entity, loop_result, config.tool.dump_stats_on_exit);
    return loop_result.exit_code;
}

/// The entity's PTP context: ptp.device "auto" reads the PHC behind the entity's interface.
auto entity_ptp(Entity const& entity, Config& config) -> StatusValue<ptpclient::PtpAppContext>
{
    config.ptp_app.interface_name = entity.config().interface_name;
    return avb_entity::setup_entity_ptp(config.ptp_app, config.tool.require_ptp);
}

/// @p entity on a reactor of its own: started, given PTP, run until shutdown and stopped. The exit code.
auto run_entity(Entity& entity, Config& config) -> int
{
    itc::StopToken shutdown_flag{};
    net::MessageReactor reactor{shutdown_flag, avb_entity::entity_reactor_clock(entity), 10};
    if (!start_entity(entity, reactor)) {
        return EXIT_FAILURE;
    }
    auto ctx_result = entity_ptp(entity, config);
    if (!ctx_result) {
        return ptp_setup_failed(entity, ctx_result.error());
    }
    return loop_then_stop(reactor, *ctx_result, entity, config);
}

/// The entity's configuration and PTP's, as the tool starts.
void print_configuration(Config const& config, Entity& entity)
{
    print_entity_config(config, entity);
    std::string ptp_summary;
    ptpclient::format_ptp_config_to(std::back_inserter(ptp_summary), config.ptp_app, "\nPTP Configuration");
    std::print("{}\n", ptp_summary);
}

/// The process set to run: shutdown signals handled, the TX kicker wanted when the frames are spread.
void prepare_run(Config& config)
{
    realtime::setup_shutdown_signal_handlers();
    avb_entity::kick_for_shaping(config.entity);
}

/// The entity made from @p config, its configuration printed, and run: the exit code.
auto make_and_run_entity(Config& config) -> int
{
    prepare_run(config);
    auto entity_result = Entity::create(std::move(config.entity));
    if (!entity_result) {
        std::print(stderr, "Error: Failed to create entity: {}\n", entity_result.error().message());
        return EXIT_FAILURE;
    }
    auto& entity = **entity_result;
    print_configuration(config, entity);
    return run_entity(entity, config);
}

}  // namespace

auto main(int argc, char** argv) -> int
{
    Config config = default_config();
    if (auto const done = read_command_line(argc, argv, config)) {
        return *done;
    }
    if (avb_entity::report_option_out_of_range(config.entity.option_range)) {
        return EXIT_FAILURE;
    }
    if (!prepare_entity_config(config)) {
        return EXIT_FAILURE;
    }
    return make_and_run_entity(config);
}
