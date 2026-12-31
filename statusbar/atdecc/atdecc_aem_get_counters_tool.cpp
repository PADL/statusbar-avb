// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// AEM Get Counters Tool - polls a target entity's descriptor counters (default
// STREAM_INPUT; --descriptor-type for AVB_INTERFACE, CLOCK_DOMAIN, STREAM_OUTPUT
// or ENTITY) once per interval via AECP GET_COUNTERS (IEEE 1722.1 Clause
// 7.4.42) and prints the counter values, named by the descriptor's own table
// (atdecc_counter_names.hpp), + per-poll deltas, so errors (unlocks,
// interruptions, sequence-number mismatches, link losses) are visible at a glance.
//
//   statusbar-aem-get-counters --interface=eth0 \
//     --target-entity-id=00:11:22:ff:fe:33:44:55 --descriptor-index=0
//
// Runs until Ctrl-C (or --count polls).

#include "statusbar/atdecc/atdecc_addresses.hpp"
#include "statusbar/atdecc/atdecc_adp.hpp"
#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_command_run_plan.hpp"
#include "statusbar/atdecc/atdecc_counter_names.hpp"
#include "statusbar/atdecc/atdecc_counters_poll.hpp"
#include "statusbar/atdecc/atdecc_format.hpp"
#include "statusbar/avtp/avtp.hpp"
#include "statusbar/avtp/avtp_option_check.hpp"
#include "statusbar/buffer/buffer.hpp"
#include "statusbar/config/config.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/nanoavb/nanoavb_controller.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_rawnet.hpp"
#include "statusbar/net/net_timed_pollable.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/status/throw_or_abort.hpp"

#include <unistd.h>

#include <array>
#include <chrono>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace {

using namespace statusbar;
using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::avtp;
using namespace statusbar::net;
using namespace statusbar::ieee;

struct Config
{
    std::string interface_name;
    Eui64 target_entity_id{};
    uint16_t descriptor_type{DESCRIPTOR_STREAM_INPUT};
    uint16_t descriptor_index{0};
    int64_t interval_ms{1000};
    int64_t count{0};  // 0 = run forever
    /// Names an option whose number is outside what it is used as.
    statusbar::avtp::OptionCheck options;
};

/// How long after the start a target that ADP never showed ends the run.
constexpr std::chrono::seconds DISCOVERY_TIMEOUT{5};
/// The exit code of a run whose target was not found or left a poll unanswered.
constexpr int EXIT_UNANSWERED = 2;

class GetCountersHandler : public net::TimedPollable
{
  public:
    /// Passkey that gates the public constructor: only GetCountersHandler can mint one, so every
    /// one is made by create(), while std::make_unique can still reach the constructor.
    class CreateKey
    {
        CreateKey() = default;
        friend class GetCountersHandler;
    };

    /// Open the socket on the configured interface, and make the handler that owns it.
    /// @return The handler, never null, or the error the socket's open gave.
    /// @p exit_code_out is kept and written as the run goes: EXIT_UNANSWERED once a poll has no answer.
    [[nodiscard]] static auto create(Config const& config, itc::StopToken& stop, int& exit_code_out, sm::TimePoint const now)
        -> StatusValue<std::unique_ptr<GetCountersHandler>>
    {
        RawnetContext context;
        if (auto const opened = context.open(config.interface_name, AVTP_ETHERTYPE, &ATDECC_MULTICAST_MAC); !opened) {
            return forward_failure(opened);
        }
        return std::make_unique<GetCountersHandler>(CreateKey{}, config, stop, exit_code_out, std::move(context), now);
    }

    /// Call create(), which supplies the key and an open @p context. @p now is the time of the start.
    GetCountersHandler(
        CreateKey, Config const& config, itc::StopToken& stop, int& exit_code_out, RawnetContext context, sm::TimePoint const now)
        : config_{config}
        , stop_{stop}
        , exit_code_{exit_code_out}
        , context_{std::move(context)}
        , controller_{counters_controller_id(static_cast<uint32_t>(::getpid()))}
        , plan_{
              now,
              {.interval = std::chrono::milliseconds{config.interval_ms},
               .count = config.count,
               .discovery_timeout = DISCOVERY_TIMEOUT}}
    {
        controller_.set_callbacks(controller_callbacks());
        controller_.start(now);
        controller_.discover(config_.target_entity_id, now);
    }

    [[nodiscard]] auto fd() const noexcept -> int override { return context_.fd(); }

    void on_ready_at(net::ReactorClock::time_point const now) override
    {
        Eui48 src_mac{};
        Eui48 dest_mac{};
        while (true) {
            auto result = context_.recv(&src_mac, &dest_mac, payload_buf_);
            if ((!result) || (*result <= 0)) {
                break;
            }
            auto const payload = std::span<uint8_t const>{payload_buf_.data(), static_cast<size_t>(*result)};
            if (payload.empty()) {
                continue;
            }
            if (payload[0] == AvtpSubtype::adp) {
                if (payload.size() >= AdpDu::LENGTH) {
                    AdpDu adp{};
                    span_load(adp, payload);
                    controller_.receive_adp(adp, src_mac, now);
                }
            } else if (payload[0] == AvtpSubtype::aecp) {
                controller_.receive_aecp(payload, now);
            }
        }
    }

    void tick_at(net::ReactorClock::time_point const now) override
    {
        controller_.tick(now);
        auto const step = plan_.step(now, controller_.find_entity(config_.target_entity_id) != nullptr);
        if (step == CommandRunStep::Send) {
            send_get_counters(now);
        }
        if (step == CommandRunStep::GiveUp) {
            give_up();
        }
    }

    [[nodiscard]] auto finished() const noexcept -> bool override { return done_; }

  private:
    /// The controller's way out through this handler's socket, and its answers back to it.
    auto controller_callbacks() -> nanoavb::AemControllerEntityCallbacks
    {
        nanoavb::AemControllerEntityCallbacks callbacks;
        callbacks.send_atdecc_multicast = [this](std::span<uint8_t const> packet) -> bool {
            return context_.send(&ATDECC_MULTICAST_MAC, packet).has_value();
        };
        callbacks.send_atdecc_unicast = [this](Eui48 const& dest_mac, std::span<uint8_t const> packet) -> bool {
            return context_.send(&dest_mac, packet).has_value();
        };
        callbacks.on_aem_response =
            [this](Eui64 /*t*/, uint16_t cmd, uint8_t status, std::span<uint8_t const> /*sent*/, std::span<uint8_t const> data) {
                if (cmd == AEM_COMMAND_GET_COUNTERS) {
                    on_counters_response(status, data);
                }
            };
        callbacks.on_aem_timeout = [this](Eui64 /*t*/, uint16_t cmd) {
            if (cmd == AEM_COMMAND_GET_COUNTERS) {
                poll_unanswered("no response: the command and its retry timed out");
            }
        };
        return callbacks;
    }

    void send_get_counters(sm::TimePoint const now)
    {  // NOLINT(statusbar-block-statements) one command built in wire order and sent
        AemGetCountersCommandPayload payload{};
        payload.descriptor_type = doublet_t{config_.descriptor_type};
        payload.descriptor_index = doublet_t{config_.descriptor_index};
        std::array<uint8_t, AemGetCountersCommandPayload::LENGTH> bytes{};
        span_store(std::span{bytes}, payload);
        if (!controller_.send_aem_command(config_.target_entity_id, AEM_COMMAND_GET_COUNTERS, bytes, {}, now)) {
            poll_unanswered("the command could not be sent");
        }
    }

    /// The poll in flight ended with no answer, for the reason @p why.
    void poll_unanswered(std::string_view const why)
    {
        if (!plan_.unanswered()) {
            return;
        }
        std::print("[poll {}] {}\n", plan_.ended(), why);
        maybe_finish();
    }

    /// The target was never discovered: the run ends.
    void give_up()
    {
        std::print("[counters] TIMEOUT: target {} not discovered\n", to_string(config_.target_entity_id).view());
        maybe_finish();
    }

    void on_counters(uint8_t status, std::span<uint8_t const> data)
    {
        if (!plan_.answered()) {
            return;
        }
        if (status != AEM_STATUS_SUCCESS) {
            std::print("[poll {}] GET_COUNTERS status={} ({})\n", plan_.ended(), status, aem_status_name(status));
            maybe_finish();
            return;
        }
        if (data.size() < sizeof(AemCountersPayload)) {
            std::print("[poll {}] short counters response ({} bytes)\n", plan_.ended(), data.size());
            maybe_finish();
            return;
        }
        print_counters(data);
        maybe_finish();
    }

    /// A GET_COUNTERS response from the controller: this poll's when it is about the descriptor asked for. One
    /// about another is not counted, nor printed: the answer to this poll is still to come.
    void on_counters_response(uint8_t const status, std::span<uint8_t const> const data)
    {
        if ((status == AEM_STATUS_SUCCESS) && (data.size() >= sizeof(AemCountersPayload))) {
            AemCountersPayload answer{};
            span_load(answer, data.subspan(0, sizeof(AemCountersPayload)));
            if (!counters_answer_is_for(answer, config_.descriptor_type, config_.descriptor_index)) {
                return;
            }
        }
        on_counters(status, data);
    }

    /// One poll's line: each valid counter named by the descriptor's table, its change since the last poll, and the
    /// error counters that went up.
    void print_counters(std::span<uint8_t const> data)
    {
        AemCountersPayload resp{};
        span_load(resp, data.subspan(0, sizeof(AemCountersPayload)));
        std::string line = std::format(
            "[poll {}] {}[{}] valid={:#010x}",
            plan_.ended(),
            counters_descriptor_name(config_.descriptor_type),
            config_.descriptor_index,
            resp.counters_valid.get());
        std::string const errors = append_counters(resp, line);
        std::print("{}\n", line);
        if (!errors.empty()) {
            std::print("           *** ERRORS this poll:{} ***\n", errors);
        }
    }

    /// Each valid counter of @p resp into @p line; returns the error counters that went up.
    auto append_counters(AemCountersPayload const& resp, std::string& line) -> std::string
    {
        std::string errors;
        uint32_t const valid = resp.counters_valid.get();
        for (size_t bit = 0; bit < 32; ++bit) {
            if ((valid & (1U << bit)) != 0) {
                append_counter(bit, resp.counters[bit].get(), line, errors);
            }
        }
        have_prev_ = true;
        return errors;
    }

    /// Counter @p bit at @p value into @p line, and into @p errors when it is an error counter that went up.
    void append_counter(size_t const bit, uint32_t const value, std::string& line, std::string& errors)
    {
        uint16_t const type = config_.descriptor_type;
        int64_t const delta = take_delta(bit, value);
        std::format_to(std::back_inserter(line), "  {}={}", counter_name(type, bit), value);
        if (delta != 0) {
            std::format_to(std::back_inserter(line), "(Δ{:+})", delta);
        }
        if (counter_is_error(type, bit) && (delta > 0)) {
            std::format_to(std::back_inserter(errors), "  {} +{}", counter_name(type, bit), delta);
        }
    }

    /// How far counter @p bit moved since the last poll, now at @p value: 0 at the first.
    auto take_delta(size_t const bit, uint32_t const value) -> int64_t
    {
        uint32_t const prev = have_prev_ ? prev_counters_[bit] : value;
        prev_counters_[bit] = value;
        return static_cast<int64_t>(value) - static_cast<int64_t>(prev);
    }

    /// Note how the run stands for its exit code, and stop it when it is over.
    void maybe_finish()
    {
        exit_code_ = plan_.clean() ? EXIT_SUCCESS : EXIT_UNANSWERED;
        if (plan_.finished()) {
            done_ = true;
            stop_.request_stop();
        }
    }

    Config config_;
    itc::StopToken& stop_;
    int& exit_code_;
    RawnetContext context_;
    nanoavb::NanoAvbAemController controller_;
    CommandRunPlan plan_;
    std::array<uint8_t, 2048> payload_buf_{};
    std::array<uint32_t, 32> prev_counters_{};
    bool have_prev_{false};
    bool done_{false};
};

void add_target_args(statusbar::args::ArgumentSpecs& specs, Config& config)
{
    specs.add_device(
        "interface", "Network interface (e.g., en0, eth0)", "", [&](auto v) { config.interface_name = std::string{v}; });
    specs.add<Eui64>(
        "target-entity-id", "Target Entity ID (EUI-64)", config.target_entity_id, [&](auto v) { config.target_entity_id = v; });
    specs.add<int64_t>("descriptor-index", "Descriptor index (default 0)", 0, [&](auto v) {
        config.descriptor_index = config.options.narrow<uint16_t>("descriptor-index", v);
    });
    specs.add<int64_t>(
        "descriptor-type",
        "Descriptor type (default 0x0005 STREAM_INPUT; 0x0006 STREAM_OUTPUT, 0x0009 AVB_INTERFACE, 0x0024 CLOCK_DOMAIN, 0 ENTITY)",
        DESCRIPTOR_STREAM_INPUT,
        [&](auto v) { config.descriptor_type = config.options.narrow<uint16_t>("descriptor-type", v); });
}

auto build_arg_specs(Config& config) -> statusbar::args::ArgumentSpecs
{
    statusbar::args::ArgumentSpecs specs;
    add_target_args(specs, config);
    specs.add<int64_t>("interval-ms", "Poll interval in milliseconds (default 1000)", 1000, [&](auto v) {
        config.interval_ms = (v < 50) ? 50 : config.options.within<int64_t>("interval-ms", v, 50, statusbar::avtp::OPTION_MS_MAX);
    });
    specs.add<int64_t>("count", "Stop after N polls (0 = run until Ctrl-C)", 0, [&](auto v) { config.count = v; });
    return specs;
}

void print_usage(char const* prog, statusbar::args::ArgumentSpecs const& specs)
{
    static constexpr std::array<std::string_view, 2> examples{
        "--interface=eth0 --target-entity-id=00:11:22:ff:fe:33:44:55 --descriptor-index=0",
        "--interface=eth0 --target-entity-id=00:11:22:ff:fe:33:44:55 --descriptor-type=0x0024 --count=1",
    };
    statusbar::config::default_print_usage(prog, specs, "", examples);
}

void print_start(Config const& config)
{
    std::print(
        "Polling GET_COUNTERS for {}[{}] of {} every {} ms (Ctrl-C to stop)\n",
        counters_descriptor_name(config.descriptor_type),
        config.descriptor_index,
        to_string(config.target_entity_id).view(),
        config.interval_ms);
}

/// Run @p handler until it stops, and give what it left in @p exit_code.
auto run_reactor(itc::StopToken& stop, std::unique_ptr<GetCountersHandler> handler, int const& exit_code) -> int;

auto run(Config const& config) -> int
{
    print_start(config);
    auto& stop = statusbar::itc::install_stop_signal();
    int exit_code = EXIT_SUCCESS;
    auto handler_ptr = GetCountersHandler::create(config, stop, exit_code, statusbar::net::read_told_time());
    if (!handler_ptr) {
        std::print(
            stderr,
            "Error: Failed to open raw socket on '{}': {} (raw sockets need root/cap_net_raw)\n",
            config.interface_name,
            handler_ptr.error().message());
        return EXIT_FAILURE;
    }

    return run_reactor(stop, std::move(*handler_ptr), exit_code);
}

auto run_reactor(itc::StopToken& stop, std::unique_ptr<GetCountersHandler> handler, int const& exit_code) -> int
{
    MessageReactor reactor{stop, monotonic_ns, 100};
    reactor.add(std::move(handler));
    reactor.run();
    return exit_code;
}

}  // namespace

/// True when the options can be run: each number within its range, and the options a run cannot do
/// without present. Says what is wrong otherwise.
auto options_usable(Config const& config) -> bool
{
    if (statusbar::avtp::report_refused_option(config.options)) {
        return false;
    }
    if (config.interface_name.empty() || (!config.target_entity_id.is_set())) {
        std::print(stderr, "Error: --interface and --target-entity-id are required\n\n");
        return false;
    }
    return true;
}

auto main(int argc, char** argv) -> int
{
    Config config;
    auto specs = build_arg_specs(config);

    auto cli_result = statusbar::config::parse_cli_args(argc, argv, specs, print_usage, "statusbar-aem-get-counters");
    if (!cli_result) {
        return statusbar::config::handled_builtin_command(cli_result) ? 0 : 1;
    }

    if (!options_usable(config)) {
        print_usage(argv[0], specs);
        return EXIT_FAILURE;
    }

    return run(config);
}
