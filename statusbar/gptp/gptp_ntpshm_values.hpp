#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The values an NTP shared memory reader takes from outside, as functions
/// that build everywhere: the segment index a command line or a device path
/// names, and the time a segment's sample gives.

#include "statusbar/gptp/gptp_time_util.hpp"
#include "statusbar/safe_arith/safe_arith.hpp"

#include <charconv>
#include <cstdint>
#include <optional>
#include <string_view>
#include <system_error>

namespace statusbar::gptp {

/// The last NTP shared memory segment a reader attaches to. A segment's key
/// is the key of segment 0 and its index, and with this limit the sum is a
/// key of that family.
inline constexpr int NTPSHM_MAX_SEGMENT = 255;

/// Whether @p segment is the index of a segment a reader attaches to.
[[nodiscard]] constexpr auto is_ntpshm_segment(int64_t const segment) noexcept -> bool
{
    return (segment >= 0) && (segment <= NTPSHM_MAX_SEGMENT);
}

/// The segment index @p text names: decimal digits and nothing else, of an
/// index a reader attaches to. None for anything else.
[[nodiscard]] inline auto ntpshm_segment_of(std::string_view const text) noexcept -> std::optional<int>
{
    int segment = 0;
    char const* const end = text.data() + text.size();
    auto const parsed = std::from_chars(text.data(), end, segment);
    bool const whole = (parsed.ec == std::errc{}) && (parsed.ptr == end);
    return (whole && is_ntpshm_segment(segment)) ? std::optional<int>{segment} : std::nullopt;
}

/// @p now_ns on the local clock as the time of a reference clock, through a
/// pair of readings taken together: the reference read @p reference_ns when
/// the local clock read @p local_ns. None when a step does not fit 64 bits
/// or the result is no time (is_time_ns()).
[[nodiscard]] constexpr auto time_through_pair_ns(int64_t const reference_ns, int64_t const local_ns, int64_t const now_ns) noexcept
    -> std::optional<int64_t>
{
    if (!can_subtract(local_ns, reference_ns)) {
        return std::nullopt;
    }
    int64_t const offset_ns = local_ns - reference_ns;
    if (!can_subtract(now_ns, offset_ns)) {
        return std::nullopt;
    }
    return is_time_ns(now_ns - offset_ns) ? std::optional<int64_t>{now_ns - offset_ns} : std::nullopt;
}

}  // namespace statusbar::gptp
