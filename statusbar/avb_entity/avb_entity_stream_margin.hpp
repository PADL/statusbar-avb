#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_stream_margin.hpp
/// @brief STATUSBAR_STREAM_MARGIN=stats, the default (cmake/avb_platform_choices.cmake): a
/// listener keeps each AVTPDU's presentation margin in its statistics and histogram, besides the
/// LATE_TIMESTAMP and EARLY_TIMESTAMP counters. Included through
/// avb_entity_stream_margin_chosen.hpp, which the build writes.

namespace statusbar::avb_entity {

/// Whether tally_presentation_margin() keeps the margin's statistics and histogram.
inline constexpr bool KEEP_MARGIN_STATS = true;

}  // namespace statusbar::avb_entity
