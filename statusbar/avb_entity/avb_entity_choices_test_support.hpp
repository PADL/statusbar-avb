#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Test support for avb's platform choices (cmake/avb_platform_choices.cmake): a test of what a
/// choice leaves out skips in a build that made it, and is counted as skipped, not passed.

#include "statusbar/avb_entity/avb_entity_kit.hpp"
#include "statusbar/avb_entity/avb_entity_state_dir.hpp"
#include "statusbar/test/test.hpp"

/// Skip the test when the build keeps no state across a restart.
#define SKIP_WITHOUT_STATE_STORE()                                                                                                 \
    do {                                                                                                                           \
        if (!::statusbar::avb_entity::entity_state_is_kept()) {                                                                    \
            SKIP("keeps no state: built with STATUSBAR_STATE_STORE=none");                                                         \
        }                                                                                                                          \
    } while (0)

/// Skip the test when the build reads no host sensors.
#define SKIP_WITHOUT_HOST_SENSORS()                                                                                                \
    do {                                                                                                                           \
        if (!::statusbar::avb_entity::host_sensors_are_read()) {                                                                   \
            SKIP("reads no host sensors: built with STATUSBAR_HOST_SENSORS=none");                                                 \
        }                                                                                                                          \
    } while (0)
