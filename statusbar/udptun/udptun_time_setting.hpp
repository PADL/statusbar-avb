#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/safe_arith/safe_arith.hpp"

#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace statusbar::udptun {

/// Lengths of time as a person gives them to a program: a count of
/// milliseconds or microseconds, or seconds as a real number. The session
/// counts nanoseconds, and a count large enough does not fit there. These
/// turn one into the other and say when it does not fit, so a program can
/// refuse to start on such a setting.

/// A setting given as @p count of a unit that is @p ns_per_unit nanoseconds
/// long, as nanoseconds. Nothing when that many nanoseconds cannot be held.
[[nodiscard]] constexpr auto setting_ns(int64_t const count, int64_t const ns_per_unit) noexcept -> std::optional<int64_t>
{
    return can_multiply(count, ns_per_unit) ? std::optional<int64_t>{count * ns_per_unit} : std::nullopt;
}

/// setting_ns() for a field that cannot say "none": a setting too large is
/// the largest count there is, and one too far below zero the smallest. A
/// program that takes its settings from a person checks them with
/// first_time_setting_out_of_range() and does not start on one.
[[nodiscard]] constexpr auto setting_ns_held(int64_t const count, int64_t const ns_per_unit) noexcept -> int64_t
{
    bool const below_zero = (count < 0) != (ns_per_unit < 0);
    int64_t const end = below_zero ? std::numeric_limits<int64_t>::min() : std::numeric_limits<int64_t>::max();
    return setting_ns(count, ns_per_unit).value_or(end);
}

/// Milliseconds as microseconds. A count too large to hold is the largest
/// there is.
[[nodiscard]] constexpr auto microseconds_from_ms(uint64_t const milliseconds) noexcept -> uint64_t
{
    constexpr uint64_t PER_MS = 1'000U;
    return can_multiply(milliseconds, PER_MS) ? (milliseconds * PER_MS) : std::numeric_limits<uint64_t>::max();
}

/// A count that has no sign, as one that has. A count above the largest
/// signed one is the largest signed one.
[[nodiscard]] constexpr auto signed_count(uint64_t const count) noexcept -> int64_t
{
    constexpr auto MOST = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    return static_cast<int64_t>((count > MOST) ? MOST : count);
}

/// A length of time given in seconds as a real number. Nothing when it is
/// below zero, is not a number, or is longer than nanoseconds can count
/// (about 292 years).
[[nodiscard]] constexpr auto setting_from_seconds(double const seconds) noexcept -> std::optional<realtime::Nanoseconds>
{
    constexpr double MOST_SECONDS = 9.2e9;
    constexpr double NS_PER_SECOND = 1e9;
    // Neither comparison holds for a value that is not a number.
    bool const held = (seconds >= 0.0) && (seconds <= MOST_SECONDS);
    return held ? std::optional{realtime::Nanoseconds{static_cast<int64_t>(seconds * NS_PER_SECOND)}} : std::nullopt;
}

/// One setting that is a length of time: the name of its option, the count
/// given, and how many nanoseconds its unit is.
struct TimeSetting
{
    std::string_view name;
    int64_t count{0};
    int64_t ns_per_unit{1};
};

/// The name of the first of @p settings that cannot be held as nanoseconds,
/// or nothing when all of them can.
[[nodiscard]] constexpr auto first_time_setting_out_of_range(std::span<TimeSetting const> const settings) noexcept
    -> std::optional<std::string_view>
{
    for (TimeSetting const& setting : settings) {
        if (!setting_ns(setting.count, setting.ns_per_unit).has_value()) {
            return setting.name;
        }
    }
    return std::nullopt;
}

}  // namespace statusbar::udptun
