#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Test support for the STATUSBAR_MAX_AVB_INTERFACES build option: a test of
/// a second AVB interface skips in a build with room for one, and is counted
/// as skipped, not passed.

#include "statusbar/nanoavb/nanoavb_capacity.hpp"
#include "statusbar/test/test.hpp"

/// Skip the test when the build has no room for a second AVB interface.
#define SKIP_WITHOUT_SECOND_AVB_INTERFACE()                                                                                        \
    do {                                                                                                                           \
        if constexpr (::statusbar::nanoavb::MAX_AVB_INTERFACES < 2) {                                                              \
            SKIP("needs a second AVB interface: built with STATUSBAR_MAX_AVB_INTERFACES=1");                                       \
        }                                                                                                                          \
    } while (0)
