// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_host_sensors.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <optional>
#include <string_view>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

/// /proc/stat of a four-CPU host, as the kernel writes it: the line of all CPUs together first, the
/// CPUs' own after it, then lines that are of no CPU.
constexpr std::string_view PROC_STAT = "cpu  1000 20 300 4000 50 6 7 8 0 0\n"
                                       "cpu0 100 0 100 800 0 0 0 0 0 0\n"
                                       "cpu1 10 2 30 400 50 6 7 8 9 9\n"
                                       "cpu2 1 1 1 1 1 1 1 1 0 0\n"
                                       "cpu3 0 0 0 0 0 0 0 0 0 0\n"
                                       "intr 12345 0 0 0\n"
                                       "ctxt 987654\n"
                                       "btime 1795000000\n"
                                       "cpufreq 4 4\n";

}  // namespace

// A thermal zone's temp file: thousandths of a degree Celsius, one decimal number and a newline.
TEST(host_sensors_temperature, a_thermal_zone_file_holds_millidegrees_celsius)
{
    EXPECT_TRUE(parse_millidegrees_celsius("45678\n") == std::optional<int32_t>{45678});
    EXPECT_TRUE(parse_millidegrees_celsius("45678") == std::optional<int32_t>{45678});
    EXPECT_TRUE(parse_millidegrees_celsius("  45678 \r\n") == std::optional<int32_t>{45678});
    EXPECT_TRUE(parse_millidegrees_celsius("0\n") == std::optional<int32_t>{0});
    // Below freezing: the kernel writes a sign.
    EXPECT_TRUE(parse_millidegrees_celsius("-5250\n") == std::optional<int32_t>{-5250});
}

TEST(host_sensors_temperature, what_is_not_one_number_is_no_temperature)
{
    EXPECT_FALSE(parse_millidegrees_celsius("").has_value());
    EXPECT_FALSE(parse_millidegrees_celsius("\n").has_value());
    EXPECT_FALSE(parse_millidegrees_celsius("warm\n").has_value());
    EXPECT_FALSE(parse_millidegrees_celsius("45678 mC\n").has_value());
    EXPECT_FALSE(parse_millidegrees_celsius("45678\n45679\n").has_value());
    EXPECT_FALSE(parse_millidegrees_celsius("45.678\n").has_value());
    EXPECT_FALSE(parse_millidegrees_celsius("99999999999999\n").has_value());  // more than the number holds
}

// 0 degrees Celsius is 273.15 K, and a degree Celsius is a kelvin.
TEST(host_sensors_temperature, kelvin_is_celsius_and_273_15)
{
    EXPECT_EQ(kelvin_of(0), 273.15F);
    EXPECT_EQ(kelvin_of(45'678), 318.828F);
    EXPECT_EQ(kelvin_of(85'000), 358.15F);
    EXPECT_EQ(kelvin_of(-273'150), 0.0F);
    EXPECT_EQ(kelvin_of(-5'250), 267.9F);
}

// proc_pid_stat(5): user, nice, system, idle, iowait, irq, softirq, steal. Idle and iowait are the time a
// CPU did nothing; the guest fields after steal are counted in user and nice already.
TEST(host_sensors_cpu, the_times_of_each_cpu_are_its_own_line)
{
    auto const cpus = parse_proc_stat(PROC_STAT);
    EXPECT_TRUE(cpus[0] == (std::optional{CpuTimes{.busy = 200, .total = 1000}}));
    // 10 + 2 + 30 + 6 + 7 + 8 busy, with 400 idle and 50 iowait: the two guest fields are left out.
    EXPECT_TRUE(cpus[1] == (std::optional{CpuTimes{.busy = 63, .total = 513}}));
    EXPECT_TRUE(cpus[2] == (std::optional{CpuTimes{.busy = 6, .total = 8}}));
    EXPECT_TRUE(cpus[3] == (std::optional{CpuTimes{.busy = 0, .total = 0}}));
    // The line of all CPUs together is nobody's, and a host of four CPUs has no fifth.
    for (size_t cpu = 4; cpu < cpus.size(); ++cpu) {
        EXPECT_FALSE(cpus[cpu].has_value());
    }
}

TEST(host_sensors_cpu, a_cpu_with_no_line_has_no_times_and_a_line_that_is_none_is_passed_over)
{
    // cpu1 is offline; cpu16 is past what a control can be of; the rest are not lines of a CPU.
    auto const cpus = parse_proc_stat("cpu0 1 2 3 4 5 6 7 8\n"
                                      "cpu2 1 2 3 4\n"
                                      "cpu3 1 2 3\n"
                                      "cpu4 many\n"
                                      "cpu16 1 2 3 4 5 6 7 8\n"
                                      "cpufreq 1 2 3 4 5 6 7 8\n"
                                      "cpu 9 9 9 9 9 9 9 9\n"
                                      "cpu15 0 0 1 0 0 0 0 0");
    EXPECT_TRUE(cpus[0] == (std::optional{CpuTimes{.busy = 27, .total = 36}}));
    EXPECT_FALSE(cpus[1].has_value());
    // An older kernel's line ends after idle: what is there is counted.
    EXPECT_TRUE(cpus[2] == (std::optional{CpuTimes{.busy = 6, .total = 10}}));
    EXPECT_FALSE(cpus[3].has_value());  // three fields are no line
    EXPECT_FALSE(cpus[4].has_value());
    EXPECT_TRUE(cpus[15] == (std::optional{CpuTimes{.busy = 1, .total = 1}}));  // the last line, with no newline
    // The line of all CPUs together has no number after its name: its first field, 9, is not one.
    EXPECT_FALSE(cpus[9].has_value());
    EXPECT_TRUE(parse_proc_stat("") == CpuTimesByNumber{});
}

// How busy a CPU was is the share of the time between two readings that it was not idle.
TEST(host_sensors_cpu, usage_is_the_busy_share_of_the_time_between_two_readings)
{
    CpuTimes const before{.busy = 200, .total = 1000};
    EXPECT_TRUE(cpu_usage_percent(before, {.busy = 250, .total = 1100}) == std::optional{50.0F});
    EXPECT_TRUE(cpu_usage_percent(before, {.busy = 200, .total = 1100}) == std::optional{0.0F});
    EXPECT_TRUE(cpu_usage_percent(before, {.busy = 300, .total = 1100}) == std::optional{100.0F});
    EXPECT_TRUE(cpu_usage_percent(before, {.busy = 201, .total = 1008}) == std::optional{12.5F});
    // What it was before the first reading does not come into it.
    EXPECT_TRUE(cpu_usage_percent({.busy = 0, .total = 0}, {.busy = 1, .total = 4}) == std::optional{25.0F});
}

TEST(host_sensors_cpu, there_is_no_usage_when_no_time_passed_or_the_counters_went_back)
{
    CpuTimes const before{.busy = 200, .total = 1000};
    EXPECT_FALSE(cpu_usage_percent(before, before).has_value());
    EXPECT_FALSE(cpu_usage_percent(before, {.busy = 250, .total = 1000}).has_value());
    // A CPU that went offline and came back counts from nothing again.
    EXPECT_FALSE(cpu_usage_percent(before, {.busy = 5, .total = 20}).has_value());
    EXPECT_FALSE(cpu_usage_percent(before, {.busy = 100, .total = 2000}).has_value());
    // More busy time than time is the counters read while they moved: 100, and no more.
    EXPECT_TRUE(cpu_usage_percent(before, {.busy = 320, .total = 1100}) == std::optional{100.0F});
}

TEST(host_sensors, a_reading_is_told_to_a_tenth)
{
    EXPECT_EQ(to_a_tenth(318.828F), 318.8F);
    EXPECT_EQ(to_a_tenth(318.86F), 318.9F);
    EXPECT_EQ(to_a_tenth(12.5F), 12.5F);
    EXPECT_EQ(to_a_tenth(0.04F), 0.0F);
    EXPECT_EQ(to_a_tenth(100.0F), 100.0F);
}

// The symbols a model names its controls with: the people who read the names count CPUs from 1.
TEST(host_sensors, the_symbol_of_a_cpus_usage_control_counts_from_one)
{
    EXPECT_EQ(CPU_TEMPERATURE_SYMBOL, "cpu_temperature_k");
    EXPECT_EQ(cpu_usage_symbol(0), "cpu_1_usage_percent");
    EXPECT_EQ(cpu_usage_symbol(3), "cpu_4_usage_percent");
    EXPECT_EQ(cpu_usage_symbol(15), "cpu_16_usage_percent");
}

TEST(host_sensors, a_file_that_is_not_there_gives_no_reading)
{
    EXPECT_FALSE(read_temperature_kelvin("").has_value());
    EXPECT_FALSE(read_temperature_kelvin("/no/such/directory/temp").has_value());
    EXPECT_TRUE(read_cpu_times("") == CpuTimesByNumber{});
    EXPECT_TRUE(read_cpu_times("/no/such/directory/stat") == CpuTimesByNumber{});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_host_sensors_test)
