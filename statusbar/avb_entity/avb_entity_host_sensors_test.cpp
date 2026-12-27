// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_host_sensors.hpp"

#include "statusbar/test/test.hpp"
#include "statusbar/test/test_temp_dir.hpp"

#include <cstddef>
#include <cstdint>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
    EXPECT_EQ(millikelvin_of(0), int64_t{273'150});
    EXPECT_EQ(millikelvin_of(45'678), int64_t{318'828});
    EXPECT_EQ(millikelvin_of(85'000), int64_t{358'150});
    EXPECT_EQ(millikelvin_of(-273'150), int64_t{0});
    EXPECT_EQ(millikelvin_of(-5'250), int64_t{267'900});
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
    EXPECT_TRUE(cpu_usage_millipercent(before, {.busy = 250, .total = 1100}) == std::optional<int64_t>{50'000});
    EXPECT_TRUE(cpu_usage_millipercent(before, {.busy = 200, .total = 1100}) == std::optional<int64_t>{0});
    EXPECT_TRUE(cpu_usage_millipercent(before, {.busy = 300, .total = 1100}) == std::optional<int64_t>{100'000});
    EXPECT_TRUE(cpu_usage_millipercent(before, {.busy = 201, .total = 1008}) == std::optional<int64_t>{12'500});
    // The first reading after boot: all the time there has been.
    EXPECT_TRUE(cpu_usage_millipercent({.busy = 0, .total = 0}, {.busy = 1, .total = 4}) == std::optional<int64_t>{25'000});
    // A third and two thirds, to the nearest thousandth of a percent.
    EXPECT_TRUE(cpu_usage_millipercent(before, {.busy = 201, .total = 1003}) == std::optional<int64_t>{33'333});
    EXPECT_TRUE(cpu_usage_millipercent(before, {.busy = 202, .total = 1003}) == std::optional<int64_t>{66'667});
}

TEST(host_sensors_cpu, there_is_no_usage_when_no_time_passed_or_the_counters_went_back)
{
    CpuTimes const before{.busy = 200, .total = 1000};
    EXPECT_FALSE(cpu_usage_millipercent(before, before).has_value());
    EXPECT_FALSE(cpu_usage_millipercent(before, {.busy = 250, .total = 1000}).has_value());
    // A CPU that went offline and came back counts from nothing again.
    EXPECT_FALSE(cpu_usage_millipercent(before, {.busy = 5, .total = 20}).has_value());
    EXPECT_FALSE(cpu_usage_millipercent(before, {.busy = 100, .total = 2000}).has_value());
    // More busy time than time is the counters read while they moved: 100 percent, and no more.
    EXPECT_TRUE(cpu_usage_millipercent(before, {.busy = 320, .total = 1100}) == std::optional<int64_t>{100'000});
}

// A reading goes into an INT16 item in the scale its control's units give: with a power of ten of -1
// the item is tenths, the nearest of them, so a controller shows 318.8 for 3188. The reading is in
// thousandths, whole numbers, and so is the arithmetic: a half goes away from nothing, every time.
// A file that is not the kernel's can hold any numbers: fields whose sum wraps are no times, and two
// readings too far apart for the share to be formed give no usage.
TEST(host_sensors_cpu, times_and_a_usage_that_64_bits_do_not_hold_are_no_reading)
{
    auto const cpus = parse_proc_stat("cpu0 18446744073709551615 18446744073709551615 0 0\n"
                                      "cpu1 18446744073709551615 0 0 0\n"
                                      "cpu2 9223372036854775808 0 0 9223372036854775808\n");
    EXPECT_FALSE(cpus.at(0).has_value());
    EXPECT_TRUE(cpus.at(1).has_value() && (cpus.at(1)->total == 18446744073709551615ULL));
    EXPECT_FALSE(cpus.at(2).has_value());

    // 2e14 busy ticks times 100000 is past 64 bits.
    EXPECT_FALSE(cpu_usage_millipercent({}, CpuTimes{.busy = 200'000'000'000'000, .total = 400'000'000'000'000}).has_value());
    // The product fits and the half of the total added to it does not.
    EXPECT_FALSE(
        cpu_usage_millipercent({}, CpuTimes{.busy = 184'467'440'737'095, .total = 18'446'744'073'709'551'615ULL}).has_value());
    // 1.84e14 ticks, some 58000 years of them, is still a share that is formed.
    EXPECT_TRUE(
        cpu_usage_millipercent({}, CpuTimes{.busy = 184'000'000'000'000, .total = 184'000'000'000'000}) == ALL_OF_IT_MILLIPERCENT);
    EXPECT_TRUE(cpu_usage_millipercent({}, CpuTimes{.busy = 46'000'000'000'000, .total = 184'000'000'000'000}) == int64_t{25'000});
}

TEST(host_sensors, a_reading_is_the_nearest_whole_number_of_its_controls_scale)
{
    EXPECT_EQ(reading_item(318'828, -1), int16_t{3188});
    EXPECT_EQ(reading_item(318'860, -1), int16_t{3189});
    EXPECT_EQ(reading_item(12'500, -1), int16_t{125});
    EXPECT_EQ(reading_item(40, -1), int16_t{0});
    EXPECT_EQ(reading_item(100'000, -1), int16_t{1000});
    // 69.450 degrees Celsius is 342.600 K; 70.000 is 343.150 K, half way between two tenths.
    EXPECT_EQ(reading_item(millikelvin_of(69'450), -1), int16_t{3426});
    EXPECT_EQ(reading_item(millikelvin_of(70'000), -1), int16_t{3432});
    EXPECT_EQ(reading_item(318'849, -1), int16_t{3188});
    EXPECT_EQ(reading_item(318'850, -1), int16_t{3189});
    // The scale is the control's: whole units with no power of ten, hundredths with -2, thousandths
    // with -3, tens with 1.
    EXPECT_EQ(reading_item(47'140, 0), int16_t{47});
    EXPECT_EQ(reading_item(47'500, 0), int16_t{48});
    EXPECT_EQ(reading_item(47'146, -2), int16_t{4715});
    EXPECT_EQ(reading_item(4'714, -3), int16_t{4714});
    EXPECT_EQ(reading_item(318'860, 1), int16_t{32});
    // A scale finer than the reading has: ten-thousandths.
    EXPECT_EQ(reading_item(1'234, -4), int16_t{12340});
    // A reading below nothing rounds as one above it does.
    EXPECT_EQ(reading_item(-260, -1), int16_t{-3});
    EXPECT_EQ(reading_item(-250, -1), int16_t{-3});
    EXPECT_EQ(reading_item(-249, -1), int16_t{-2});
}

// An INT16 holds -32768 to 32767: a reading that would lie beyond them is held at the end, in a
// scale as fine or as coarse as a multiplier can say.
TEST(host_sensors, a_reading_beyond_an_int16_is_held_at_its_end)
{
    EXPECT_EQ(reading_item(3'276'700, -1), int16_t{32767});
    EXPECT_EQ(reading_item(3'276'800, -1), int16_t{32767});
    EXPECT_EQ(reading_item(400'000, -2), int16_t{32767});
    EXPECT_EQ(reading_item(-3'276'900, -1), int16_t{-32768});
    EXPECT_EQ(reading_item(40'000, -4), int16_t{32767});
    EXPECT_EQ(reading_item(1, -128), int16_t{32767});
    EXPECT_EQ(reading_item(-1, -128), int16_t{-32768});
    EXPECT_EQ(reading_item(0, -128), int16_t{0});
    EXPECT_EQ(reading_item(INT64_MAX, 127), int16_t{0});
    EXPECT_EQ(reading_item(INT64_MAX, 15), int16_t{9});
    EXPECT_EQ(reading_item(INT64_MIN + 1, -1), int16_t{-32768});
}

// The symbols a model names its two controls with: one control for each reading, an item for each
// sensor or CPU.
TEST(host_sensors, each_reading_has_one_symbol)
{
    EXPECT_EQ(TEMPERATURE_SYMBOL, "temperature_k");
    EXPECT_EQ(CPU_USAGE_SYMBOL, "cpu_usage_percent");
}

// A reading is shown in an array of INT16 items and in no control of another value type: the kit
// writes whole numbers, one for each item, in the scale the control's units give.
TEST(host_sensors, a_reading_is_shown_in_an_array_of_int16_alone)
{
    EXPECT_TRUE(shows_readings(atdecc::aem::CONTROL_ARRAY_INT16));
    EXPECT_FALSE(shows_readings(atdecc::aem::CONTROL_LINEAR_INT16));
    EXPECT_FALSE(shows_readings(atdecc::aem::CONTROL_ARRAY_UINT16));
    EXPECT_FALSE(shows_readings(atdecc::aem::CONTROL_ARRAY_FLOAT));
    EXPECT_FALSE(shows_readings(atdecc::aem::CONTROL_ARRAY_INT32));
    EXPECT_FALSE(shows_readings(atdecc::aem::CONTROL_UTF8));
}

// What a monitor's name file holds is its name and a line end.
TEST(host_sensors, a_name_is_the_text_without_the_blanks_around_it)
{
    EXPECT_EQ(trimmed("cpu_thermal\n"), "cpu_thermal");
    EXPECT_EQ(trimmed("  rp1_adc \t\r\n"), "rp1_adc");
    EXPECT_EQ(trimmed("two words"), "two words");
    EXPECT_EQ(trimmed(""), "");
    EXPECT_EQ(trimmed(" \n"), "");
}

// The configuration names the sensors of the temperature control's items in their order, with commas
// between them.
TEST(host_sensors, the_sensors_named_are_the_items_in_their_order)
{
    using Names = std::vector<std::string>;
    EXPECT_TRUE(sensor_names("cpu_thermal,rp1_adc") == (Names{"cpu_thermal", "rp1_adc"}));
    EXPECT_TRUE(sensor_names(" cpu_thermal , rp1_adc ") == (Names{"cpu_thermal", "rp1_adc"}));
    EXPECT_TRUE(sensor_names("one") == Names{"one"});
    // A name left empty between two commas is an item nothing is read for, and keeps its place.
    EXPECT_TRUE(sensor_names("a,,c") == (Names{"a", "", "c"}));
    EXPECT_TRUE(sensor_names(",b") == (Names{"", "b"}));
    // Nothing after the last comma is no item, and a list of nothing names none; a comma alone is
    // one item with no name.
    EXPECT_TRUE(sensor_names("a,") == Names{"a"});
    EXPECT_TRUE(sensor_names("").empty());
    EXPECT_TRUE(sensor_names(" , ") == Names{""});
}

TEST(host_sensors, a_file_that_is_not_there_gives_no_reading)
{
    EXPECT_FALSE(read_temperature_millikelvin("").has_value());
    EXPECT_FALSE(read_temperature_millikelvin("/no/such/directory/temp").has_value());
    EXPECT_TRUE(hwmon_temperature_file("", "cpu_thermal").empty());
    EXPECT_TRUE(hwmon_temperature_file("/no/such/directory/hwmon", "cpu_thermal").empty());
    EXPECT_FALSE(read_hwmon_temperature_millikelvin("/no/such/directory/hwmon", "cpu_thermal").has_value());
    EXPECT_TRUE(read_cpu_times("") == CpuTimesByNumber{});
    EXPECT_TRUE(read_cpu_times("/no/such/directory/stat") == CpuTimesByNumber{});
}

//
// A file is read only up to a ceiling
//

namespace {

// A file of `octets` octets of `fill` in a directory of the test's own, and its path.
auto file_of(statusbar::test::TempDir const& dir, size_t const octets, char const fill = '7') -> std::string
{
    std::string const path = (dir.path() / "file").string();
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out << std::string(octets, fill);
    return path;
}

}  // namespace

TEST(state_file_ceiling, a_file_up_to_the_ceiling_is_read_whole_and_one_octet_more_is_not_read)
{
    statusbar::test::TempDir const dir{"statusbar-state-file"};
    auto const whole = listener_bindings_detail::read_file(file_of(dir, 1000), 1000);
    EXPECT_TRUE(whole.has_value());
    EXPECT_EQ(whole.value_or("").size(), size_t{1000});
    EXPECT_FALSE(listener_bindings_detail::read_file(file_of(dir, 1001), 1000).has_value());
    EXPECT_TRUE(listener_bindings_detail::read_file(file_of(dir, 0), 0).has_value());
    EXPECT_FALSE(listener_bindings_detail::read_file(file_of(dir, 1), 0).has_value());
}

TEST(state_file_ceiling, the_ceiling_holds_at_the_edges_of_the_read_buffer)
{
    statusbar::test::TempDir const dir{"statusbar-state-file"};
    EXPECT_TRUE(listener_bindings_detail::read_file(file_of(dir, 512), 512).has_value());
    EXPECT_FALSE(listener_bindings_detail::read_file(file_of(dir, 513), 512).has_value());
    EXPECT_TRUE(listener_bindings_detail::read_file(file_of(dir, 1024), 1024).has_value());
    EXPECT_FALSE(listener_bindings_detail::read_file(file_of(dir, 1024), 1023).has_value());
}

TEST(state_file_ceiling, a_file_of_saved_state_is_held_to_its_own_ceiling)
{
    statusbar::test::TempDir const dir{"statusbar-state-file"};
    EXPECT_TRUE(listener_bindings_detail::read_file(file_of(dir, listener_bindings_detail::MAX_STATE_FILE_OCTETS)).has_value());
    EXPECT_FALSE(
        listener_bindings_detail::read_file(file_of(dir, listener_bindings_detail::MAX_STATE_FILE_OCTETS + 1)).has_value());
}

TEST(state_file_ceiling, a_path_that_names_an_endless_device_is_given_up_at_the_ceiling)
{
    EXPECT_FALSE(listener_bindings_detail::read_file("/dev/zero", 4096).has_value());
    EXPECT_FALSE(listener_bindings_detail::read_file("/dev/zero").has_value());
}

namespace {

// A file that starts with `text` and is filled with `fill` to `octets` octets, and its path.
auto file_starting(statusbar::test::TempDir const& dir, std::string_view const text, size_t const octets, char const fill)
    -> std::string
{
    std::string const path = (dir.path() / "file").string();
    std::ofstream out{path, std::ios::binary | std::ios::trunc};
    out << text << std::string(octets - text.size(), fill);
    return path;
}

}  // namespace

TEST(state_file_ceiling, a_temperature_file_is_read_up_to_the_sensor_ceiling_and_no_further)
{
    statusbar::test::TempDir const dir{"statusbar-sensor-file"};
    // A temperature and blank space after it: a file the parser takes at any length it is given.
    EXPECT_TRUE(read_temperature_millikelvin(file_starting(dir, "45000\n", MAX_SENSOR_FILE_OCTETS, ' ')).has_value());
    EXPECT_FALSE(read_temperature_millikelvin(file_starting(dir, "45000\n", MAX_SENSOR_FILE_OCTETS + 1, ' ')).has_value());
    EXPECT_FALSE(read_temperature_millikelvin("/dev/zero").has_value());
}

TEST(state_file_ceiling, a_cpu_times_file_is_read_up_to_the_sensor_ceiling_and_no_further)
{
    statusbar::test::TempDir const dir{"statusbar-sensor-file"};
    // One CPU's line and empty lines after it.
    auto const at_the_ceiling = read_cpu_times(file_starting(dir, "cpu0 1 2 3 4 5 6 7 8\n", MAX_SENSOR_FILE_OCTETS, '\n'));
    EXPECT_TRUE(at_the_ceiling[0].has_value());
    auto const past_it = read_cpu_times(file_starting(dir, "cpu0 1 2 3 4 5 6 7 8\n", MAX_SENSOR_FILE_OCTETS + 1, '\n'));
    EXPECT_FALSE(past_it[0].has_value());
    EXPECT_FALSE(read_cpu_times("/dev/zero")[0].has_value());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_host_sensors_test)
