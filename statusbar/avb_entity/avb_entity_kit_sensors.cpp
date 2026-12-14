// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The kit's host sensors in a build with STATUSBAR_HOST_SENSORS=procfs, the default (avb's
/// cmake/avb_platform_choices.cmake): the temperatures come from the kernel's hardware monitors
/// under sensors_hwmon and the CPU times from sensors_cpu_times, in the form of /proc/stat
/// (avb_entity_host_sensors.hpp). A build whose host has neither takes
/// avb_entity_kit_sensors_none.cpp.

#include "statusbar/avb_entity/avb_entity_kit.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <utility>

namespace statusbar::avb_entity {

auto host_sensors_are_read() noexcept -> bool
{
    return true;
}

void AvbEntityKit::poll_host_sensors(int64_t const now_ns)
{
    if (next_host_sensor_poll_ns_.has_value() && now_ns < *next_host_sensor_poll_ns_) {
        return;
    }
    if (!next_host_sensor_poll_ns_.has_value()) {
        find_host_sensor_controls();
    }
    next_host_sensor_poll_ns_ = now_ns + (int64_t{config_.sensors_period_ms} * 1'000'000);
    publish_temperatures();
    publish_cpu_usage();
}

void AvbEntityKit::find_host_sensor_controls()
{
    host_sensors_.temperature = reading_control(TEMPERATURE_SYMBOL);
    host_sensors_.cpu_usage = reading_control(CPU_USAGE_SYMBOL);
    host_sensors_.temperature_sensors = sensor_names(config_.sensors_temperatures);
}

void AvbEntityKit::publish_temperatures()
{
    // The sensors are read for a model that has the control, and for no other.
    if (!host_sensors_.temperature.has_value()) {
        return;
    }
    auto const& control = *host_sensors_.temperature;
    auto readings = current_readings(control.index);
    size_t const read = take_temperatures(readings, control.multiplier);
    publish_readings(control.index, readings, read == readings.size() / READING_ITEM_OCTETS);
}

auto AvbEntityKit::take_temperatures(Readings& readings, int8_t const multiplier) const -> size_t
{
    // The control has an item for each sensor the configuration names, in its order. Fewer items
    // than names shows the first sensors. An item no sensor is named for, like one whose sensor the
    // host lacks or that holds no temperature now, is not read: it keeps the number it had.
    size_t const items = std::min(readings.size() / READING_ITEM_OCTETS, host_sensors_.temperature_sensors.size());
    size_t read = 0;
    for (size_t item = 0; item < items; ++item) {
        auto const millikelvin = read_hwmon_temperature_millikelvin(config_.sensors_hwmon, host_sensors_.temperature_sensors[item]);
        if (millikelvin.has_value()) {
            put_reading(readings, item, reading_item(*millikelvin, multiplier));
            ++read;
        }
    }
    return read;
}

void AvbEntityKit::publish_cpu_usage()
{
    if (!host_sensors_.cpu_usage.has_value()) {
        return;
    }
    auto const& control = *host_sensors_.cpu_usage;
    auto const now = read_cpu_times(config_.sensors_cpu_times);
    auto readings = current_readings(control.index);
    size_t const read = take_cpu_usages(readings, std::exchange(host_sensors_.cpu_times, now), now, control.multiplier);
    publish_readings(control.index, readings, read == readings.size() / READING_ITEM_OCTETS);
}

}  // namespace statusbar::avb_entity
