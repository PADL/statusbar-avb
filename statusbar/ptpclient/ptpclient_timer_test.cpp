// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file ptpclient_timer_test.cpp
/// @brief What a PtpTimer is made with, and the grid of one with a contract on made-up time. No
/// timer is started here: the thread, the sleep and the wakes are tried in
/// ptpclient_bridge_functional_test.cpp.

#include "statusbar/ptpclient/ptpclient_timer.hpp"

#include "statusbar/ptpclient/ptpclient_base.hpp"
#include "statusbar/ptpclient/ptpclient_bridge.hpp"
#include "statusbar/ptpclient/ptpclient_contract_grid.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_contract_schedule.hpp"
#include "statusbar/realtime/realtime_late_decider.hpp"
#include "statusbar/realtime/realtime_timer_schedule.hpp"
#include "statusbar/realtime/realtime_timing_contract.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <type_traits>
#include <vector>

using namespace statusbar::ptpclient;
using statusbar::realtime::Nanoseconds;

namespace {

constexpr auto NO_WAKE = [](statusbar::StatusValue<TimerWakeInfo> const&) {};

template <typename T>
concept MadeWithoutAPeriod = requires { T{.compensation = Nanoseconds{0}}; };
template <typename T>
concept MadeWithAPeriod = requires { T{.period = Nanoseconds{1'000'000}}; };
template <typename T>
concept MadeWithACountForAPeriod = requires { T{.period = 1'000'000}; };

// The period has to be given, and as a length of time: a bare count is not one.
static_assert(MadeWithAPeriod<PtpTimerParams>);
static_assert(!MadeWithoutAPeriod<PtpTimerParams>);
static_assert(!MadeWithACountForAPeriod<PtpTimerParams>);
static_assert(!std::is_default_constructible_v<PtpTimerParams>);

namespace rt = statusbar::realtime;
using rt::GptpClock0;
using rt::MonotonicRawClock;
using namespace std::chrono_literals;

/// Every 125 us, done within a millisecond, 25 us each, and a 1 ms stall is caught up with.
auto contract(rt::BlownAction const blown = rt::BlownAction::tell_application) -> rt::CheckedContract
{
    return rt::check_contract(
               {.period = 125us,
                .early = 5us,
                .deadline = 1ms,
                .budget = 25us,
                .longest_hold = 1ms,
                .late = rt::CatchUp{.longest_stall = 1ms},
                .blown = blown},
               {.earliest = 0ns, .latest = 20us})
        .value();
}

/// A PHC that the test steps and hides: `ahead` of RAW, on timeline `epoch`.
struct ToldPhcClock
{
    int64_t ahead{1'000'000};
    uint64_t epoch{1};
    bool known{true};

    [[nodiscard]] auto now_ns() const noexcept -> int64_t { return 0; }
    [[nodiscard]] auto to_raw_ns(int64_t const ns) const noexcept -> int64_t { return ns - ahead; }
    [[nodiscard]] auto from_raw_ns(int64_t const ns) const noexcept -> int64_t { return ns + ahead; }
    [[nodiscard]] auto is_healthy() const noexcept -> bool { return known; }
    [[nodiscard]] auto quality() const noexcept -> rt::ClockQuality
    {
        return {
            .synced_at = {},
            .bound_at_sync = known ? rt::Nanoseconds{1us} : rt::UNBOUNDED_ACCURACY,
            .epoch = epoch,
            .time_source = rt::TimeSource::ptp};
    }
};

using ToldGrid = PtpContractGrid<rt::ClockAdapter<GptpClock0, ToldPhcClock>>;

/// The timer's thread with made-up time: each call takes 25 us, and nothing else takes any.
struct Bench
{
    /// What a call was told, and the cycle it was made for.
    struct Told
    {
        GptpClock0::time_point scheduled;
        Nanoseconds lateness;
        int64_t skipped;
    };

    auto call(rt::WaitResult const& wait) -> Nanoseconds
    {
        told.push_back({grid.next(), wait.error, wait.skipped_counts});
        if (told.size() == step_at_call) {
            phc.ahead += 50'000'000;
            ++phc.epoch;
            phc.known = known_after_step;
        }
        now += 25us;
        return 25us;
    }
    [[nodiscard]] auto raw_now() const -> MonotonicRawClock::time_point { return now; }
    [[nodiscard]] auto keep_going() const -> bool { return true; }

    /// Wake @p lateness past the grid's next cycle and serve what is due.
    auto wake(Nanoseconds const lateness) -> rt::LateDecision
    {
        now = MonotonicRawClock::from_ns(phc.to_raw_ns(GptpClock0::to_ns(grid.next()))) + lateness;
        return grid.serve(lateness, *this);
    }

    ToldPhcClock phc{};
    std::vector<rt::ContractBlown<GptpClock0>> blown{};
    ToldGrid grid{
        rt::ClockAdapter<GptpClock0, ToldPhcClock>{phc},
        contract(),
        [this](rt::ContractBlown<GptpClock0> const& b) { blown.push_back(b); },
        true};
    std::vector<Told> told{};
    MonotonicRawClock::time_point now{};
    size_t step_at_call{0};
    bool known_after_step{false};
};

}  // namespace

// The grid lies on whole periods of the PHC, and begins at the first one ahead.
TEST(ptp_contract_grid, the_first_cycle_is_the_next_period_boundary_of_the_phc)
{
    Bench bench;
    EXPECT_TRUE(bench.grid.align(MonotonicRawClock::from_ns(10'000)));
    EXPECT_EQ(GptpClock0::to_ns(bench.grid.next()), int64_t{1'125'000});
    // On a boundary, the next one: the one it stands on is not ahead.
    EXPECT_TRUE(bench.grid.align(MonotonicRawClock::from_ns(125'000)));
    EXPECT_EQ(GptpClock0::to_ns(bench.grid.next()), int64_t{1'250'000});
}

// Without a bound on the PHC there is nothing to lay a grid on.
TEST(ptp_contract_grid, a_clock_that_is_not_known_lays_no_grid)
{
    Bench bench;
    bench.phc.known = false;
    EXPECT_FALSE(bench.grid.align(MonotonicRawClock::from_ns(10'000)));
    bench.phc.known = true;
    EXPECT_TRUE(bench.grid.align(MonotonicRawClock::from_ns(10'000)));
}

// Every cycle of a stall is called, each with its own scheduled time.
TEST(ptp_contract_grid, a_stall_is_caught_up_with_cycle_by_cycle)
{
    Bench bench;
    EXPECT_TRUE(bench.grid.align(MonotonicRawClock::from_ns(0)));
    auto const first = bench.grid.next();
    EXPECT_TRUE(bench.wake(589us).action == rt::LateAction::wait);
    EXPECT_EQ(bench.told.size(), 6U);
    for (size_t i = 0; i < bench.told.size(); ++i) {
        EXPECT_TRUE(bench.told[i].scheduled == (first + (static_cast<int64_t>(i) * Nanoseconds{125us})));
        EXPECT_EQ(bench.told[i].skipped, int64_t{0});
    }
    EXPECT_TRUE(bench.told[1].lateness == (589us + 25us - 125us));
    EXPECT_TRUE(bench.blown.empty());
}

// Past the longest stall the contract is blown, and the next call is told what was dropped.
TEST(ptp_contract_grid, a_stall_too_long_is_blown_and_the_next_call_is_told)
{
    Bench bench;
    EXPECT_TRUE(bench.grid.align(MonotonicRawClock::from_ns(0)));
    auto const ended = bench.wake(5ms);
    EXPECT_TRUE(ended.action == rt::LateAction::blown);
    EXPECT_EQ(bench.blown.size(), size_t{1});
    EXPECT_EQ(bench.blown[0].missed, ended.missed);
    EXPECT_TRUE(bench.blown[0].next.time == bench.grid.next());
    auto const last = bench.told.back().scheduled;
    EXPECT_TRUE(bench.wake(0ns).action == rt::LateAction::wait);
    EXPECT_EQ(bench.told.back().skipped, ended.missed);
    EXPECT_TRUE((bench.told.back().scheduled - last) == ((ended.missed + 1) * Nanoseconds{125us}));
}

// A step in the middle of catching up ends it. The new grid begins on time, and nothing of the
// step or of the calls before it counts as late, missed or blown.
TEST(ptp_contract_grid, a_step_of_the_phc_is_nobodys_lateness)
{
    Bench bench;
    EXPECT_TRUE(bench.grid.align(MonotonicRawClock::from_ns(0)));
    bench.step_at_call = 3;
    (void)bench.wake(900us);
    EXPECT_EQ(bench.told.size(), 3U);
    EXPECT_FALSE(bench.grid.on_timeline());
    EXPECT_FALSE(bench.grid.align(bench.now));
    bench.phc.known = true;
    // The clock is known again, and the grid still has to be laid.
    EXPECT_FALSE(bench.grid.on_timeline());
    EXPECT_TRUE(bench.grid.align(bench.now));
    EXPECT_TRUE(bench.grid.on_timeline());
    EXPECT_TRUE(bench.wake(0ns).action == rt::LateAction::wait);
    EXPECT_TRUE(bench.told.back().lateness == 0ns);
    EXPECT_EQ(bench.told.back().skipped, int64_t{0});
    EXPECT_TRUE(bench.blown.empty());
    EXPECT_EQ(bench.grid.keeper().late_record().blown, uint64_t{0});
    EXPECT_EQ(bench.grid.keeper().late_record().missed, uint64_t{0});
}

// A clock that is known again at once has stepped all the same: no call is made on a grid that
// nobody laid.
TEST(ptp_contract_grid, a_step_that_is_over_at_once_still_ends_the_grid)
{
    Bench bench;
    EXPECT_TRUE(bench.grid.align(MonotonicRawClock::from_ns(0)));
    bench.step_at_call = 3;
    bench.known_after_step = true;
    (void)bench.wake(900us);
    EXPECT_EQ(bench.told.size(), 3U);
    EXPECT_FALSE(bench.grid.on_timeline());
    EXPECT_TRUE(bench.grid.align(bench.now));
    EXPECT_TRUE(bench.grid.on_timeline());
}

// The contract sets the period, and a compensation cannot wake before its early limit.
TEST(ptp_timer_params, a_contract_sets_the_period_and_cuts_the_compensation)
{
    PtpTimeBridge bridge;
    auto const no_blown = [](rt::ContractBlown<GptpClock0> const&) {};
    auto const cut = make_ptp_timer(bridge, {.contract = contract(), .blown = no_blown, .compensation = -40us, .cpu = 2}, NO_WAKE);
    EXPECT_TRUE(cut.period() == 125us);
    EXPECT_TRUE(cut.compensation() == -5us);
    EXPECT_TRUE(cut.cpu() == 2);
    EXPECT_TRUE(cut.realtime_enabled());
    auto const kept = make_ptp_timer(bridge, {.contract = contract(), .blown = no_blown, .compensation = -3us}, NO_WAKE);
    EXPECT_TRUE(kept.compensation() == -3us);
    EXPECT_FALSE(kept.cpu().has_value());
}

// A timer without a contract has nothing to tell of one.
TEST(ptp_timer_params, a_timer_without_a_contract_has_no_record_and_no_evidence)
{
    PtpTimeBridge bridge;
    auto timer = make_ptp_timer(bridge, {.period = Nanoseconds{1'000'000}}, NO_WAKE);
    EXPECT_EQ(timer.late_record().calls, uint64_t{0});
    EXPECT_FALSE(timer.take_evidence().has_value());
}

// A timer made with its period alone compensates nothing, runs at realtime priority and is pinned
// to no CPU.
TEST(ptp_timer_params, a_period_alone_leaves_the_rest_at_what_the_struct_says)
{
    PtpTimeBridge bridge;
    auto const timer = make_ptp_timer(bridge, {.period = std::chrono::microseconds{125}}, NO_WAKE);
    EXPECT_EQ(timer.period().count(), int64_t{125'000});
    EXPECT_EQ(timer.period_ns(), int64_t{125'000});
    EXPECT_EQ(timer.compensation().count(), int64_t{0});
    EXPECT_TRUE(timer.realtime_enabled());
    EXPECT_FALSE(timer.cpu().has_value());
    EXPECT_FALSE(timer.is_running());
}

// Each value given by name is the one the timer has.
TEST(ptp_timer_params, each_value_given_is_the_one_the_timer_has)
{
    PtpTimeBridge bridge;
    auto const timer = make_ptp_timer(
        bridge,
        {.period = Nanoseconds{1'000'000}, .compensation = Nanoseconds{-40'000}, .realtime_priority = false, .cpu = 2},
        NO_WAKE);
    EXPECT_EQ(timer.period().count(), int64_t{1'000'000});
    EXPECT_EQ(timer.compensation().count(), int64_t{-40'000});
    EXPECT_EQ(timer.compensation_ns(), int64_t{-40'000});
    EXPECT_FALSE(timer.realtime_enabled());
    EXPECT_TRUE(timer.cpu() == 2);
}

// A CPU below zero is none, as a configuration writes it, and CPU 0 is a CPU.
TEST(ptp_timer_params, a_cpu_below_zero_is_none_and_cpu_zero_is_a_cpu)
{
    PtpTimeBridge bridge;
    int const from_config = -1;
    EXPECT_FALSE(make_ptp_timer(bridge, {.period = Nanoseconds{1'000'000}, .cpu = from_config}, NO_WAKE).cpu().has_value());
    EXPECT_TRUE(make_ptp_timer(bridge, {.period = Nanoseconds{1'000'000}, .cpu = 0}, NO_WAKE).cpu() == 0);
    EXPECT_FALSE(make_ptp_timer(bridge, {.period = Nanoseconds{1'000'000}, .cpu = std::nullopt}, NO_WAKE).cpu().has_value());
}

// The form that takes its values in a row makes the same timer.
TEST(ptp_timer_params, the_form_with_values_in_a_row_makes_the_same_timer)
{
    PtpTimeBridge bridge;
    auto const in_a_row = make_ptp_timer(bridge, 250'000, NO_WAKE, -5'000, false, 1);
    auto const by_name = make_ptp_timer(
        bridge,
        {.period = Nanoseconds{250'000}, .compensation = Nanoseconds{-5'000}, .realtime_priority = false, .cpu = 1},
        NO_WAKE);
    EXPECT_TRUE(in_a_row.period() == by_name.period());
    EXPECT_TRUE(in_a_row.compensation() == by_name.compensation());
    EXPECT_TRUE(in_a_row.realtime_enabled() == by_name.realtime_enabled());
    EXPECT_TRUE(in_a_row.cpu() == by_name.cpu());
    // The old form pins to CPU 3 unless told; the new one pins nowhere unless told.
    EXPECT_TRUE(make_ptp_timer(bridge, 250'000, NO_WAKE).cpu() == 3);
}

// A period of zero or below is refused at start(), and no thread is made.
TEST(ptp_timer_params, a_period_not_above_zero_is_refused_at_start)
{
    PtpTimeBridge bridge;
    for (int64_t const period : {int64_t{0}, int64_t{-1'000'000}}) {
        auto timer = make_ptp_timer(bridge, {.period = Nanoseconds{period}}, NO_WAKE);
        auto const started = timer.start();
        EXPECT_TRUE((!started.has_value()) && (started.error() == PtpError::invalid_period));
        EXPECT_FALSE(timer.is_running());
    }
}

TEST_MAIN(statusbar_ptpclient, ptpclient_timer_test)
