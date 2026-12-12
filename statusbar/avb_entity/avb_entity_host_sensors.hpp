#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_host_sensors.hpp
/// @brief What the host says of itself, as the values of read-only CONTROLs.
///
/// Two readings: the CPU's temperature, and how busy each CPU is. An entity
/// whose model has a control for one shows it there (AvbEntityKit); a model
/// with none has nothing read for it.
///
/// Both come from files the kernel keeps, named by the configuration:
///
///  - the temperature from a thermal zone's `temp` file, which holds the
///    temperature in thousandths of a degree Celsius as one decimal number
///    (/sys/class/thermal/thermal_zone0/temp is the CPU's on a Raspberry Pi);
///  - the CPU times from /proc/stat, whose `cpu<N>` lines count the time CPU N
///    has spent in each state since boot. How busy a CPU is over a span of
///    time is the share of its time, between two readings, that it was not
///    idle.
///
/// The parsing and the arithmetic are pure and are told what they work on; the
/// two read functions do the file I/O, on the reactor thread. Nothing here
/// reads a clock: the span a usage figure covers is the time between the two
/// readings it is made of, whenever the caller took them.

#include "statusbar/avb_entity/avb_entity_listener_bindings.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace statusbar::avb_entity {

/// The CPUs a usage control can be of: cpu0 to cpu15.
inline constexpr size_t MAX_SENSED_CPUS = 16;

/// The symbol of the CONTROL that shows the CPU's temperature, in kelvin.
inline constexpr std::string_view CPU_TEMPERATURE_SYMBOL = "cpu_temperature_k";

/// The symbol of the CONTROL that shows how busy CPU @p cpu is, in percent: `cpu_<n>_usage_percent`,
/// n counted from 1 as the controls are named for a person, so cpu0's is `cpu_1_usage_percent`.
[[nodiscard]] inline auto cpu_usage_symbol(size_t const cpu) -> std::string
{
    return "cpu_" + std::to_string(cpu + 1) + "_usage_percent";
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

/// The times the fields of one `cpu<N>` line add up to; nullopt for fewer fields than a line has.
[[nodiscard]] constexpr auto times_of_fields(std::string_view fields) noexcept -> std::optional<CpuTimes>
{
    CpuTimes times{};
    size_t taken = 0;
    for (; taken < CPU_TIME_FIELDS; ++taken) {
        auto const field = take_decimal<uint64_t>(fields);
        if (!field.has_value()) {
            break;
        }
        bool const idle = taken == CPU_IDLE_FIELD || taken == CPU_IOWAIT_FIELD;
        times.total += *field;
        times.busy += idle ? 0 : *field;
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
    bool const numbered = !line.empty() && line.front() >= '0' && line.front() <= '9';
    auto const number = numbered ? take_decimal<size_t>(line) : std::nullopt;
    if (number.has_value() && *number < cpus.size()) {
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

/// @p millidegrees_celsius in kelvin.
[[nodiscard]] constexpr auto kelvin_of(int32_t const millidegrees_celsius) noexcept -> float
{
    return static_cast<float>(static_cast<double>(millidegrees_celsius + ZERO_CELSIUS_MILLIKELVIN) / 1000.0);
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

/// How busy a CPU was between two readings of its times, 0 to 100: the share of the time that passed
/// that it was not idle. nullopt when no time passed between them, or the counters went back (the
/// CPU went offline and came back, and counts from nothing again).
[[nodiscard]] constexpr auto cpu_usage_percent(CpuTimes const& before, CpuTimes const& now) noexcept -> std::optional<float>
{
    if (now.total <= before.total || now.busy < before.busy) {
        return std::nullopt;
    }
    auto const total = static_cast<double>(now.total - before.total);
    auto const busy = static_cast<double>(now.busy - before.busy);
    return static_cast<float>(std::min(100.0, 100.0 * busy / total));
}

/// @p value to one decimal place. A reading told to controllers each time it changes is told when it
/// has moved by a tenth, and not for the noise below that.
[[nodiscard]] inline auto to_a_tenth(float const value) noexcept -> float
{
    return std::round(value * 10.0F) / 10.0F;
}

/// The temperature the thermal zone file @p path holds, in kelvin; nullopt when there is no such file
/// or it does not hold a temperature.
[[nodiscard]] inline auto read_temperature_kelvin(std::string const& path) -> std::optional<float>
{
    auto const text = listener_bindings_detail::read_file(path);
    auto const millidegrees = text.has_value() ? parse_millidegrees_celsius(*text) : std::nullopt;
    return millidegrees.has_value() ? std::optional{kelvin_of(*millidegrees)} : std::nullopt;
}

/// The CPU times the file @p path holds, in the form of /proc/stat; every CPU nullopt when there is no such file.
[[nodiscard]] inline auto read_cpu_times(std::string const& path) -> CpuTimesByNumber
{
    auto const text = listener_bindings_detail::read_file(path);
    return text.has_value() ? parse_proc_stat(*text) : CpuTimesByNumber{};
}

}  // namespace statusbar::avb_entity
