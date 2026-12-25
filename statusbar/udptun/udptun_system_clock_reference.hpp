#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The time reference that is the system clock: the wire time is UTC as the
/// operating system keeps it, or that moved by a fixed offset, as TAI is.
/// Both ends are then as close as their time daemons hold them.
///
/// The wire time is CLOCK_MONOTONIC_RAW carried through a mapping
/// (SystemClockMapping) that is learned from pairs of the two clocks, four
/// times a second. So a stamp reads no clock, one odd pair changes nothing,
/// a step of the system clock is a new timeline, and a clock on the move is
/// not measured by: the reference then says its mapping is not settled.
/// It has no master link.

#include "statusbar/udptun/udptun_system_clock.hpp"
#include "statusbar/udptun/udptun_system_clock_mapping.hpp"
#include "statusbar/udptun/udptun_time_reference.hpp"
#include "statusbar/udptun/udptun_wire_clock.hpp"

#include <memory>

namespace statusbar::udptun {

/// How the system clock's error is taken to grow, and how it is mapped.
struct SystemClockReferenceSettings
{
    /// How fast the clock's worst-case error grows from its time daemon's
    /// last update, in parts per billion.
    uint32_t holdover_drift_ppb{realtime::DEFAULT_HOLDOVER_DRIFT_PPB};

    /// An error the daemon's own report does not show, added to its bound
    /// at every update.
    realtime::Nanoseconds fixed_error{0};

    /// What is added to the system clock's time to make the wire's:
    /// nothing for UTC, TAI minus UTC where the ends stamp with TAI.
    realtime::Nanoseconds wire_offset{0};

    /// The tuning of the filter that learns the mapping.
    ptpclient::KalmanRatioTracker::Config mapping_filter{SystemClockMapping::Config{}.filter};
};

class SystemClockReference final : public TimeReference
{
  public:
    /// The name the reference is offered under, and its name where the wire
    /// time is the system clock's own.
    static constexpr std::string_view NAME{"realtime"};

    /// Its name where the wire time is moved by an offset.
    static constexpr std::string_view OFFSET_NAME{"gps-tai over realtime"};

    /// How often a pair is taken.
    static constexpr realtime::Nanoseconds PAIR_INTERVAL{250'000'000};

    /// How many readings of the system clock a pair is chosen from.
    static constexpr uint32_t PAIR_TRIES{3};

    /// @param clock Where the system clock is read
    /// @param settings How its error grows and how it is mapped
    SystemClockReference(std::unique_ptr<SystemClock> clock, SystemClockReferenceSettings const& settings);

    [[nodiscard]] auto name() const noexcept -> std::string_view override { return name_; }

    /// The mapping's time at @p raw. No clock is read.
    [[nodiscard]] auto wire(realtime::MonotonicRawClock::time_point const raw) noexcept -> BoundedWireTime override
    {
        return mapping_.wire(raw);
    }

    /// Asks after the system clock's keeper, and takes a pair when one is due.
    void service(realtime::MonotonicRawClock::time_point raw) noexcept override;

    /// Whether the mapping has its first three pairs.
    [[nodiscard]] auto ready() const noexcept -> bool override { return mapping_.ready(); }

    [[nodiscard]] auto quality() const noexcept -> TimeReferenceQuality override;
    [[nodiscard]] auto wait_on() const noexcept -> std::span<int const> override { return {}; }
    void stop() noexcept override {}

  private:
    [[nodiscard]] auto pair_due(realtime::MonotonicRawClock::time_point now) const noexcept -> bool;

    std::unique_ptr<SystemClock> clock_;
    SystemClockWatch watch_;
    SystemClockMapping mapping_;
    std::string_view name_;
    realtime::MonotonicRawClock::time_point last_pair_at_{};
    bool pair_taken_{false};
};

/// The system clock as the operating system keeps it, as a time reference.
/// @param settings How its error grows and how it is mapped
[[nodiscard]] auto make_system_clock_reference(SystemClockReferenceSettings const& settings) -> std::unique_ptr<TimeReference>;

/// Offer the system clock under SystemClockReference::NAME.
/// @param settings How its error grows and how it is mapped; it must outlive @p menu
void offer_system_clock_reference(TimeReferenceMenu& menu, SystemClockReferenceSettings const& settings);

}  // namespace statusbar::udptun
