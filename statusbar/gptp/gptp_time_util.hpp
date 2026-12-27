#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Shared gPTP time utilities used by multiple translation units.

#include "statusbar/gptp/gptp_base.hpp"
#include "statusbar/safe_arith/safe_arith.hpp"

#include <algorithm>
#include <cstdint>
#include <optional>

namespace statusbar::gptp {

/// Valid gPTP logMessageInterval range (IEEE 802.1AS-2020 Clause 10.6.2.1).
inline constexpr int8_t k_log_interval_min = -7;
inline constexpr int8_t k_log_interval_max = 7;

/// Clamp a log2 message-interval exponent to the valid range. Config values are
/// pre-validated to this range, but a value taken from a received message header
/// (e.g. a Sync's logMessageInterval) is NOT -- an out-of-range exponent would
/// push the pow()/int64 conversion into undefined behaviour (large positive) or
/// arm a zero-length timeout (large negative). Clamp before converting.
[[nodiscard]] constexpr auto clamp_log_interval(int8_t log_interval) noexcept -> int8_t
{
    return std::clamp<int8_t>(log_interval, k_log_interval_min, k_log_interval_max);
}

/// Convert a gptp::Timestamp (6 byte seconds + 4 byte nanos) to a
/// signed int64 nanoseconds value. Only differences between timestamps
/// matter for rate ratio math. For realistic PTP timestamps (post-2000
/// TAI) this is ~2^30 seconds x 10^9 ≈ 2^60 ns, well within int64 range.
inline auto ts_to_ns(Timestamp const& ts) noexcept -> int64_t
{
    int64_t const secs = static_cast<int64_t>(ts.seconds());
    int64_t const ns = static_cast<int64_t>(ts.nanos());
    return (secs * 1'000'000'000LL) + ns;
}

/// One past the latest time, in nanoseconds, that this module takes from a
/// message or from the kernel: 2^62. The difference of two times below it
/// fits 64 bits.
inline constexpr int64_t TIME_LIMIT_NS = int64_t{1} << 62U;

/// Whether @p ns is a time: 0 or later, and before TIME_LIMIT_NS.
[[nodiscard]] constexpr auto is_time_ns(int64_t const ns) noexcept -> bool
{
    return (ns >= 0) && (ns < TIME_LIMIT_NS);
}

/// A message's timestamp in nanoseconds; none when it is no time: a second
/// or more of nanoseconds, or seconds that are not below the whole seconds
/// in TIME_LIMIT_NS.
[[nodiscard]] inline auto wire_time_ns(Timestamp const& ts) noexcept -> std::optional<int64_t>
{
    constexpr uint64_t MAX_SECONDS = static_cast<uint64_t>(TIME_LIMIT_NS) / 1'000'000'000U;
    if ((ts.nanos() >= 1'000'000'000U) || (ts.seconds() >= MAX_SECONDS)) {
        return std::nullopt;
    }
    return ts_to_ns(ts);
}

/// Whether @p sec seconds and @p nsec nanoseconds, as a kernel's timespec
/// holds a clock reading or a packet's timestamp, are a time: neither is
/// negative, the nanoseconds are less than a second, and the seconds are
/// below the whole seconds in TIME_LIMIT_NS.
[[nodiscard]] constexpr auto is_kernel_time(int64_t const sec, int64_t const nsec) noexcept -> bool
{
    constexpr int64_t MAX_SECONDS = TIME_LIMIT_NS / 1'000'000'000LL;
    return (sec >= 0) && (sec < MAX_SECONDS) && (nsec >= 0) && (nsec < 1'000'000'000LL);
}

/// A kernel's clock reading or packet timestamp in nanoseconds; none when
/// it is no time (is_kernel_time()).
[[nodiscard]] constexpr auto kernel_time_ns(int64_t const sec, int64_t const nsec) noexcept -> std::optional<int64_t>
{
    return is_kernel_time(sec, nsec) ? std::optional<int64_t>{(sec * 1'000'000'000LL) + nsec} : std::nullopt;
}

/// Whether @p ns, a count of nanoseconds held in a double, is a number
/// within TIME_LIMIT_NS of zero, so that it converts to int64. A NaN is not.
[[nodiscard]] constexpr auto converts_to_ns(double const ns) noexcept -> bool
{
    constexpr auto LIMIT = static_cast<double>(TIME_LIMIT_NS);
    return (ns > -LIMIT) && (ns < LIMIT);
}

/// @p a + @p b + @p c; none when a sum on the way does not fit 64 bits.
[[nodiscard]] constexpr auto checked_sum_ns(int64_t const a, int64_t const b, int64_t const c) noexcept -> std::optional<int64_t>
{
    if ((!can_add(a, b)) || (!can_add(a + b, c))) {
        return std::nullopt;
    }
    return a + b + c;
}

/// @p time_ns moved by @p step_ns; none when there is no time to move, the
/// sum does not fit 64 bits, or the result is no time (is_time_ns()).
[[nodiscard]] constexpr auto stepped_time_ns(std::optional<int64_t> const time_ns, int64_t const step_ns) noexcept
    -> std::optional<int64_t>
{
    if ((!time_ns.has_value()) || (!can_add(*time_ns, step_ns))) {
        return std::nullopt;
    }
    return is_time_ns(*time_ns + step_ns) ? std::optional<int64_t>{*time_ns + step_ns} : std::nullopt;
}

}  // namespace statusbar::gptp
