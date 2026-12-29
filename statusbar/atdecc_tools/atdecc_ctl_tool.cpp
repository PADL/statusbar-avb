// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// statusbar-atdecc-ctl — scriptable (non-interactive) ATDECC controller.
//
// A thin command front-end over ControllerSimple: discovers entities via ADP,
// resolves NAMES to entity IDs (or accepts raw EUI-64s), and drives ACMP
// connect/disconnect and AEM set/get-clock-source. Supports a TOML batch file
// so many operations run in one process (one discovery pass), instead of
// spawning one controller per connection.
//
// Commands:
//   --command=list            [--entity NAME]            list entities (or one's clocks)
//   --command=connect         --talker NAME:UID --listener NAME:UID
//   --command=disconnect      --talker NAME:UID --listener NAME:UID
//   --command=set-clock-source --entity NAME --clock-source S [--clock-domain D]
//   --command=get-clock-source --entity NAME             [--clock-domain D]
//   --command=set-name --entity NAME [--descriptor-type T --descriptor I --name-index N] --name TEXT | --default-name
//   --command=get-name --entity NAME [--descriptor-type T --descriptor I --name-index N]
//   --command=set-max-transit-time --entity NAME --descriptor I --max-transit-time-ns NS
//   --command=get-max-transit-time --entity NAME --descriptor I
//   --command=get-audio-map --entity NAME --descriptor PORT [--descriptor-type STREAM_PORT_OUTPUT] [--map-index N]
//   --command=add-audio-mappings --entity NAME --descriptor PORT --mappings STREAM:CH:CLUSTER:CH[,...]
//   --command=remove-audio-mappings --entity NAME --descriptor PORT --mappings STREAM:CH:CLUSTER:CH[,...]
//   --command=identify        --entity NAME [--state on|off]
//   --command=set-signal-selector --entity NAME [--descriptor N] --signal-type TYPE [--signal-index I] [--signal-output O]
//   --command=get-signal-selector --entity NAME [--descriptor N]
//   --command=batch           --file ops.toml
//   --command=supervise       --file ops.toml  [--watch-ms N]
//                             ensure each declared connection exists (idempotent:
//                             connect only legs that aren't connected; never tear
//                             down a live one). --watch-ms>0 repeats forever.

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc_tools/atdecc_controller_simple.hpp"
#include "statusbar/atdecc_tools/atdecc_ctl_ops.hpp"
#include "statusbar/atdecc_tools/atdecc_limit_options.hpp"
#include "statusbar/atdecc_tools/atdecc_tools_common.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/avtp/avtp_option_check.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_posix_util.hpp"
#include "statusbar/net/net_rawnet.hpp"
#include "statusbar/toml/toml.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <format>
#include <iterator>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <variant>
#include <vector>

namespace {

using namespace statusbar;
using namespace statusbar::atdecc;
using namespace statusbar::ieee;
using namespace statusbar::net;

using atdecc_tools::AcmpCommandCompletedEvent;
using atdecc_tools::AcmpTraceEvent;
using atdecc_tools::ControllerAction;
using atdecc_tools::ControllerActionKind;
using atdecc_tools::ControllerSimple;
using atdecc_tools::EntityDisplayInfo;
using atdecc_tools::HandshakeLegs;
using atdecc_tools::Op;
using atdecc_tools::OpKind;
using atdecc_tools::StatusChangedEvent;

/// When the program started, on the reactor's clock. That clock is the one the controller's service
/// stamps its commands with, so that they time out.
int64_t const g_start_ns = statusbar::net::monotonic_ns();

struct Config
{
    std::string command;  // list|connect|disconnect|set-clock-source|get-clock-source|batch
    std::string interface_name;
    std::string talker;       // NAME:UID
    std::string listener;     // NAME:UID
    std::string entity;       // NAME (clock-source target / list detail)
    std::string file;         // batch TOML path
    std::string state{"on"};  // identify: desired state (on|off)
    std::string signal_type;  // set-signal-selector: source descriptor type (name or integer)
    std::string backend{atdecc_tools::default_controller_backend()};  // raw (own SMs) or avb (macOS AVB framework)
    int64_t discover_ms{0};  // 0: atdecc_tools::discovery_window_ms() picks it (run_controller)
    int64_t clock_domain{0};
    int64_t clock_source{0};
    int64_t descriptor{0};                  // signal-selector ops: SIGNAL_SELECTOR descriptor index
    int64_t signal_index{0};                // set-signal-selector: source signal_index
    int64_t signal_output{0};               // set-signal-selector: source signal_output
    std::string descriptor_type{"ENTITY"};  // set-name, get-name: the descriptor's type (name or integer)
    int64_t name_index{0};                  // set-name, get-name: which name of the descriptor
    std::string name;                       // set-name: the new name
    bool default_name{false};               // set-name: send an empty name (the entity's default name back)
    int64_t max_transit_time_ns{-1};        // set-max-transit-time: the presentation time offset
    int64_t map_index{0};                   // get-audio-map: which map of the stream port
    std::string mappings;                   // add-audio-mappings, remove-audio-mappings: the mappings
    int64_t interval_ms{700};  // deprecated/ignored (was the supervise counter-sample gap; supervise is now connection-state based)
    int64_t watch_ms{0};       // supervise: >0 => loop forever, sleeping this long between passes
    bool once{true};           // supervise: single pass (default); watch-ms>0 overrides
    bool trace{false};         // connect/disconnect: print a per-leg ACMP handshake verdict
    avtp::OptionCheck options;  // names an option whose number is outside what it is used as
    atdecc_tools::ControllerLimits limits;
};

/// Options: the command, where it runs and the entities it names.
void add_target_specs(args::ArgumentSpecs& specs, Config& config)
{
    specs.add_choice(
        "command",
        "Action: list, validate, connect, disconnect, get-rx-state, get-tx-state, set-clock-source, get-clock-source, "
        "set-signal-selector, get-signal-selector, set-name, get-name, set-max-transit-time, get-max-transit-time, "
        "identify, batch, supervise",
        {"list",
         "validate",
         "connect",
         "disconnect",
         "get-rx-state",
         "get-tx-state",
         "set-clock-source",
         "get-clock-source",
         "set-signal-selector",
         "get-signal-selector",
         "set-name",
         "get-name",
         "set-max-transit-time",
         "get-max-transit-time",
         "identify",
         "batch",
         "supervise"},
        "list",
        [&](auto v) { config.command = std::string{v}; });
    specs.add_device("interface", "Network interface (e.g., eth0)", "", [&](auto v) { config.interface_name = std::string{v}; });
    specs.add_choice(
        "backend",
        "Controller backend: raw (own state machines over the 0x22F0 raw socket) or avb (macOS AVB framework; required "
        "to reach the Mac's own virtual entity). Defaults to avb on macOS, raw elsewhere.",
        {"raw", "avb"},
        atdecc_tools::default_controller_backend(),
        [&](auto v) { config.backend = std::string{v}; });
    specs.add<std::string>(
        "talker", "Talker endpoint NAME:UID (connect/disconnect)", "", [&](auto v) { config.talker = std::string{v}; });
    specs.add<std::string>(
        "listener", "Listener endpoint NAME:UID (connect/disconnect)", "", [&](auto v) { config.listener = std::string{v}; });
    specs.add<std::string>("entity", "Target entity NAME (clock-source / identify / list detail)", "", [&](auto v) {
        config.entity = std::string{v};
    });
}

/// Options: identify's state, the file of batch and supervise, the discovery
/// window and the clock source.
void add_op_specs(args::ArgumentSpecs& specs, Config& config)
{
    specs.add_choice("state", "identify: desired state", {"on", "off"}, "on", [&](auto v) { config.state = std::string{v}; });
    specs.add<std::string>(
        "file", "Batch/supervise TOML file (command=batch|supervise)", "", [&](auto v) { config.file = std::string{v}; });
    specs.add<int64_t>(
        "discover-ms",
        "Discovery window in ms; 0 picks it: 1500, or 13000 for a list without --entity. An entity the command names is "
        "waited for beyond it, up to 13 s after the start",
        0,
        [&](auto v) {
            config.discover_ms = config.options.within<int64_t>("discover-ms", std::max<int64_t>(v, 0), 0, avtp::OPTION_MS_MAX);
        });
    specs.add<int64_t>("clock-domain", "CLOCK_DOMAIN index (clock-source ops)", 0, [&](auto v) { config.clock_domain = v; });
    specs.add<int64_t>("clock-source", "CLOCK_SOURCE index (set-clock-source)", 0, [&](auto v) { config.clock_source = v; });
}

/// Options of the signal selector commands.
void add_signal_selector_specs(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<int64_t>(
        "descriptor",
        "Descriptor index: the SIGNAL_SELECTOR of the signal-selector ops, the descriptor of set-name and get-name, the "
        "STREAM_OUTPUT of the max-transit-time ops",
        0,
        [&](auto v) { config.descriptor = v; });
    specs.add<std::string>(
        "signal-type", "set-signal-selector: source descriptor type (name like AUDIO_CLUSTER, or integer)", "", [&](auto v) {
            config.signal_type = std::string{v};
        });
    specs.add<int64_t>("signal-index", "set-signal-selector: source signal_index", 0, [&](auto v) { config.signal_index = v; });
    specs.add<int64_t>("signal-output", "set-signal-selector: source signal_output", 0, [&](auto v) { config.signal_output = v; });
}

/// Options of the audio mapping commands. The stream port is --descriptor, an input port unless
/// --descriptor-type says STREAM_PORT_OUTPUT.
void add_audio_map_specs(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<int64_t>("map-index", "get-audio-map: which map of the stream port", 0, [&](auto v) { config.map_index = v; });
    specs.add<std::string>(
        "mappings",
        "add-audio-mappings, remove-audio-mappings: stream:channel:cluster:channel, with commas between, 63 at most",
        "",
        [&](auto v) { config.mappings = std::string{v}; });
}

/// Options of the name, max transit time and audio mapping commands.
void add_value_specs(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<std::string>(
        "descriptor-type",
        "set-name, get-name: the descriptor's type (name like STREAM_OUTPUT, or integer); the audio mapping commands: "
        "STREAM_PORT_OUTPUT for an output port, an input port when left out",
        "ENTITY",
        [&](auto v) { config.descriptor_type = std::string{v}; });
    specs.add<int64_t>(
        "name-index", "set-name, get-name: which name of the descriptor (an ENTITY's 1 is its group name)", 0, [&](auto v) {
            config.name_index = v;
        });
    specs.add<std::string>(
        "name", "set-name: the new name, UTF-8 of at most 64 octets", "", [&](auto v) { config.name = std::string{v}; });
    specs.add<bool>(
        "default-name", "set-name: send an empty name, which asks the entity for its default name back", false, [&](auto v) {
            config.default_name = v;
        });
    specs.add<int64_t>("max-transit-time-ns", "set-max-transit-time: the presentation time offset in nanoseconds", -1, [&](auto v) {
        config.max_transit_time_ns = v;
    });
    add_audio_map_specs(specs, config);
}

/// Options of the commands that name a descriptor: the signal selector ones, the name ones and
/// the max transit time ones.
void add_descriptor_command_specs(args::ArgumentSpecs& specs, Config& config)
{
    add_signal_selector_specs(specs, config);
    add_value_specs(specs, config);
}

/// Options of supervise, and --trace.
void add_supervise_and_trace_specs(args::ArgumentSpecs& specs, Config& config)
{
    specs.add<int64_t>("interval-ms", "deprecated/ignored (supervise is now connection-state based)", 700, [&](auto v) {
        config.interval_ms = v;
    });
    specs.add<int64_t>("watch-ms", "supervise: if >0, loop forever sleeping this long between passes (ms)", 0, [&](auto v) {
        config.watch_ms = config.options.within<int64_t>("watch-ms", std::max<int64_t>(v, 0), 0, avtp::OPTION_MS_MAX);
    });
    specs.add_flag("once", "supervise: run a single pass (default; ignored when --watch-ms>0)", [&](auto v) { config.once = v; });
    specs.add_flag(
        "trace", "connect/disconnect: print a per-leg ACMP handshake verdict (RX -> relay -> talker -> listener)", [&](auto v) {
            config.trace = v;
        });
}

void add_command_specs(args::ArgumentSpecs& specs, Config& config)
{
    add_op_specs(specs, config);
    add_descriptor_command_specs(specs, config);
}

auto build_arg_specs(Config& config) -> args::ArgumentSpecs
{
    args::ArgumentSpecs specs;
    add_target_specs(specs, config);
    add_command_specs(specs, config);
    add_supervise_and_trace_specs(specs, config);
    atdecc_tools::add_controller_limit_specs(specs, config.options, config.limits);
    return specs;
}

void print_usage(char const* prog, args::ArgumentSpecs const& specs)
{
    static constexpr std::array<std::string_view, 7> examples{
        "--interface=eth0 --command=list",
        "--interface=eth0 --command=connect --talker=node-a:0 --listener=node-d:0",
        "--interface=eth0 --command=set-clock-source --entity=node-a --clock-source=1",
        "--interface=eth0 --command=set-signal-selector --entity=node-a --signal-type=AUDIO_CLUSTER --signal-index=1",
        "--interface=eth0 --command=identify --entity=node-a --state=on",
        "--interface=eth0 --command=batch --file=ops.toml",
        "--interface=eth0 --command=supervise --file=ops.toml",
    };
    config::default_print_usage(
        prog, specs, "Scriptable ATDECC controller (connect / clock-source / discovery / batch).", examples);
}

// Run the reactor for up to `budget_ms`, invoking `on_event` for every drained
// event, until `done()` returns true or the budget elapses. Returns done().
template <typename DoneFn, typename EventFn>
auto pump(MessageReactor& reactor, ControllerSimple& ctrl, int64_t budget_ms, DoneFn done, EventFn on_event) -> bool
{
    int64_t const deadline = statusbar::net::monotonic_ns() + (budget_ms * 1'000'000);
    while (statusbar::net::monotonic_ns() < deadline) {
        reactor.poll_once(20);
        for (auto const& ev : ctrl.drain_events()) {
            if (auto const* const reached = std::get_if<atdecc_tools::LimitReachedEvent>(&ev)) {
                std::println(stderr, "{}", atdecc_tools::to_string(*reached));
            }
            on_event(ev);
        }
        if (done()) {
            return true;
        }
    }
    return false;
}

// Resolve a NAME (or EUI-64) against the current discovery snapshot, printing an
// error on failure.
auto resolve_or_report(std::string_view name, std::vector<EntityDisplayInfo> const& snap) -> std::optional<Eui64>
{
    std::string err;
    auto id = atdecc_tools::resolve_entity(name, snap, err);
    if (!id) {
        std::println(stderr, "Error: {}", err);
    }
    return id;
}

/// @p names in one line, for a message.
auto listed(std::span<std::string const> names) -> std::string
{
    std::string text;
    for (auto const& name : names) {
        text += std::format("{}'{}'", text.empty() ? "" : ", ", name);
    }
    return text;
}

/// The discovery snapshot, taken once every entity of @p names is in it. An
/// entity may take seconds to answer the ENTITY_DISCOVER this tool starts
/// with (atdecc_tools::NAMED_ENTITY_WAIT_MS), longer than the discovery
/// window; one that is named and not there yet is waited for until it is, or
/// until no entity can still be on its way. Nothing is waited for when every
/// name is known.
auto snapshot_with(MessageReactor& reactor, ControllerSimple& ctrl, std::vector<std::string> const& names)
    -> std::vector<EntityDisplayInfo>
{
    auto const missing = [&] { return atdecc_tools::unknown_entities(names, ctrl.get_display_entities()); };
    int64_t const left_ms = atdecc_tools::named_entity_wait_left_ms((statusbar::net::monotonic_ns() - g_start_ns) / 1'000'000);
    if ((left_ms > 0) && (!missing().empty())) {
        std::println(stderr, "discovery: {} not seen yet, waiting up to {} ms more", listed(missing()), left_ms);
        (void)pump(reactor, ctrl, left_ms, [&] { return missing().empty(); }, [](auto const&) {});
    }
    return ctrl.get_display_entities();
}

/// The names of a handshake's four messages, in protocol order.
struct LegNames
{
    char const* rx_command;
    char const* relay;
    char const* talker_response;
    char const* listener_response;
};

auto leg_names(bool is_connect) -> LegNames
{
    return is_connect
        ? LegNames{"CONNECT_RX_COMMAND", "CONNECT_TX_COMMAND", "CONNECT_TX_RESPONSE", "CONNECT_RX_RESPONSE"}
        : LegNames{"DISCONNECT_RX_COMMAND", "DISCONNECT_TX_COMMAND", "DISCONNECT_TX_RESPONSE", "DISCONNECT_RX_RESPONSE"};
}

/// The status a leg's response carried, or that none was seen.
auto leg_status(std::optional<uint8_t> const& status) -> std::string_view
{
    return status ? acmp_status_name(*status) : "NO REPLY";
}

/// What was seen of each of a handshake's four messages.
void print_trace_legs(bool is_connect, atdecc_tools::HandshakeLegs const& legs)
{
    auto const names = leg_names(is_connect);
    std::println("    [1] controller -> listener   {:<22} sent", names.rx_command);
    std::println("    [2] listener   -> talker     {:<22} {}", names.relay, legs.relay_seen ? "relayed" : "NOT SEEN");
    std::println("    [3] talker     -> listener   {:<22} {}", names.talker_response, leg_status(legs.talker_status));
    std::println("    [4] listener   -> controller {:<22} {}", names.listener_response, leg_status(legs.listener_status));
}

// Print the leg-by-leg verdict for a (dis)connect handshake. `done` is whether
// the high-level success criterion was met; the legs explain WHY when it wasn't
// (atdecc_tools::handshake_verdict() pinpoints the first leg that broke).
void print_trace_verdict(Op const& op, bool is_connect, atdecc_tools::HandshakeLegs const& legs, bool done)
{
    std::println(
        "  ACMP handshake  talker {}:{}  listener {}:{}",
        op.talker.name,
        op.talker.unique_id,
        op.listener.name,
        op.listener.unique_id);
    print_trace_legs(is_connect, legs);
    std::println("    verdict: {}{}", atdecc_tools::handshake_verdict(op, is_connect, legs), (done ? "" : "  [unconfirmed]"));
}

// Execute a single op. Returns true on success. When `trace` is set (connect/
// disconnect only), prints a per-leg ACMP handshake verdict for diagnosis.
/// Format one typed command outcome for the console.
auto describe_completion(atdecc_tools::CommandCompletedEvent const& ev) -> std::string
{
    using atdecc::AemCommandDelivery;
    switch (ev.delivery) {
        case AemCommandDelivery::Responded:
            return std::format("{} {}", aem_command_name(ev.command_type), aem_status_name(ev.aem_status));
        case AemCommandDelivery::TimedOut:
            return std::format("{} TIMEOUT (no response)", aem_command_name(ev.command_type));
        case AemCommandDelivery::SendFailed:
            break;
    }
    return std::format("{} SEND FAILED (entity unknown or queue full)", aem_command_name(ev.command_type));
}

/// Pump until the CommandCompletedEvent for @p command_type arrives (the
/// typed completion surface -- no status-string matching).
auto await_command(MessageReactor& reactor, ControllerSimple& ctrl, uint16_t command_type, atdecc_tools::CommandCompletedEvent& out)
    -> bool
{
    bool done = false;
    (void)pump(
        reactor,
        ctrl,
        5000,
        [&] { return done; },
        [&](auto const& ev) {
            if (auto const* c = std::get_if<atdecc_tools::CommandCompletedEvent>(&ev)) {
                if (c->command_type == command_type) {
                    out = *c;
                    done = true;
                }
            }
        });
    return done;
}

// The message types of one (dis)connect handshake's three observable legs.
struct HandshakeLegTypes
{
    uint8_t relay{0};              ///< the *_TX_COMMAND the listener relays to the talker
    uint8_t talker_response{0};    ///< the talker's *_TX_RESPONSE
    uint8_t listener_response{0};  ///< the listener's *_RX_RESPONSE to us
};

auto leg_types(bool is_connect) -> HandshakeLegTypes
{
    if (is_connect) {
        return {ACMP_MESSAGE_TYPE_CONNECT_TX_COMMAND, ACMP_MESSAGE_TYPE_CONNECT_TX_RESPONSE, ACMP_MESSAGE_TYPE_CONNECT_RX_RESPONSE};
    }
    return {
        ACMP_MESSAGE_TYPE_DISCONNECT_TX_COMMAND,
        ACMP_MESSAGE_TYPE_DISCONNECT_TX_RESPONSE,
        ACMP_MESSAGE_TYPE_DISCONNECT_RX_RESPONSE};
}

/// Both endpoints of a stream op resolved against the snapshot (talker, listener),
/// or nullopt after reporting the one that did not resolve.
auto resolve_stream_endpoints(Op const& op, std::vector<EntityDisplayInfo> const& snap) -> std::optional<std::pair<Eui64, Eui64>>
{
    auto const tid = resolve_or_report(op.talker.name, snap);
    auto const lid = resolve_or_report(op.listener.name, snap);
    if ((!tid) || (!lid)) {
        return std::nullopt;
    }
    return std::pair{*tid, *lid};
}

void set_stream_endpoints(atdecc_tools::StreamRequest& request, Op const& op, Eui64 const& tid, Eui64 const& lid)
{
    request.talker_entity_id = tid;
    request.talker_unique_id = op.talker.unique_id;
    request.listener_entity_id = lid;
    request.listener_unique_id = op.listener.unique_id;
}

auto make_stream_action(Op const& op, Eui64 const& tid, Eui64 const& lid, bool is_connect) -> ControllerAction
{
    ControllerAction action{};
    action.kind = is_connect ? ControllerActionKind::ConnectStream : ControllerActionKind::DisconnectStream;
    set_stream_endpoints(action.request, op, tid, lid);
    return action;
}

/// One (dis)connect handshake: dispatches the command (a few attempts), watches
/// the controller's events for OUR command's outcome and, when tracing, for the
/// handshake's legs, and prints the result.
class HandshakeWatch
{
  public:
    HandshakeWatch(Op const& op, Eui64 const& lid, bool is_connect, bool trace)
        : op_{op}
        , lid_{lid}
        , is_connect_{is_connect}
        , trace_{trace}
        , types_{leg_types(is_connect)}
    {}

    /// Run the handshake to a verdict; true on success.
    auto run(MessageReactor& reactor, ControllerSimple& ctrl, ControllerAction const& action) -> bool
    {
        std::println(
            "{} {}:{} -> {}:{} ...",
            is_connect_ ? "connect" : "disconnect",
            op_.talker.name,
            op_.talker.unique_id,
            op_.listener.name,
            op_.listener.unique_id);
        ctrl.set_acmp_trace(trace_);
        attempt(reactor, ctrl, action);
        watch_probe(reactor, ctrl);
        ctrl.set_acmp_trace(false);
        return finish();
    }

  private:
    void attempt(MessageReactor& reactor, ControllerSimple& ctrl, ControllerAction const& action)
    {
        // Some listeners (notably the DSP processor) only respond on a later attempt, so
        // re-issue the command up to a few times across the budget, until the listener
        // answers it whatever the answer. Re-sending a CONNECT/DISCONNECT for the same
        // stream is idempotent.
        constexpr int kAttempts = 4;
        for (int attempt = 0; (attempt < kAttempts) && (!answer_); ++attempt) {
            ctrl.dispatch(action, statusbar::net::monotonic_ns());
            (void)pump(reactor, ctrl, 2500, [this] { return answer_.has_value(); }, [this](auto const& ev) { on_event(ev); });
        }
    }

    // A traced connect that a Milan listener acknowledged: its probe of the
    // talker and the talker's answer come after its response to us, so the
    // legs are watched a little longer (atdecc_tools::awaits_probe_response).
    void watch_probe(MessageReactor& reactor, ControllerSimple& ctrl)
    {
        auto const pending = [this] { return trace_ && atdecc_tools::awaits_probe_response(legs_, is_connect_); };
        if (pending()) {
            (void)pump(
                reactor, ctrl, atdecc_tools::PROBE_WATCH_MS, [&] { return !pending(); }, [this](auto const& ev) { on_event(ev); });
        }
    }

    auto finish() -> bool
    {
        auto const verdict = atdecc_tools::sink_command_verdict(is_connect_, answer_);
        std::println("  {}", verdict.line);
        if (trace_) {
            print_trace_verdict(op_, is_connect_, legs_, answer_.has_value());
        }
        return verdict.ok;
    }

    // The outcome is the listener's *_RX_RESPONSE to OUR command (matched by
    // the controller state machine on controller id, sequence id and message
    // type), naming the sink we asked about, whatever its status. Passive
    // ConnectionAdded/Removed observations would also fire on the talker's TX
    // leg and on other controllers' transactions. The sink, not the talker
    // fields: not every device echoes those faithfully.
    void on_event(atdecc_tools::ControllerEvent const& ev)
    {
        if (auto const* c = std::get_if<AcmpCommandCompletedEvent>(&ev); (c != nullptr) && (!answer_)) {
            answer_ = atdecc_tools::sink_command_answer(*c, is_connect_, lid_, op_.listener.unique_id);
        }
        if (auto const* t = std::get_if<AcmpTraceEvent>(&ev); trace_ && (t != nullptr)) {
            note_leg(*t);
        }
    }

    // Leg matching: the relayed command, talker response and listener response
    // all carry OUR listener id+uid (the talker fields aren't faithfully echoed
    // by every device, so we key on the listener sink).
    void note_leg(AcmpTraceEvent const& t)
    {
        if ((t.listener_entity_id != lid_) || (t.listener_unique_id != op_.listener.unique_id)) {
            return;
        }
        if (t.message_type == types_.relay) {
            legs_.relay_seen = true;
        } else if (t.message_type == types_.talker_response) {
            legs_.talker_status = t.status;
        } else if (t.message_type == types_.listener_response) {
            legs_.listener_status = t.status;
        }
    }

    Op const& op_;
    Eui64 lid_;
    bool is_connect_;
    bool trace_;
    HandshakeLegTypes types_;
    HandshakeLegs legs_{};
    std::optional<uint8_t> answer_{};  ///< the listener's status for OUR command, once it answers
};

/// Execute a connect or disconnect op. Returns true on success. When `trace` is
/// set, prints a per-leg ACMP handshake verdict for diagnosis.
auto execute_stream_op(
    MessageReactor& reactor, ControllerSimple& ctrl, Op const& op, bool trace, std::vector<EntityDisplayInfo> const& snap) -> bool
{
    auto const ids = resolve_stream_endpoints(op, snap);
    if (!ids) {
        return false;
    }
    bool const is_connect = (op.kind == OpKind::Connect);
    HandshakeWatch watch{op, ids->second, is_connect, trace};
    return watch.run(reactor, ctrl, make_stream_action(op, ids->first, ids->second, is_connect));
}

/// The IdentifyEntity action of @p op for the entity it resolved to.
auto make_identify_action(Op const& op, Eui64 const& entity) -> ControllerAction
{
    ControllerAction action{};
    action.kind = ControllerActionKind::IdentifyEntity;
    action.request.talker_entity_id = entity;
    action.request.identify_state = op.identify_on ? int8_t{1} : int8_t{0};
    return action;
}

/// Send an identify's SET_CONTROL and say how it ended. The completion is
/// what proves the entity heard us (a send failure surfaces as SendFailed on
/// the same event).
auto send_identify(MessageReactor& reactor, ControllerSimple& ctrl, ControllerAction const& action) -> bool
{
    ctrl.dispatch(action, statusbar::net::monotonic_ns());
    atdecc_tools::CommandCompletedEvent done_ev{};
    if (!await_command(reactor, ctrl, AEM_COMMAND_SET_CONTROL, done_ev)) {
        std::println("  FAILED (no completion within 5s)");
        return false;
    }
    std::println("  {}", describe_completion(done_ev));
    return done_ev.ok();
}

/// identify: set the entity's primary IDENTIFY control on or off. An entity
/// says in its ADPDU whether it has one (IEEE 1722.1-2021 6.2.2.19), and it
/// may have none. That is said as what it is; the SET_CONTROL is not tried, since
/// there is no control index to send it to.
auto identify_entity(MessageReactor& reactor, ControllerSimple& ctrl, Op const& op, std::vector<EntityDisplayInfo> const& snap)
    -> bool
{
    auto const eid = resolve_or_report(op.entity, snap);
    if (!eid) {
        return false;
    }
    std::println("identify {} {} ...", op.entity, op.identify_on ? "on" : "off");
    if (!ctrl.advertises_identify_control(*eid)) {
        std::println(
            "  FAILED: '{}' advertises no IDENTIFY control (AEM_IDENTIFY_CONTROL_INDEX_VALID is clear in its ADPDU)", op.entity);
        return false;
    }
    return send_identify(reactor, ctrl, make_identify_action(op, *eid));
}

/// Dispatch @p action, wait for its command @p cmd_code to complete and print
/// how it ended in @p describe's words. True when the command succeeded.
auto complete_command(
    MessageReactor& reactor,
    ControllerSimple& ctrl,
    ControllerAction const& action,
    uint16_t cmd_code,
    std::string (*describe)(atdecc_tools::CommandCompletedEvent const&)) -> bool
{
    ctrl.dispatch(action, statusbar::net::monotonic_ns());
    atdecc_tools::CommandCompletedEvent done_ev{};
    if (!await_command(reactor, ctrl, cmd_code, done_ev)) {
        std::println("  FAILED (no completion within 5s)");
        return false;
    }
    std::println("  {}", describe(done_ev));
    return done_ev.ok();
}

/// The Set or GetClockSource action of @p op for the entity it resolved to.
auto make_clock_source_action(Op const& op, Eui64 const& entity) -> ControllerAction
{
    ControllerAction action{};
    action.kind = (op.kind == OpKind::SetClockSource) ? ControllerActionKind::SetClockSource : ControllerActionKind::GetClockSource;
    action.request.talker_entity_id = entity;
    action.request.desc_index = static_cast<uint16_t>(op.clock_domain);
    action.request.clock_source_index = op.clock_source;
    return action;
}

/// A clock source command's outcome, with the domain and the source its
/// response carries when it succeeded.
auto describe_clock_source_completion(atdecc_tools::CommandCompletedEvent const& done_ev) -> std::string
{
    auto text = describe_completion(done_ev);
    if (done_ev.ok() && (done_ev.response.size() >= aem::AemClockSourcePayload::LENGTH)) {
        aem::AemClockSourcePayload csp{};
        span_load(csp, std::span<uint8_t const>{done_ev.response.data(), aem::AemClockSourcePayload::LENGTH});
        text += std::format(" clock_domain={} clock_source={}", csp.descriptor_index.get(), csp.clock_source_index.get());
    }
    return text;
}

/// set-clock-source and get-clock-source: send the command to the entity
/// @p op names and print the clock source it answers with.
auto clock_source_op(MessageReactor& reactor, ControllerSimple& ctrl, Op const& op, std::vector<EntityDisplayInfo> const& snap)
    -> bool
{
    auto const eid = resolve_or_report(op.entity, snap);
    if (!eid) {
        return false;
    }
    bool const is_set = (op.kind == OpKind::SetClockSource);
    std::println(
        "{} {} clock_domain={}{} ...",
        is_set ? "set-clock-source" : "get-clock-source",
        op.entity,
        op.clock_domain,
        is_set ? std::format(" clock_source={}", op.clock_source) : std::string{});
    auto const cmd_code = is_set ? AEM_COMMAND_SET_CLOCK_SOURCE : AEM_COMMAND_GET_CLOCK_SOURCE;
    return complete_command(reactor, ctrl, make_clock_source_action(op, *eid), cmd_code, describe_clock_source_completion);
}

/// Copy the source signal @p op names into a request.
void set_signal_source(atdecc_tools::StreamRequest& request, Op const& op)
{
    request.signal_type = op.signal_type;
    request.signal_index = op.signal_index;
    request.signal_output = op.signal_output;
}

/// The Set or GetSignalSelector action of @p op for the entity it resolved to.
auto make_signal_selector_action(Op const& op, Eui64 const& entity) -> ControllerAction
{
    ControllerAction action{};
    action.kind =
        (op.kind == OpKind::SetSignalSelector) ? ControllerActionKind::SetSignalSelector : ControllerActionKind::GetSignalSelector;
    action.request.talker_entity_id = entity;
    action.request.desc_index = op.descriptor;
    set_signal_source(action.request, op);
    return action;
}

/// A signal selector command's outcome, with the selector and the source its
/// response carries when it succeeded.
auto describe_signal_selector_completion(atdecc_tools::CommandCompletedEvent const& done_ev) -> std::string
{
    auto text = describe_completion(done_ev);
    if (done_ev.ok() && (done_ev.response.size() >= (aem::AemSignalSelectorPayload::LENGTH - 2))) {
        aem::AemSignalSelectorPayload ssp{};
        span_load_padded(ssp, std::span<uint8_t const>{done_ev.response.data(), done_ev.response.size()});
        text += std::format(
            " signal_selector={} signal_type={} signal_index={} signal_output={}",
            ssp.descriptor_index.get(),
            aem::descriptor_type_name(ssp.source.signal_type.get()),
            ssp.source.signal_index.get(),
            ssp.source.signal_output.get());
    }
    return text;
}

/// set-signal-selector and get-signal-selector: send the command to the entity
/// @p op names and print the source it answers with.
auto signal_selector_op(MessageReactor& reactor, ControllerSimple& ctrl, Op const& op, std::vector<EntityDisplayInfo> const& snap)
    -> bool
{
    auto const eid = resolve_or_report(op.entity, snap);
    if (!eid) {
        return false;
    }
    bool const is_set = (op.kind == OpKind::SetSignalSelector);
    std::println(
        "{} {} descriptor={}{} ...",
        is_set ? "set-signal-selector" : "get-signal-selector",
        op.entity,
        op.descriptor,
        is_set ? std::format(
                     " signal_type={} signal_index={} signal_output={}",
                     atdecc::aem::descriptor_type_name(op.signal_type),
                     op.signal_index,
                     op.signal_output)
               : std::string{});
    auto const cmd_code = is_set ? AEM_COMMAND_SET_SIGNAL_SELECTOR : AEM_COMMAND_GET_SIGNAL_SELECTOR;
    return complete_command(reactor, ctrl, make_signal_selector_action(op, *eid), cmd_code, describe_signal_selector_completion);
}

auto execute_op(MessageReactor& reactor, ControllerSimple& ctrl, Op const& op, bool trace = false) -> bool
{
    auto const snap = snapshot_with(reactor, ctrl, atdecc_tools::op_entity_names(op));

    switch (op.kind) {
        case OpKind::Connect:
        case OpKind::Disconnect:
            return execute_stream_op(reactor, ctrl, op, trace, snap);
        case OpKind::SetClockSource:
        case OpKind::GetClockSource:
            return clock_source_op(reactor, ctrl, op, snap);
        case OpKind::SetSignalSelector:
        case OpKind::GetSignalSelector:
            return signal_selector_op(reactor, ctrl, op, snap);
        case OpKind::Identify:
            return identify_entity(reactor, ctrl, op, snap);
    }
    return false;
}

// supervise: is the listener leg connected to THIS talker? Queries ACMP
// GET_RX_STATE (retried — a single datagram can drop) and returns true only on a
// definitive "connected to this talker" reply. Returns false on "not connected"
// OR no reply at all; the caller then (re)asserts the connection, which is
// harmless because the listener treats a CONNECT_RX for an already-connected
// stream as a no-op (idempotent). So a listener that doesn't answer GET_RX_STATE
// still gets connected without churn.
auto leg_connected(
    MessageReactor& reactor,
    ControllerSimple& ctrl,
    Eui64 const& talker_eid,
    uint16_t talker_uid,
    Eui64 const& listener_eid,
    uint16_t listener_uid) -> bool
{
    bool got = false;
    bool connected_here = false;
    constexpr int kAttempts = 3;
    for (int attempt = 0; (attempt < kAttempts) && (!got); ++attempt) {
        ctrl.query_rx_state(listener_eid, listener_uid, statusbar::net::monotonic_ns());
        (void)pump(
            reactor,
            ctrl,
            600,
            [&] { return got; },
            [&](auto const& ev) {
                if (auto const* r = std::get_if<atdecc_tools::RxStateEvent>(&ev)) {
                    if ((r->listener_entity_id == listener_eid) && (r->listener_unique_id == listener_uid)) {
                        got = true;
                        connected_here = r->connected && (r->talker_entity_id == talker_eid) && (r->talker_unique_id == talker_uid);
                    }
                }
            });
    }
    return connected_here;
}

// supervise: (re)assert one leg's connection with a single CONNECT_RX. Idempotent
// at the listener, so calling it on a leg that is already up is a no-op there (no
// teardown, no MSRP churn).
void connect_leg(
    MessageReactor& reactor,
    ControllerSimple& ctrl,
    Eui64 const& talker_eid,
    uint16_t talker_uid,
    Eui64 const& listener_eid,
    uint16_t listener_uid)
{  // NOLINT(statusbar-block-statements) one command: its fields filled in, then sent
    using atdecc_tools::ControllerAction;
    using atdecc_tools::ControllerActionKind;

    ControllerAction a{};
    a.kind = ControllerActionKind::ConnectStream;
    a.request.talker_entity_id = talker_eid;
    a.request.talker_unique_id = talker_uid;
    a.request.listener_entity_id = listener_eid;
    a.request.listener_unique_id = listener_uid;
    ctrl.dispatch(a, statusbar::net::monotonic_ns());
    (void)pump(reactor, ctrl, 500, [] { return false; }, [](auto const&) {});
}

/// The ENTITY_DISCOVER every run starts with, and supervise repeats between
/// its passes.
auto discover_action() -> ControllerAction
{
    ControllerAction discover{};
    discover.kind = ControllerActionKind::DiscoverAll;
    return discover;
}

/// The entities the command line names: the talker and the listener of an
/// endpoint option, and --entity.
auto named_entities(Config const& config) -> std::vector<std::string>
{
    std::vector<std::string> names;
    for (auto const* token : {&config.talker, &config.listener}) {
        if (auto const endpoint = atdecc_tools::parse_endpoint(*token)) {
            names.push_back(endpoint->name);
        }
    }
    if (!config.entity.empty()) {
        names.push_back(config.entity);
    }
    return names;
}

/// Whether the command is a list of whatever is on the network: it names no
/// entity that discovery could wait for.
auto lists_every_entity(Config const& config) -> bool
{
    return (config.command == "list") && config.entity.empty();
}

/// DISCOVER phase: announce + read every entity's ENTITY descriptor (the
/// controller auto-enqueues that on ENTITY_AVAILABLE, populating names). The
/// discovery window is always spent; an entity the command line names is
/// waited for beyond it (snapshot_with()).
auto discover_entities(MessageReactor& reactor, ControllerSimple& ctrl, Config const& config) -> std::vector<EntityDisplayInfo>
{
    if (lists_every_entity(config)) {
        std::println(stderr, "discovery: listening {} ms for every entity to answer (--discover-ms sets it)", config.discover_ms);
    }
    ctrl.dispatch(discover_action(), statusbar::net::monotonic_ns());
    (void)pump(reactor, ctrl, config.discover_ms, [] { return false; }, [](auto const&) {});
    return snapshot_with(reactor, ctrl, named_entities(config));
}

/// One listener sink that get-rx-state asks for its state.
struct RxSink
{
    Eui64 id;
    uint16_t uid;
    std::string label;
};

/// The one sink an endpoint names. Nothing, after the report, when its entity
/// is not in @p snap.
auto listener_rx_sink(atdecc_tools::Endpoint const& l, std::vector<EntityDisplayInfo> const& snap)
    -> std::optional<std::vector<RxSink>>
{
    auto const lid = resolve_or_report(l.name, snap);
    if (!lid) {
        return std::nullopt;
    }
    return std::vector<RxSink>{{*lid, l.unique_id, std::format("{}:{}", l.name, l.unique_id)}};
}

/// How many listener sinks the entity @p eid advertises in @p snap; 0 when
/// it is not there.
auto listener_sink_count(Eui64 const& eid, std::vector<EntityDisplayInfo> const& snap) -> uint16_t
{
    uint16_t count = 0;
    for (auto const& e : snap) {
        if (e.entity_id == eid) {
            count = e.listener_stream_sinks;
        }
    }
    return count;
}

/// The sinks 0 to @p count - 1 of one entity, each labelled NAME:UID.
auto numbered_rx_sinks(Eui64 const& eid, std::string const& name, uint16_t count) -> std::vector<RxSink>
{
    std::vector<RxSink> sinks;
    for (uint16_t i = 0; i < count; ++i) {
        sinks.push_back({eid, i, std::format("{}:{}", name, i)});
    }
    return sinks;
}

/// Every listener sink of the entity --entity names. Nothing, after the
/// report, when the entity is not in @p snap or advertises no sink.
auto entity_rx_sinks(Config const& config, std::vector<EntityDisplayInfo> const& snap) -> std::optional<std::vector<RxSink>>
{
    auto const eid = resolve_or_report(config.entity, snap);
    if (!eid) {
        return std::nullopt;
    }
    uint16_t const count = listener_sink_count(*eid, snap);
    if (count == 0) {
        std::println(stderr, "Error: '{}' advertises no listener sinks", config.entity);
        return std::nullopt;
    }
    return numbered_rx_sinks(*eid, config.entity, count);
}

/// The sinks get-rx-state asks: the one --listener names, or every sink of
/// --entity. Nothing, after the report, when the command line names none.
auto rx_sinks_to_ask(Config const& config, std::vector<EntityDisplayInfo> const& snap) -> std::optional<std::vector<RxSink>>
{
    if (auto const l = atdecc_tools::parse_endpoint(config.listener)) {
        return listener_rx_sink(*l, snap);
    }
    if (!config.entity.empty()) {
        return entity_rx_sinks(config, snap);
    }
    std::println(stderr, "Error: get-rx-state needs --listener=NAME:UID or --entity=NAME");
    return std::nullopt;
}

/// What a GET_RX_STATE reply says about its sink.
auto describe_rx_state(atdecc_tools::RxStateEvent const& r) -> std::string
{
    if (r.connected) {
        return std::format(
            "CONNECTED to talker {}:{} (status={})",
            ieee::to_string(r.talker_entity_id).view(),
            r.talker_unique_id,
            static_cast<int>(r.status));
    }
    return std::format("not connected (status={})", static_cast<int>(r.status));
}

/// Ask one sink for its ACMP receive state and wait for the reply, re-issued
/// up to three times since a single ACMP datagram can be lost. The reply in
/// words, or nothing when none came.
auto ask_rx_state(MessageReactor& reactor, ControllerSimple& ctrl, RxSink const& s) -> std::optional<std::string>
{
    std::optional<std::string> text;
    constexpr int kAttempts = 3;
    for (int attempt = 0; (attempt < kAttempts) && (!text); ++attempt) {
        ctrl.query_rx_state(s.id, s.uid, statusbar::net::monotonic_ns());
        (void)pump(
            reactor,
            ctrl,
            600,
            [&] { return text.has_value(); },
            [&](auto const& ev) {
                if (auto const* r = std::get_if<atdecc_tools::RxStateEvent>(&ev)) {
                    if ((r->listener_entity_id == s.id) && (r->listener_unique_id == s.uid)) {
                        text = describe_rx_state(*r);
                    }
                }
            });
    }
    return text;
}

/// get-rx-state (ACMP listener-sink connection state).
/// Diagnostic for the macOS acquire path: Audio MIDI Setup / avbdiagnose send
/// ACMP GET_RX_STATE to each of the entity's listener sinks and abort the
/// acquire ("Input stream N ... timed out") if any sink does not reply. This
/// probes exactly that: query one sink (--listener NAME:UID) or every sink of
/// an entity (--entity NAME), and report reply-vs-timeout per sink.
auto run_get_rx_state(
    Config const& config, MessageReactor& reactor, ControllerSimple& ctrl, std::vector<EntityDisplayInfo> const& snap) -> int
{
    auto const sinks = rx_sinks_to_ask(config, snap);
    if (!sinks) {
        return 1;
    }
    int failures = 0;
    for (auto const& s : *sinks) {
        if (auto const text = ask_rx_state(reactor, ctrl, s)) {
            std::println("  {:<22} REPLY: {}", s.label, *text);
        } else {
            std::println("  {:<22} TIMEOUT (no GET_RX_STATE_RESPONSE)", s.label);
            ++failures;
        }
    }
    std::println("get-rx-state: {} replied, {} timed out", sinks->size() - static_cast<size_t>(failures), failures);
    return failures == 0 ? 0 : 1;
}

/// Ask one talker source for its ACMP transmit state and wait for the
/// connection it reports, re-issued up to three times. The connection in
/// words, or nothing when none was reported.
auto ask_tx_state(MessageReactor& reactor, ControllerSimple& ctrl, Eui64 const& tid, uint16_t uid) -> std::optional<std::string>
{
    std::optional<std::string> text;
    constexpr int kAttempts = 3;
    for (int attempt = 0; (attempt < kAttempts) && (!text); ++attempt) {
        ctrl.query_tx_state(tid, uid, statusbar::net::monotonic_ns());
        (void)pump(
            reactor,
            ctrl,
            600,
            [&] { return text.has_value(); },
            [&](auto const& ev) {
                if (auto const* c = std::get_if<atdecc_tools::ConnectionAddedEvent>(&ev)) {
                    if ((c->connection.talker_entity_id == tid) && (c->connection.talker_unique_id == uid)) {
                        text = std::format(
                            "connection present (listener {})", ieee::to_string(c->connection.listener_entity_id).view());
                    }
                }
            });
    }
    return text;
}

/// get-tx-state (ACMP talker-source connection state).
/// Companion to get-rx-state: probes the TALKER side, which macOS reads
/// successfully. Run both to isolate whether silence is listener-specific.
auto run_get_tx_state(
    Config const& config, MessageReactor& reactor, ControllerSimple& ctrl, std::vector<EntityDisplayInfo> const& snap) -> int
{
    auto const t = atdecc_tools::parse_endpoint(config.talker);
    if (!t) {
        std::println(stderr, "Error: get-tx-state needs --talker=NAME:UID");
        return 1;
    }
    auto const tid = resolve_or_report(t->name, snap);
    if (!tid) {
        return 1;
    }
    // The ACMP_TRACE env var prints every received ACMP frame, so a
    // GET_TX_STATE_RESPONSE shows there even when there is no connection
    // (which would not raise a ConnectionAddedEvent).
    std::println(
        "  {}:{:<20} {}",
        t->name,
        t->unique_id,
        ask_tx_state(reactor, ctrl, *tid, t->unique_id).value_or("no ConnectionAddedEvent (check ACMP_TRACE for mt=5 reply)"));
    return 0;
}

/// The commands that ask and change nothing: list, validate, get-rx-state and
/// get-tx-state. nullopt when @p config names none of them.
auto run_query_command(
    Config const& config, MessageReactor& reactor, ControllerSimple* ctrl, std::vector<EntityDisplayInfo> const& snap)
    -> std::optional<int>
{
    // ----- list -----
    if (config.command == "list") {
        if (!config.entity.empty()) {  // NOLINT(statusbar-block-statements) one read: asked for, waited for, printed
            auto const eid = resolve_or_report(config.entity, snap);
            if (!eid) {
                return 1;
            }
            atdecc_tools::ControllerAction read{};
            read.kind = atdecc_tools::ControllerActionKind::ReadEntityDescriptors;
            read.request.talker_entity_id = *eid;
            ctrl->dispatch(read, statusbar::net::monotonic_ns());
            bool got = false;
            (void)pump(
                reactor,
                *ctrl,
                5000,
                [&] { return got; },
                [&](auto const& ev) {
                    if (auto const* d = std::get_if<atdecc_tools::EntityDetailReadyEvent>(&ev)) {
                        if (d->detail.entity_id == *eid) {
                            std::println("== {} ({}) ==", d->detail.name, ieee::to_string(*eid).view());
                            for (auto const& line : d->detail.lines) {
                                std::println("{}", line.text);
                            }
                            got = true;
                        }
                    }
                });
            if (!got) {
                std::println(stderr, "Error: no descriptor detail for '{}' within 5s", config.entity);
                return 1;
            }
            return 0;
        }
        std::println("{} entit{} discovered:", snap.size(), snap.size() == 1 ? "y" : "ies");
        std::println("{:<28} {:<26} talker  listener", "NAME", "ENTITY_ID");
        for (auto const& e : snap) {
            std::println(
                "{:<28} {:<26} {:>6}  {:>8}",
                e.name.empty() ? "(unnamed)" : e.name,
                ieee::to_string(e.entity_id).view(),
                e.talker_stream_sources,
                e.listener_stream_sinks);
        }
        return 0;
    }

    // ----- validate (AEM model compliance) -----
    if (config.command == "validate") {  // NOLINT(statusbar-block-statements) a long block that waits for a split
        if (config.entity.empty()) {
            std::println(stderr, "Error: --entity=<name> is required for validate");
            return 1;
        }
        auto const eid = resolve_or_report(config.entity, snap);
        if (!eid) {
            return 1;
        }
        // Crawl the full descriptor tree, then validate the cached raw descriptors.
        atdecc_tools::ControllerAction read{};
        read.kind = atdecc_tools::ControllerActionKind::ReadEntityDescriptors;
        read.request.talker_entity_id = *eid;
        ctrl->dispatch(read, statusbar::net::monotonic_ns());
        bool crawled = false;
        (void)pump(
            reactor,
            *ctrl,
            8000,
            [&] { return crawled; },
            [&](auto const& ev) {
                if (auto const* d = std::get_if<atdecc_tools::EntityDetailReadyEvent>(&ev)) {
                    if (d->detail.entity_id == *eid) {
                        crawled = true;
                    }
                }
            });
        auto const descs = ctrl->cached_descriptors(*eid);
        if (descs.empty()) {
            std::println(stderr, "Error: no descriptors read from '{}' (entity unreachable?)", config.entity);
            return 1;
        }
        std::println("== AEM model validation: {} ({}) ==", config.entity, ieee::to_string(*eid).view());
        std::println("crawled {} descriptors{}", descs.size(), crawled ? "" : " (crawl did not signal complete; partial)");
        auto const findings = atdecc_tools::validate_aem_model(descs);
        int errors = 0;
        int warns = 0;
        for (auto const& f : findings) {
            if (f.severity == atdecc_tools::Severity::Error) {
                ++errors;
            } else if (f.severity == atdecc_tools::Severity::Warn) {
                ++warns;
            }
            std::println("  [{}] {}: {}", atdecc_tools::severity_name(f.severity), f.where, f.message);
        }
        std::println(
            "result: {} error(s), {} warning(s), {} info", errors, warns, static_cast<int>(findings.size()) - errors - warns);
        return errors == 0 ? 0 : 1;
    }

    if (config.command == "get-rx-state") {
        return run_get_rx_state(config, reactor, *ctrl, snap);
    }
    if (config.command == "get-tx-state") {
        return run_get_tx_state(config, reactor, *ctrl, snap);
    }

    return std::nullopt;
}

/// The get-signal-selector op the command line describes; a set starts from it.
auto signal_selector_get_op(Config const& config) -> Op
{
    Op op{};
    op.kind = OpKind::GetSignalSelector;
    op.entity = config.entity;
    op.descriptor = static_cast<uint16_t>(config.descriptor);
    return op;
}

/// The set-signal-selector op the command line describes, with the source
/// signal type --signal-type parsed to.
auto signal_selector_set_op(Config const& config, uint16_t sig_type) -> Op
{
    Op op = signal_selector_get_op(config);
    op.kind = OpKind::SetSignalSelector;
    op.signal_type = sig_type;
    op.signal_index = static_cast<uint16_t>(config.signal_index);
    op.signal_output = static_cast<uint16_t>(config.signal_output);
    return op;
}

/// The op of set-signal-selector or get-signal-selector. Nothing, after the
/// report, when a set's --signal-type names no descriptor type.
auto signal_selector_op_of(Config const& config) -> std::optional<Op>
{
    if (config.command != "set-signal-selector") {
        return signal_selector_get_op(config);
    }
    auto const sig_type = atdecc_tools::parse_descriptor_type(config.signal_type);
    if (!sig_type) {
        std::println(stderr, "Error: --signal-type must be a descriptor type name (e.g. AUDIO_CLUSTER) or integer");
        return std::nullopt;
    }
    return signal_selector_set_op(config, *sig_type);
}

/// set-signal-selector and get-signal-selector from the command line: the
/// options checked, then the one op run.
auto run_signal_selector_command(Config const& config, MessageReactor& reactor, ControllerSimple& ctrl) -> int
{
    if (config.entity.empty()) {
        std::println(stderr, "Error: --entity is required");
        return 1;
    }
    if ((config.descriptor < 0) || (config.descriptor > 0xFFFF) || (config.signal_index < 0) || (config.signal_index > 0xFFFF) ||
        (config.signal_output < 0) || (config.signal_output > 0xFFFF)) {
        std::println(stderr, "Error: --descriptor, --signal-index, and --signal-output must be 0..65535");
        return 1;
    }
    auto const op = signal_selector_op_of(config);
    if (!op) {
        return 1;
    }
    return execute_op(reactor, ctrl, *op) ? 0 : 1;
}

/// The commands that are one operation, named on the command line: connect,
/// disconnect, the clock source, the signal selector and identify. nullopt
/// when @p config names none of them.
auto run_op_command(Config const& config, MessageReactor& reactor, ControllerSimple* ctrl) -> std::optional<int>
{
    // ----- single-op commands -----
    if ((config.command == "connect") || (config.command == "disconnect")) {
        auto const t = atdecc_tools::parse_endpoint(config.talker);
        auto const l = atdecc_tools::parse_endpoint(config.listener);
        if ((!t) || (!l)) {
            std::println(stderr, "Error: --talker and --listener (NAME:UID) are required");
            return 1;
        }
        Op op{
            .kind = (config.command == "connect") ? OpKind::Connect : OpKind::Disconnect,
            .talker = *t,
            .listener = *l,
            .entity = {},
            .clock_domain = 0,
            .clock_source = 0};
        return execute_op(reactor, *ctrl, op, config.trace) ? 0 : 1;
    }
    if ((config.command == "set-clock-source") || (config.command == "get-clock-source")) {
        if (config.entity.empty()) {
            std::println(stderr, "Error: --entity is required");
            return 1;
        }
        // These are descriptor indices (uint16 on the wire). The TOML path range-
        // checks them; the single-command CLI path must too, or e.g. --clock-domain
        // 70000 would silently wrap to 4464.
        if ((config.clock_domain < 0) || (config.clock_domain > 0xFFFF) || (config.clock_source < 0) ||
            (config.clock_source > 0xFFFF)) {
            std::println(stderr, "Error: --clock-domain and --clock-source must be 0..65535");
            return 1;
        }
        Op op{
            .kind = (config.command == "set-clock-source") ? OpKind::SetClockSource : OpKind::GetClockSource,
            .talker = {},
            .listener = {},
            .entity = config.entity,
            .clock_domain = static_cast<uint16_t>(config.clock_domain),
            .clock_source = static_cast<uint16_t>(config.clock_source)};
        return execute_op(reactor, *ctrl, op) ? 0 : 1;
    }

    if ((config.command == "set-signal-selector") || (config.command == "get-signal-selector")) {
        return run_signal_selector_command(config, reactor, *ctrl);
    }

    if (config.command == "identify") {
        if (config.entity.empty()) {
            std::println(stderr, "Error: --entity is required");
            return 1;
        }
        Op op{};
        op.kind = OpKind::Identify;
        op.entity = config.entity;
        op.identify_on = (config.state != "off");
        return execute_op(reactor, *ctrl, op) ? 0 : 1;
    }

    return std::nullopt;
}

/// The operations of the TOML file --file names. Nothing, after the report,
/// when the file does not parse or holds an operation that is not valid.
auto load_ops(Config const& config) -> std::optional<std::vector<Op>>
{
    auto parsed = toml::parse_file(config.file);
    if (!parsed) {
        std::println(stderr, "Error: cannot parse '{}': {}", config.file, parsed.error().message());
        return std::nullopt;
    }
    std::string err;
    auto ops = atdecc_tools::parse_batch_ops(*parsed, err);
    if (!ops) {
        std::println(stderr, "Error: {}", err);
    }
    return ops;
}

/// What one supervise pass did with the connections it was given.
struct SupervisePass
{
    int legs{0};      ///< connections whose talker and listener both resolved
    int already{0};   ///< of those, found connected and left alone
    int asserted{0};  ///< of those, sent a CONNECT_RX
};

/// Ensure one connection between resolved endpoints (talker, listener): leave
/// it alone when the listener says it is connected to the talker, assert a
/// single CONNECT_RX otherwise. True when it was left alone.
auto leg_left_alone(MessageReactor& reactor, ControllerSimple& ctrl, Op const& op, std::pair<Eui64, Eui64> const& ids) -> bool
{
    auto const label = std::format("{}:{} -> {}:{}", op.talker.name, op.talker.unique_id, op.listener.name, op.listener.unique_id);
    if (leg_connected(reactor, ctrl, ids.first, op.talker.unique_id, ids.second, op.listener.unique_id)) {
        std::println("supervise: {} CONNECTED -> leave as-is", label);
        return true;
    }
    std::println("supervise: {} not connected -> assert CONNECT_RX", label);
    connect_leg(reactor, ctrl, ids.first, op.talker.unique_id, ids.second, op.listener.unique_id);
    return false;
}

/// One connection of a supervise pass, counted into @p pass. A connection
/// whose talker or listener is not in @p snap cannot be acted on and is
/// passed over.
void supervise_leg(
    MessageReactor& reactor, ControllerSimple& ctrl, Op const& op, std::vector<EntityDisplayInfo> const& snap, SupervisePass& pass)
{
    auto const ids = resolve_stream_endpoints(op, snap);
    if (!ids) {
        return;
    }
    ++pass.legs;
    if (leg_left_alone(reactor, ctrl, op, *ids)) {
        ++pass.already;
    } else {
        ++pass.asserted;
    }
}

/// One supervise pass: every Connect of @p ops ensured against the entities
/// known now. Only stream connections are ensured; other ops are passed over.
void supervise_pass(MessageReactor& reactor, ControllerSimple& ctrl, std::vector<Op> const& ops)
{
    auto const pass_snap = ctrl.get_display_entities();
    SupervisePass pass{};
    for (auto const& op : ops) {
        if (op.kind == OpKind::Connect) {
            supervise_leg(reactor, ctrl, op, pass_snap, pass);
        }
    }
    std::println("supervise: pass done -- {} leg(s): {} already connected, {} asserted", pass.legs, pass.already, pass.asserted);
}

/// supervise (ensure each declared connection exists).
/// For each Connect op in the TOML, query the listener's ACMP GET_RX_STATE:
/// if it is already connected to the named talker, leave it completely alone
/// (no ACMP traffic at all); otherwise assert a single CONNECT_RX. This is
/// purely idempotent — it NEVER tears down a live connection — so a periodic
/// re-assert can't churn an established MSRP reservation. A listener that does
/// not answer GET_RX_STATE is (re)asserted anyway, harmlessly, since CONNECT_RX
/// is a no-op at an already-connected listener. With --watch-ms>0 the pass
/// repeats forever.
auto run_supervise(Config const& config, MessageReactor& reactor, ControllerSimple& ctrl, itc::StopToken& stop) -> int
{
    if (config.file.empty()) {
        std::println(stderr, "Error: --file is required for supervise");
        return 1;
    }
    auto const ops = load_ops(config);
    if (!ops) {
        return 1;
    }
    if (config.watch_ms > 0) {
        while (!stop.stop_requested()) {
            supervise_pass(reactor, ctrl, *ops);
            // Re-discover between passes so newly-(re)appeared entities resolve.
            (void)pump(reactor, ctrl, config.watch_ms, [&] { return stop.stop_requested(); }, [](auto const&) {});
            ctrl.dispatch(discover_action(), statusbar::net::monotonic_ns());
            (void)pump(reactor, ctrl, config.discover_ms, [] { return false; }, [](auto const&) {});
        }
        return 0;
    }
    supervise_pass(reactor, ctrl, *ops);
    return 0;
}

/// The commands that take their operations from a TOML file: batch and
/// supervise. Anything else is no command.
auto run_file_command(Config const& config, MessageReactor& reactor, ControllerSimple* ctrl, itc::StopToken& stop) -> int
{
    // ----- batch -----
    if (config.command == "batch") {
        if (config.file.empty()) {
            std::println(stderr, "Error: --file is required for batch");
            return 1;
        }
        auto parsed = toml::parse_file(config.file);
        if (!parsed) {
            std::println(stderr, "Error: cannot parse '{}': {}", config.file, parsed.error().message());
            return 1;
        }
        std::string err;
        auto ops = atdecc_tools::parse_batch_ops(*parsed, err);
        if (!ops) {
            std::println(stderr, "Error: {}", err);
            return 1;
        }
        std::println("batch: {} operation(s)", ops->size());
        int failures = 0;
        for (auto const& op : *ops) {
            if (!execute_op(reactor, *ctrl, op)) {
                ++failures;
            }
        }
        std::println("batch done: {} ok, {} failed", ops->size() - static_cast<size_t>(failures), failures);
        return failures == 0 ? 0 : 1;
    }

    if (config.command == "supervise") {
        return run_supervise(config, reactor, *ctrl, stop);
    }

    std::println(stderr, "Error: unknown command '{}'", config.command);
    return 1;
}

/// The options of a name or max transit time command as the pure layer takes them. An option not
/// given arrives as its default, so a name is one that is not empty, or the empty one --default-name asks for.
auto value_command_of(Config const& config) -> atdecc_tools::ValueCommand
{
    bool const named = config.default_name || (!config.name.empty());
    return atdecc_tools::ValueCommand{
        .command = config.command,
        .descriptor_type = config.descriptor_type,
        .descriptor = config.descriptor,
        .name_index = config.name_index,
        .name = named ? std::optional{config.default_name ? std::string{} : config.name} : std::nullopt,
        .max_transit_time_ns = config.max_transit_time_ns,
        .map_index = config.map_index,
        .mappings = config.mappings};
}

/// What a name or max transit time command is sent to, for the console. A max transit time is a
/// STREAM_OUTPUT's whatever --descriptor-type says.
auto value_command_label(Config const& config) -> std::string
{
    bool const named = (config.command == "set-name") || (config.command == "get-name");
    if (atdecc_tools::audio_map_command_code(config.command).has_value()) {
        bool const output =
            atdecc_tools::detail::stream_port_type(config.descriptor_type) == atdecc::aem::DESCRIPTOR_STREAM_PORT_OUTPUT;
        return std::format(
            "{} {} {} {}", config.command, config.entity, output ? "STREAM_PORT_OUTPUT" : "STREAM_PORT_INPUT", config.descriptor);
    }
    std::string_view const type = named ? std::string_view{config.descriptor_type} : std::string_view{"STREAM_OUTPUT"};
    return std::format("{} {} {} {}", config.command, config.entity, type, config.descriptor);
}

/// Say what @p config sends, send @p action and print what the entity answered: true when it answered SUCCESS.
auto send_value_command(
    MessageReactor& reactor, ControllerSimple& ctrl, ControllerAction const& action, uint16_t const code, Config const& config)
    -> bool
{
    std::println("{} ...", value_command_label(config));
    ctrl.dispatch(action, statusbar::net::monotonic_ns());
    atdecc_tools::CommandCompletedEvent done{};
    if (!await_command(reactor, ctrl, code, done)) {
        std::println("  FAILED (no completion within 5s)");
        return false;
    }
    std::println("  {}{}", describe_completion(done), atdecc_tools::describe_value_answer(done));
    return done.ok();
}

/// The action of a name or max transit time command for the entity --entity names; nullopt with
/// the reason in @p err, which arrives saying that --entity is missing.
auto value_action(Config const& config, MessageReactor& reactor, ControllerSimple& ctrl, std::string& err)
    -> std::optional<ControllerAction>
{
    if (config.entity.empty()) {
        return std::nullopt;
    }
    auto const snap = snapshot_with(reactor, ctrl, {config.entity});
    auto const entity = atdecc_tools::resolve_entity(config.entity, snap, err);
    return entity ? atdecc_tools::value_command_action(value_command_of(config), *entity, err) : std::nullopt;
}

/// set-name, get-name, set-max-transit-time and get-max-transit-time: nullopt for any other command.
auto run_value_command(Config const& config, MessageReactor& reactor, ControllerSimple& ctrl) -> std::optional<int>
{
    auto const code = atdecc_tools::value_command_code(config.command);
    if (!code.has_value()) {
        return std::nullopt;
    }
    std::string err{"--entity is required"};
    auto const action = value_action(config, reactor, ctrl, err);
    if (!action.has_value()) {
        std::println(stderr, "Error: {}", err);
        return 1;
    }
    return send_value_command(reactor, ctrl, *action, *code, config) ? 0 : 1;
}

/// Discover, then run the one command @p config names.
auto run_command(Config const& config, MessageReactor& reactor, ControllerSimple* ctrl, itc::StopToken& stop) -> int
{
    auto const snap = discover_entities(reactor, *ctrl, config);
    if (auto const rc = run_query_command(config, reactor, ctrl, snap)) {
        return *rc;
    }
    if (auto const rc = run_op_command(config, reactor, ctrl)) {
        return *rc;
    }
    if (auto const rc = run_value_command(config, reactor, *ctrl)) {
        return *rc;
    }
    return run_file_command(config, reactor, ctrl, stop);
}

/// The controller with the entity ID @p id on the backend @p config names;
/// null, with the reason printed, when the backend cannot be had.
auto make_controller_as(Config const& config, Eui64 const& id) -> std::unique_ptr<ControllerSimple>
{
    std::string backend_error;
    auto service = atdecc_tools::make_controller_service(config.backend, config.interface_name, id, backend_error);
    if (service == nullptr) {
        std::println(stderr, "Error: {}", backend_error);
        return nullptr;
    }
    return std::make_unique<ControllerSimple>(std::move(service), config.limits);
}

/// The controller on the interface @p config names; null, with the reason
/// printed, when the interface or the backend cannot be had.
auto make_controller(Config const& config) -> std::unique_ptr<ControllerSimple>
{
    // Controller entity ID derived from our own NIC MAC (tool-id discriminated).
    atdecc_tools::CommonConfig cc;
    cc.interface_name = config.interface_name;
    auto id_result = atdecc_tools::resolve_controller_id(cc, atdecc_tools::TOOL_ID_CONTROLLER);
    if (!id_result) {
        std::println(stderr, "Error: cannot open interface '{}': {}", config.interface_name, id_result.error().message());
        return nullptr;
    }
    return make_controller_as(config, *id_result);
}

/// Run @p config's command with @p pollable as its controller, on a reactor
/// of its own that a stop signal ends.
auto run_with_controller(Config const& config, std::unique_ptr<ControllerSimple> pollable) -> int
{
    auto* ctrl = pollable.get();
    auto& stop = statusbar::itc::install_stop_signal();
    MessageReactor reactor{stop, statusbar::net::monotonic_ns, 10};
    reactor.add(std::move(pollable));
    return run_command(config, reactor, ctrl, stop);
}

/// Open the controller @p config asks for and run its command. A discovery
/// window left to us (--discover-ms 0) is settled here, once, for everything
/// that reads it.
auto run_controller(Config config) -> int
{
    config.discover_ms = atdecc_tools::discovery_window_ms(config.discover_ms, lists_every_entity(config));
    auto pollable = make_controller(config);
    return pollable ? run_with_controller(config, std::move(pollable)) : 1;
}

/// True when the options can be run: each number within its range and the interface named. Says
/// what is wrong otherwise.
auto options_usable(Config const& config) -> bool
{
    if (avtp::report_refused_option(config.options)) {
        return false;
    }
    if (config.interface_name.empty()) {
        std::println(stderr, "Error: --interface is required");
        return false;
    }
    return true;
}

}  // namespace

int main(int argc, char* argv[])
{
    Config config;
    auto specs = build_arg_specs(config);
    auto cli_result = config::parse_cli_args(argc, argv, specs, print_usage, "statusbar-atdecc-ctl");
    if (!cli_result) {
        return config::handled_builtin_command(cli_result) ? 0 : 1;
    }
    return options_usable(config) ? run_controller(config) : 1;
}
