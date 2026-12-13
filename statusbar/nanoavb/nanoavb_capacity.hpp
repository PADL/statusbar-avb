#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// How many AVB interfaces an entity built on this stack may run at most:
/// the upper bound of every per-interface table in nanoavb and avb_entity.
///
/// It is avb's STATUSBAR_MAX_AVB_INTERFACES build option, carried by a header
/// the build generates and installs beside this one, so a library and every
/// program built against it see the same value. Its default, 2, is Milan
/// redundancy's primary and secondary (Milan v1.3 8.2). A build for a device
/// with one network port sets 1 and keeps no room for a second. A tree built
/// without that header (an application that compiles the sources itself, as
/// a microcontroller build does) gets 2 unless it defines the macro.

#if __has_include("statusbar/nanoavb/nanoavb_capacity_config.hpp")
#    include "statusbar/nanoavb/nanoavb_capacity_config.hpp"
#endif

#ifndef STATUSBAR_MAX_AVB_INTERFACES
#    define STATUSBAR_MAX_AVB_INTERFACES 2
#endif

#include <cstddef>

namespace statusbar::nanoavb {

/// The AVB interfaces one entity runs at most. Each has its own ADP
/// advertiser, MVRP and MSRP (NanoAvbComponents::add_avb_interface()).
inline constexpr size_t MAX_AVB_INTERFACES = STATUSBAR_MAX_AVB_INTERFACES;

static_assert(
    MAX_AVB_INTERFACES >= 1 && MAX_AVB_INTERFACES <= 2,
    "STATUSBAR_MAX_AVB_INTERFACES is 1 or 2: one network, or Milan's primary and secondary");

}  // namespace statusbar::nanoavb
