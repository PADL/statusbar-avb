// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file owlm_tool_config_test.cpp
/// @brief The OWLM tool's options that are lengths of time: what the session is given for each,
/// which one is named when it cannot be held as nanoseconds, and how long the run lasts.
/// The tool's configuration exists on Linux only, and this file is built there only.

#include "statusbar/owlm/owlm_tool_config.hpp"

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/owlm/owlm_tx_identity.hpp"
#include "statusbar/realtime/realtime_accuracy_limit.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <string>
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

TEST(owlm_tool_config, the_gptp_slave_takes_its_settings_from_the_options)
{
    owlm::tool::Config cli{};
    cli.gptp_interface = "eth7";
    cli.software_timestamping = true;
    cli.ptp4l.sampling.holdover_drift_ppb = 2'500;
    cli.ptp4l.sampling.fixed_error_ns = 80;
    cli.bridge_stable_samples = 24;
    cli.bridge_stable_rate_ppm = 1.5;
    cli.bridge_stable_offset_ns = 40'000;
    auto const settings = owlm::tool::build_reference_settings(cli).gptp_slave;
    EXPECT_EQ(settings.slave.interface, std::string{"eth7"});
    EXPECT_TRUE(settings.slave.software_timestamping);
    EXPECT_TRUE(settings.slave.bridge);           // the wire time is read through it
    EXPECT_TRUE(settings.slave.phc_passthrough);  // the PHC is left alone
    EXPECT_EQ(settings.slave.holdover_drift_ppb, uint32_t{2'500});
    EXPECT_EQ(settings.slave.fixed_error_ns, int64_t{80});
    EXPECT_EQ(settings.stable_samples, 24);
    EXPECT_EQ(settings.stable_rate_ppm, 1.5);
    EXPECT_EQ(settings.stable_offset_ns, int64_t{40'000});
}

TEST(owlm_tool_config, the_phc_client_takes_its_settings_as_they_are)
{
    owlm::tool::Config cli{};
    cli.ptp4l.device_path = "/dev/ptp3";
    cli.ptp4l.lock_memory = false;
    auto const settings = owlm::tool::build_reference_settings(cli).ptp4l;
    EXPECT_EQ(settings.app.device_path, std::string{"/dev/ptp3"});
    EXPECT_FALSE(settings.app.lock_memory);
    EXPECT_EQ(settings.healthy_within.count(), int64_t{30'000'000'000});
}

TEST(owlm_tool_config, the_system_clocks_growth_reaches_both_references_that_read_it)
{
    owlm::tool::Config cli{};
    cli.utc_holdover_drift_ppb = 2'000;
    cli.utc_fixed_error_ns = 300;
    cli.tai_minus_utc_ns = 38'000'000'000;
    auto const settings = owlm::tool::build_reference_settings(cli);
    EXPECT_EQ(settings.system_clock.holdover_drift_ppb, uint32_t{2'000});
    EXPECT_EQ(settings.system_clock.fixed_error.count(), int64_t{300});
    EXPECT_EQ(settings.gps_tai.utc_holdover_drift_ppb, uint32_t{2'000});
    EXPECT_EQ(settings.gps_tai.utc_fixed_error.count(), int64_t{300});
    EXPECT_EQ(settings.gps_tai.tai_minus_utc.count(), int64_t{38'000'000'000});
}

TEST(owlm_tool_config, a_growth_too_large_is_the_largest_held_and_an_error_below_zero_is_none)
{
    owlm::tool::Config cli{};
    cli.utc_holdover_drift_ppb = uint64_t{UINT32_MAX} + 1;
    cli.utc_fixed_error_ns = -5;
    auto const settings = owlm::tool::build_reference_settings(cli);
    EXPECT_EQ(settings.system_clock.holdover_drift_ppb, UINT32_MAX);
    EXPECT_EQ(settings.system_clock.fixed_error.count(), int64_t{0});
    EXPECT_EQ(settings.gps_tai.utc_holdover_drift_ppb, UINT32_MAX);
    EXPECT_EQ(settings.gps_tai.utc_fixed_error.count(), int64_t{0});
}

// The GPS-TAI mapping learns from the master link only while the link is inside the limit the
// session itself measures by.
TEST(owlm_tool_config, the_gps_tai_mapping_learns_inside_the_sessions_link_limit)
{
    owlm::tool::Config cli{};
    cli.max_clock_error_us = 50;
    EXPECT_EQ(owlm::tool::build_reference_settings(cli).gps_tai.max_link_error.count(), int64_t{50'000});
    EXPECT_EQ(owlm::tool::build_session_config(cli).max_clock_error_ns, int64_t{50'000});
    cli.max_clock_error_us = -1;
    EXPECT_TRUE(owlm::tool::build_reference_settings(cli).gps_tai.max_link_error == realtime::AccuracyLimit::ANY_BOUNDED);
    cli.max_clock_error_us = 0;
    EXPECT_EQ(owlm::tool::build_reference_settings(cli).gps_tai.max_link_error.count(), int64_t{0});
}

// The mapping to TAI follows the system clock slowly unless the options say otherwise.
TEST(owlm_tool_config, the_gps_tai_mapping_is_slow_unless_the_options_tune_it)
{
    Config cli{};
    auto const as_set = owlm::tool::build_reference_settings(cli).gps_tai.mapping_filter;
    EXPECT_TRUE(as_set.meas_noise_ns == udptun::MAPPING_MEAS_NOISE_NS);
    EXPECT_TRUE(as_set.jerk_psd == udptun::MAPPING_JERK_PSD);
    EXPECT_TRUE(as_set.meas_noise_ns == 20'000.0);
    EXPECT_TRUE(as_set.jerk_psd == 1e-7);

    cli.gps_tai_meas_noise_ns = 200.0;
    cli.gps_tai_jerk_psd = 1e-2;
    auto const tuned = owlm::tool::build_reference_settings(cli).gps_tai.mapping_filter;
    EXPECT_TRUE(tuned.meas_noise_ns == 200.0);
    EXPECT_TRUE(tuned.jerk_psd == 1e-2);
}

// The system clock reference takes a step only after three far pairs, follows the system clock as
// slowly as the mapping to TAI does unless the options tune it, and makes TAI itself where
// --wire-clock=gps-tai asks for it.
TEST(owlm_tool_config, the_system_clock_reference_maps_slowly_and_makes_tai_itself)
{
    Config cli{};
    cli.tai_minus_utc_ns = 38'000'000'000;
    auto const utc = owlm::tool::build_reference_settings(cli).system_clock;
    EXPECT_EQ(utc.wire_offset.count(), int64_t{0});
    EXPECT_TRUE(utc.mapping_filter.meas_noise_ns == udptun::MAPPING_MEAS_NOISE_NS);
    EXPECT_TRUE(utc.mapping_filter.jerk_psd == udptun::MAPPING_JERK_PSD);
    EXPECT_EQ(utc.mapping_filter.step_run, 3U);

    cli.wire_clock_gps_tai = true;
    cli.gps_tai_meas_noise_ns = 200.0;
    cli.gps_tai_jerk_psd = 1e-2;
    auto const tai = owlm::tool::build_reference_settings(cli).system_clock;
    EXPECT_EQ(tai.wire_offset.count(), int64_t{38'000'000'000});
    EXPECT_TRUE(tai.mapping_filter.meas_noise_ns == 200.0);
    EXPECT_TRUE(tai.mapping_filter.jerk_psd == 1e-2);
    EXPECT_EQ(tai.mapping_filter.step_run, 3U);
}

// The audio profile sets the packet, and where no timer period was given, four wakes for each
// packet and the same five seconds before the first.
TEST(owlm_tool_config, the_audio_profile_sets_the_packet_and_four_wakes_for_each)
{
    Config cli{};
    EXPECT_EQ(cli.wan_timer.period_ns, owlm::tool::DEFAULT_WAN_TIMER_PERIOD_NS);
    EXPECT_EQ(cli.wan_timer.start_offset_cycles, owlm::tool::DEFAULT_WAN_TIMER_START_OFFSET_CYCLES);
    cli.packet_profile_audio = true;
    owlm::tool::apply_packet_profile(cli);
    EXPECT_EQ(cli.payload_bytes, uint32_t{1'420});
    EXPECT_EQ(cli.tx_interval_us, uint64_t{458});
    EXPECT_EQ(cli.wan_timer.period_ns, int64_t{114'500});
    EXPECT_EQ(cli.wan_timer.period_ns * 4, int64_t{458'000});
    EXPECT_EQ(cli.wan_timer.start_offset_cycles, int64_t{43'668});
}

// A period that was given is kept, the portable loop's zero too, and its first wake with it.
TEST(owlm_tool_config, the_audio_profile_keeps_a_timer_period_that_was_given)
{
    for (int64_t const given : {int64_t{0}, int64_t{458'000}, int64_t{250'000}}) {
        Config cli{};
        cli.packet_profile_audio = true;
        cli.wan_timer.period_ns = given;
        owlm::tool::apply_packet_profile(cli);
        EXPECT_EQ(cli.wan_timer.period_ns, given);
        EXPECT_EQ(cli.wan_timer.start_offset_cycles, int64_t{5'000});
        EXPECT_EQ(cli.tx_interval_us, uint64_t{458});
    }
}

// A first wake that was given is kept when the profile sets the period.
TEST(owlm_tool_config, the_audio_profile_keeps_a_first_wake_that_was_given)
{
    Config cli{};
    cli.packet_profile_audio = true;
    cli.wan_timer.start_offset_cycles = 2;
    owlm::tool::apply_packet_profile(cli);
    EXPECT_EQ(cli.wan_timer.period_ns, int64_t{114'500});
    EXPECT_EQ(cli.wan_timer.start_offset_cycles, int64_t{2});
}

TEST(owlm_tool_config, without_the_audio_profile_nothing_is_set)
{
    Config cli{};
    cli.payload_bytes = 64;
    owlm::tool::apply_packet_profile(cli);
    EXPECT_EQ(cli.payload_bytes, uint32_t{64});
    EXPECT_EQ(cli.tx_interval_us, uint64_t{100'000});
    EXPECT_EQ(cli.wan_timer.period_ns, int64_t{1'000'000});
    EXPECT_EQ(cli.wan_timer.start_offset_cycles, int64_t{5'000});
}

TEST(owlm_tool_config, the_session_is_named_from_the_slaves_interface_with_the_slave_and_the_tunnels_otherwise)
{
    owlm::tool::Config cli{};
    cli.gptp_interface = "eth0";
    cli.owlm_interface = "eth1";
    cli.time_source = "gptp-slave";
    EXPECT_EQ(owlm::tool::build_session_config(cli).mac_interface, std::string{"eth0"});
    cli.time_source = "ptp4l";
    EXPECT_EQ(owlm::tool::build_session_config(cli).mac_interface, std::string{"eth1"});
    cli.time_source = "realtime";
    EXPECT_EQ(owlm::tool::build_session_config(cli).mac_interface, std::string{"eth1"});
    cli.owlm_interface.clear();
    EXPECT_EQ(owlm::tool::build_session_config(cli).mac_interface, std::string{"eth0"});
}

TEST(owlm_tool_config, the_wan_timer_locks_memory_on_its_own_setting_without_the_phc)
{
    owlm::tool::Config cli{};
    cli.ptp4l.lock_memory = false;  // not looked at: no PHC setup locks the process
    for (auto const* const source : {"gptp-slave", "realtime"}) {
        cli.time_source = source;
        cli.wan_timer.lock_memory = true;
        EXPECT_TRUE(owlm::tool::build_session_config(cli).wan_timer.lock_memory);
        cli.wan_timer.lock_memory = false;
        EXPECT_FALSE(owlm::tool::build_session_config(cli).wan_timer.lock_memory);
    }
}

// The PHC setup locks the process once, or not at all with ptp.no-mlock; the timer must not lock
// behind that flag.
TEST(owlm_tool_config, ptp_no_mlock_keeps_the_wan_timer_from_locking_memory)
{
    owlm::tool::Config cli{};
    cli.time_source = "ptp4l";
    cli.ptp4l.lock_memory = true;
    cli.wan_timer.lock_memory = true;
    EXPECT_TRUE(owlm::tool::build_session_config(cli).wan_timer.lock_memory);
    cli.wan_timer.lock_memory = false;
    EXPECT_FALSE(owlm::tool::build_session_config(cli).wan_timer.lock_memory);
    cli.ptp4l.lock_memory = false;
    cli.wan_timer.lock_memory = true;
    EXPECT_FALSE(owlm::tool::build_session_config(cli).wan_timer.lock_memory);
}

TEST(owlm_tool_config, the_time_source_is_the_gptp_slave_unless_another_is_named)
{
    owlm::tool::Config const cli{};
    EXPECT_EQ(cli.time_source, std::string{"gptp-slave"});
    EXPECT_FALSE(cli.wire_clock_gps_tai);
}

TEST(owlm_tool_config, an_option_outside_the_range_it_can_have_is_named)
{
    auto const named_of = [](Config const& cli) { return owlm::tool::first_option_out_of_range(cli).value_or(std::string_view{}); };
    Config cli{};
    EXPECT_EQ(named_of(cli), std::string_view{});
    cli.tx_interval_us = std::numeric_limits<uint32_t>::max();
    cli.manual_peer_delay_ns = gptp::MAX_MANUAL_PEER_DELAY_NS;
    cli.ptp4l.sampling.fixed_error_ns = gptp::MAX_FIXED_ERROR_NS;
    EXPECT_EQ(named_of(cli), std::string_view{});

    // 2^32 + 1 microseconds between transmits would go out in packets that say 1.
    cli.tx_interval_us = 4'294'967'297;
    EXPECT_EQ(named_of(cli), std::string_view{"tx-interval-us"});
    cli.tx_interval_us = 100'000;
    cli.manual_peer_delay_ns = gptp::MAX_MANUAL_PEER_DELAY_NS + 1;
    EXPECT_EQ(named_of(cli), std::string_view{"manual-peer-delay"});
    cli.manual_peer_delay_ns = -1;
    cli.ptp4l.sampling.fixed_error_ns = MOST;
    EXPECT_EQ(named_of(cli), std::string_view{"ptp.fixed_error_ns"});
    cli.ptp4l.sampling.fixed_error_ns = 0;
    cli.ptp4l.option_out_of_range = "ptp.cpu";
    EXPECT_EQ(named_of(cli), std::string_view{"ptp.cpu"});
}

TEST_MAIN(statusbar_owlm, owlm_tool_config_test)
