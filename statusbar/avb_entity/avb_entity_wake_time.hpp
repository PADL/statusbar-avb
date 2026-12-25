#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_wake_time.hpp
/// @brief The time of the media thread's latest wake, as the thread told it.
///
/// An entity's media thread wakes at an instant of the gPTP time its media clock runs on, and
/// does the work of that wake. Code on other threads needs that instant as its "now", and reads
/// no clock: the reactor path's stream input counts stamp a frame's presentation time against
/// it, the tunnel looks its timestamps up at it. So the media thread tells it, first thing in
/// each wake (tell_gptp_wake() of the kit, or of a stream class an entity drives itself), and
/// each class that needs it keeps a WakeTime of its own.
///
/// A WakeTime is one count of nanoseconds, so a reader on another thread sees a whole instant,
/// the latest or the one before. The count zero stands for "no wake yet": a wake at exactly 0 ns
/// reads as none until the next wake.
///
/// The older constructors take a std::atomic<int64_t> the entity stores each wake's nanoseconds
/// into. A WakeTime made with one reads it until it is first told a wake; from then on what it
/// was told is what it reads. One made for a class that is given no such count is made with
/// never_stored().

#include "statusbar/ptpclient/ptpclient_media_clock.hpp"

#include <atomic>
#include <cstdint>
#include <optional>

namespace statusbar::avb_entity {

/// The gPTP clock an entity's media clock runs on: the clock of the media clock generator's time
/// points. What tells and reads a wake names this, and no gPTP domain.
using MediaGptpClock = ptpclient::MediaClockGenerator::TimePoint::clock;

/// One thread tells (the media thread); any thread reads, at any time. The wake is one count in a
/// std::atomic<int64_t>, so a reader gets a whole value that was told, and this class takes no lock
/// of its own. What a load costs is the platform's: one instruction where the processor has 64-bit
/// atomics, and so never a wait; where it has none (ARMv7-M, built with STATUSBAR_ATOMIC64=lock),
/// itc's short critical section around the two words (on Zephyr a kernel spinlock, which masks
/// interrupts), held for a few instructions by whoever is in it.
///
/// @tparam Clock the clock the wakes are on (a realtime::Clock)
template <typename Clock>
class WakeTime
{
  public:
    using time_point = typename Clock::time_point;

    /// Reads @p entity_count, nanoseconds on Clock with zero for none, until it is first told a wake.
    /// @p entity_count is bound: it outlives this.
    explicit WakeTime(std::atomic<int64_t> const& entity_count) noexcept
        : entity_count_{entity_count}
    {}
    WakeTime(WakeTime const&) = delete;
    auto operator=(WakeTime const&) -> WakeTime& = delete;
    WakeTime(WakeTime&&) = delete;
    auto operator=(WakeTime&&) -> WakeTime& = delete;
    ~WakeTime() = default;

    /// A count nothing stores into, for a WakeTime that is only ever told.
    [[nodiscard]] static auto never_stored() noexcept -> std::atomic<int64_t>& { return never_stored_; }

    /// The media thread, first thing in each wake.
    void tell(time_point const wake) noexcept { told_ns_.store(Clock::to_ns(wake), std::memory_order_relaxed); }

    /// What was told no longer holds: until the next tell() there is none, as before the first.
    void forget() noexcept { told_ns_.store(0, std::memory_order_relaxed); }

    /// The latest wake in nanoseconds, zero for none. Any thread, at any time: one or two atomic loads.
    [[nodiscard]] auto ns() const noexcept -> int64_t
    {
        int64_t const told = told_ns_.load(std::memory_order_relaxed);
        return told != 0 ? told : entity_count_.load(std::memory_order_relaxed);
    }

    /// ns(), spelled as the count this stands in for is read. The order is not used.
    [[nodiscard]] auto load(std::memory_order /*order*/) const noexcept -> int64_t { return ns(); }

    /// The latest wake; nothing before the first. Any thread, at any time: one or two atomic loads.
    [[nodiscard]] auto last() const noexcept -> std::optional<time_point>
    {
        int64_t const latest = ns();
        return latest == 0 ? std::nullopt : std::optional{Clock::from_ns(latest)};
    }

  private:
    static inline constinit std::atomic<int64_t> never_stored_{0};

    std::atomic<int64_t> told_ns_{0};
    std::atomic<int64_t> const& entity_count_;
};

}  // namespace statusbar::avb_entity
