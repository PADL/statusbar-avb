#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Test doubles for the time a tunnel is handed: a system clock and a time
/// reference whose every answer the test sets. Neither reads a clock. For
/// tests only.

#include "statusbar/realtime/realtime.hpp"
#include "statusbar/realtime/realtime_clock_sample.hpp"
#include "statusbar/udptun/udptun_system_clock.hpp"
#include "statusbar/udptun/udptun_time_reference.hpp"

#include <cstdint>
#include <functional>
#include <vector>

namespace statusbar::udptun {

/// A system clock that reads what the test says. A pair is exact unless the
/// test gives it a read error: the reading belongs to `raw`, known to
/// `read_error`, which is half the bracket a real read would have had.
class MadeUpSystemClock final : public SystemClock
{
  public:
    /// The CLOCK_MONOTONIC_RAW instant of the next pair.
    realtime::MonotonicRawClock::time_point raw{};

    /// What the system clock reads then, less that instant's count.
    realtime::Nanoseconds utc_ahead_of_raw{0};

    /// How well the next pair's reading is placed on RAW.
    realtime::Nanoseconds read_error{0};

    /// What the keeper says.
    realtime::ClockErrorReport report{.synchronized = true, .max_error = realtime::Nanoseconds{1'000}};

    int pairs_read{0};
    int reports_read{0};

    [[nodiscard]] auto read_pair() noexcept -> realtime::RawSample<realtime::UtcClock::time_point> override
    {
        ++pairs_read;
        auto const utc = realtime::UtcClock::from_ns(realtime::MonotonicRawClock::to_ns(raw) + utc_ahead_of_raw.count());
        return {.when = {.time = raw, .accuracy = read_error, .epoch = 0}, .value = utc};
    }

    [[nodiscard]] auto read_report() noexcept -> realtime::ClockErrorReport override
    {
        ++reports_read;
        return report;
    }
};

/// A time reference that answers what the test says: the wire time is the
/// CLOCK_MONOTONIC_RAW count plus `ahead_of_raw`.
class MadeUpReference final : public TimeReference
{
  public:
    realtime::Nanoseconds ahead_of_raw{0};
    realtime::Nanoseconds accuracy{100};
    uint64_t epoch{0};
    TimeReferenceQuality answers{.has_link = true};
    bool is_ready{true};
    std::vector<int> sockets{};

    /// Called at the end of each service(), on the thread that serves: a
    /// test that runs a whole session does its own part of each pass here.
    std::function<void()> each_pass{};

    int services{0};
    int wires{0};
    int stops{0};
    realtime::MonotonicRawClock::time_point last_service{};

    [[nodiscard]] auto name() const noexcept -> std::string_view override { return "made-up"; }

    [[nodiscard]] auto wire(realtime::MonotonicRawClock::time_point const raw) noexcept -> BoundedWireTime override
    {
        ++wires;
        return {
            .time = WireTimeline::from_ns(realtime::MonotonicRawClock::to_ns(raw) + ahead_of_raw.count()),
            .accuracy = accuracy,
            .epoch = epoch};
    }

    void service(realtime::MonotonicRawClock::time_point const raw) noexcept override
    {
        ++services;
        last_service = raw;
        if (each_pass) {
            each_pass();
        }
    }

    [[nodiscard]] auto ready() const noexcept -> bool override { return is_ready; }
    [[nodiscard]] auto quality() const noexcept -> TimeReferenceQuality override { return answers; }
    [[nodiscard]] auto wait_on() const noexcept -> std::span<int const> override { return sockets; }
    void stop() noexcept override { ++stops; }
};

}  // namespace statusbar::udptun
