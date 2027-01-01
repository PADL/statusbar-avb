// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// AEM Control Tool - gets or sets a target entity's CONTROL descriptor
// current values via AECP GET_CONTROL / SET_CONTROL (IEEE 1722.1 Clause
// 7.4.25/7.4.26). The tool first reads the CONTROL descriptor to learn its
// control_value_type and number_of_values, so values are encoded/decoded in
// the control's own linear/array element format — no per-control flags.
//
// A value is shown and taken in its unit: the number on the wire multiplied
// by the power of ten its units carry (IEEE 1722.1 Clause 7.3.3), so an
// INT16 of 3426 in tenths of a kelvin is 342.6, and --set=342.6 sends 3426.
// --raw shows and takes the numbers as they are on the wire.
//
// A control whose descriptor has the u bit of its value type set (7.3.6.1:
// the value "is not known or does not yet exist") is shown as not known,
// with the numbers it holds beside that for what they are worth.
//
//   statusbar-aem-control --interface=eth0 \
//     --target-entity-id=70:b3:d5:ed:c2:00:c8:f0 --descriptor-index=1
//   statusbar-aem-control --interface=eth0 \
//     --target-entity-id=... --descriptor-index=1 --set=-3.0
//
// One-shot: exits 0 on SUCCESS with the (new) current values printed,
// non-zero on timeout or a non-SUCCESS AEM status.

#include "statusbar/atdecc/atdecc_addresses.hpp"
#include "statusbar/atdecc/atdecc_adp.hpp"
#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_control_values.hpp"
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
#include "statusbar/text/text_number.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <memory>
#include <optional>
#include <print>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace {

using namespace statusbar;
using namespace statusbar::atdecc;
using namespace statusbar::atdecc::aem;
using namespace statusbar::avtp;
using namespace statusbar::net;
using namespace statusbar::ieee;

constexpr Eui64 MY_CONTROLLER_ENTITY_ID(0x70, 0xB3, 0xD5, 0xED, 0xC0, 0x00, 0x00, 0x03);

/// A run sends two commands: the read of the CONTROL descriptor, then the GET or SET of its values.
constexpr int64_t COMMANDS_OF_A_RUN = 2;

struct Config
{
    std::string interface_name;
    Eui64 target_entity_id{};
    uint16_t descriptor_index{0};
    bool do_set{false};
    bool raw{false};
    std::vector<double> set_values;
    int64_t timeout_ms{5000};
    /// Names an option whose number is outside what it is used as.
    statusbar::avtp::OptionCheck options;
};

/// Parse a comma-separated list of numbers ("-3.0,1.5,0"). Nothing when an item is not a number: a
/// control is not set to zero for a word.
[[nodiscard]] auto parse_values(std::string_view text) -> std::optional<std::vector<double>>
{
    std::vector<double> out;
    size_t at = 0;
    while (at <= text.size()) {
        auto comma = text.find(',', at);
        if (comma == std::string_view::npos) {
            comma = text.size();
        }
        auto const item = text.substr(at, comma - at);
        if (!item.empty()) {
            auto const number = statusbar::text::real_number(item);
            if (!number) {
                return std::nullopt;
            }
            out.push_back(*number);
        }
        at = comma + 1;
    }
    return out;
}

/// Decode one element of the control's linear/array family at @p offset.
[[nodiscard]] auto decode_element(uint16_t value_type, std::span<uint8_t const> bytes) -> double
{
    auto load = [&]<typename T>() -> double {
        std::array<uint8_t, sizeof(T)> b{};
        std::copy_n(bytes.begin(), sizeof(T), b.begin());
        return static_cast<double>(statusbar::atdecc::aem::detail::decode_linear_field<T>(b));
    };
    switch (value_type) {
        case CONTROL_LINEAR_INT8:
        case CONTROL_ARRAY_INT8:
            return load.operator()<int8_t>();
        case CONTROL_LINEAR_UINT8:
        case CONTROL_ARRAY_UINT8:
            return load.operator()<uint8_t>();
        case CONTROL_LINEAR_INT16:
        case CONTROL_ARRAY_INT16:
            return load.operator()<int16_t>();
        case CONTROL_LINEAR_UINT16:
        case CONTROL_ARRAY_UINT16:
            return load.operator()<uint16_t>();
        case CONTROL_LINEAR_INT32:
        case CONTROL_ARRAY_INT32:
            return load.operator()<int32_t>();
        case CONTROL_LINEAR_UINT32:
        case CONTROL_ARRAY_UINT32:
            return load.operator()<uint32_t>();
        case CONTROL_LINEAR_FLOAT:
        case CONTROL_ARRAY_FLOAT:
            return load.operator()<float>();
        case CONTROL_LINEAR_DOUBLE:
        case CONTROL_ARRAY_DOUBLE:
            return load.operator()<double>();
        default:
            return 0.0;
    }
}

void encode_element(uint16_t value_type, double value, std::vector<uint8_t>& out)
{
    // A whole-number element takes the nearest whole number: 342.6 / 0.1 is
    // a hair under 3426, and a cast alone would send 3425.
    auto store = [&]<typename T>() {
        std::array<uint8_t, sizeof(T)> b{};
        T const element = std::is_integral_v<T> ? static_cast<T>(std::llround(value)) : static_cast<T>(value);
        statusbar::atdecc::aem::detail::encode_linear_field(element, b);
        out.insert(out.end(), b.begin(), b.end());
    };
    switch (value_type) {
        case CONTROL_LINEAR_INT8:
        case CONTROL_ARRAY_INT8:
            store.operator()<int8_t>();
            return;
        case CONTROL_LINEAR_UINT8:
        case CONTROL_ARRAY_UINT8:
            store.operator()<uint8_t>();
            return;
        case CONTROL_LINEAR_INT16:
        case CONTROL_ARRAY_INT16:
            store.operator()<int16_t>();
            return;
        case CONTROL_LINEAR_UINT16:
        case CONTROL_ARRAY_UINT16:
            store.operator()<uint16_t>();
            return;
        case CONTROL_LINEAR_INT32:
        case CONTROL_ARRAY_INT32:
            store.operator()<int32_t>();
            return;
        case CONTROL_LINEAR_UINT32:
        case CONTROL_ARRAY_UINT32:
            store.operator()<uint32_t>();
            return;
        case CONTROL_LINEAR_FLOAT:
        case CONTROL_ARRAY_FLOAT:
            store.operator()<float>();
            return;
        case CONTROL_LINEAR_DOUBLE:
        case CONTROL_ARRAY_DOUBLE:
            store.operator()<double>();
            return;
        default:
            return;
    }
}

class AemControlHandler : public net::TimedPollable
{
  public:
    /// Passkey that gates the public constructor: only AemControlHandler can mint one, so every
    /// one is made by create(), while std::make_unique can still reach the constructor.
    class CreateKey
    {
        CreateKey() = default;
        friend class AemControlHandler;
    };

    /// Open the socket on the configured interface, and make the handler that owns it.
    /// @return The handler, never null, or the error the socket's open gave.
    [[nodiscard]] static auto create(Config const& config, itc::StopToken& stop, int& exit_code, sm::TimePoint const now)
        -> StatusValue<std::unique_ptr<AemControlHandler>>
    {
        RawnetContext context;
        if (auto const opened = context.open(config.interface_name, AVTP_ETHERTYPE, &ATDECC_MULTICAST_MAC); !opened) {
            return forward_failure(opened);
        }
        return std::make_unique<AemControlHandler>(CreateKey{}, config, stop, exit_code, std::move(context), now);
    }

    /// Call create(), which supplies the key and an open @p context. @p now is the time of the start.
    AemControlHandler(
        CreateKey, Config const& config, itc::StopToken& stop, int& exit_code, RawnetContext context, sm::TimePoint const now)
        : config_{config}
        , stop_{stop}
        , exit_code_{exit_code}
        , context_{std::move(context)}
        , controller_{MY_CONTROLLER_ENTITY_ID}
        , plan_{
              now,
              {.interval = std::chrono::nanoseconds{0},
               .count = COMMANDS_OF_A_RUN,
               .discovery_timeout = std::chrono::milliseconds{config.timeout_ms}}}
    {  // NOLINT(statusbar-block-statements) wiring: each callback to the socket or the handler, then the start
        nanoavb::AemControllerEntityCallbacks callbacks;
        callbacks.send_atdecc_multicast = [this](std::span<uint8_t const> packet) -> bool {
            return context_.send(&ATDECC_MULTICAST_MAC, packet).has_value();
        };
        callbacks.send_atdecc_unicast = [this](Eui48 const& dest_mac, std::span<uint8_t const> packet) -> bool {
            return context_.send(&dest_mac, packet).has_value();
        };
        callbacks.on_aem_response =
            [this](Eui64 /*t*/, uint16_t cmd, uint8_t status, std::span<uint8_t const> /*sent*/, std::span<uint8_t const> data) {
                on_response(cmd, status, data);
            };
        callbacks.on_aem_timeout = [this](Eui64 /*t*/, uint16_t cmd) {
            if (plan_.unanswered()) {
                std::print(stderr, "{}: no response (timeout)\n", aem_command_name(cmd));
                finish(EXIT_FAILURE);
            }
        };
        controller_.set_callbacks(std::move(callbacks));
        controller_.start(now);
        controller_.discover(config_.target_entity_id, now);
    }

    [[nodiscard]] auto fd() const noexcept -> int override { return context_.fd(); }
    [[nodiscard]] auto finished() const noexcept -> bool override { return done_; }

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
        if (done_) {
            return;
        }
        // The second command is prepared by the response callback and sent here: send_aem_command
        // re-enters handle_aem_response, so sending from inside on_aem_response recurses until the
        // stack dies.
        auto const step = plan_.step(now, controller_.find_entity(config_.target_entity_id) != nullptr);
        if (step == CommandRunStep::Send) {
            send_next(now);
        }
        if (step == CommandRunStep::GiveUp) {
            std::print(stderr, "timed out ({} ms): entity not discovered\n", config_.timeout_ms);
            finish(EXIT_FAILURE);
        }
    }

  private:
    /// Send the run's next command: the read of the descriptor first, then the GET or SET that its
    /// answer prepared.
    void send_next(sm::TimePoint const now)
    {
        bool const sent = (plan_.ended() == 0)
            ? controller_.read_descriptor(config_.target_entity_id, DESCRIPTOR_CONTROL, config_.descriptor_index, now)
            : controller_.send_aem_command(config_.target_entity_id, pending_cmd_, pending_payload_, {}, now);
        if ((!sent) && plan_.unanswered()) {
            std::print(stderr, "the command could not be sent\n");
            finish(EXIT_FAILURE);
        }
    }

    void on_response(uint16_t cmd, uint8_t status, std::span<uint8_t const> data)
    {
        if (!plan_.answered()) {
            return;
        }
        if (status != AEM_STATUS_SUCCESS) {
            std::print(stderr, "{}: status {} ({})\n", aem_command_name(cmd), status, aem_status_name(status));
            finish(EXIT_FAILURE);
            return;
        }
        if (cmd == AEM_COMMAND_READ_DESCRIPTOR) {
            on_descriptor(data);
        } else if ((cmd == AEM_COMMAND_GET_CONTROL) || (cmd == AEM_COMMAND_SET_CONTROL)) {
            print_values(cmd, data);
        }
    }

    /// READ_DESCRIPTOR response: 4-byte config/reserved echo + descriptor.
    void on_descriptor(std::span<uint8_t const> data)
    {
        if (!learn_control(data)) {
            finish(EXIT_FAILURE);
            return;
        }
        pending_payload_ = control_header();
        if (config_.do_set && (!append_set_values(pending_payload_))) {
            finish(EXIT_FAILURE);
            return;
        }
        pending_cmd_ = config_.do_set ? AEM_COMMAND_SET_CONTROL : AEM_COMMAND_GET_CONTROL;
    }

    /// What the CONTROL descriptor in @p data says of the control's values:
    /// their type, how many, and the scale of each. False, with the reason
    /// printed, for a descriptor cut short or a value type this tool does
    /// not decode.
    [[nodiscard]] auto learn_control(std::span<uint8_t const> data) -> bool
    {
        if (data.size() < (4 + DescriptorControl::LENGTH)) {
            std::print(stderr, "short CONTROL descriptor ({} bytes)\n", data.size());
            return false;
        }
        DescriptorControl desc{};
        span_load_padded(desc, data.subspan(4));
        take_value_layout(desc);
        learn_scales(desc, data.subspan(4));
        return value_layout_supported();
    }

    void take_value_layout(DescriptorControl const& desc)
    {
        auto const bits = unpack_control_value_type(static_cast<uint16_t>(desc.control_value_type.get()));
        value_type_ = bits.value_type;
        unknown_ = bits.unknown;
        count_ = desc.number_of_values.get();
        element_size_ = control_value_element_size(value_type_);
        object_name_ = std::string{desc.object_name.as_string_view()};
    }

    /// For each value, what its number on the wire is multiplied by to be in
    /// its unit: ten to the power its units carry, read from @p descriptor,
    /// the CONTROL descriptor's octets. 1 for a value with no units field,
    /// and for every value with --raw.
    void learn_scales(DescriptorControl const& desc, std::span<uint8_t const> descriptor)
    {
        auto const details = descriptor.subspan(std::min<size_t>(desc.values_offset.get(), descriptor.size()));
        scales_.assign(count_, 1.0);
        for (size_t i = 0; (i < count_) && (!config_.raw); ++i) {
            auto const units = control_value_units(value_type_, details, i);
            scales_[i] = units.has_value() ? units_scale(*units) : 1.0;
        }
    }

    [[nodiscard]] auto value_layout_supported() const -> bool
    {
        if ((element_size_ != 0) && (count_ != 0)) {
            return true;
        }
        std::print(
            stderr,
            "CONTROL[{}] '{}' has unsupported value_type {} ({})\n",
            config_.descriptor_index,
            object_name_,
            value_type_,
            control_value_type_name(value_type_));
        return false;
    }

    /// The start of a GET_CONTROL or SET_CONTROL body: the control it is of.
    [[nodiscard]] auto control_header() const -> std::vector<uint8_t>
    {
        AemControlPayloadHeader header{};
        header.descriptor_type = doublet_t{DESCRIPTOR_CONTROL};
        header.descriptor_index = doublet_t{config_.descriptor_index};
        std::vector<uint8_t> payload(AemControlPayloadHeader::LENGTH);
        span_store(std::span{payload.data(), AemControlPayloadHeader::LENGTH}, header);
        return payload;
    }

    /// The values of --set after @p payload, each taken out of its unit's
    /// scale: exactly N values, or one value fanned out to all N. False,
    /// with the reason printed, for any other number of them.
    [[nodiscard]] auto append_set_values(std::vector<uint8_t>& payload) const -> bool
    {
        auto values = config_.set_values;
        if ((values.size() == 1) && (count_ > 1)) {
            values.assign(count_, values[0]);
        }
        if (values.size() != count_) {
            std::print(
                stderr,
                "CONTROL[{}] '{}' carries {} values; --set gave {}\n",
                config_.descriptor_index,
                object_name_,
                count_,
                config_.set_values.size());
            return false;
        }
        for (size_t i = 0; i < values.size(); ++i) {
            encode_element(value_type_, values[i] / scales_[i], payload);
        }
        return true;
    }

    void print_values(uint16_t cmd, std::span<uint8_t const> data)
    {
        auto const values = data.size() > AemControlPayloadHeader::LENGTH ? data.subspan(AemControlPayloadHeader::LENGTH)
                                                                          : std::span<uint8_t const>{};
        std::string numbers;
        for (size_t i = 0; ((i + element_size_) <= values.size()) && ((i / element_size_) < count_); i += element_size_) {
            double const shown = decode_element(value_type_, values.subspan(i)) * scales_[i / element_size_];
            std::format_to(std::back_inserter(numbers), "{}{:g}", i == 0 ? "" : " ", shown);
        }
        print_line(cmd, shown_values(numbers));
        finish(EXIT_SUCCESS);
    }

    /// @p numbers as the control's values are shown: as they are, or, for a
    /// control whose descriptor said its values are not known, as what the
    /// control holds and the entity does not vouch for.
    [[nodiscard]] auto shown_values(std::string const& numbers) const -> std::string
    {
        return unknown_ ? std::format("not known (holds {})", numbers) : numbers;
    }

    void print_line(uint16_t cmd, std::string const& shown) const
    {
        std::print(
            "{}CONTROL[{}] '{}' ({} x {}): {}\n",
            cmd == AEM_COMMAND_SET_CONTROL ? "SET ok — " : "",
            config_.descriptor_index,
            object_name_,
            count_,
            control_value_type_name(value_type_),
            shown);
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
    uint16_t value_type_{0};
    /// The u bit of the descriptor's value type: the entity does not know the values.
    bool unknown_{false};
    uint16_t count_{0};
    size_t element_size_{0};
    /// Each value's scale (learn_scales).
    std::vector<double> scales_;
    std::string object_name_;
    /// The GET or SET that the descriptor's answer prepared, sent as the run's second command.
    uint16_t pending_cmd_{0};
    std::vector<uint8_t> pending_payload_;
    bool done_{false};
};

/// The options that say which control of which entity, and how long to wait.
void add_target_specs(statusbar::args::ArgumentSpecs& specs, Config& config)
{
    specs.add_device(
        "interface", "Network interface (e.g., en0, eth0)", "", [&](auto v) { config.interface_name = std::string{v}; });
    specs.add<Eui64>(
        "target-entity-id", "Target Entity ID (EUI-64)", config.target_entity_id, [&](auto v) { config.target_entity_id = v; });
    specs.add<int64_t>("descriptor-index", "CONTROL descriptor index (default 0)", 0, [&](auto v) {
        config.descriptor_index = config.options.narrow<uint16_t>("descriptor-index", v);
    });
    specs.add<int64_t>("timeout-ms", "How long to wait for the target to be discovered (default 5000)", 5000, [&](auto v) {
        config.timeout_ms = config.options.within<int64_t>("timeout-ms", v, 0, statusbar::avtp::OPTION_MS_MAX);
    });
}

/// The options about the values: what to set, and in which scale they are shown and taken.
void add_value_specs(statusbar::args::ArgumentSpecs& specs, Config& config, std::string& set_text)
{
    specs.add<std::string>("set", "Set values, comma-separated (omit to GET)", "", [&](auto v) { set_text = std::string{v}; });
    specs.add_flag("raw", "Show and take the numbers as they are on the wire, not in their unit", [&](auto v) { config.raw = v; });
}

auto build_arg_specs(Config& config, std::string& set_text) -> statusbar::args::ArgumentSpecs
{
    statusbar::args::ArgumentSpecs specs;
    add_target_specs(specs, config);
    add_value_specs(specs, config, set_text);
    return specs;
}

void print_usage(char const* prog, statusbar::args::ArgumentSpecs const& specs)
{
    static constexpr std::array<std::string_view, 2> examples{
        "--interface=eth0 --target-entity-id=70:b3:d5:ed:c2:00:c8:f0 --descriptor-index=1",
        "--interface=eth0 --target-entity-id=70:b3:d5:ed:c2:00:c8:f0 --descriptor-index=1 --set=-3.0",
    };
    statusbar::config::default_print_usage(prog, specs, "", examples);
}

/// Take the text of --set into the configuration as the values to set. False, with the reason
/// printed, when the text is not a list of numbers.
auto take_set_values(Config& config, std::string const& set_text) -> bool
{
    if (set_text.empty()) {
        return true;
    }
    auto values = parse_values(set_text);
    if (!values) {
        std::print(stderr, "--set takes numbers with commas between them; '{}' is not that\n", set_text);
        return false;
    }
    config.do_set = true;
    config.set_values = std::move(*values);
    return true;
}

/// True when the options a run cannot do without are present; says what is required otherwise.
auto required_options_present(Config const& config, char const* prog, statusbar::args::ArgumentSpecs const& specs) -> bool
{
    if (statusbar::avtp::report_refused_option(config.options)) {
        print_usage(prog, specs);
        return false;
    }
    if (config.interface_name.empty() || (!config.target_entity_id.is_set()) || (config.do_set && config.set_values.empty())) {
        std::print(stderr, "Error: --interface and --target-entity-id are required (--set needs values)\n\n");
        print_usage(prog, specs);
        return false;
    }
    return true;
}

/// Fill the configuration from the command line. Gives the exit code when the program ends here:
/// a built-in command was handled, or the command line cannot be run.
auto configure(int argc, char** argv, Config& config) -> std::optional<int>
{
    std::string set_text;
    auto specs = build_arg_specs(config, set_text);

    auto cli_result = statusbar::config::parse_cli_args(argc, argv, specs, print_usage, "statusbar-aem-control");
    if (!cli_result) {
        return statusbar::config::handled_builtin_command(cli_result) ? 0 : 1;
    }
    if (!take_set_values(config, set_text)) {
        return EXIT_FAILURE;
    }
    return required_options_present(config, argv[0], specs) ? std::nullopt : std::optional<int>{EXIT_FAILURE};
}

/// Run the handler in a reactor until it stops.
void run_in_reactor(itc::StopToken& stop, std::unique_ptr<AemControlHandler> handler_ptr)
{
    MessageReactor reactor{stop, monotonic_ns, 100};
    reactor.add(std::move(handler_ptr));
    reactor.run();
}

/// Read or set the control the configuration names, and give the program's exit code.
auto run_control(Config const& config) -> int
{
    auto& stop = statusbar::itc::install_stop_signal();
    int exit_code = EXIT_SUCCESS;
    auto handler_ptr = AemControlHandler::create(config, stop, exit_code, statusbar::net::read_told_time());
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

auto main(int argc, char** argv) -> int
{
    Config config;
    auto const early_exit = configure(argc, argv, config);
    if (early_exit) {
        return *early_exit;
    }
    return run_control(config);
}
