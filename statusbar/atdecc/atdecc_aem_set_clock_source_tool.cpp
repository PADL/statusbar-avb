// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// AEM Set/Get Clock Source Tool - command-line AECP/AEM controller that issues a
// SET_CLOCK_SOURCE (IEEE 1722.1 Clause 7.4.23) or GET_CLOCK_SOURCE (7.4.24)
// command to a target entity's CLOCK_DOMAIN descriptor.
//
// Use case: after connecting our talker to a remote listener's STREAM_INPUT N,
// tell that device to discipline its media clock to the incoming stream by
// selecting the INPUT_STREAM-type CLOCK_SOURCE whose location is Stream Input N.
//
//   statusbar-aem-set-clock-source --interface=eth0 \
//     --target-entity-id=00:11:22:ff:fe:33:44:55 \
//     --clock-domain-index=0 --clock-source-index=5
//
// Discovers the target via ADP (to learn its MAC), sends the command, prints the
// response status (and the resulting clock_source_index), then exits.

#include "statusbar/atdecc/atdecc_addresses.hpp"
#include "statusbar/atdecc/atdecc_adp.hpp"
#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_command_run_plan.hpp"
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

// J. D. Koftinoff Software, Ltd. OUI-36 based EUI-64.
constexpr Eui64 MY_CONTROLLER_ENTITY_ID(0x70, 0xB3, 0xD5, 0xED, 0xC0, 0x00, 0x00, 0x01);

// How long after the start a target that was never discovered ends the run. Once it is discovered, the
// AEM controller state machine says when its command has had no answer.
constexpr std::chrono::seconds DISCOVERY_TIMEOUT{5};

struct Config
{
    std::string interface_name;
    Eui64 target_entity_id{};
    bool do_set{true};  // SET (true) vs GET (false)
    uint16_t clock_domain_index{0};
    uint16_t clock_source_index{0};
    /// Names an option whose number is no descriptor index.
    statusbar::avtp::OptionCheck options;
};

class SetClockSourceHandler : public net::TimedPollable
{
  public:
    /// Passkey that gates the public constructor: only SetClockSourceHandler can mint one, so every
    /// one is made by create(), while std::make_unique can still reach the constructor.
    class CreateKey
    {
        CreateKey() = default;
        friend class SetClockSourceHandler;
    };

    /// Open the socket on the configured interface, and make the handler that owns it.
    /// @return The handler, never null, or the error the socket's open gave.
    [[nodiscard]] static auto create(Config const& config, itc::StopToken& stop, int& exit_code_out, sm::TimePoint const now)
        -> StatusValue<std::unique_ptr<SetClockSourceHandler>>
    {
        RawnetContext context;
        if (auto const opened = context.open(config.interface_name, AVTP_ETHERTYPE, &ATDECC_MULTICAST_MAC); !opened) {
            return forward_failure(opened);
        }
        return std::make_unique<SetClockSourceHandler>(CreateKey{}, config, stop, exit_code_out, std::move(context), now);
    }

    /// Call create(), which supplies the key and an open @p context. @p now is the time of the start.
    SetClockSourceHandler(
        CreateKey, Config const& config, itc::StopToken& stop, int& exit_code_out, RawnetContext context, sm::TimePoint const now)
        : config_{config}
        , stop_{stop}
        , exit_code_{exit_code_out}
        , context_{std::move(context)}
        , controller_{MY_CONTROLLER_ENTITY_ID}
        , plan_{now, {.interval = std::chrono::nanoseconds{0}, .count = 1, .discovery_timeout = DISCOVERY_TIMEOUT}}
    {  // NOLINT(statusbar-block-statements) wiring: each callback to the socket or the handler, then the start
        nanoavb::AemControllerEntityCallbacks callbacks;
        callbacks.send_atdecc_multicast = [this](std::span<uint8_t const> packet) -> bool {
            return context_.send(&ATDECC_MULTICAST_MAC, packet).has_value();
        };
        callbacks.send_atdecc_unicast = [this](Eui48 const& dest_mac, std::span<uint8_t const> packet) -> bool {
            return context_.send(&dest_mac, packet).has_value();
        };
        callbacks.on_entity_available = [this](atdecc::DiscoveredEntity const& e) {
            if (e.adpdu.entity_id == config_.target_entity_id) {
                advance(told_);
            }
        };
        callbacks.on_aem_response =
            [this](Eui64 target, uint16_t cmd, uint8_t status, std::span<uint8_t const> /*sent*/, std::span<uint8_t const> data) {
                on_response(target, cmd, status, data);
            };
        callbacks.on_aem_timeout = [this](Eui64 /*target*/, uint16_t cmd) {
            if (plan_.unanswered()) {
                std::print("[clock] TIMEOUT waiting for {} response\n", aem_command_name(cmd));
                finish(2);
            }
        };
        controller_.set_callbacks(std::move(callbacks));
        controller_.start(now);
        controller_.discover(config_.target_entity_id, now);
    }

    [[nodiscard]] auto my_mac() const noexcept -> Eui48 const& { return context_.my_mac(); }

    [[nodiscard]] auto fd() const noexcept -> int override { return context_.fd(); }

    void on_ready_at(net::ReactorClock::time_point const now) override
    {
        told_ = now;
        Eui48 src_mac{};
        Eui48 dest_mac{};
        while (true) {
            auto result = context_.recv(&src_mac, &dest_mac, payload_buf_);
            if ((!result) || (*result <= 0)) {
                break;
            }
            dispatch_frame(now, src_mac, {payload_buf_.data(), static_cast<size_t>(*result)});
        }
    }

    void tick_at(net::ReactorClock::time_point const now) override
    {
        told_ = now;
        controller_.tick(now);
        advance(now);
    }

    [[nodiscard]] auto finished() const noexcept -> bool override { return done_; }

  private:
    void dispatch_frame(net::ReactorClock::time_point const now, Eui48 const& src_mac, std::span<uint8_t const> payload)
    {
        if (payload.empty()) {
            return;
        }
        switch (payload[0]) {
            case AvtpSubtype::adp: {
                if (payload.size() < AdpDu::LENGTH) {
                    return;
                }
                AdpDu adp{};
                span_load(adp, payload);
                controller_.receive_adp(adp, src_mac, now);
                break;
            }
            case AvtpSubtype::aecp:
                controller_.receive_aecp(payload, now);
                break;
            default:
                break;
        }
    }

    /// Send the command once the target is discovered, or end the run when it never was.
    void advance(sm::TimePoint const now)
    {
        auto const step = plan_.step(now, controller_.find_entity(config_.target_entity_id) != nullptr);
        if (step == CommandRunStep::Send) {
            send_command(now);
        }
        if (step == CommandRunStep::GiveUp) {
            std::print("[clock] TIMEOUT: target {} not discovered\n", to_string(config_.target_entity_id).view());
            finish(2);
        }
    }

    void send_command(sm::TimePoint const now)
    {
        bool const sent = config_.do_set ? send_set(now) : send_get(now);
        if ((!sent) && plan_.unanswered()) {
            std::print("[clock] the command could not be sent\n");
            finish(2);
        }
    }

    [[nodiscard]] auto send_set(sm::TimePoint const now) -> bool
    {  // NOLINT(statusbar-block-statements) one command built in wire order and sent
        AemClockSourcePayload payload{};
        payload.descriptor_type = doublet_t{DESCRIPTOR_CLOCK_DOMAIN};
        payload.descriptor_index = doublet_t{config_.clock_domain_index};
        payload.clock_source_index = doublet_t{config_.clock_source_index};
        std::array<uint8_t, AemClockSourcePayload::LENGTH> bytes{};
        span_store(std::span{bytes}, payload);
        std::print(
            "[clock] -> SET_CLOCK_SOURCE target={} clock_domain={} clock_source={}\n",
            to_string(config_.target_entity_id).view(),
            config_.clock_domain_index,
            config_.clock_source_index);
        return controller_.send_aem_command(config_.target_entity_id, AEM_COMMAND_SET_CLOCK_SOURCE, bytes, {}, now);
    }

    [[nodiscard]] auto send_get(sm::TimePoint const now) -> bool
    {  // NOLINT(statusbar-block-statements) one command built in wire order and sent
        AemGetClockSourceCommandPayload payload{};
        payload.descriptor_type = doublet_t{DESCRIPTOR_CLOCK_DOMAIN};
        payload.descriptor_index = doublet_t{config_.clock_domain_index};
        std::array<uint8_t, AemGetClockSourceCommandPayload::LENGTH> bytes{};
        span_store(std::span{bytes}, payload);
        std::print(
            "[clock] -> GET_CLOCK_SOURCE target={} clock_domain={}\n",
            to_string(config_.target_entity_id).view(),
            config_.clock_domain_index);
        return controller_.send_aem_command(config_.target_entity_id, AEM_COMMAND_GET_CLOCK_SOURCE, bytes, {}, now);
    }

    void on_response(Eui64 /*target*/, uint16_t cmd, uint8_t status, std::span<uint8_t const> data)
    {
        if (!plan_.answered()) {
            return;
        }
        bool const ok = (status == AEM_STATUS_SUCCESS);
        std::print("[clock] <- {} status={} ({})\n", aem_command_name(cmd), status, aem_status_name(status));
        if (ok && (data.size() >= AemClockSourcePayload::LENGTH)) {
            AemClockSourcePayload resp{};
            span_load(resp, data.subspan(0, AemClockSourcePayload::LENGTH));
            std::print(
                "[clock] now: clock_domain={} clock_source={}\n", resp.descriptor_index.get(), resp.clock_source_index.get());
        }
        finish(ok ? 0 : 1);
    }

    void finish(int code)
    {
        if (!done_) {
            exit_code_ = code;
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
    sm::TimePoint told_{};  ///< the time of the tick or packet being handled, for the controller's callbacks
    bool done_{false};
};

/// Add the options that name the clock domain and the clock source to select in it.
void add_clock_index_specs(statusbar::args::ArgumentSpecs& specs, Config& config)
{
    specs.add<int64_t>("clock-domain-index", "CLOCK_DOMAIN descriptor index (default 0)", 0, [&](auto v) {
        config.clock_domain_index = config.options.narrow<uint16_t>("clock-domain-index", v);
    });
    specs.add<int64_t>("clock-source-index", "Clock source index to select (SET only)", 0, [&](auto v) {
        config.clock_source_index = config.options.narrow<uint16_t>("clock-source-index", v);
    });
}

auto build_arg_specs(Config& config) -> statusbar::args::ArgumentSpecs
{
    statusbar::args::ArgumentSpecs specs;
    specs.add_device(
        "interface", "Network interface (e.g., en0, eth0)", "", [&](auto v) { config.interface_name = std::string{v}; });
    specs.add_choice("action", "SET (default) or GET the clock source", {"SET", "GET"}, "SET", [&](auto v) {
        config.do_set = !((v == "GET") || (v == "get"));
    });
    specs.add<Eui64>(
        "target-entity-id", "Target Entity ID (EUI-64)", config.target_entity_id, [&](auto v) { config.target_entity_id = v; });
    add_clock_index_specs(specs, config);
    return specs;
}

void print_usage(char const* prog, statusbar::args::ArgumentSpecs const& specs)
{
    static constexpr std::array<std::string_view, 2> examples{
        "--interface=eth0 --target-entity-id=00:11:22:ff:fe:33:44:55 \\\n"
        "    --clock-domain-index=0 --clock-source-index=5",
        "--interface=eth0 --action=GET --target-entity-id=00:11:22:ff:fe:33:44:55",
    };
    statusbar::config::default_print_usage(prog, specs, "", examples);
}

/// Run the handler in a reactor until it stops.
void run_in_reactor(itc::StopToken& stop, std::unique_ptr<SetClockSourceHandler> handler_ptr)
{
    MessageReactor reactor{stop, monotonic_ns, 100};
    reactor.add(std::move(handler_ptr));
    reactor.run();
}

/// Send the command the configuration names, wait for its end, and give the program's exit code.
auto run_command(Config const& config) -> int
{
    auto& stop = statusbar::itc::install_stop_signal();
    int exit_code = 0;
    auto handler_ptr = SetClockSourceHandler::create(config, stop, exit_code, statusbar::net::read_told_time());
    if (!handler_ptr) {
        std::print(
            stderr,
            "Error: Failed to open raw socket on '{}': {} (raw sockets need root/cap_net_raw)\n",
            config.interface_name,
            handler_ptr.error().message());
        return EXIT_FAILURE;
    }
    run_in_reactor(stop, std::move(*handler_ptr));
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

    auto cli_result = statusbar::config::parse_cli_args(argc, argv, specs, print_usage, "statusbar-aem-set-clock-source");
    if (!cli_result) {
        return statusbar::config::handled_builtin_command(cli_result) ? 0 : 1;
    }

    if (!options_usable(config)) {
        print_usage(argv[0], specs);
        return EXIT_FAILURE;
    }
    return run_command(config);
}
