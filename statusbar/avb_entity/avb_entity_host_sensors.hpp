#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_host_sensors.hpp
/// @brief What the host says of itself, as the values of read-only CONTROLs.
///
/// Two readings: the temperatures of the host's sensors, and how busy each CPU
/// is. Each is one read-only CONTROL of an array value type (IEEE 1722.1-2021
/// 7.3.6.2.3), an item for each sensor or CPU. An entity whose model has the
/// control shows the reading there (AvbEntityKit); a model without it has
/// nothing read for it.
///
/// Both come from files the kernel keeps, named by the configuration:
///
///  - a temperature from the `temp1_input` file of a hardware monitor, a
///    directory of /sys/class/hwmon whose `name` file says which sensor it is
///    (`cpu_thermal` is the processor and `rp1_adc` the I/O controller of a
///    Raspberry Pi 5). The file holds thousandths of a degree Celsius as one
///    decimal number. A monitor is found by its name, since the number the
///    kernel gives its directory is not the same from one boot to the next;
///  - the CPU times from /proc/stat, whose `cpu<N>` lines count the time CPU N
///    has spent in each state since boot. How busy a CPU is over a span of
///    time is the share of its time, between two readings, that it was not
///    idle.
///
/// A reading is kept in thousandths of its unit, whole numbers, from the file
/// to the control: a control's item is a whole number too, in the scale its
/// units give (tenths, with a power of ten of -1), and reading_item() makes
/// one of the other with no floating point between them.
///
/// The parsing and the arithmetic are pure and are told what they work on; the
/// read functions do the file I/O, on the reactor thread. Nothing here reads a
/// clock: the span a usage figure covers is the time between the two readings
/// it is made of, whenever the caller took them.

#include "statusbar/atdecc/atdecc_aem_control_values.hpp"
#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"
#include "statusbar/safe_arith/safe_arith.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

namespace statusbar::avb_entity {

/// The CPUs the usage control can have an item for: cpu0 to cpu15.
inline constexpr size_t MAX_SENSED_CPUS = 16;

/// The symbol of the CONTROL that shows the temperatures, in kelvin: an item for each sensor the
/// configuration names, in the order it names them.
inline constexpr std::string_view TEMPERATURE_SYMBOL = "temperature_k";

/// The symbol of the CONTROL that shows how busy the CPUs are, in percent: item n is cpu<n>.
inline constexpr std::string_view CPU_USAGE_SYMBOL = "cpu_usage_percent";

/// Whether a control of value type @p value_type (one of atdecc::aem::CONTROL_*, without its r and u
/// bits) is one a reading is shown in: an array of INT16 items, whole numbers that the power of ten in
/// the control's units makes tenths, or whatever its model chose. A control of any other type under
/// one of the two symbols is left as its model has it.
[[nodiscard]] constexpr auto shows_readings(uint16_t const value_type) noexcept -> bool
{
    return value_type == atdecc::aem::CONTROL_ARRAY_INT16;
}

/// 0 degrees Celsius in thousandths of a kelvin.
inline constexpr int64_t ZERO_CELSIUS_MILLIKELVIN = 273'150;

/// The time CPU counters of one `cpu<N>` line: all of it, and the part of it not idle.
struct CpuTimes
{
    uint64_t busy{0};
    uint64_t total{0};

    auto operator==(CpuTimes const&) const noexcept -> bool = default;
};

/// The times of each CPU by its number; nullopt for a CPU /proc/stat has no line for (one that is offline).
using CpuTimesByNumber = std::array<std::optional<CpuTimes>, MAX_SENSED_CPUS>;

namespace host_sensors_detail {

/// The decimal number at the front of @p text, taken off it with the blanks before it; nullopt when there is none.
template <typename T>
[[nodiscard]] constexpr auto take_decimal(std::string_view& text) noexcept -> std::optional<T>
{
    text.remove_prefix(std::min(text.find_first_not_of(" \t"), text.size()));
    T value{};
    auto const [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{}) {
        return std::nullopt;
    }
    text.remove_prefix(static_cast<size_t>(end - text.data()));
    return value;
}

/// The first line of @p text, taken off it.
[[nodiscard]] constexpr auto take_line(std::string_view& text) noexcept -> std::string_view
{
    size_t const end = std::min(text.find('\n'), text.size());
    auto const line = text.substr(0, end);
    text.remove_prefix(std::min(end + 1, text.size()));
    return line;
}

/// The fields of a `cpu<N>` line after its name, in the kernel's order (proc_pid_stat(5)): user, nice,
/// system, idle, iowait, irq, softirq, steal. The guest fields after them are counted in user and nice
/// already. A line of an older kernel ends before steal; one with fewer than the first four is no line.
inline constexpr size_t CPU_TIME_FIELDS = 8;
inline constexpr size_t CPU_TIME_FIELDS_NEEDED = 4;
inline constexpr size_t CPU_IDLE_FIELD = 3;
inline constexpr size_t CPU_IOWAIT_FIELD = 4;

/// The times the fields of one `cpu<N>` line add up to; nullopt for fewer fields than a line has,
/// and for fields whose sum 64 bits do not hold, which no kernel's counters are.
[[nodiscard]] constexpr auto times_of_fields(std::string_view fields) noexcept -> std::optional<CpuTimes>
{
    CpuTimes times{};
    size_t taken = 0;
    for (; taken < CPU_TIME_FIELDS; ++taken) {
        auto const field = take_decimal<uint64_t>(fields);
        if (!field.has_value()) {
            break;
        }
        if (!can_add(times.total, *field)) {
            return std::nullopt;
        }
        bool const idle = (taken == CPU_IDLE_FIELD) || (taken == CPU_IOWAIT_FIELD);
        times.total += *field;
        times.busy += idle ? 0 : *field;  // no more than the total, which fits
    }
    return taken >= CPU_TIME_FIELDS_NEEDED ? std::optional{times} : std::nullopt;
}

/// One line of /proc/stat into @p cpus when it is a `cpu<N>` line of a CPU a control can be of.
constexpr void take_cpu_line(std::string_view line, CpuTimesByNumber& cpus) noexcept
{
    constexpr std::string_view NAME = "cpu";
    if (!line.starts_with(NAME)) {
        return;
    }
    line.remove_prefix(NAME.size());
    // The line of all CPUs together is "cpu" and a blank: no number follows the name at once.
    bool const numbered = (!line.empty()) && (line.front() >= '0') && (line.front() <= '9');
    auto const number = numbered ? take_decimal<size_t>(line) : std::nullopt;
    if (number.has_value() && (*number < cpus.size())) {
        cpus[*number] = times_of_fields(line);
    }
}

}  // namespace host_sensors_detail

/// The temperature a thermal zone's `temp` file holds, in thousandths of a degree Celsius: one decimal
/// number, which may be below zero, and nothing after it but blanks and the end of the line. nullopt
/// for anything else.
[[nodiscard]] constexpr auto parse_millidegrees_celsius(std::string_view text) noexcept -> std::optional<int32_t>
{
    auto const value = host_sensors_detail::take_decimal<int32_t>(text);
    bool const ends = text.find_first_not_of(" \t\r\n") == std::string_view::npos;
    return ends ? value : std::nullopt;
}

/// @p millidegrees_celsius in thousandths of a kelvin.
[[nodiscard]] constexpr auto millikelvin_of(int32_t const millidegrees_celsius) noexcept -> int64_t
{
    return int64_t{millidegrees_celsius} + ZERO_CELSIUS_MILLIKELVIN;
}

/// The CPU times /proc/stat's text holds, by CPU number. The line of all CPUs together, and the lines
/// that are not of a CPU, are passed over.
[[nodiscard]] constexpr auto parse_proc_stat(std::string_view text) noexcept -> CpuTimesByNumber
{
    CpuTimesByNumber cpus{};
    while (!text.empty()) {
        host_sensors_detail::take_cpu_line(host_sensors_detail::take_line(text), cpus);
    }
    return cpus;
}

/// 100 percent in thousandths of a percent.
inline constexpr int64_t ALL_OF_IT_MILLIPERCENT = 100'000;

/// How busy a CPU was between two readings of its times, in thousandths of a percent, 0 to 100000:
/// the share of the time that passed that it was not idle, to the nearest. nullopt when no time
/// passed between them, or the counters went back (the CPU went offline and came back, and counts
/// from nothing again), or so much time passed that the share cannot be formed in 64 bits.
[[nodiscard]] constexpr auto cpu_usage_millipercent(CpuTimes const& before, CpuTimes const& now) noexcept -> std::optional<int64_t>
{
    if ((now.total <= before.total) || (now.busy < before.busy)) {
        return std::nullopt;
    }
    uint64_t const total = now.total - before.total;
    // More busy time than time is the counters read while they moved: all of it, and no more.
    uint64_t const busy = std::min(now.busy - before.busy, total);
    auto const scale = static_cast<uint64_t>(ALL_OF_IT_MILLIPERCENT);
    if ((!can_multiply(busy, scale)) || (!can_add(busy * scale, total / 2))) {
        return std::nullopt;
    }
    return static_cast<int64_t>(((busy * scale) + (total / 2)) / total);
}

namespace host_sensors_detail {

/// 10 to the power @p places, for 0 to 18 of them: what an int64_t holds.
[[nodiscard]] constexpr auto power_of_ten(int const places) noexcept -> int64_t
{
    int64_t power = 1;
    for (int i = 0; i < places; ++i) {
        power *= 10;
    }
    return power;
}

/// @p value divided by @p divisor, which is above nothing, to the nearest whole number: a half goes
/// away from nothing. No sum here is larger than @p value or @p divisor, so none runs over.
[[nodiscard]] constexpr auto to_nearest(int64_t const value, int64_t const divisor) noexcept -> int64_t
{
    int64_t const whole = value / divisor;  // towards nothing
    int64_t const rest = value % divisor;   // of value's sign, and smaller than the divisor
    int64_t const left_over = rest < 0 ? -rest : rest;
    bool const half_or_more = left_over >= (divisor - left_over);
    return half_or_more ? whole + (value < 0 ? -1 : 1) : whole;
}

/// @p value held at the ends of INT16 when it lies beyond them.
[[nodiscard]] constexpr auto held_in_int16(int64_t const value) noexcept -> int16_t
{
    return static_cast<int16_t>(std::clamp<int64_t>(value, INT16_MIN, INT16_MAX));
}

}  // namespace host_sensors_detail

/// A reading of @p thousandths of its unit (millikelvin, thousandths of a percent) as the INT16 item
/// of a control whose units carry the power of ten @p multiplier (IEEE 1722.1-2021 7.3.3): the
/// nearest whole number of that scale. 342570 with -1 is 3426, tenths; with 0 it is 343, whole units.
/// Held at the ends of INT16 when it would lie beyond them.
[[nodiscard]] constexpr auto reading_item(int64_t const thousandths, int8_t const multiplier) noexcept -> int16_t
{
    using namespace host_sensors_detail;
    // The decimal places a thousandth has more than the item's scale (or, below nothing, fewer).
    int const places = 3 + int{multiplier};
    if (places > 18) {
        return 0;  // a scale so coarse that every reading an int64_t holds is less than half of one
    }
    if (places >= 0) {
        return held_in_int16(to_nearest(thousandths, power_of_ten(places)));
    }
    // A scale finer than thousandths: a reading an INT16 cannot hold in thousandths it cannot hold there.
    return held_in_int16(int64_t{held_in_int16(thousandths)} * power_of_ten(std::min(-places, 5)));
}

/// @p text without the blanks and line ends around it: what a monitor's `name` file holds, or one
/// name of a list.
[[nodiscard]] constexpr auto trimmed(std::string_view text) noexcept -> std::string_view
{
    constexpr std::string_view BLANKS = " \t\r\n";
    text.remove_prefix(std::min(text.find_first_not_of(BLANKS), text.size()));
    size_t const last = text.find_last_not_of(BLANKS);
    return last == std::string_view::npos ? std::string_view{} : text.substr(0, last + 1);
}

/// The names of a list with commas between them, in its order, each trimmed(). A name left empty
/// between two commas stays in its place: it is an item nothing is read for.
[[nodiscard]] inline auto sensor_names(std::string_view list) -> std::vector<std::string>
{
    std::vector<std::string> names{};
    while (!trimmed(list).empty()) {
        size_t const comma = std::min(list.find(','), list.size());
        names.emplace_back(trimmed(list.substr(0, comma)));
        list.remove_prefix(std::min(comma + 1, list.size()));
    }
    return names;
}

/// The most octets a sensor's file is read to: a temperature, a monitor's name, or the CPU times
/// in the form of /proc/stat. A file that holds more is read as a sensor that gives no value.
inline constexpr size_t MAX_SENSOR_FILE_OCTETS = size_t{64} * 1024;

/// The temperature the file @p path holds, in thousandths of a kelvin; nullopt when there is no such
/// file or it does not hold a temperature.
[[nodiscard]] inline auto read_temperature_millikelvin(std::string const& path) -> std::optional<int64_t>
{
    auto const text = listener_bindings_detail::read_file(path, MAX_SENSOR_FILE_OCTETS);
    auto const millidegrees = text.has_value() ? parse_millidegrees_celsius(*text) : std::nullopt;
    return millidegrees.has_value() ? std::optional{millikelvin_of(*millidegrees)} : std::nullopt;
}

/// The `temp1_input` file of the hardware monitor named @p name among the directories of
/// @p hwmon_dir (/sys/class/hwmon); empty when @p name is, or no monitor there has that name.
[[nodiscard]] inline auto hwmon_temperature_file(std::string const& hwmon_dir, std::string_view const name) -> std::string
{
    std::error_code ignored{};
    std::filesystem::directory_iterator monitors{hwmon_dir, ignored};
    for (; (!name.empty()) && (!ignored) && (monitors != std::filesystem::directory_iterator{}); monitors.increment(ignored)) {
        auto const said = listener_bindings_detail::read_file((monitors->path() / "name").string(), MAX_SENSOR_FILE_OCTETS);
        if (said.has_value() && (trimmed(*said) == name)) {
            return (monitors->path() / "temp1_input").string();
        }
    }
    return {};
}

/// The temperature of the hardware monitor named @p name under @p hwmon_dir, in thousandths of a
/// kelvin; nullopt when the host has no such monitor or it holds no temperature now.
[[nodiscard]] inline auto read_hwmon_temperature_millikelvin(std::string const& hwmon_dir, std::string_view const name)
    -> std::optional<int64_t>
{
    auto const file = hwmon_temperature_file(hwmon_dir, name);
    return file.empty() ? std::nullopt : read_temperature_millikelvin(file);
}

/// The CPU times the file @p path holds, in the form of /proc/stat; every CPU nullopt when there is no such file.
[[nodiscard]] inline auto read_cpu_times(std::string const& path) -> CpuTimesByNumber
{
    auto const text = listener_bindings_detail::read_file(path, MAX_SENSOR_FILE_OCTETS);
    return text.has_value() ? parse_proc_stat(*text) : CpuTimesByNumber{};
}

}  // namespace statusbar::avb_entity
