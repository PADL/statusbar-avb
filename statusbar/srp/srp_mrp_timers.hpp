#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

//
// Per-port MRP timer scheduler.
//
// Tracks four deadline-based timers — Join, Leave, LeaveAll, Periodic —
// and exposes next_deadline() for integration with any event loop. Three
// are the port's own; the Leave slot is the EARLIEST of the per-Registrar
// leavetimers (IEEE 802.1Q-2022 10.7.4.2 runs one per Registrar), which
// live on the attribute records and re-arm this slot as they expire.
// Monotonic std::chrono::steady_clock based; no OS timers, no threads.
//
// The participant is responsible for driving tick() at or after the
// deadlines it learns from next_deadline(). Expired timers are
// reported and then cleared; the caller decides whether to rearm.
//
// Timer durations come from a TimerConfig: IEEE 802.1Q Table 10-7 by
// default; a profile such as Milan sets its own.
//

#include "statusbar/seeded_random/seeded_random.hpp"
#include "statusbar/sm/sm.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace statusbar::srp::mrp {

using sm::Clock;
using sm::TimePoint;

/// MRP timer durations. The defaults are IEEE 802.1Q Table 10-7's, which are
/// also what the AVnu end station tests name: JoinTime 200 ms, LeaveTime
/// 1000 ms (the top of its 600 to 1000 ms), a leavealltimer drawn from
/// LeaveAllTime to 1.5 times LeaveAllTime (10 to 15 s), and a 1 s
/// periodictimer.
struct TimerConfig
{
    /// JoinTime (10.7.4.1): the wait for a transmit opportunity.
    std::chrono::milliseconds join_time{200};
    /// LeaveTime (10.7.4.2): how long a Registrar stays in LV for a re-Join.
    std::chrono::milliseconds leave_time{1000};
    /// The leavealltimer (10.7.4.3) is drawn uniformly from
    /// [leave_all_time_min, leave_all_time_max).
    std::chrono::milliseconds leave_all_time_min{10000};
    std::chrono::milliseconds leave_all_time_max{15000};
    /// The periodictimer (10.7.4.4).
    std::chrono::milliseconds periodic_time{1000};

    /// Every duration positive and the leavealltimer's range not empty.
    [[nodiscard]] constexpr auto valid() const noexcept -> bool
    {
        return join_time.count() > 0 && leave_time.count() > 0 && periodic_time.count() > 0 && leave_all_time_min.count() > 0 &&
            leave_all_time_max > leave_all_time_min;
    }

    friend auto operator==(TimerConfig const&, TimerConfig const&) -> bool = default;
};

/// Per-port MRP timer scheduler. Not thread-safe; a participant is
/// assumed to be driven from a single event loop thread.
class TimerScheduler
{
  public:
    /// The default durations (TimerConfig{}), under their earlier names.
    static constexpr auto JOIN_TIME = std::chrono::milliseconds(200);
    static constexpr auto LEAVE_TIME = std::chrono::milliseconds(1000);
    /// LeaveAllTime: the leavealltimer runs from this to 1.5 times this.
    static constexpr auto LEAVE_ALL_TIME_NOMINAL = std::chrono::milliseconds(10000);
    static constexpr auto PERIODIC_TIME = std::chrono::milliseconds(1000);

    /// Construct with @p config's durations, and with the seed the
    /// leavealltimer's random durations are drawn from.
    ///
    /// A @p seed other than 0 is used as given: it draws the same durations
    /// on every run and every system. With 0, the default, the scheduler
    /// takes a seed of its own from the program's global seed
    /// (seed_from_global()), so no caller has to carry a seed down to it and
    /// no two schedulers draw the same durations: ports that did would fire
    /// their LeaveAlls together, which is what the random draw is there to
    /// prevent. A test run has set the global seed, so its schedulers draw
    /// the same durations every time. A program that has not set it gets
    /// one from std::random_device the first time a scheduler is made.
    explicit TimerScheduler(uint64_t seed = 0, TimerConfig const& config = {});

    /// The durations the timers are armed with.
    [[nodiscard]] auto config() const noexcept -> TimerConfig const& { return config_; }

    /// Other durations from here on: a timer already running keeps its
    /// deadline and takes the new duration when it is next armed. An invalid
    /// @p config is refused and changes nothing.
    auto set_config(TimerConfig const& config) noexcept -> bool
    {
        if (!config.valid()) {
            return false;
        }
        config_ = config;
        return true;
    }

    // --- Idempotent starts --------------------------------------------
    // If the timer is already running, these are a no-op (deadline is
    // preserved). Mirrors mrp.c's start-if-not-running pattern.
    void start_join(TimePoint now) noexcept;
    void start_leaveall(TimePoint now);
    void start_periodic(TimePoint now) noexcept;

    // --- The Registrars' leavetimers ------------------------------------
    // A Registrar's leavetimer started at @p now, or one with a known
    // @p deadline: the slot keeps the earliest, so tick() reports when the
    // first Registrar is due and the participant looks at each record's
    // own deadline to see which.
    void start_leave(TimePoint now) noexcept;
    void start_leave_at(TimePoint deadline) noexcept;

    // --- Force rearm --------------------------------------------------
    // Unconditionally (re)sets the deadline, even if already running.
    void arm_join(TimePoint now) noexcept;
    void arm_leave(TimePoint now) noexcept;
    void arm_leaveall(TimePoint now);
    void arm_periodic(TimePoint now) noexcept;

    // --- Stops --------------------------------------------------------
    void stop_join() noexcept { join_.reset(); }
    void stop_leave() noexcept { leave_.reset(); }
    void stop_leaveall() noexcept { leaveall_.reset(); }
    void stop_periodic() noexcept { periodic_.reset(); }

    // --- Queries ------------------------------------------------------
    [[nodiscard]] auto join_running() const noexcept -> bool { return join_.has_value(); }
    [[nodiscard]] auto leave_running() const noexcept -> bool { return leave_.has_value(); }
    [[nodiscard]] auto leaveall_running() const noexcept -> bool { return leaveall_.has_value(); }
    [[nodiscard]] auto periodic_running() const noexcept -> bool { return periodic_.has_value(); }

    /// Earliest deadline across all running timers.
    /// Returns TimePoint::max() if none are running (caller can wait
    /// indefinitely for external events).
    [[nodiscard]] auto next_deadline() const noexcept -> TimePoint;

    /// Report of which timers expired during the most recent tick().
    struct Expired
    {
        bool join{false};
        bool leave{false};
        bool leaveall{false};
        bool periodic{false};

        [[nodiscard]] auto any() const noexcept -> bool { return join || leave || leaveall || periodic; }
    };

    /// Check all running timers against `now`. Any timer whose
    /// deadline has been reached is reported AND cleared (i.e. becomes
    /// not-running). The caller must arm or restart as appropriate
    /// based on FSM outputs after dispatching the expiry events.
    [[nodiscard]] auto tick(TimePoint now) noexcept -> Expired;

  private:
    /// A duration drawn from [leave_all_time_min, leave_all_time_max).
    auto randomized_leaveall_duration() noexcept -> std::chrono::milliseconds;

    TimerConfig config_{};
    std::optional<TimePoint> join_{};
    std::optional<TimePoint> leave_{};
    std::optional<TimePoint> leaveall_{};
    std::optional<TimePoint> periodic_{};
    SeededRandom random_;
};

}  // namespace statusbar::srp::mrp
