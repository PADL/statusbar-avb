// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// AVB Entity Tones Tool: the tones entity (avb_entity_tones.hpp) on a Linux host.
//
// Runs the entity a device with no codec runs: the tones of an audio model, each set by the
// model's tone controls, on the model's AAF and CRF outputs, with what the model's AAF inputs
// receive added to the tones (InputMix). Given examples/audio-tones-aaf.json it is what the
// audio-tones-aaf kind of statusbar-avb-entity sends, without that entity's inter-site tunnel and
// with its media clock on gPTP time. It runs on a host to be compared with that kind, before a
// device runs the same entity.
//
// Usage: statusbar-avb-tones --interface=eth0 --descriptor-storage=entity_audio_tones_aaf.bin
//
// This source makes two programs. Linked with avb_entity_tones_local_audio_none.cpp it is
// statusbar-avb-tones. Linked with avb_entity_tones_local_audio_pipewire.cpp it is
// statusbar-avb-tones-pipewire, which also plays what its outputs carry to a PipeWire sink
// (avb_entity_tones_local_audio.hpp).
//
// The main loop, the common arguments, PTP and the telemetry are the shared kit runner's
// (avb_entity_runner.hpp).

#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_runner.hpp"
#include "statusbar/avb_entity/avb_entity_tones.hpp"
#include "statusbar/avb_entity/avb_entity_tones_local_audio.hpp"
#include "statusbar/avb_entity/avb_entity_version.hpp"
#include "statusbar/config/config.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/ptpclient/ptpclient.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/status/status.hpp"

#include <array>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <iterator>
#include <optional>
#include <print>
#include <string>

namespace {

using namespace statusbar;
using Entity = avb_entity::AvbEntityTones;

using LocalAudio = avb_entity::TonesLocalAudio;

struct Config
{
    ptpclient::PtpAppConfig ptp_app;
    avb_entity::EntityToolOptions tool;
    avb_entity::TonesLocalAudioOptions local;

    avb_entity::AvbEntityAudioIOConfig entity{
        // entity_id / entity_name: derived from the interface and the host name in main() unless
        // given. entity_model_id is left unset: the entity reports the one derived from its model.
        .entity_id = ieee::Eui64{},
        // JDKS OUI-36 multicast (not the 91:E0:F0 MAAP pool), as the audio entity's.
        .am824_talker_dest_mac = {0x71, 0xB3, 0xD5, 0xED, 0xCF, 0xFD},
        .aaf_talker_dest_mac = {0x71, 0xB3, 0xD5, 0xED, 0xCF, 0xFE},
        .crf_talker_dest_mac = {0x71, 0xB3, 0xD5, 0xED, 0xCF, 0xFF},
        // The grandmaster ptp4l follows, not whichever the Announces on the wire name.
        .gptp_grandmaster_source = "ptp4l",
        // The stream frames spread across each wake (Milan v1.3 4.3.4).
        .stream_shaping = "spread",
        .vlan_id = 2,
        // The tones entity's media clock is gPTP time.
        .media_lock_to_gptp = true,
        .entity_name = "",
        .firmware_version = std::string{statusbar::avb_entity::build_version},
    };
};

/// What a tone with no control plays.
void add_tone_args(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<double>(
        "tone.freq_hz",
        "Frequency in Hz of each channel whose model has no frequency control (default 96000/7 ~= 13714)",
        config.entity.tone_freq_hz,
        [&](auto v) { config.entity.tone_freq_hz = v; });
    specs.add<double>(
        "tone.amplitude",
        "Amplitude, 0..1 linear, of each channel whose model has no gain control (1.0 = 0 dBFS; default 0.5)",
        static_cast<double>(config.entity.tone_amplitude),
        [&](auto v) { config.entity.tone_amplitude = static_cast<float>(v); });
}

/// The inputs: the listener's media lock detector, and how the AAF inputs are added to the tones
/// (InputMix).
void add_input_args(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<uint64_t>(
        "lock.tolerance_ns",
        "MEDIA_LOCKED detector tolerance in ns (default 5000)",
        static_cast<uint64_t>(config.entity.lock_tolerance_ns),
        [&](auto v) { config.entity.lock_tolerance_ns = static_cast<uint32_t>(std::min<uint64_t>(v, 0xFFFFFFFFULL)); });
    specs.add<uint64_t>(
        "mix.delay_ns",
        "How much later than it was presented an AAF input's sample is added to the tones, in ns (default 1000000)",
        config.entity.input_mix_delay_ns,
        [&](auto v) { config.entity.input_mix_delay_ns = v; });
}

/// The audio's arguments: the tones, the inputs, and this build's local audio.
void add_audio_args(args::ArgumentSpecs& specs, Config& config)
{
    add_tone_args(specs, config);
    add_input_args(specs, config);
    avb_entity::add_tones_local_audio_args(specs, config.local);
}

auto build_arg_specs(Config& config) -> args::ArgumentSpecs
{
    args::ArgumentSpecs specs;
    ptpclient::add_ptp_arg_specs(specs, config.ptp_app);
    avb_entity::add_common_entity_arg_specs(specs, config.entity, config.tool);
    add_audio_args(specs, config);
    return specs;
}

/// The arguments the tool takes with no RX drain timer: the reactor drains the inputs, and the TX
/// kicker runs when the frames are spread (kick_for_shaping, after the arguments).
void use_the_reactor_for_rx(Config& config)
{
    config.entity.stream_rx_rt_timer = false;
    config.entity.stream_tx_kicker = false;
    config.entity.stream_tx_kick_in_rx_timer = false;
}

void print_usage(char const* program_name, args::ArgumentSpecs const& specs)
{
    static constexpr std::array<std::string_view, 1> examples{
        "--interface=eth0 --descriptor-storage=entity_audio_tones_aaf.bin",
    };
    std::string description{
        "AVB Entity Tones Tool\n"
        "Runs the tones of an audio model, each set by the model's tone controls, with its AAF inputs mixed in."};
    description += avb_entity::tones_local_audio_summary();
    config::default_print_usage(program_name, specs, description, examples);
    std::print(stderr, "\nPress Ctrl-C to stop.\n");
}

/// How the model's tone controls were taken.
void print_tone_controls(avb_entity::ToneControlCounts const& counts)
{
    std::print(
        "Tone Controls:    {} frequency, {} gain, {} mute, {} left out\n",
        counts.frequency,
        counts.gain,
        counts.mute,
        counts.unusable);
}

/// The banner: what runs, and how the model's tone controls were taken.
void print_entity_config(Config const& config, Entity const& entity)
{
    auto const& ecfg = entity.config();
    std::print("AVB Entity Tones Tool\n=====================\nDescriptor Storage: {}\n", config.tool.descriptor_storage_path);
    std::print("Entity ID:        {}\n", ieee::to_string(ecfg.entity_id).view());
    std::print("Entity Name:      {}  Interface: {}\n", ecfg.entity_name, ecfg.interface_name);
    std::print("Channels:         {}  VLAN: {}\n", entity.channels(), ecfg.vlan_id);
    print_tone_controls(entity.tone_control_counts());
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

/// Nothing when @p missing is null; otherwise say the required argument @p missing was not given, with
/// the usage, and the exit code.
auto report_missing(char const* const missing, char const* const program, args::ArgumentSpecs const& specs) -> std::optional<int>
{
    if (missing == nullptr) {
        return std::nullopt;
    }
    std::print(stderr, "Error: {} is required\n", missing);
    print_usage(program, specs);
    return EXIT_FAILURE;
}

/// The command line read into @p config: nullopt to go on, or the exit code when the run ends here.
auto read_command_line(int const argc, char** const argv, Config& config) -> std::optional<int>
{
    auto specs = build_arg_specs(config);
    auto cli_result = config::parse_cli_args(argc, argv, specs, print_usage, avb_entity::tones_program_name());
    if (!cli_result) {
        return config::handled_builtin_command(cli_result) ? 0 : 1;
    }
    if (avb_entity::report_option_out_of_range(config.entity.option_range) ||
        avb_entity::report_option_out_of_range(config.local.option_range)) {
        return EXIT_FAILURE;
    }
    return report_missing(missing_argument(config), argv[0], specs);
}

/// The node's identity defaults and the entity model into @p config: false, with the error printed,
/// when the model's file does not load.
auto prepare_entity_config(Config& config) -> bool
{
    avb_entity::apply_node_identity_defaults(
        config.entity.interface_name,
        config.entity.entity_id,
        config.entity.entity_name,
        ieee::Eui64{0x70, 0xB3, 0xD5, 0xED, 0xCF, 0x00, 0x00, 0x04},
        "Statusbar Tones");
    auto blob = avb_entity::load_blob_file(config.tool.descriptor_storage_path);
    if (blob.empty()) {
        std::print(stderr, "Error: Failed to load descriptor storage file: {}\n", config.tool.descriptor_storage_path);
        return false;
    }
    config.entity.descriptor_storage_blob = std::move(blob);
    return true;
}

/// One wake per Class A packet interval (125 us), times packets_per_wake.
auto packet_period_ns(Entity const& entity) -> int64_t
{
    return static_cast<int64_t>(avb_entity::ClassA96k::PACKET_INTERVAL_NS) * static_cast<int64_t>(entity.config().packets_per_wake);
}

/// What the shared runner's loop needs of this program: its entity, its options and its local audio.
struct Run
{
    Entity& entity;
    Config const& config;
    LocalAudio& local;
};

/// The runner's shutdown, once the media timer has stopped: the TX kicker stopped, and the local
/// audio ended while it still holds audio.
template <typename Kicker>
void stop_kicker_and_local_audio(Kicker& tx_kicker, LocalAudio& local)
{
    (void)tx_kicker.stop();  // it is stopped either way: stop() refuses only a timer that is not running
    avb_entity::report_timer_record(avb_entity::TX_KICKER_NAME, tx_kicker);
    local.stop();
}

/// The shared runner's main loop with the TX kicker around it (when the frames are spread), and the
/// local audio looked at each time round.
auto run_main_loop(net::MessageReactor& reactor, ptpclient::PtpAppContext& ctx, Run const& run) -> avb_entity::MainLoopResult
{
    auto tx_kicker = avb_entity::make_tx_kicker(run.entity, ctx);
    avb_entity::start_tx_kicker(tx_kicker, run.entity, ctx);
    auto& local = run.local;
    avb_entity::EntityRunnerHooks const hooks{
        .poll =
            [&local, &tx_kicker]() {
                local.poll(statusbar::net::read_told_time());
                avb_entity::report_timer_evidence(avb_entity::TX_KICKER_NAME, tx_kicker);
            },
        .extra_telemetry = [&local]() { local.print_state(); },
        .stop_timers = [&tx_kicker, &local]() { stop_kicker_and_local_audio(tx_kicker, local); }};
    return avb_entity::run_entity_main_loop(reactor, ctx, run.entity, run.config.tool, packet_period_ns(run.entity), hooks);
}

/// The main loop until shutdown, then @p entity stopped and its final status printed: the exit code.
auto loop_then_stop(net::MessageReactor& reactor, ptpclient::PtpAppContext& ctx, Run const& run) -> int
{
    std::print("\nStarting main loop (Ctrl-C to stop)...\n\n");
    auto loop_result = run_main_loop(reactor, ctx, run);
    run.entity.on_link_down(statusbar::net::read_told_time());
    (void)run.entity.stop(statusbar::net::read_told_time());  // it was started: stop() refuses only an entity that is not running
    avb_entity::print_final_status(run.entity, loop_result, run.config.tool.dump_stats_on_exit);
    return loop_result.exit_code;
}

/// PTP was not set up (@p error), or a shutdown was asked for meanwhile: @p entity stopped, and the exit code.
auto ptp_setup_failed(Entity& entity, std::error_code const& error) -> int
{
    (void)entity.stop(statusbar::net::read_told_time());  // it was started: stop() refuses only an entity that is not running
    if (realtime::is_shutdown_requested()) {
        return EXIT_SUCCESS;
    }
    std::print(stderr, "Error: Failed to setup PTP: {}\n", error.message());
    return EXIT_FAILURE;
}

/// Start @p entity on @p reactor: false, with the error printed, when it does not start.
auto start_entity(Entity& entity, net::MessageReactor& reactor) -> bool
{
    auto const started = entity.start(reactor, statusbar::net::read_told_time());
    if (!started) {
        std::print(stderr, "Error: Failed to start entity: {}\n", started.error().message());
    }
    return started.has_value();
}

/// The entity's PTP context: ptp.device "auto" reads the PHC behind the entity's interface (the entity's own
/// configuration: config.entity was moved into the entity).
auto entity_ptp(Entity const& entity, Config& config) -> StatusValue<ptpclient::PtpAppContext>
{
    config.ptp_app.interface_name = entity.config().interface_name;
    return avb_entity::setup_entity_ptp(config.ptp_app, config.tool.require_ptp);
}

/// @p entity on a reactor of its own: started, given PTP, run until shutdown and stopped, with
/// @p local looked at as it runs. The exit code.
auto run_entity(Entity& entity, Config& config, LocalAudio& local) -> int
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
    return loop_then_stop(reactor, *ctx_result, Run{.entity = entity, .config = config, .local = local});
}

/// @p entity run with this build's local audio, which is made first and ended after the entity has
/// stopped. The exit code.
auto run_with_local_audio(Entity& entity, Config& config) -> int
{
    auto local = avb_entity::make_tones_local_audio(config.local, entity);
    if (!local) {
        std::print(stderr, "Error: Failed to make the local audio: {}\n", local.error().message());
        return EXIT_FAILURE;
    }
    int const exit_code = run_entity(entity, config, **local);
    (*local)->stop();  // an entity that did not get as far as its main loop left it running
    (*local)->print_state();
    return exit_code;
}

/// The entity made from @p config, its configuration printed, and run: the exit code.
auto make_and_run_entity(Config& config) -> int
{
    realtime::setup_shutdown_signal_handlers();
    avb_entity::kick_for_shaping(config.entity);
    auto entity_result = Entity::create(std::move(config.entity));
    if (!entity_result) {
        std::print(stderr, "Error: Failed to create entity: {}\n", entity_result.error().message());
        return EXIT_FAILURE;
    }
    print_entity_config(config, **entity_result);
    return run_with_local_audio(**entity_result, config);
}

}  // namespace

auto main(int argc, char** argv) -> int
{
    Config config{};
#ifdef STATUSBAR_AVB_DEFAULT_TONES_BLOB
    config.tool.descriptor_storage_path = STATUSBAR_AVB_DEFAULT_TONES_BLOB;
#endif
    use_the_reactor_for_rx(config);
    if (auto const done = read_command_line(argc, argv, config)) {
        return *done;
    }
    if (!prepare_entity_config(config)) {
        return EXIT_FAILURE;
    }
    return make_and_run_entity(config);
}
