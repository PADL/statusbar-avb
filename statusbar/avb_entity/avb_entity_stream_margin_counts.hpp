#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_stream_margin_counts.hpp
/// @brief STATUSBAR_STREAM_MARGIN=counts (cmake/avb_platform_choices.cmake): a listener keeps the
/// LATE_TIMESTAMP and EARLY_TIMESTAMP counters alone, and no statistics or histogram of the margin,
/// whose 64-bit atomics take a lock each on a processor without them. The exit report's margin
/// lines and the margin CSV are then empty. Included through avb_entity_stream_margin_chosen.hpp,
/// which the build writes.

namespace statusbar::avb_entity {

/// Whether tally_presentation_margin() keeps the margin's statistics and histogram.
inline constexpr bool KEEP_MARGIN_STATS = false;

}  // namespace statusbar::avb_entity
