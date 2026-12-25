// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file owlm_tool_config_test.cpp
/// @brief The OWLM tool's options that are lengths of time: what the session is given for each,
/// which one is named when it cannot be held as nanoseconds, and how long the run lasts.
/// The tool's configuration exists on Linux only, and this file is built there only.

#include "statusbar/owlm/owlm_tool_config.hpp"

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/owlm/owlm_tx_identity.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <string_view>

using namespace statusbar;

namespace {

using owlm::tool::Config;
using realtime::Nanoseconds;

constexpr int64_t MOST = std::numeric_limits<int64_t>::max();

/// The option first_time_out_of_range() names for @p cli, or an empty name.
[[nodiscard]] auto named(Config const& cli) -> std::string_view
{
    return owlm::tool::first_time_out_of_range(cli).value_or(std::string_view{});
}

}  // namespace

TEST(owlm_tool_config, the_defaults_reach_the_session_as_nanoseconds)
{
    Config const cli{};
    auto const cfg = owlm::tool::build_session_config(cli);
    EXPECT_EQ(cfg.worst_case_latency_ns, int64_t{60'000'000});
    EXPECT_EQ(cfg.max_clock_error_ns, udptun::DEFAULT_MAX_CLOCK_ERROR_NS);
    EXPECT_EQ(cfg.max_utc_error_ns, int64_t{0});
    EXPECT_EQ(cfg.tx_interval_us, uint64_t{100'000});
    EXPECT_EQ(cfg.report_interval_us, uint64_t{1'000'000});
    EXPECT_EQ(named(cli), std::string_view{});
}

TEST(owlm_tool_config, each_length_of_time_is_scaled_by_its_own_unit)
{
    Config cli{};
    cli.worst_case_latency_ms = 25;
    cli.max_clock_error_us = 40;
    cli.max_utc_error_us = 7;
    auto const cfg = owlm::tool::build_session_config(cli);
    EXPECT_EQ(cfg.worst_case_latency_ns, int64_t{25'000'000});
    EXPECT_EQ(cfg.max_clock_error_ns, int64_t{40'000});
    EXPECT_EQ(cfg.max_utc_error_ns, int64_t{7'000});
}

TEST(owlm_tool_config, the_limits_keep_their_special_values)
{
    Config cli{};
    cli.max_clock_error_us = -5;  // below zero: any bounded link
    cli.max_utc_error_us = -5;    // zero and below: shown, not enforced
    auto const cfg = owlm::tool::build_session_config(cli);
    EXPECT_EQ(cfg.max_clock_error_ns, int64_t{-1});
    EXPECT_EQ(cfg.max_utc_error_ns, int64_t{0});
    cli.max_clock_error_us = 0;  // zero: met by no link
    EXPECT_EQ(owlm::tool::build_session_config(cli).max_clock_error_ns, int64_t{0});
}

TEST(owlm_tool_config, a_length_too_long_to_hold_is_the_longest_there_is)
{
    Config cli{};
    cli.worst_case_latency_ms = (MOST / 1'000'000) + 1;
    cli.max_clock_error_us = (MOST / 1'000) + 1;
    cli.max_utc_error_us = MOST;
    auto const cfg = owlm::tool::build_session_config(cli);
    EXPECT_EQ(cfg.worst_case_latency_ns, MOST);
    EXPECT_EQ(cfg.max_clock_error_ns, MOST);
    EXPECT_EQ(cfg.max_utc_error_ns, MOST);
}

TEST(owlm_tool_config, the_largest_length_that_fits_is_not_named)
{
    Config cli{};
    cli.worst_case_latency_ms = MOST / 1'000'000;
    cli.temporal_shift_ms = MOST / 1'000'000;
    cli.max_clock_error_us = MOST / 1'000;
    cli.max_utc_error_us = MOST / 1'000;
    cli.tx_interval_us = static_cast<uint64_t>(MOST / 1'000);
    cli.report_interval_us = static_cast<uint64_t>(MOST / 1'000);
    cli.duration_s = 9.2e9;
    EXPECT_EQ(named(cli), std::string_view{});
    EXPECT_EQ(owlm::tool::build_session_config(cli).worst_case_latency_ns, (MOST / 1'000'000) * 1'000'000);
}

TEST(owlm_tool_config, each_option_that_does_not_fit_is_named)
{
    Config a{};
    a.tx_interval_us = static_cast<uint64_t>(MOST / 1'000) + 1;
    EXPECT_EQ(named(a), std::string_view{"tx-interval-us"});
    Config b{};
    b.report_interval_us = udptun::microseconds_from_ms(std::numeric_limits<uint64_t>::max());
    EXPECT_EQ(named(b), std::string_view{"report-interval-ms"});
    Config c{};
    c.temporal_shift_ms = (MOST / 1'000'000) + 1;
    EXPECT_EQ(named(c), std::string_view{"temporal-shift-ms"});
    Config d{};
    d.worst_case_latency_ms = (MOST / 1'000'000) + 1;
    EXPECT_EQ(named(d), std::string_view{"worst-case-latency-ms"});
    Config e{};
    e.max_clock_error_us = (MOST / 1'000) + 1;
    EXPECT_EQ(named(e), std::string_view{"max-clock-error-us"});
    Config f{};
    f.max_utc_error_us = (MOST / 1'000) + 1;
    EXPECT_EQ(named(f), std::string_view{"max-utc-error-us"});
    Config g{};
    g.duration_s = 9.3e9;
    EXPECT_EQ(named(g), std::string_view{"duration-s"});
}

TEST(owlm_tool_config, the_first_of_two_that_do_not_fit_is_the_one_named)
{
    Config cli{};
    cli.max_utc_error_us = MOST;
    cli.temporal_shift_ms = MOST;
    EXPECT_EQ(named(cli), std::string_view{"temporal-shift-ms"});
}

TEST(owlm_tool_config, a_run_lasts_as_long_as_duration_says)
{
    Config cli{};
    EXPECT_FALSE(owlm::tool::run_duration(cli).has_value());  // 0: until stopped
    cli.duration_s = -3.0;
    EXPECT_FALSE(owlm::tool::run_duration(cli).has_value());
    EXPECT_EQ(named(cli), std::string_view{});  // below zero asks for no limit, and is not an error
    cli.duration_s = 0.5;
    EXPECT_TRUE(owlm::tool::run_duration(cli) == std::optional{Nanoseconds{500'000'000}});
    cli.duration_s = 1e300;
    EXPECT_FALSE(owlm::tool::run_duration(cli).has_value());
}

TEST(owlm_tool_config, the_recording_is_sized_for_the_run)
{
    Config cli{};
    cli.bin_output_path = "recording.colbin";
    // No duration: the session's own size stands.
    EXPECT_EQ(owlm::tool::build_session_config(cli).bin_capacity_bytes, udptun::SessionConfig{}.bin_capacity_bytes);
    cli.duration_s = 36'000.0;  // ten hours, more than the smallest recording holds
    auto const ten_hours = static_cast<uint64_t>(36'000.0 * ((96000.0 / 44.0) * 2.0) * 48.0 * 1.25);
    EXPECT_TRUE(ten_hours > udptun::default_colbin_capacity_bytes);
    EXPECT_EQ(owlm::tool::build_session_config(cli).bin_capacity_bytes, ten_hours);
    cli.colbin_max_mb = 16;  // a size given outright comes first
    EXPECT_EQ(owlm::tool::build_session_config(cli).bin_capacity_bytes, uint64_t{16} * 1024 * 1024);
    cli.colbin_max_mb = std::numeric_limits<uint64_t>::max();  // more bytes than can be counted: the most there is
    EXPECT_EQ(owlm::tool::build_session_config(cli).bin_capacity_bytes, std::numeric_limits<uint64_t>::max());
}

TEST(owlm_tool_config, the_redundant_copy_is_shifted_by_the_option_in_nanoseconds)
{
    ieee::Eui48 const mac{};
    auto const usual = owlm::build_tx_identity(mac, {.redundant = true, .legacy_mid = 0xFFFE, .temporal_shift_ms = 10});
    EXPECT_TRUE(usual.first.redundant_enabled);
    EXPECT_EQ(usual.first.temporal_shift_ns, int64_t{10'000'000});
    auto const too_long = owlm::build_tx_identity(mac, {.redundant = true, .legacy_mid = 0xFFFE, .temporal_shift_ms = MOST});
    EXPECT_EQ(too_long.first.temporal_shift_ns, MOST);
    auto const single = owlm::build_tx_identity(mac, {.redundant = false, .legacy_mid = 0xFFFE, .temporal_shift_ms = 10});
    EXPECT_FALSE(single.first.redundant_enabled);
    EXPECT_EQ(single.first.temporal_shift_ns, int64_t{0});
}

TEST_MAIN(statusbar_owlm, owlm_tool_config_test)
