#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// PTP Timer module
/// Provides PtpTimer class for periodic wake-ups synchronized to PTP time

#include "statusbar/itc/itc_telemetry_counter.hpp"
#include "statusbar/params/params_required.hpp"
#include "statusbar/ptpclient/ptpclient_base.hpp"
#include "statusbar/ptpclient/ptpclient_bridge.hpp"
#include "statusbar/ptpclient/ptpclient_contract_grid.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/realtime/realtime_call_history.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_clock_line.hpp"
#include "statusbar/realtime/realtime_late_decider.hpp"
#include "statusbar/realtime/realtime_timer_schedule.hpp"
#include "statusbar/realtime/realtime_timing_contract.hpp"
#include "statusbar/status/catch_or_status.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <expected>
#include <memory>
#include <optional>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

namespace statusbar::ptpclient {

using statusbar::failure;
using statusbar::Status;
using statusbar::StatusValue;
using statusbar::success;

/// What a PtpTimer is made with, each value by its name.
struct PtpTimerParams
{
    /// The time from one wake to the next. Above zero, or start() refuses.
    params::Required<realtime::Nanoseconds> period;
    /// Added to each wake time. Below zero wakes earlier.
    realtime::Nanoseconds compensation{0};
    /// Run the timer thread at realtime priority (SCHED_FIFO).
    bool realtime_priority{true};
    /// The CPU the timer thread is pinned to. None unless told; a number below zero is none too,
    /// as configurations write it.
    std::optional<int> cpu{};
};

/// What a PtpTimer that keeps a timing contract is made with, each value by its name.
struct PtpContractTimerParams
{
    /// The terms, accepted by realtime::check_contract(). The period is in them.
    params::Required<realtime::CheckedContract> contract;
    /// Called on the timer's thread each time the contract is blown. With BlownAction::tripwire
    /// the timer makes no further call after it.
    params::Required<PtpBlownCallback> blown;
    /// Added to each wake time. Below zero wakes earlier, by the contract's early limit at most.
    realtime::Nanoseconds compensation{0};
    /// Run the timer thread at realtime priority (SCHED_FIFO).
    bool realtime_priority{true};
    /// The CPU the timer thread is pinned to. None unless told; a number below zero is none too.
    std::optional<int> cpu{};
    /// Keep the last calls, for PtpTimer::take_evidence().
    bool keep_call_history{true};
};

//
// PtpTimerBase - Non-template base class for cross-thread state + telemetry
//

/// Base class that holds the atomic running flag and the recovery /
/// missed-cycle TelemetryCounters with out-of-line implementations,
/// to prevent inlining issues across module boundaries (LLVM Issue #172241)
class PtpTimerBase
{
  public:
    PtpTimerBase() noexcept;

  protected:
    // Running state
    [[nodiscard]] auto is_running_atomic() const noexcept -> bool;
    auto exchange_running(bool value) noexcept -> bool;
    auto set_running(bool value) noexcept -> void;

    // Recovery count
    [[nodiscard]] auto load_recovery_count() const noexcept -> int64_t;
    auto increment_recovery_count() noexcept -> void;
    auto reset_recovery_count() noexcept -> void;

    // Missed cycles
    [[nodiscard]] auto load_missed_cycles() const noexcept -> int64_t;
    auto add_missed_cycles(int64_t count) noexcept -> void;
    auto reset_missed_cycles() noexcept -> void;

    // Stopped by its contract: the loop has ended, and stop() still joins the thread
    [[nodiscard]] auto has_tripped() const noexcept -> bool;
    auto set_tripped(bool value) noexcept -> void;

    // For passing to monitor threads that need to stop when timer stops
    [[nodiscard]] auto running_flag_ptr() noexcept -> std::atomic<bool>* { return &running_; }

  private:
    std::atomic<bool> running_;
    std::atomic<bool> tripped_{false};
    statusbar::itc::TelemetryCounter<int64_t> recovery_count_{};
    statusbar::itc::TelemetryCounter<int64_t> missed_cycles_{};
};

//
// Timer Wake Info
//

/// Information passed to callback on each timer wake: the wake told on each
/// clock the callback may care about, so nothing it calls reads a clock.
struct TimerWakeInfo
{
    realtime::GptpClock0::time_point scheduled_time;  ///< Target wake time, on the PHC's clock
    realtime::GptpClock0::time_point actual_time;     ///< Actual wake time, on the PHC's clock
    realtime::Nanoseconds error;                      ///< actual - scheduled (positive = late, negative = early)
    int64_t wake_count;                               ///< Total successful wakes so far
    /// The wake instant on CLOCK_MONOTONIC_RAW: the one reading actual_time
    /// was converted from. Typed, so it can only be told to something that
    /// takes the RAW clock (an RX drain, which tells it to the port).
    realtime::MonotonicRawClock::time_point actual_raw{};

    /// What was left of the spin window (ptp.spin_ns, or
    /// longest_timer_spin() of the period when that is shorter) when the
    /// kernel sleep before this wake returned: the window less how late the kernel woke
    /// the thread. Near the whole window on a quiet core; at or below zero
    /// the sleep overran the window and the wake was late by that much.
    /// Empty when the wake did not sleep (its deadline was already inside
    /// the window, or behind).
    std::optional<realtime::Nanoseconds> spin_headroom{};

    /// The cycles dropped since the call before, for a timer with a contract: they are never
    /// called. A timer without one counts them in missed_cycles() and leaves this at zero.
    int64_t skipped_counts{0};

    /// The same three as bare nanosecond counts, for a callback that prints
    /// or records them.
    [[nodiscard]] constexpr auto scheduled_time_ns() const noexcept -> int64_t
    {
        return realtime::GptpClock0::to_ns(scheduled_time);
    }
    [[nodiscard]] constexpr auto actual_time_ns() const noexcept -> int64_t { return realtime::GptpClock0::to_ns(actual_time); }
    [[nodiscard]] constexpr auto error_ns() const noexcept -> int64_t { return error.count(); }
};

/// The longest a periodic timer of @p period spins before a wake: half the
/// period. A spin window (ptp.spin_ns) as long as the period would leave the
/// timer no sleep at all: its thread would hold a whole core, and a kernel
/// that limits its realtime threads (kernel.sched_rt_runtime_us) stops such
/// a thread for part of every second.
[[nodiscard]] constexpr auto longest_timer_spin(realtime::Nanoseconds const period) noexcept -> realtime::Nanoseconds
{
    return period / 2;
}

//
// PTP Timer
//

/// Periodic timer synchronized to PTP time
///
/// @tparam Callback Callable type invoked on each wake with StatusValue<TimerWakeInfo> const&
///                  Can be a lambda, function pointer, or any callable object.
///
/// Usage:
///   PtpTimeBridge bridge;
///   auto guard = bridge.start_sampling(ptp_client, params);
///   // ... wait for healthy ...
///
///   auto timer = make_ptp_timer(bridge, 1'000'000,  // 1ms period
///       [](StatusValue<TimerWakeInfo> const& info) {
///           if (info) {
///               // Handle wake at info->scheduled_time
///           } else {
///               // Handle error
///           }
///       });
///   timer.start();
///   // ... do other work ...
///   timer.stop();
///
/// A timer made with a timing contract (PtpContractTimerParams) keeps its terms: a late call is
/// caught up with or dropped as the contract says, each call is told its own scheduled time and
/// the cycles dropped before it, and a blown contract is told to the application. One made without
/// runs a late cycle once and drops the periods that passed meanwhile.
///
/// The timer goes by the PHC and by nothing else. With no grandmaster the PHC runs free and the
/// timer goes on. After a step of the PHC the bridge has to learn it again: until then the timer
/// makes no calls but tells the callback the error, and then goes on at the next period boundary.
/// That is counted by recovery_count(). It is no late call and does not blow a contract.
template <typename Callback>
class PtpTimer : public PtpTimerBase
{
    static_assert(
        std::is_invocable_v<Callback, StatusValue<TimerWakeInfo> const&>,
        "Callback must be invocable with StatusValue<TimerWakeInfo> const&");

  public:
    /// Construct a PTP timer
    /// @param bridge Reference to PTP time bridge (must remain valid while timer is running)
    /// @param period_ns Wake period in nanoseconds
    /// @param callback Function called on each wake with StatusValue<TimerWakeInfo>
    /// @param compensation_ns Compensation offset in nanoseconds (negative = wake earlier)
    /// @param enable_realtime Enable realtime thread priority (SCHED_FIFO) for timer thread
    /// @param cpu_affinity CPU to pin timer thread to (-1 to disable)
    /// @param threshold Wake-jitter threshold in ns. Currently unused (the ftrace
    ///        tripwire that consumed it was removed); retained for API stability.
    PtpTimer(
        PtpTimeBridge& bridge,
        int64_t period_ns,
        Callback callback,
        int64_t compensation_ns = 0,
        bool enable_realtime = true,
        int cpu_affinity = 3,
        int64_t threshold = 50'000) noexcept(std::is_nothrow_move_constructible_v<Callback>)
        : bridge_{bridge}
        , period_ns_{period_ns}
        , compensation_ns_{compensation_ns}
        , enable_realtime_{enable_realtime}
        , cpu_affinity_{cpu_affinity}
        , threshold_{threshold}
        , callback_{std::move(callback)}
    {}

    /// A timer on @p bridge (which must stay valid while the timer runs) made with @p params, that
    /// calls @p callback on each wake with StatusValue<TimerWakeInfo>.
    PtpTimer(PtpTimeBridge& bridge, PtpTimerParams const& params, Callback callback) noexcept(
        std::is_nothrow_move_constructible_v<Callback>)
        : bridge_{bridge}
        , period_ns_{params.period.value.count()}
        , compensation_ns_{params.compensation.count()}
        , enable_realtime_{params.realtime_priority}
        , cpu_affinity_{params.cpu.value_or(-1)}
        , threshold_{0}
        , callback_{std::move(callback)}
    {}

    /// A timer on @p bridge (which must stay valid while the timer runs) that keeps the contract
    /// in @p params and calls @p callback for each cycle with StatusValue<TimerWakeInfo>.
    PtpTimer(PtpTimeBridge& bridge, PtpContractTimerParams const& params, Callback callback)
        : bridge_{bridge}
        , period_ns_{params.contract.value.period().count()}
        , compensation_ns_{std::max(params.compensation, -params.contract.value.early()).count()}
        , enable_realtime_{params.realtime_priority}
        , cpu_affinity_{params.cpu.value_or(-1)}
        , threshold_{0}
        , callback_{std::move(callback)}
        , grid_{std::make_unique<Grid>(PhcClock{bridge}, params.contract.value, params.blown.value, params.keep_call_history)}
    {}

    ~PtpTimer() noexcept { stop(); }

    // No copy/move (has thread and references)
    PtpTimer(PtpTimer const&) = delete;
    auto operator=(PtpTimer const&) -> PtpTimer& = delete;
    PtpTimer(PtpTimer&&) = delete;
    auto operator=(PtpTimer&&) -> PtpTimer& = delete;

    /// Prefault `bytes` of the timer thread's stack before its loop, so the
    /// first deep calls in it fault on nothing (realtime::prefault_stack()).
    /// 0, the default, prefaults nothing. Set it before start().
    auto set_stack_prefault(size_t const bytes) noexcept -> void { stack_prefault_bytes_ = bytes; }

    /// Stack bytes prefaulted before the loop; 0 for none.
    [[nodiscard]] auto stack_prefault_bytes() const noexcept -> size_t { return stack_prefault_bytes_; }

    /// Lock the process's memory once more from the timer thread, before its
    /// loop (mlockall(MCL_CURRENT)). A process that locks its memory at
    /// start-up does so before this thread exists, and MCL_CURRENT takes in
    /// only what is mapped at that moment: the timer thread's own stack and
    /// thread-local storage, made when the thread is, are then left unlocked,
    /// and the kernel may migrate their pages (memory compaction) or swap them
    /// out. A touch of a page that is being migrated waits for the migration,
    /// which on a small host under memory pressure was seen to take 0.2 to
    /// 2.6 ms in the middle of a callback. Off by default; set it before
    /// start() wherever the process locks its memory.
    auto set_lock_memory(bool const lock) noexcept -> void { lock_memory_ = lock; }

    /// Whether the timer thread locks the process's memory before its loop.
    [[nodiscard]] auto locks_memory() const noexcept -> bool { return lock_memory_; }

    /// Start the timer
    /// @return Success or error if timer is already running
    [[nodiscard]] auto start() -> Status
    {
        // A non-positive period would divide by zero in the catch-up path
        // (periods_behind = ... / period_ns_). Refuse rather than SIGFPE.
        if (period_ns_ <= 0) {
            return failure(PtpError::invalid_period);
        }
        if (exchange_running(true)) {
            // Already running
            return failure(PtpError::bridge_not_running);  // Reuse error code
        }

        reset_stats();
        set_tripped(false);

        timer_thread_ = std::thread([this]() -> void { timer_loop(); });

        return success();
    }

    /// Start the statistics afresh, as start() does: wakes, lateness, work, missed cycles,
    /// recoveries and headroom (the atomics are cleared one by one; a wake meanwhile may count
    /// in some and not others). Any thread.
    void reset_stats() noexcept
    {
        stats_.reset();
        headroom_.reset();
        reset_recovery_count();
        reset_missed_cycles();
    }

    /// Stop the timer (blocks until thread joins)
    void stop() noexcept
    {
        bool const was_running = exchange_running(false);
        if (was_running && timer_thread_.joinable()) {
            timer_thread_.join();
        }
    }

    /// Check if timer is running. False as well once the contract's tripwire has stopped it; stop()
    /// it then before the next start().
    [[nodiscard]] auto is_running() const noexcept -> bool { return is_running_atomic() && (!has_tripped()); }

    /// What the timer has been through under its contract, as of its last wake; all zero without a
    /// contract. It goes on through stop() and start(). Any thread.
    [[nodiscard]] auto late_record() const noexcept -> realtime::LateRecord
    {
        return grid_ ? grid_->keeper().late_record() : realtime::LateRecord{};
    }

    /// The calls that led up to a contract that was blown or nearly so, if any wait to be taken.
    /// One thread besides the timer's may ask. Always empty without a contract.
    [[nodiscard]] auto take_evidence() noexcept -> std::optional<realtime::Evidence>
    {
        return grid_ ? grid_->keeper().take_evidence() : std::nullopt;
    }

    /// Wake statistics (thread-safe copy): error = actual minus scheduled wake (positive = late),
    /// duration = callback time per wake, skipped_counts = periods skipped by a late wake.
    [[nodiscard]] auto stats() const noexcept -> stats::AtomicWakeStats::Snapshot { return stats_.snapshot(); }

    /// Get configured period in nanoseconds
    [[nodiscard]] auto period_ns() const noexcept -> int64_t { return period_ns_; }

    /// Get configured compensation in nanoseconds
    [[nodiscard]] auto compensation_ns() const noexcept -> int64_t { return compensation_ns_; }

    /// The time from one wake to the next.
    [[nodiscard]] auto period() const noexcept -> realtime::Nanoseconds { return realtime::Nanoseconds{period_ns_}; }

    /// What is added to each wake time; below zero wakes earlier.
    [[nodiscard]] auto compensation() const noexcept -> realtime::Nanoseconds { return realtime::Nanoseconds{compensation_ns_}; }

    /// The CPU the timer thread is pinned to, if any.
    [[nodiscard]] auto cpu() const noexcept -> std::optional<int>
    {
        return (cpu_affinity_ >= 0) ? std::optional<int>{cpu_affinity_} : std::nullopt;
    }

    /// Check if realtime priority is enabled
    [[nodiscard]] auto realtime_enabled() const noexcept -> bool { return enable_realtime_; }

    /// Get the number of times the timer transitioned from healthy to unhealthy
    [[nodiscard]] auto recovery_count() const noexcept -> int64_t { return load_recovery_count(); }

    /// Get the total number of missed cycles (periods skipped due to running behind)
    [[nodiscard]] auto missed_cycles() const noexcept -> int64_t { return load_missed_cycles(); }

    /// Wake headroom (thread-safe copy): per wake that slept, what was left of the spin window
    /// (BridgeSamplingParams::wake_refine_spin_ns) when the sleep returned; negative = overran.
    /// The OS wake latency is the window minus the headroom.
    [[nodiscard]] auto wake_headroom() const noexcept -> stats::AtomicTimeStats::Snapshot { return headroom_.snapshot(); }

    /// Name the timer thread (default "ptp-timer"; Linux keeps 15 characters, the
    /// rest is dropped). Copied; applies from the next start(). Call it
    /// while the timer is stopped.
    void set_thread_name(std::string_view const name) noexcept
    {
        thread_name_ = {};
        name.copy(thread_name_.data(), thread_name_.size() - 1);
    }

  private:
    using PtpTimePoint = realtime::GptpClock0::time_point;
    using PhcClock = realtime::ClockAdapter<realtime::GptpClock0, PtpTimeBridge>;
    using Grid = PtpContractGrid<PhcClock>;

    /// The timer's thread, as the contract sees it: the calls of one wake.
    struct WakePort
    {
        PtpTimer& timer;
        realtime::MonotonicRawClock::time_point raw;
        realtime::Nanoseconds headroom;  ///< told to the first call; the others did not sleep

        auto call(realtime::WaitResult const& wait) -> realtime::Nanoseconds
        {
            return timer.call_for_cycle(wait, raw, std::exchange(headroom, NOT_SLEPT));
        }
        [[nodiscard]] auto raw_now() -> realtime::MonotonicRawClock::time_point
        {
            raw = realtime::read_monotonic_raw();
            return raw;
        }
        [[nodiscard]] auto keep_going() const -> bool { return timer.is_running_atomic(); }
    };

    /// The schedule after a wake at @p actual_wake: the next period, or,
    /// when that is already behind the wake, the first period boundary still
    /// ahead, the skipped ones counted as missed cycles. Returns how many.
    auto advance_schedule(PtpTimePoint const actual_wake, PtpTimePoint& next_wake) noexcept -> int64_t
    {
        int64_t periods_behind = 0;
        next_wake += period();
        if (actual_wake > next_wake) {
            periods_behind = ((actual_wake - next_wake).count() / period_ns_) + 1;
            next_wake += periods_behind * period();
            add_missed_cycles(periods_behind);
        }
        return periods_behind;
    }

    /// The first period boundary after @p now on the PHC's clock.
    [[nodiscard]] auto next_boundary(PtpTimePoint const now) const noexcept -> PtpTimePoint
    {
        return PtpTimePoint{((now.time_since_epoch() / period()) + 1) * period()};
    }

    /// What sleep_until_ptp leaves in its headroom argument when it did not sleep.
    static constexpr realtime::Nanoseconds NOT_SLEPT{realtime::Nanoseconds::min()};

    /// Process a successful wake: update stats, call the callback with the
    /// wake told on both clocks and the spin headroom, advance the schedule.
    /// @return wake error
    auto process_wake(PtpTimeBridge::WakeTimes const& wake, PtpTimePoint& next_wake, realtime::Nanoseconds const headroom)
        -> realtime::Nanoseconds
    {
        realtime::Nanoseconds const error = wake.ptp - next_wake;
        stats_.update(error.count());
        callback_(success(TimerWakeInfo{
            .scheduled_time = next_wake,
            .actual_time = wake.ptp,
            .error = error,
            .wake_count = stats_.count(),
            .actual_raw = wake.raw,
            .spin_headroom = headroom == NOT_SLEPT ? std::nullopt : std::optional{headroom}}));
        int64_t const periods_behind = advance_schedule(wake.ptp, next_wake);
        stats_.update_duration((realtime::read_monotonic_raw() - wake.raw).count(), periods_behind);
        return error;
    }

    /// Call for the grid's current cycle, with the thread at @p raw_now, and return how long it took.
    auto call_for_cycle(
        realtime::WaitResult const& wait,
        realtime::MonotonicRawClock::time_point const raw_now,
        realtime::Nanoseconds const headroom) -> realtime::Nanoseconds
    {
        PtpTimePoint const scheduled = grid_->next();
        stats_.update(wait.error.count());
        callback_(success(TimerWakeInfo{
            .scheduled_time = scheduled,
            .actual_time = scheduled + wait.error,
            .error = wait.error,
            .wake_count = stats_.count(),
            .actual_raw = raw_now,
            .spin_headroom = headroom == NOT_SLEPT ? std::nullopt : std::optional{headroom},
            .skipped_counts = wait.skipped_counts}));
        realtime::Nanoseconds const duration = realtime::read_monotonic_raw() - raw_now;
        stats_.update_duration(duration.count(), wait.skipped_counts);
        return duration;
    }

    /// The loop of a timer with a contract.
    void contract_loop()
    {
        bool aligned = false;
        while (is_running()) {
            aligned = aligned ? wait_and_serve() : lay_grid();
        }
    }

    /// Lay the grid if the bridge knows its PHC; else tell the callback so and wait a little.
    [[nodiscard]] auto lay_grid() -> bool
    {
        if (bridge_.is_running() && bridge_.is_healthy() && grid_->align(realtime::read_monotonic_raw())) {
            return true;
        }
        callback_(failure(PtpError::bridge_not_healthy));
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
        return false;
    }

    /// Wait for the next cycle and make the calls that are due.
    /// @return false when the grid has to be laid again
    [[nodiscard]] auto wait_and_serve() -> bool
    {
        if (!grid_->on_timeline()) {
            return tell_lost(make_error_code(PtpError::bridge_epoch_changed));
        }
        realtime::Nanoseconds headroom = NOT_SLEPT;
        auto const wake =
            bridge_.sleep_until_ptp(grid_->next() + compensation(), running_flag_ptr(), &headroom, longest_timer_spin(period()));
        if (!wake) {
            return tell_lost(wake.error());
        }
        serve_wake(*wake, headroom);
        return true;
    }

    /// The clock was lost, unless the timer was only told to stop.
    /// @return false: the grid has to be laid again
    auto tell_lost(std::error_code const& error) -> bool
    {
        if (is_running_atomic()) {
            increment_recovery_count();
            callback_(failure(error));
        }
        return false;
    }

    void serve_wake(PtpTimeBridge::WakeTimes const& wake, realtime::Nanoseconds const headroom)
    {
        if (headroom != NOT_SLEPT) {
            headroom_.update(headroom.count());
        }
        WakePort port{*this, wake.raw, headroom};
        auto const ended = grid_->serve(wake.ptp - grid_->next(), port);
        if (ended.action != realtime::LateAction::call) {
            add_missed_cycles(ended.missed);
        }
        set_tripped(grid_->keeper().stops_after(ended));
    }

    void timer_loop()
    {
        run_guarded("PTP timer thread", [this]() { timer_loop_impl(); });
    }

    /// Lock the process's memory from the timer thread (set_lock_memory).
    /// The thread allocates once first: a thread's first allocation is what
    /// makes its allocator arena, a mapping of its own in glibc, and the lock
    /// takes in only the mappings that exist when it is called. Locked here,
    /// the arena stays locked as it grows.
    static void lock_thread_memory() noexcept
    {
        // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory,hicpp-no-malloc)
        void* volatile first_allocation = std::malloc(64);
        // NOLINTNEXTLINE(cppcoreguidelines-no-malloc,cppcoreguidelines-owning-memory,hicpp-no-malloc)
        std::free(first_allocation);
        (void)realtime::lock_memory_ex();
    }

    /// Make the timer thread ready for its loop: stack prefault, the memory
    /// lock that takes in this thread's stack (set_lock_memory), CPU
    /// affinity, SCHED_FIFO priority. The last two log their failure and
    /// the loop runs anyway.
    void prepare_timer_thread()
    {
        realtime::prefault_stack(stack_prefault_bytes_);
        realtime::set_current_thread_name(thread_name_.data());
        if (lock_memory_) {
            lock_thread_memory();
        }
        // Set realtime affinity if set (log failure but continue)
        if (cpu_affinity_ >= 0) {
            (void)realtime::set_realtime_affinity_logged(cpu_affinity_, "PTP timer");
        }
        // Set realtime priority if enabled (log failure but continue). Priority
        // 49: below kernel IRQ threads (@50) and far below migration/RCU (@99);
        // matches the realtime_timer_config default. Max priority would contend
        // with critical per-CPU kernel threads on the isolated core.
        if (enable_realtime_) {
            (void)realtime::set_realtime_priority_logged(49, "PTP timer");
        }
    }

    void timer_loop_impl()
    {
        prepare_timer_thread();
        if (grid_) {
            contract_loop();
            return;
        }

        // Do NOT block waiting for sync at startup. Enter the loop immediately;
        // while the bridge is unhealthy (no sync yet, or sync lost mid-run) we
        // report "no sync" via the callback and retry, rather than exiting. When
        // sync arrives (or returns) we realign to the next period boundary and
        // resume firing. The timer must keep running and recover on its own
        // whenever time sync comes back, however long it takes.
        PtpTimePoint next_wake{};
        bool aligned = false;

        while (is_running_atomic()) {
            if (!aligned) {
                auto const mapping = bridge_.get_mapping();
                if ((!mapping.healthy) || (!bridge_.is_running())) {
                    // No sync: report and retry without blocking forever. A
                    // bridge that has stopped keeps its last mapping, so it
                    // is asked as well: aligning to it would only fail at the
                    // next sleep, and this path would spin.
                    callback_(failure(PtpError::bridge_not_healthy));
                    std::this_thread::sleep_for(std::chrono::milliseconds(10));
                    continue;
                }
                // Sync (re)acquired: align to the next period boundary after
                // the PHC time of one read of the authoritative RAW clock,
                // converted through the bridge's PHC line.
                realtime::LineClock<realtime::GptpClock0> const phc{bridge_.phc_line()};
                next_wake = next_boundary(phc.from_raw(realtime::read_monotonic_raw()).time);
                aligned = true;
            }

            realtime::Nanoseconds headroom = NOT_SLEPT;
            auto wake_result = bridge_.sleep_until_ptp(
                next_wake + realtime::Nanoseconds{compensation_ns_}, running_flag_ptr(), &headroom, longest_timer_spin(period()));

            if (!wake_result) {
                if (!is_running_atomic()) {
                    break;
                }
                // Lost sync mid-run: count the transition, report it, and drop
                // back to the realignment path (which keeps reporting no-sync).
                increment_recovery_count();
                callback_(failure(wake_result.error()));
                aligned = false;
                continue;
            }

            // Updates wake stats, invokes the callback, and advances the
            // schedule (catching up if we ran behind). A late wake is recorded
            // in the stats but never stops the timer.
            if (headroom != NOT_SLEPT) {
                headroom_.update(headroom.count());
            }
            (void)process_wake(*wake_result, next_wake, headroom);
        }
    }

    PtpTimeBridge& bridge_;
    int64_t period_ns_;
    int64_t compensation_ns_;
    bool enable_realtime_;
    int cpu_affinity_;
    size_t stack_prefault_bytes_{0};      ///< prefaulted before the loop; 0 = none
    bool lock_memory_{false};             ///< mlockall(MCL_CURRENT) from the thread before the loop
    [[maybe_unused]] int64_t threshold_;  ///< retained for API stability; ftrace tripwire that used it was removed

    Callback callback_;
    std::unique_ptr<Grid> grid_{};  ///< empty for a timer without a contract
    // Atomics are in PtpTimerBase
    std::thread timer_thread_;
    std::array<char, realtime::thread_name_max> thread_name_{'p', 't', 'p', '-', 't', 'i', 'm', 'e', 'r'};
    stats::AtomicWakeStats stats_;
    stats::AtomicTimeStats headroom_;
};

/// Factory function to create a PtpTimer with type deduction
/// @param bridge Reference to PTP time bridge
/// @param period_ns Wake period in nanoseconds
/// @param callback Function called on each wake
/// @param compensation_ns Compensation offset in nanoseconds (negative = wake earlier)
/// @param enable_realtime Enable realtime thread priority
/// @param cpu_affinity CPU to pin timer thread to (-1 to disable)
/// @param threshold Jitter threshold in nanoseconds for wake statistics
template <typename Callback>
[[nodiscard]] auto make_ptp_timer(
    PtpTimeBridge& bridge,
    int64_t period_ns,
    Callback&& callback,
    int64_t compensation_ns = 0,
    bool enable_realtime = true,
    int cpu_affinity = 3,
    int64_t threshold = 50'000) -> PtpTimer<std::decay_t<Callback>>
{
    return PtpTimer<std::decay_t<Callback>>{
        bridge, period_ns, std::forward<Callback>(callback), compensation_ns, enable_realtime, cpu_affinity, threshold};
}

/// A PtpTimer on @p bridge made with @p params, its callback's type deduced:
/// `make_ptp_timer(bridge, {.period = std::chrono::microseconds{125}, .cpu = 3}, on_wake)`.
template <typename Callback>
[[nodiscard]] auto make_ptp_timer(PtpTimeBridge& bridge, PtpTimerParams const& params, Callback&& callback)
    -> PtpTimer<std::decay_t<Callback>>
{
    return PtpTimer<std::decay_t<Callback>>{bridge, params, std::forward<Callback>(callback)};
}

/// A PtpTimer on @p bridge that keeps the contract in @p params, its callback's type deduced:
/// `make_ptp_timer(bridge, {.contract = *checked, .blown = on_blown, .cpu = 3}, on_wake)`.
template <typename Callback>
[[nodiscard]] auto make_ptp_timer(PtpTimeBridge& bridge, PtpContractTimerParams const& params, Callback&& callback)
    -> PtpTimer<std::decay_t<Callback>>
{
    return PtpTimer<std::decay_t<Callback>>{bridge, params, std::forward<Callback>(callback)};
}

}  // namespace statusbar::ptpclient
