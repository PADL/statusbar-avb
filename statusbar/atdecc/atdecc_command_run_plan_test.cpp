// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/atdecc/atdecc_command_run_plan.hpp"

#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>

using namespace statusbar;
using namespace statusbar::atdecc;

namespace {

using namespace std::chrono_literals;

constexpr auto at(std::chrono::milliseconds const ms) -> sm::TimePoint
{
    return sm::Clock::from_ns(std::chrono::nanoseconds{ms}.count());
}

constexpr auto plan_of(int64_t const count) -> CommandRunPlan
{
    return CommandRunPlan{at(0ms), {.interval = 1000ms, .count = count, .discovery_timeout = 5000ms}};
}

}  // namespace

TEST(command_run_plan, one_command_is_in_flight_at_a_time)
{
    auto plan = plan_of(0);
    EXPECT_TRUE(plan.step(at(100ms), true) == CommandRunStep::Send);
    EXPECT_TRUE(plan.step(at(200ms), true) == CommandRunStep::Wait);
    // Not answered and not timed out yet: the interval alone sends nothing.
    EXPECT_TRUE(plan.step(at(1100ms), true) == CommandRunStep::Wait);
    EXPECT_TRUE(plan.step(at(5000ms), true) == CommandRunStep::Wait);
    EXPECT_EQ(plan.ended(), 0);
}

TEST(command_run_plan, the_next_command_goes_an_interval_after_the_last)
{
    auto plan = plan_of(0);
    EXPECT_TRUE(plan.step(at(100ms), true) == CommandRunStep::Send);
    EXPECT_TRUE(plan.answered());
    EXPECT_EQ(plan.ended(), 1);
    EXPECT_TRUE(plan.step(at(1099ms), true) == CommandRunStep::Wait);
    EXPECT_TRUE(plan.step(at(1100ms), true) == CommandRunStep::Send);
    EXPECT_TRUE(plan.clean());
}

// The state machine's timeout ends the poll as an answer does, so a run of a count ends against a
// target that answers nothing.
TEST(command_run_plan, a_timeout_ends_the_poll_and_counts)
{
    auto plan = plan_of(2);
    EXPECT_TRUE(plan.step(at(100ms), true) == CommandRunStep::Send);
    EXPECT_TRUE(plan.unanswered());
    EXPECT_FALSE(plan.finished());
    EXPECT_TRUE(plan.step(at(1100ms), true) == CommandRunStep::Send);
    EXPECT_TRUE(plan.unanswered());
    EXPECT_TRUE(plan.finished());
    EXPECT_EQ(plan.ended(), 2);
    EXPECT_EQ(plan.unanswered_count(), 2);
    EXPECT_FALSE(plan.clean());
    EXPECT_TRUE(plan.step(at(2100ms), true) == CommandRunStep::Wait);
}

TEST(command_run_plan, a_run_of_a_count_ends_at_its_count_and_one_of_none_does_not)
{
    auto counted = plan_of(1);
    EXPECT_TRUE(counted.step(at(0ms), true) == CommandRunStep::Send);
    EXPECT_FALSE(counted.finished());
    EXPECT_TRUE(counted.answered());
    EXPECT_TRUE(counted.finished());
    EXPECT_TRUE(counted.clean());

    auto endless = plan_of(0);
    for (int i = 0; i < 50; ++i) {
        EXPECT_TRUE(endless.step(at(std::chrono::milliseconds{i * 1000}), true) == CommandRunStep::Send);
        EXPECT_TRUE(endless.answered());
    }
    EXPECT_FALSE(endless.finished());
    EXPECT_EQ(endless.ended(), 50);
}

TEST(command_run_plan, a_target_never_discovered_ends_the_run)
{
    auto plan = plan_of(0);
    EXPECT_TRUE(plan.step(at(0ms), false) == CommandRunStep::Wait);
    EXPECT_TRUE(plan.step(at(4999ms), false) == CommandRunStep::Wait);
    EXPECT_FALSE(plan.finished());
    EXPECT_TRUE(plan.step(at(5000ms), false) == CommandRunStep::GiveUp);
    EXPECT_TRUE(plan.finished());
    EXPECT_FALSE(plan.clean());
    EXPECT_EQ(plan.ended(), 0);
    // It gives up once, and sends nothing to a target that turns up after.
    EXPECT_TRUE(plan.step(at(5100ms), false) == CommandRunStep::Wait);
    EXPECT_TRUE(plan.step(at(5200ms), true) == CommandRunStep::Wait);
}

// A target that was there and went away is waited for: the run does not end, and polls again when it is back.
TEST(command_run_plan, a_target_that_leaves_is_waited_for)
{
    auto plan = plan_of(0);
    EXPECT_TRUE(plan.step(at(4000ms), true) == CommandRunStep::Send);
    EXPECT_TRUE(plan.answered());
    EXPECT_TRUE(plan.step(at(9000ms), false) == CommandRunStep::Wait);
    EXPECT_TRUE(plan.step(at(60000ms), false) == CommandRunStep::Wait);
    EXPECT_FALSE(plan.finished());
    EXPECT_TRUE(plan.step(at(60100ms), true) == CommandRunStep::Send);
    EXPECT_TRUE(plan.clean());
}

TEST(command_run_plan, an_outcome_with_no_poll_in_flight_changes_nothing)
{
    auto plan = plan_of(1);
    EXPECT_FALSE(plan.answered());
    EXPECT_FALSE(plan.unanswered());
    EXPECT_EQ(plan.ended(), 0);
    EXPECT_TRUE(plan.step(at(0ms), true) == CommandRunStep::Send);
    EXPECT_TRUE(plan.answered());
    // A second answer to the one command is not a second poll.
    EXPECT_FALSE(plan.answered());
    EXPECT_FALSE(plan.unanswered());
    EXPECT_EQ(plan.ended(), 1);
    EXPECT_TRUE(plan.clean());
}

TEST_MAIN(statusbar_atdecc, atdecc_command_run_plan_test)
