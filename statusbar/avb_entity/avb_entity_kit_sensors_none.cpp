// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The kit's host sensors in a build with STATUSBAR_HOST_SENSORS=none (avb's
/// cmake/avb_platform_choices.cmake), for a host with no kernel hardware monitors and no
/// /proc/stat. The model's temperature and CPU usage CONTROLs stay, and are marked unknown once,
/// at the first poll: there is never a reading to put in them. Nothing here reads a file, so the
/// build links no file system for its sensors. avb_entity_kit_sensors.cpp is the procfs choice.

#include "statusbar/avb_entity/avb_entity_kit.hpp"

#include <cstdint>
#include <initializer_list>

namespace statusbar::avb_entity {

auto host_sensors_are_read() noexcept -> bool
{
    return false;
}

void AvbEntityKit::poll_host_sensors(int64_t const now_ns)
{
    // The first poll is the only one: what it marks stays so.
    if (next_host_sensor_poll_ns_.has_value()) {
        return;
    }
    next_host_sensor_poll_ns_ = now_ns;
    for (auto const symbol : {TEMPERATURE_SYMBOL, CPU_USAGE_SYMBOL}) {
        if (auto const control = reading_control(symbol); control.has_value()) {
            storage_handler_.set_control_values_unknown(control->index, true);
        }
    }
}

}  // namespace statusbar::avb_entity
