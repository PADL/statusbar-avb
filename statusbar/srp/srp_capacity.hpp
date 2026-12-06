#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// How many streams per direction an entity built on this stack may have,
/// the one number the stream tables of srp, nanoavb and avb_entity are sized
/// from.
///
/// It is avb's STATUSBAR_MAX_ENTITY_STREAMS build option, carried by a header
/// the build generates and installs beside this one, so a library and every
/// program built against it see the same value. Its default, 34, has room for
/// 16 redundant pairs and a CRF pair (Milan v1.3 8.2: a primary and a
/// secondary stream on two AVB interfaces). A tree built without that header
/// (an application that compiles the sources itself, as a microcontroller
/// build does) gets 8.

#if __has_include("statusbar/srp/srp_capacity_config.hpp")
#    include "statusbar/srp/srp_capacity_config.hpp"
#endif

#ifndef STATUSBAR_MAX_ENTITY_STREAMS
#    define STATUSBAR_MAX_ENTITY_STREAMS 8
#endif

#include <cstddef>

namespace statusbar::srp {

/// Streams per direction (talker or listener) of one entity.
inline constexpr size_t MAX_ENTITY_STREAMS = STATUSBAR_MAX_ENTITY_STREAMS;

static_assert(MAX_ENTITY_STREAMS >= 1 && MAX_ENTITY_STREAMS <= 1024, "STATUSBAR_MAX_ENTITY_STREAMS out of range");

}  // namespace statusbar::srp
