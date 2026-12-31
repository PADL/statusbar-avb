// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#pragma once

// The plan of a command-line tool that discovers one target and sends it commands: when to send one,
// when one has ended, and when the run has.

#include "statusbar/params/params_required.hpp"
#include "statusbar/sm/sm_core.hpp"

#include <chrono>
#include <cstdint>
#include <optional>

namespace statusbar::atdecc {

/// What a tool that sends commands to one target does at a tick.
enum class CommandRunStep : uint8_t
{
    Wait,    ///< Nothing now.
    Send,    ///< Send the next command. The plan takes it as sent.
    GiveUp,  ///< The target was not discovered in time, and the run ends.
};

/// The run of a tool that sends commands to one target, by what the AEM controller state machine tells
/// it: one command, or a poll at an interval. One command is in flight at a time. A response ends it,
/// and so does the state machine's timeout, which comes when the command and its retry have each gone
/// 250 ms without one (IEEE 1722.1-2021 9.3.2.6 and timeout(inflight), 9.3.6.3.4). A target that was
/// never discovered ends the run.
class CommandRunPlan
{
  public:
    struct Params
    {
        /// The time from one command to the next.
        params::Required<std::chrono::nanoseconds> interval;
        /// The commands of the run, or 0 for a run that goes on until it is stopped.
        params::Required<int64_t> count;
        /// How long after the start a target that was never discovered ends the run.
        params::Required<std::chrono::nanoseconds> discovery_timeout;
    };

    /// A plan for a run that starts at @p start.
    constexpr CommandRunPlan(sm::TimePoint const start, Params const& params) noexcept
        : start_{start}
        , interval_{params.interval.value}
        , count_{params.count.value}
        , discovery_timeout_{params.discovery_timeout.value}
    {}

    /// What to do at @p now, with the target discovered (@p target_known) or not.
    [[nodiscard]] constexpr auto step(sm::TimePoint const now, bool const target_known) noexcept -> CommandRunStep
    {
        if (finished()) {
            return CommandRunStep::Wait;
        }
        if (!target_known) {
            return step_without_target(now);
        }
        ever_known_ = true;
        return due(now) ? take_send(now) : CommandRunStep::Wait;
    }

    /// The command in flight was answered. False, and nothing changes, when none is in flight.
    constexpr auto answered() noexcept -> bool { return end_command(false); }

    /// The command in flight ended with no answer: the state machine's timeout, or it could not be sent.
    /// False, and nothing changes, when none is in flight.
    constexpr auto unanswered() noexcept -> bool { return end_command(true); }

    /// Whether the run is over: it gave up on the target, or it has had its count of commands.
    [[nodiscard]] constexpr auto finished() const noexcept -> bool { return gave_up_ || ((count_ > 0) && (ended_ >= count_)); }

    /// The commands that have ended, answered or not.
    [[nodiscard]] constexpr auto ended() const noexcept -> int64_t { return ended_; }

    /// The commands that ended with no answer.
    [[nodiscard]] constexpr auto unanswered_count() const noexcept -> int64_t { return unanswered_; }

    /// Whether the target was found and every command so far was answered.
    [[nodiscard]] constexpr auto clean() const noexcept -> bool { return (!gave_up_) && (unanswered_ == 0); }

  private:
    /// Whether the next command goes now: none is in flight, and the last went an interval ago or none has gone.
    [[nodiscard]] constexpr auto due(sm::TimePoint const now) const noexcept -> bool
    {
        return (!in_flight_) && ((!last_sent_) || ((now - *last_sent_) >= interval_));
    }

    constexpr auto take_send(sm::TimePoint const now) noexcept -> CommandRunStep
    {
        last_sent_ = now;
        in_flight_ = true;
        return CommandRunStep::Send;
    }

    /// A tick with no target: the run ends when it has never had one for the discovery timeout.
    constexpr auto step_without_target(sm::TimePoint const now) noexcept -> CommandRunStep
    {
        if (ever_known_ || ((now - start_) < discovery_timeout_)) {
            return CommandRunStep::Wait;
        }
        gave_up_ = true;
        return CommandRunStep::GiveUp;
    }

    constexpr auto end_command(bool const without_answer) noexcept -> bool
    {
        if (!in_flight_) {
            return false;
        }
        in_flight_ = false;
        ++ended_;
        unanswered_ += without_answer ? 1 : 0;
        return true;
    }

    sm::TimePoint start_;
    std::chrono::nanoseconds interval_;
    int64_t count_;
    std::chrono::nanoseconds discovery_timeout_;
    std::optional<sm::TimePoint> last_sent_{};
    int64_t ended_{0};
    int64_t unanswered_{0};
    bool in_flight_{false};
    bool ever_known_{false};
    bool gave_up_{false};
};

}  // namespace statusbar::atdecc
