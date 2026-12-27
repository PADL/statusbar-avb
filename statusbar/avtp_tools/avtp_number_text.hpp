#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The numbers a capture tool reads from its command line as text: a 64-bit count in decimal, or
/// in hex after 0x.

#include "statusbar/safe_arith/safe_arith.hpp"

#include <cstdint>
#include <optional>
#include <string_view>

namespace statusbar::avtp_tools {

/// @p value with one more @p digit after it in @p base, or nothing when that is past 64 bits.
[[nodiscard]] constexpr auto with_digit(uint64_t const value, uint64_t const base, uint64_t const digit) noexcept
    -> std::optional<uint64_t>
{
    if ((!can_multiply(value, base)) || (!can_add(value * base, digit))) {
        return std::nullopt;
    }
    return (value * base) + digit;
}

// Accumulates digits in the given base (10 or 16) into out. False at the
// first character that is not a digit of that base, and at the digit that
// takes the number past 64 bits.
[[nodiscard]] constexpr auto parse_digits(std::string_view digits, int base, uint64_t& out) noexcept -> bool
{
    out = 0;
    for (char const c : digits) {
        int digit = -1;
        if ((c >= '0') && (c <= '9')) {
            digit = c - '0';
        } else if ((base == 16) && (c >= 'a') && (c <= 'f')) {
            digit = 10 + (c - 'a');
        } else if ((base == 16) && (c >= 'A') && (c <= 'F')) {
            digit = 10 + (c - 'A');
        }
        if ((digit < 0) || (digit >= base)) {
            return false;
        }
        auto const next = with_digit(out, static_cast<uint64_t>(base), static_cast<uint64_t>(digit));
        if (!next) {
            return false;
        }
        out = *next;
    }
    return true;
}

[[nodiscard]] constexpr auto parse_hex_or_decimal_u64(std::string_view s, uint64_t& out) noexcept -> bool
{
    if (s.empty()) {
        return false;
    }
    if ((s.size() > 2) && (s[0] == '0') && ((s[1] == 'x') || (s[1] == 'X'))) {
        return parse_digits(s.substr(2), 16, out);
    }
    return parse_digits(s, 10, out);
}

}  // namespace statusbar::avtp_tools
