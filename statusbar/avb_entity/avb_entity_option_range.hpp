#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_option_range.hpp
/// @brief The range an option's value is held to.
///
/// An option's setter is handed a value and cannot refuse it. A setter that
/// narrows or scales the value takes it through option_in_range() or
/// option_as(), which note the option when the value is outside what the
/// setter can hold. Once the command line and the configuration file are read
/// the tool asks report_option_out_of_range(), and does not start when an
/// option was noted.

#include "statusbar/safe_arith/safe_arith.hpp"

#include <concepts>
#include <cstdio>
#include <print>
#include <string_view>
#include <type_traits>
#include <utility>

namespace statusbar::avb_entity {

/// The first option given a value outside its range; none when `first` is empty.
struct OptionRangeNote
{
    std::string_view first{};
};

/// @p value when it is from @p lowest to @p highest. Otherwise @p lowest, and
/// @p name is noted in @p note when no option was noted before it. @p name is
/// kept as it is given: a string literal.
template <std::integral T>
[[nodiscard]] constexpr auto option_in_range(
    OptionRangeNote& note,
    std::string_view const name,
    T const value,
    std::type_identity_t<T> const lowest,
    std::type_identity_t<T> const highest) noexcept -> T
{
    if ((value >= lowest) && (value <= highest)) {
        return value;
    }
    if (note.first.empty()) {
        note.first = name;
    }
    return lowest;
}

/// @p value as a To when a To can hold it. Otherwise zero, and @p name is
/// noted in @p note when no option was noted before it. @p name is kept as it
/// is given: a string literal.
template <std::integral To, std::integral From>
[[nodiscard]] constexpr auto option_as(OptionRangeNote& note, std::string_view const name, From const value) noexcept -> To
{
    if (std::in_range<To>(value)) {
        return static_cast<To>(value);
    }
    if (note.first.empty()) {
        note.first = name;
    }
    return To{};
}

/// @p value times @p scale when the product fits a T. Otherwise zero, and
/// @p name is noted in @p note when no option was noted before it. @p name is
/// kept as it is given: a string literal.
template <std::integral T>
[[nodiscard]] constexpr auto option_scaled(
    OptionRangeNote& note, std::string_view const name, T const value, std::type_identity_t<T> const scale) noexcept -> T
{
    if (can_multiply(value, scale)) {
        return static_cast<T>(value * scale);
    }
    if (note.first.empty()) {
        note.first = name;
    }
    return T{};
}

/// Say on stderr which option was given a value outside its range, when one was.
/// @return Whether one was: the tool does not start
inline auto report_option_out_of_range(OptionRangeNote const& note) -> bool
{
    if (note.first.empty()) {
        return false;
    }
    std::print(stderr, "Error: --{} has a value outside the range it can have\n", note.first);
    return true;
}

}  // namespace statusbar::avb_entity
