#pragma once
// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// How many streams per direction the 1722.1 ACMP state machines hold.
///
/// An entity makes one talker context and one listener context, each with a
/// place for every stream of its model, and a model may have as many streams
/// per direction as the build allows (srp/srp_capacity.hpp). The contexts are
/// sized from that same number, so no model the build accepts asks them for
/// a stream they have no place for. 32 is the least: what the contexts held
/// before the number came from the build.

#include "statusbar/srp/srp_capacity.hpp"

#include <algorithm>
#include <cstddef>

namespace statusbar::atdecc {

/// Streams per direction an ACMP talker or listener context has a place for.
inline constexpr size_t AcmpStreamCapacity = std::max<size_t>(32, statusbar::srp::MAX_ENTITY_STREAMS);

}  // namespace statusbar::atdecc
