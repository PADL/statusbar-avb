#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file ptpclient_contract_grid.hpp
/// @brief The grid of period boundaries that a PtpTimer with a timing contract runs on, and the
///        contract it keeps. It has no thread and reads no clock: PtpTimer is the thread.

#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_contract_keeper.hpp"
#include "statusbar/realtime/realtime_contract_schedule.hpp"
#include "statusbar/realtime/realtime_late_decider.hpp"
#include "statusbar/realtime/realtime_timer_schedule.hpp"
#include "statusbar/realtime/realtime_timing_contract.hpp"

#include <cstdint>
#include <type_traits>
#include <utility>

namespace statusbar::ptpclient {

/// Told on the timer's thread that the contract was blown. The cycle numbers in it count periods
/// of the PHC's clock since that clock's zero.
using PtpBlownCallback = realtime::BlownCallback<realtime::GptpClock0>;

/// A grid belongs to the timeline the clock was on when the grid was laid. After a step of the
/// clock its instants are times of a clock that no longer exists: the timer lays it again, and the
/// cycles that the step took away are nobody's lateness.
/// @tparam ClockAdapterT The PHC's clock, with its quality
template <realtime::TimerClockType ClockAdapterT>
    requires std::is_same_v<typename ClockAdapterT::clock_type, realtime::GptpClock0>
class PtpContractGrid
{
  public:
    using time_point = realtime::GptpClock0::time_point;

    PtpContractGrid(
        ClockAdapterT const& clock, realtime::CheckedContract const& contract, PtpBlownCallback blown, bool const keep_call_history)
        : schedule_{clock, {.period = contract.period(), .start_offset_cycles = 1, .resync_interval_cycles = 1}}
        , keeper_{contract, std::move(blown), keep_call_history}
    {}

    /// Lay the grid: its first cycle is the first period boundary after @p raw_now.
    /// @return false when the clock claims no bound, or stepped meanwhile: ask again later
    [[nodiscard]] auto align(realtime::MonotonicRawClock::time_point const raw_now) -> bool
    {
        if (!schedule_.is_ready()) {
            return false;
        }
        timeline_ = schedule_.adapter().quality().epoch;
        schedule_.begin(schedule_.adapter().from_raw(raw_now));
        return on_timeline();
    }

    /// Whether the clock is still on the timeline that align() found.
    [[nodiscard]] auto on_timeline() const -> bool
    {
        return (schedule_.timeline() == timeline_) && (!schedule_.timeline_changed());
    }

    /// The scheduled time of the cycle to be called next.
    [[nodiscard]] auto next() const noexcept -> time_point { return schedule_.deadline().scheduled; }

    /// Serve a wake that came @p lateness past next(): make the calls that the contract says are
    /// due through @p port. A step of the clock ends it, as the port's own keep_going() does.
    template <realtime::ContractPort PortT>
    auto serve(realtime::Nanoseconds const lateness, PortT& port) -> realtime::LateDecision
    {
        SteadyPort<PortT> steady{*this, port};
        return keeper_.serve(schedule_, lateness, steady);
    }

    [[nodiscard]] auto keeper() noexcept -> realtime::ContractKeeper<realtime::GptpClock0>& { return keeper_; }
    [[nodiscard]] auto keeper() const noexcept -> realtime::ContractKeeper<realtime::GptpClock0> const& { return keeper_; }

  private:
    /// The timer's port, for as long as the clock stays on the grid's timeline.
    template <realtime::ContractPort PortT>
    struct SteadyPort
    {
        PtpContractGrid const& grid;
        PortT& port;

        auto call(realtime::WaitResult const& wait) -> realtime::Nanoseconds { return port.call(wait); }
        [[nodiscard]] auto raw_now() -> realtime::MonotonicRawClock::time_point { return port.raw_now(); }
        [[nodiscard]] auto keep_going() -> bool { return port.keep_going() && grid.on_timeline(); }
    };

    realtime::TimerSchedule<ClockAdapterT> schedule_;
    realtime::ContractKeeper<realtime::GptpClock0> keeper_;
    uint64_t timeline_{0};
};

}  // namespace statusbar::ptpclient
