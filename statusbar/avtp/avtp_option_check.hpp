#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Range tests for the numbers a command line tool takes from its options. An option is read
/// as a 64-bit number or a double, and the tool then needs it as an index of fewer bits, or
/// scales it to another unit: the number is tested here before it is cut or scaled, and a tool
/// that was given one it cannot use says which option and does not start.

#include <concepts>
#include <cstdint>
#include <cstdio>
#include <string_view>
#include <utility>

namespace statusbar::avtp {

/// The longest time a tool takes in a millisecond option: 366 days. Its nanoseconds, and a
/// monotonic clock reading added to them, are far inside 64 bits.
inline constexpr int64_t OPTION_MS_MAX = 366LL * 24 * 60 * 60 * 1000;

/// The longest time a tool takes in a seconds option: the same 366 days.
inline constexpr double OPTION_SECONDS_MAX = 366.0 * 24 * 60 * 60;

/// Tests each number a tool takes from its command line and notes the first option whose number
/// the tool cannot use. The tool gives every number it reads to narrow() or within() and, once
/// the command line is parsed, refuses to start when refused() names an option.
class OptionCheck
{
  public:
    /// @p value as a T. When a T cannot hold it: T{}, and option @p name is noted.
    /// @param name The option's name, without the dashes; a string that outlives this object.
    template <std::integral T>
    [[nodiscard]] constexpr auto narrow(std::string_view const name, int64_t const value) noexcept -> T
    {
        if (!std::in_range<T>(value)) {
            note(name);
            return T{};
        }
        return static_cast<T>(value);
    }

    /// @p value when it is from @p lowest to @p highest. Else @p lowest, and option @p name is
    /// noted; a double that is not a number is outside every range.
    /// @param name The option's name, without the dashes; a string that outlives this object.
    template <typename T>
        requires std::integral<T> || std::floating_point<T>
    [[nodiscard]] constexpr auto within(std::string_view const name, T const value, T const lowest, T const highest) noexcept -> T
    {
        if (!((value >= lowest) && (value <= highest))) {
            note(name);
            return lowest;
        }
        return value;
    }

    /// The option noted first, or an empty name when every number could be used.
    [[nodiscard]] constexpr auto refused() const noexcept -> std::string_view { return refused_; }

  private:
    constexpr void note(std::string_view const name) noexcept
    {
        if (refused_.empty()) {
            refused_ = name;
        }
    }

    std::string_view refused_{};
};

/// Says on stderr which option @p check refused, as a tool's other usage errors are said.
/// @return true when an option was refused: the tool prints its usage and does not start.
inline auto report_refused_option(OptionCheck const& check) -> bool
{
    auto const name = check.refused();
    if (name.empty()) {
        return false;
    }
    std::fprintf(stderr, "Error: the value of --%.*s is out of range\n", static_cast<int>(name.size()), name.data());
    return true;
}

}  // namespace statusbar::avtp
