// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// PtpTimeBridge and PtpTimer with real threads and the real clocks: the
// sampler thread's start and stop, one sleep to a deadline, and the timer
// thread's first wake. The bridge's arithmetic is tested on made-up time in
// ptpclient_bridge_test.cpp; here it is the threads and the waits that are
// tried, and nothing is asserted that depends on how long they took.

#include "statusbar/ptpclient/ptpclient.hpp"
#include "statusbar/ptpclient/ptpclient_bridge_test_support.hpp"
#include "statusbar/realtime/realtime_base.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/test/test.hpp"

#include <pthread.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <charconv>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>

#include <sys/resource.h>

using namespace statusbar::ptpclient;
using namespace statusbar::ptpclient::test_support;

namespace {

/// For the tests that let real code wait on the real clocks: tell the
/// bridge a history that agrees with those clocks as they stand at this
/// call, 64 readings ending now. The mapping is then fixed, so what such a
/// test asserts is exact or one-sided, and never how long the wait took.
auto tell_history_ending_now(PtpTimeBridge& bridge, PtpTimeBridge::SamplerState& state) -> ToldPhc
{
    constexpr int READINGS = 64;
    int64_t const raw_now = statusbar::realtime::read_monotonic_raw_ns();
    int64_t const mono_now = statusbar::realtime::read_monotonic_ns();
    ToldPhc phc;
    phc.raw_ns = raw_now - (READINGS * ToldPhc::SAMPLE_INTERVAL_NS);
    phc.phc_ns = phc.raw_ns + ToldPhc::PHC_AHEAD_OF_RAW_NS;
    phc.mono_ns = phc.raw_ns + (mono_now - raw_now);
    feed(bridge, state, phc, READINGS);
    return phc;
}

/// A PHC reader for the sampler thread's start and stop tests: it counts,
/// and reads no clock.
auto counting_reader() -> PtpTimeBridge::PtpTimeReader
{
    return [count = int64_t{0}]() mutable -> statusbar::StatusValue<int64_t> { return statusbar::success(++count); };
}

}  // namespace

//
// Tests: PtpTimeBridge - start_sampling with PtpTimeReader
//

TEST(ptp_bridge_sampling, start_with_reader_succeeds)
{
    PtpTimeBridge bridge;
    auto result = bridge.start_sampling(counting_reader());

    EXPECT_TRUE(result.has_value());
    EXPECT_TRUE(bridge.is_running());

    // Stop via guard destruction
    result->stop();
    EXPECT_FALSE(bridge.is_running());
}

TEST(ptp_bridge_sampling, guard_stops_on_destruction)
{
    PtpTimeBridge bridge;

    {
        auto result = bridge.start_sampling(counting_reader());
        EXPECT_TRUE(result.has_value());
        EXPECT_TRUE(bridge.is_running());
    }  // Guard goes out of scope

    EXPECT_FALSE(bridge.is_running());
}

TEST(ptp_bridge_sampling, stop_sampling_is_idempotent)
{
    PtpTimeBridge bridge;
    auto result = bridge.start_sampling(counting_reader());
    EXPECT_TRUE(result.has_value());

    bridge.stop_sampling();
    EXPECT_FALSE(bridge.is_running());

    // Second stop should be safe
    bridge.stop_sampling();
    EXPECT_FALSE(bridge.is_running());
}

TEST(ptp_bridge_sampling, cannot_start_twice)
{
    PtpTimeBridge bridge;

    auto result1 = bridge.start_sampling(counting_reader());
    EXPECT_TRUE(result1.has_value());

    // Second start should fail
    auto result2 = bridge.start_sampling(counting_reader());
    EXPECT_FALSE(result2.has_value());

    bridge.stop_sampling();
}

//
// Tests: SamplingGuard - RAII behavior
//

TEST(ptp_bridge_guard, guard_active_when_valid)
{
    PtpTimeBridge bridge;
    auto result = bridge.start_sampling(counting_reader());
    EXPECT_TRUE(result.has_value());
    EXPECT_TRUE(result->active());

    result->stop();
    EXPECT_FALSE(result->active());
}

TEST(ptp_bridge_guard, guard_release_transfers_ownership)
{
    PtpTimeBridge bridge;
    auto result = bridge.start_sampling(counting_reader());
    EXPECT_TRUE(result.has_value());

    // Release ownership
    auto* released = result->release();
    EXPECT_EQ(released, &bridge);
    EXPECT_FALSE(result->active());

    // Bridge should still be running
    EXPECT_TRUE(bridge.is_running());

    // Manual cleanup
    bridge.stop_sampling();
}

TEST(ptp_bridge_guard, guard_move_transfers_ownership)
{
    PtpTimeBridge bridge;
    auto result = bridge.start_sampling(counting_reader());
    EXPECT_TRUE(result.has_value());

    SamplingGuard guard2 = std::move(*result);
    EXPECT_TRUE(guard2.active());
    EXPECT_FALSE(result->active());

    guard2.stop();
    EXPECT_FALSE(bridge.is_running());
}

//
// Tests: PtpTimeBridge - sleep_until_ptp on the real clocks
//

// The one test of the sleep itself on the real clocks. It says nothing of
// how long the sleep took, only what no amount of load can change: it does
// not end before its deadline, and the wake it tells is one instant on both
// clocks.
TEST(ptp_bridge_sleep, a_real_sleep_never_ends_before_its_deadline)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc const phc = tell_history_ending_now(bridge, state);

    int64_t const deadline_ptp = phc.phc_ns + 2'000'000LL;
    auto const result = bridge.sleep_until_ptp(ptp(deadline_ptp));

    EXPECT_TRUE(result.has_value());
    EXPECT_TRUE(result->ptp >= ptp(deadline_ptp));
    EXPECT_TRUE(result->raw >= raw(bridge.to_raw_ns(deadline_ptp)));
    EXPECT_TRUE(ptp(bridge.from_raw_ns(MonotonicRawClock::to_ns(result->raw))) == result->ptp);
    EXPECT_TRUE(statusbar::realtime::read_monotonic_raw() >= result->raw);
}

TEST(ptp_bridge_sleep, a_wake_that_never_slept_tells_no_headroom)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc const phc = tell_history_ending_now(bridge, state);

    // A deadline already behind: nothing to sleep for, and the spin ends at once.
    constexpr Nanoseconds untouched{-1};
    Nanoseconds headroom = untouched;
    auto const result = bridge.sleep_until_ptp(ptp(phc.phc_ns - 1'000'000LL), nullptr, &headroom);

    EXPECT_TRUE(result.has_value());
    EXPECT_TRUE(headroom == untouched);
}

// One-sided, as the tests above: the headroom is the window less how late
// the kernel woke the thread, so load can only make it less.
TEST(ptp_bridge_sleep, a_real_sleep_leaves_no_more_headroom_than_the_spin_its_caller_allowed)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.wake_refine_spin_ns = 200'000;
    auto state = bridge.begin_told_sampling(params);
    ToldPhc const phc = tell_history_ending_now(bridge, state);

    constexpr Nanoseconds untouched{Nanoseconds::max()};
    constexpr Nanoseconds longest_spin{20'000};
    Nanoseconds headroom = untouched;
    auto const result = bridge.sleep_until_ptp(ptp(phc.phc_ns + 5'000'000LL), nullptr, &headroom, longest_spin);

    EXPECT_TRUE(result.has_value());
    // A host that took 5 ms to get here did not sleep, and told no headroom.
    EXPECT_TRUE((headroom == untouched) || (headroom <= longest_spin));
}

//
// Tests: PtpTimeBridge - get_mapping() consistency
//

TEST(ptp_bridge_mapping, get_mapping_returns_consistent_snapshot)
{
    PtpTimeBridge bridge;

    auto guard = bridge.start_sampling(counting_reader());
    EXPECT_TRUE(guard.has_value());

    // Get multiple mappings and verify they're consistent
    auto m1 = bridge.get_mapping();
    auto m2 = bridge.get_mapping();

    // Epoch should be the same (or m2 >= m1)
    EXPECT_TRUE(m2.epoch >= m1.epoch);

    bridge.stop_sampling();
}

//
// Tests: PtpTimer - each wake tells its RAW instant
//

// The PtpTimer tests run its real thread, since a thread waking and a stack
// being prefaulted are what they test. They block until the first wake has
// been told, however long the host takes to get there, and assert nothing
// about when that was.
TEST(ptp_timer, each_wake_carries_the_raw_instant_its_ptp_time_was_made_from)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    (void)tell_history_ending_now(bridge, state);
    EXPECT_TRUE(bridge.is_healthy());

    // The callback is told the wake on both clocks; it compares the RAW one
    // with the clock as it stands on entry and with the PTP one through the
    // bridge, and reads nothing else.
    std::atomic<int64_t> raw_skew_ns{INT64_MIN};
    std::atomic<int64_t> ptp_skew_ns{INT64_MAX};
    std::atomic<int64_t> error_skew_ns{INT64_MAX};
    std::atomic<int> wakes{0};
    std::atomic<bool> told{false};
    auto timer = make_ptp_timer(
        bridge,
        {.period = statusbar::realtime::Nanoseconds{1'000'000},
         .compensation = statusbar::realtime::Nanoseconds{0},
         .realtime_priority = /*enable_realtime=*/false,
         .cpu = /*cpu_affinity=*/-1},
        [&](statusbar::StatusValue<TimerWakeInfo> const& info) {
            if ((!info) || (wakes.fetch_add(1) != 0)) {
                return;
            }
            int64_t const raw_ns = statusbar::realtime::MonotonicRawClock::to_ns(info->actual_raw);
            raw_skew_ns.store(statusbar::realtime::read_monotonic_raw_ns() - raw_ns);
            ptp_skew_ns.store(bridge.from_raw_ns(raw_ns) - info->actual_time_ns());
            error_skew_ns.store(((info->actual_time - info->scheduled_time) - info->error).count());
            told.store(true);
            told.notify_all();
        });
    EXPECT_TRUE(timer.start().has_value());
    told.wait(false);
    timer.stop();

    // The RAW instant is one the clock had reached, and the PTP time is that
    // instant through the bridge's mapping, to the nanosecond.
    EXPECT_TRUE(raw_skew_ns.load() >= 0);
    EXPECT_EQ(ptp_skew_ns.load(), int64_t{0});
    EXPECT_EQ(error_skew_ns.load(), int64_t{0});
    bridge.stop_sampling();
}

namespace {

/// Use 64 KiB of stack, one write per page.
[[gnu::noinline]] auto use_stack() noexcept -> unsigned char
{
    constexpr size_t bytes = size_t{64} * 1024;
    unsigned char volatile buf[bytes];
    for (size_t i = 0; i < bytes; i += 4096) {
        buf[i] = static_cast<unsigned char>(i);
    }
    asm volatile("" : : "r"(&buf[0]) : "memory");
    return buf[0];
}

#if defined(__linux__)
/// Minor faults this thread has taken so far.
auto minor_faults() -> long
{
    rusage usage{};
    (void)getrusage(RUSAGE_THREAD, &usage);
    return usage.ru_minflt;
}
#endif

}  // namespace

TEST(ptp_timer, a_stack_prefault_leaves_the_timer_thread_nothing_to_fault_on)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    (void)tell_history_ending_now(bridge, state);
    EXPECT_TRUE(bridge.is_healthy());

    // The first wake uses 64 KiB of stack and counts the minor faults that
    // took: none, once the thread prefaulted 128 KiB before its loop.
    (void)use_stack();  // its code is resident before anything is counted
    std::atomic<long> faults{-1};
    std::atomic<int> wakes{0};
    std::atomic<bool> told{false};
    auto timer = make_ptp_timer(
        bridge,
        1'000'000,
        [&](statusbar::StatusValue<TimerWakeInfo> const& info) {
            if ((!info) || (wakes.fetch_add(1) != 0)) {
                return;
            }
#if defined(__linux__)
            (void)minor_faults();  // and so is getrusage's
            long const before = minor_faults();
            (void)use_stack();
            faults.store(minor_faults() - before);
#else
            (void)use_stack();
            faults.store(0);
#endif
            told.store(true);
            told.notify_all();
        },
        0,
        /*enable_realtime=*/false,
        /*cpu_affinity=*/-1);
    EXPECT_EQ(timer.stack_prefault_bytes(), size_t{0});
    timer.set_stack_prefault(size_t{128} * 1024);
    EXPECT_EQ(timer.stack_prefault_bytes(), size_t{128} * 1024);
    EXPECT_TRUE(timer.start().has_value());
    told.wait(false);
    timer.stop();

    EXPECT_EQ(faults.load(), 0);
    bridge.stop_sampling();
}

namespace {

#if defined(__linux__)
/// The address range a line of /proc/self/smaps opens a mapping with, when
/// the line is one of those ("start-end perms ..." in hexadecimal).
auto mapping_range(std::string_view const line) -> std::optional<std::pair<std::uintptr_t, std::uintptr_t>>
{
    std::uintptr_t first = 0;
    std::uintptr_t last = 0;
    char const* const line_end = line.data() + line.size();
    auto const dash = std::from_chars(line.data(), line_end, first, 16);
    if ((dash.ec != std::errc{}) || (dash.ptr == line_end) || (*dash.ptr != '-')) {
        return std::nullopt;
    }
    return std::from_chars(dash.ptr + 1, line_end, last, 16).ec == std::errc{} ? std::optional{std::pair{first, last}}
                                                                               : std::nullopt;
}

/// Whether the mapping that holds `address` is locked in memory: the "lo"
/// flag on its VmFlags line in /proc/self/smaps.
auto mapping_is_locked(void const* const address) -> bool
{
    auto const target = reinterpret_cast<std::uintptr_t>(address);
    std::ifstream smaps{"/proc/self/smaps"};
    bool inside = false;
    for (std::string line; std::getline(smaps, line);) {
        if (auto const range = mapping_range(line)) {
            inside = (range->first <= target) && (target < range->second);
        } else if (inside && line.starts_with("VmFlags:")) {
            return line.find(" lo") != std::string::npos;
        }
    }
    return false;
}
#endif

}  // namespace

TEST(ptp_timer, a_timer_told_to_lock_memory_locks_what_its_own_thread_brought)
{
#if !defined(__linux__)
    SKIP("a mapping's lock state is read from /proc/self/smaps");
#else
    // The process locks its memory first, as an application does at start-up,
    // and only then is the timer thread made. That lock takes in the mappings
    // of its moment: the thread's stack, mapped afterwards, would stay
    // unlocked, and so would the allocator arena glibc gives the thread at
    // its first allocation. The timer's own lock takes both in.
    int on_main_stack = 0;
    if ((!statusbar::realtime::lock_memory()) || (!mapping_is_locked(&on_main_stack))) {
        SKIP("this process may not lock its memory");
    }
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    (void)tell_history_ending_now(bridge, state);
    EXPECT_TRUE(bridge.is_healthy());

    std::atomic<int> stack_locked{-1};
    std::atomic<int> allocation_locked{-1};
    std::atomic<bool> told{false};
    auto timer = make_ptp_timer(
        bridge,
        {.period = statusbar::realtime::Nanoseconds{1'000'000},
         .compensation = statusbar::realtime::Nanoseconds{0},
         .realtime_priority = /*enable_realtime=*/false,
         .cpu = /*cpu_affinity=*/-1},
        [&](statusbar::StatusValue<TimerWakeInfo> const& info) {
            if ((!info) || told.load()) {
                return;
            }
            int on_thread_stack = 0;
            auto const allocation = std::make_unique<std::array<char, 64>>();
            stack_locked.store(mapping_is_locked(&on_thread_stack) ? 1 : 0);
            allocation_locked.store(mapping_is_locked(allocation.get()) ? 1 : 0);
            told.store(true);
            told.notify_all();
        });
    EXPECT_FALSE(timer.locks_memory());
    timer.set_lock_memory(true);
    EXPECT_TRUE(timer.locks_memory());
    EXPECT_TRUE(timer.start().has_value());
    told.wait(false);
    timer.stop();

    EXPECT_EQ(stack_locked.load(), 1);
#    if defined(__GLIBC__)
    EXPECT_EQ(allocation_locked.load(), 1);
#    endif
    bridge.stop_sampling();
    (void)statusbar::realtime::unlock_memory();
#endif
}

// The share of the period is arithmetic (ptpclient_bridge_test.cpp); here it
// is that the timer's own thread asks the bridge for it. One-sided: a late
// kernel wake only leaves less headroom.
TEST(ptp_timer, a_timer_s_wakes_leave_no_more_headroom_than_half_its_period)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.wake_refine_spin_ns = 900'000;  // nearly the whole period
    auto state = bridge.begin_told_sampling(params);
    (void)tell_history_ending_now(bridge, state);

    constexpr int WAKES = 20;
    constexpr int64_t PERIOD_NS = 1'000'000;
    std::atomic<int64_t> most_headroom_ns{INT64_MIN};
    std::atomic<int> wakes{0};
    std::atomic<bool> done{false};
    auto timer = make_ptp_timer(
        bridge,
        {.period = statusbar::realtime::Nanoseconds{PERIOD_NS},
         .compensation = statusbar::realtime::Nanoseconds{0},
         .realtime_priority = /*enable_realtime=*/false,
         .cpu = /*cpu_affinity=*/-1},
        [&](statusbar::StatusValue<TimerWakeInfo> const& info) {
            if ((!info) || done.load()) {
                return;
            }
            if (info->spin_headroom) {
                most_headroom_ns.store(std::max(most_headroom_ns.load(), info->spin_headroom->count()));
            }
            if ((wakes.fetch_add(1) + 1) >= WAKES) {
                done.store(true);
                done.notify_all();
            }
        });
    EXPECT_TRUE(timer.start().has_value());
    done.wait(false);
    timer.stop();

    EXPECT_TRUE(most_headroom_ns.load() <= longest_timer_spin(Nanoseconds{PERIOD_NS}).count());
    bridge.stop_sampling();
}

//
// Tests: PtpTimer - statistics and thread name
//

// Six wakes of a timer named test-timer, whose first callback reads its
// thread's name and works 200 us. What is asserted holds however late the
// host wakes the thread.
TEST(ptp_timer_stats, headroom_duration_and_thread_name)
{
    PtpTimeBridge bridge;
    auto params = told_params();
    params.wake_refine_spin_ns = 50'000;
    auto state = bridge.begin_told_sampling(params);
    (void)tell_history_ending_now(bridge, state);
    EXPECT_TRUE(bridge.is_healthy());

    constexpr int WAKES = 6;
    std::atomic<int> wakes{0};
    std::array<char, 16> name{};
    auto timer = make_ptp_timer(
        bridge,
        1'000'000,
        [&](statusbar::StatusValue<TimerWakeInfo> const& info) {
            if (!info) {
                return;
            }
            if (wakes.load() == 0) {
#if defined(__linux__)
                (void)pthread_getname_np(pthread_self(), name.data(), name.size());
#endif
                std::this_thread::sleep_for(std::chrono::microseconds(200));  // measurable work
            }
            wakes.fetch_add(1);
            wakes.notify_all();
        },
        0,
        /*enable_realtime=*/false,
        /*cpu_affinity=*/-1);
    timer.set_thread_name("test-timer");
    EXPECT_TRUE(timer.start().has_value());
    for (int seen = wakes.load(); seen < WAKES; seen = wakes.load()) {
        wakes.wait(seen);
    }
    timer.stop();

    auto const headroom = timer.wake_headroom();
    auto const stats = timer.stats();
    // Headroom is told only for wakes that slept, and never a whole period.
    EXPECT_TRUE(headroom.count >= 1);
    EXPECT_TRUE(headroom.count <= stats.error.count);
    EXPECT_TRUE(headroom.max_ns < 1'000'000);
    EXPECT_EQ(stats.duration.count, stats.error.count);
    EXPECT_TRUE(stats.duration.max_ns >= 200'000);
    EXPECT_EQ(stats.skipped_counts, timer.missed_cycles());
#if defined(__linux__)
    EXPECT_EQ(std::string_view{name.data()}, std::string_view{"test-timer"});
#endif
    bridge.stop_sampling();
}

//
// Tests: PtpTimer with a timing contract
//

namespace {

/// Every millisecond, with terms that no host is slow enough to break by itself.
auto patient_contract(statusbar::realtime::BlownAction const blown, statusbar::realtime::Nanoseconds const longest_stall)
    -> statusbar::realtime::CheckedContract
{
    using namespace std::chrono_literals;
    return statusbar::realtime::check_contract(
               {.period = 1ms,
                .deadline = 10min,
                .budget = 10us,
                .longest_hold = 10min,
                .late = statusbar::realtime::CatchUp{.longest_stall = longest_stall},
                .blown = blown},
               {.earliest = 0ns, .latest = 1ms})
        .value();
}

/// What the callback of a timer under test was told, for the test to wait on.
struct ToldCalls
{
    std::atomic<int> calls{0};
    std::atomic<int> errors{0};
    std::atomic<int> gaps{0};  ///< calls whose time does not follow from the one before and skipped_counts
    std::atomic<int64_t> skipped{0};
    int64_t last_ns{0};

    void operator()(statusbar::StatusValue<TimerWakeInfo> const& info)
    {
        if (!info) {
            last_ns = 0;
            count(errors);
            return;
        }
        int64_t const expected = last_ns + ((info->skipped_counts + 1) * 1'000'000);
        if ((last_ns != 0) && (info->scheduled_time_ns() != expected)) {
            ++gaps;
        }
        last_ns = info->scheduled_time_ns();
        skipped += info->skipped_counts;
        count(calls);
    }

    static void count(std::atomic<int>& what)
    {
        ++what;
        what.notify_all();
    }

    static void wait_for(std::atomic<int> const& what, int const at_least)
    {
        for (int seen = what.load(); seen < at_least; seen = what.load()) {
            what.wait(seen);
        }
    }
};

constexpr auto NOT_TOLD = [](statusbar::realtime::ContractBlown<statusbar::realtime::GptpClock0> const&) {};

}  // namespace

// However the host wakes the thread, each cycle has a call of its own.
TEST(ptp_timer_contract, every_cycle_is_called_once_with_its_own_time)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    (void)tell_history_ending_now(bridge, state);
    ToldCalls told;
    auto timer = make_ptp_timer(
        bridge,
        {.contract = patient_contract(statusbar::realtime::BlownAction::tell_application, std::chrono::minutes{5}),
         .blown = NOT_TOLD,
         .realtime_priority = false},
        std::ref(told));
    EXPECT_TRUE(timer.start().has_value());
    ToldCalls::wait_for(told.calls, 20);
    timer.stop();
    EXPECT_EQ(told.gaps.load(), 0);
    EXPECT_EQ(told.skipped.load(), int64_t{0});
    EXPECT_EQ(timer.missed_cycles(), int64_t{0});
    EXPECT_EQ(timer.late_record().calls, static_cast<uint64_t>(told.calls.load()));
    EXPECT_EQ(timer.late_record().blown, uint64_t{0});
    bridge.stop_sampling();
}

// The PHC steps an hour ahead: the callback is told, the calls go on by the new time, and the hour
// is neither late nor missed.
TEST(ptp_timer_contract, a_step_of_the_phc_is_told_and_blows_no_contract)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    ToldPhc phc = tell_history_ending_now(bridge, state);
    ToldCalls told;
    std::error_code first_error;
    // The epoch ends inside a call, so the timer finds that out before it sleeps again.
    auto timer = make_ptp_timer(
        bridge,
        {.contract = patient_contract(statusbar::realtime::BlownAction::tell_application, std::chrono::minutes{5}),
         .blown = NOT_TOLD,
         .realtime_priority = false},
        [&](statusbar::StatusValue<TimerWakeInfo> const& info) {
            if ((!info) && (!first_error)) {
                first_error = info.error();
            }
            told(info);
            if (info && (told.calls.load() == 5)) {
                bridge.reset_epoch();
            }
        });
    EXPECT_TRUE(timer.start().has_value());
    ToldCalls::wait_for(told.errors, 1);
    phc.phc_ns += 3'600'000'000'000;
    feed(bridge, state, phc, 64);
    ToldCalls::wait_for(told.calls, 10);
    timer.stop();
    EXPECT_TRUE(first_error == PtpError::bridge_epoch_changed);
    EXPECT_EQ(told.gaps.load(), 0);
    EXPECT_EQ(timer.recovery_count(), int64_t{1});
    EXPECT_EQ(timer.missed_cycles(), int64_t{0});
    EXPECT_EQ(timer.late_record().blown, uint64_t{0});
    bridge.stop_sampling();
}

// A call that stalls past the contract's limit: the tripwire stops the timer, which can be started
// again once it is stopped.
TEST(ptp_timer_contract, a_tripwire_ends_the_calls_until_the_next_start)
{
    PtpTimeBridge bridge;
    auto state = bridge.begin_told_sampling(told_params());
    (void)tell_history_ending_now(bridge, state);
    std::atomic<int> blown{0};
    std::atomic<int64_t> skipped{0};
    auto timer = make_ptp_timer(
        bridge,
        {.contract = patient_contract(statusbar::realtime::BlownAction::tripwire, std::chrono::milliseconds{1}),
         .blown = [&blown](statusbar::realtime::ContractBlown<statusbar::realtime::GptpClock0> const&) { ToldCalls::count(blown); },
         .realtime_priority = false},
        [&skipped](statusbar::StatusValue<TimerWakeInfo> const& info) {
            if (info) {
                skipped += info->skipped_counts;
                std::this_thread::sleep_for(std::chrono::milliseconds{20});
            }
        });
    for (int round = 1; round <= 2; ++round) {
        EXPECT_TRUE(timer.start().has_value());
        ToldCalls::wait_for(blown, round);
        while (timer.is_running()) {
            std::this_thread::yield();
        }
        EXPECT_EQ(timer.late_record().blown, static_cast<uint64_t>(round));
        timer.stop();
        // What was dropped before the stop is told to the first call after the start.
        EXPECT_EQ(skipped.load(), static_cast<int64_t>(timer.late_record().missed) - timer.missed_cycles());
        EXPECT_TRUE(timer.missed_cycles() > 0);
        EXPECT_TRUE(timer.take_evidence().has_value());
    }
    EXPECT_EQ(blown.load(), 2);
    bridge.stop_sampling();
}

TEST_MAIN(statusbar_ptpclient, ptpclient_bridge_functional_test)
