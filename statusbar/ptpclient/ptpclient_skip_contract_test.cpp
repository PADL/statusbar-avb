// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/ptpclient/ptpclient_skip_contract.hpp"

#include "statusbar/realtime/realtime_late_decider.hpp"
#include "statusbar/realtime/realtime_timing_contract.hpp"
#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>

namespace {

using namespace statusbar;
using namespace std::chrono_literals;
using ptpclient::skip_contract;
using realtime::ContractFault;
using realtime::LateAction;
using realtime::Nanoseconds;

auto decider() -> realtime::LateDecider
{
    return realtime::LateDecider{*skip_contract({.period = 50us, .longest_stall = 1ms})};
}

/// Why there is no contract. The one fault these cases never have stands for a contract.
auto fault_of(ptpclient::SkipContractNeeds const& needs) -> ContractFault
{
    auto const contract = skip_contract(needs);
    return contract ? ContractFault::claim_negative : contract.error();
}

}  // namespace

TEST(skip_contract, the_terms_follow_from_the_period)
{
    auto const contract = skip_contract({.period = 50us, .longest_stall = 1ms});
    EXPECT_TRUE(contract.has_value());
    EXPECT_FALSE(contract->catches_up());
    EXPECT_TRUE(contract->budget() == 40us);
    EXPECT_TRUE(contract->latest_start() == 50us);
    EXPECT_TRUE(contract->longest_stall() == 1ms);
}

TEST(skip_contract, periods_from_6_us_to_100_s_have_one)
{
    for (int64_t us = 6; us <= 1000; ++us) {
        EXPECT_TRUE(skip_contract({.period = std::chrono::microseconds{us}, .longest_stall = 1ms}).has_value());
    }
    for (auto const period : {Nanoseconds{10ms}, Nanoseconds{1s}, Nanoseconds{100s}}) {
        EXPECT_TRUE(skip_contract({.period = period, .longest_stall = 100s}).has_value());
    }
    EXPECT_TRUE(fault_of({.period = 5us, .longest_stall = 1ms}) == ContractFault::early_out_of_range);
}

TEST(skip_contract, values_out_of_range_are_refused)
{
    EXPECT_TRUE(fault_of({.period = 0ns, .longest_stall = 1ms}) == ContractFault::period_not_positive);
    EXPECT_TRUE(fault_of({.period = Nanoseconds::min(), .longest_stall = 1ms}) == ContractFault::period_not_positive);
    EXPECT_TRUE(fault_of({.period = 100s + 1ns, .longest_stall = 1ms}) == ContractFault::too_large);
    EXPECT_TRUE(fault_of({.period = Nanoseconds::max(), .longest_stall = 1ms}) == ContractFault::too_large);
    EXPECT_TRUE(fault_of({.period = 50us, .longest_stall = Nanoseconds::max()}) == ContractFault::too_large);
    EXPECT_TRUE(fault_of({.period = 50us, .longest_stall = -1ns}) == ContractFault::stall_out_of_range);
}

TEST(skip_contract, a_compensation_as_long_as_the_period_is_refused)
{
    EXPECT_TRUE(skip_contract({.period = 50us, .longest_stall = 1ms, .compensation = 49us}).has_value());
    EXPECT_TRUE(fault_of({.period = 50us, .longest_stall = 1ms, .compensation = 50us}) == ContractFault::wakes_too_late);
    EXPECT_TRUE(
        fault_of({.period = 50us, .longest_stall = 1ms, .compensation = Nanoseconds::max()}) == ContractFault::wakes_too_late);
    EXPECT_TRUE(skip_contract({.period = 50us, .longest_stall = 1ms, .compensation = -44us}).has_value());
    EXPECT_TRUE(fault_of({.period = 50us, .longest_stall = 1ms, .compensation = -50us}) == ContractFault::wakes_too_early);
    EXPECT_TRUE(
        fault_of({.period = 50us, .longest_stall = 1ms, .compensation = Nanoseconds::min()}) == ContractFault::wakes_too_early);
}

TEST(skip_contract, a_call_late_by_a_period_is_made_at_once)
{
    auto late = decider();
    EXPECT_TRUE(late.woken(50us).action == LateAction::call);
    EXPECT_EQ(late.record().missed, uint64_t{0});
}

TEST(skip_contract, a_later_call_is_left_out_and_the_next_does_its_work)
{
    auto late = decider();
    auto const decision = late.woken(713us);
    EXPECT_TRUE(decision.action == LateAction::pass_over);
    EXPECT_EQ(late.record().blown, uint64_t{0});
    auto const next = late.woken(2us);
    EXPECT_TRUE(next.action == LateAction::call);
    EXPECT_EQ(next.missed, decision.missed);
}

TEST(skip_contract, a_longer_stall_is_blown)
{
    auto late = decider();
    EXPECT_TRUE(late.woken(1ms).action == LateAction::pass_over);
    EXPECT_TRUE(late.woken(1ms + 1ns).action == LateAction::blown);
    EXPECT_EQ(late.record().blown, uint64_t{1});
}

TEST_MAIN(statusbar_ptpclient, ptpclient_skip_contract_test)
