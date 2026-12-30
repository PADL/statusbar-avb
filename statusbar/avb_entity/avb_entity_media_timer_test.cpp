// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The media timer's timing contract: its terms from the entity's settings, the time a tick is told,
// and what a stall does to the packets, on synthetic time.

#include "statusbar/avb_entity/avb_entity_media_timer.hpp"

#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <limits>

using namespace std::chrono_literals;
using namespace statusbar;
using avb_entity::media_tick;
using avb_entity::media_timer_contract;
using avb_entity::MediaTimerNeeds;
using avb_entity::MediaTimerOptions;
using realtime::ContractFault;
using Gptp = realtime::GptpClock0;
using Raw = realtime::MonotonicRawClock;

namespace {

/// Strict class A: a packet each 125 us, presented 2 ms ahead.
constexpr MediaTimerNeeds CLASS_A{.period = 125us, .presentation_offset_ns = 2'000'000};

constexpr int64_t EPOCH_NS = 1'765'000'000'000'000'000;

/// The wake for the tick scheduled @p at past the epoch, which came @p late.
auto wake_at(realtime::Nanoseconds const at, realtime::Nanoseconds const late) -> ptpclient::TimerWakeInfo
{
    auto const scheduled = Gptp::from_ns(EPOCH_NS) + at;
    return {
        .scheduled_time = scheduled,
        .actual_time = scheduled + late,
        .error = late,
        .wake_count = 1,
        .actual_raw = Raw::time_point{} + 7s + at + late};
}

/// How the packets of a media clock fared around one stall.
struct Fared
{
    int64_t least_margin_ns{std::numeric_limits<int64_t>::max()};
    int short_of_margin{0};
    uint32_t largest_packet{0};
    uint64_t samples{0};
};

/// A thousand ticks of the default contract, tick 100 working for @p stall and the others for 32 us.
auto run_through(realtime::Nanoseconds const stall) -> Fared
{
    ptpclient::MediaClockGenerator clock{{.sample_rate_hz = 48'000.0, .presentation_offset_ns = 2'000'000}};
    auto const contract = media_timer_contract(CLASS_A, {});
    realtime::LateDecider decider{*contract};
    Fared fared{};
    realtime::Nanoseconds now{0};
    for (int64_t k = 0; k < 1000; ++k) {
        auto const at = k * 125us;
        bool const slept = now <= at;
        now = std::max(now, realtime::Nanoseconds{at});
        auto const decision = slept ? decider.woken(now - at) : decider.returned(now - at);
        if (decision.action == realtime::LateAction::blown) {
            k += decision.missed - 1;
            continue;
        }
        auto const tick = media_tick(wake_at(at, now - at), true);
        auto const emit = clock.advance(tick.gptp, ptpclient::MediaClockGenerator::Rate{}, 6);
        auto const margin = (clock.presentation_for(emit.first_index) - (Gptp::from_ns(EPOCH_NS) + now)).count();
        fared.least_margin_ns = std::min(fared.least_margin_ns, margin);
        fared.short_of_margin += margin < 1'875'000 ? 1 : 0;
        fared.largest_packet = std::max(fared.largest_packet, emit.samples);
        fared.samples += emit.samples;
        realtime::Nanoseconds const worked = k == 100 ? stall : realtime::Nanoseconds{32us};
        decider.took(worked);
        now += worked;
    }
    return fared;
}

}  // namespace

TEST(media_timer, class_a_catches_up_a_stall_of_half_the_presentation_offset)
{
    auto const contract = media_timer_contract(CLASS_A, {});
    EXPECT_TRUE(contract.has_value());
    if (!contract) {
        return;
    }
    EXPECT_TRUE(contract->catches_up());
    EXPECT_TRUE(contract->longest_stall() == 1ms);
    EXPECT_TRUE(contract->budget() == 100us);
    EXPECT_TRUE(contract->blown_action() == realtime::BlownAction::tell_application);
}

TEST(media_timer, the_options_set_the_budget_and_the_stall)
{
    auto const contract = media_timer_contract(CLASS_A, {.budget_us = 60, .longest_stall_us = 1'500});
    EXPECT_TRUE(contract.has_value());
    if (!contract) {
        return;
    }
    EXPECT_TRUE(contract->budget() == 60us);
    EXPECT_TRUE(contract->longest_stall() == 1500us);
}

TEST(media_timer, a_longer_period_has_a_longer_budget)
{
    auto const contract = media_timer_contract({.period = 500us, .presentation_offset_ns = 4'000'000}, {});
    EXPECT_TRUE(contract.has_value());
    if (!contract) {
        return;
    }
    EXPECT_TRUE(contract->budget() == 400us);
    EXPECT_TRUE(contract->longest_stall() == 2ms);
}

TEST(media_timer, a_compensation_either_way_is_within_the_contract)
{
    for (auto const shift : {-20'000, 20'000}) {
        auto const contract = media_timer_contract(
            {.period = 125us, .presentation_offset_ns = 2'000'000, .compensation = realtime::Nanoseconds{shift}}, {});
        EXPECT_TRUE(contract.has_value());
        if (!contract) {
            return;
        }
        EXPECT_TRUE(contract->early() == (shift < 0 ? 25us : 5us));
    }
}

TEST(media_timer, a_wake_moved_by_the_compensation_is_expected_that_much_earlier_or_later)
{
    auto const claim = [](realtime::Nanoseconds const compensation) {
        return avb_entity::media_wake_claim({.period = 125us, .presentation_offset_ns = 2'000'000, .compensation = compensation});
    };
    EXPECT_TRUE((claim(0us).earliest.value == 5us) && (claim(0us).latest.value == 50us));
    EXPECT_TRUE((claim(20us).earliest.value == 5us) && (claim(20us).latest.value == 70us));
    EXPECT_TRUE((claim(-20us).earliest.value == 25us) && (claim(-20us).latest.value == 50us));
}

// Settings from outside: each is refused with its reason, and none overflows on the way.
TEST(media_timer, terms_that_cannot_be_kept_are_refused)
{
    constexpr auto MOST = realtime::Nanoseconds::max();
    auto const fault = [](MediaTimerNeeds const& needs, MediaTimerOptions const& options) {
        auto const contract = media_timer_contract(needs, options);
        return contract ? std::optional<ContractFault>{} : std::optional{contract.error()};
    };
    EXPECT_TRUE(fault(CLASS_A, {.budget_us = 125}) == ContractFault::budget_out_of_range);
    EXPECT_TRUE(fault(CLASS_A, {.budget_us = 120, .longest_stall_us = 1'000'000}) == ContractFault::hold_too_long);
    EXPECT_TRUE(fault({.period = 0ns, .presentation_offset_ns = 2'000'000}, {}) == ContractFault::period_not_positive);
    EXPECT_TRUE(fault({.period = 125us, .presentation_offset_ns = 0}, {}) == ContractFault::wakes_too_late);
    EXPECT_TRUE(
        fault({.period = 125us, .presentation_offset_ns = 2'000'000, .compensation = -MOST}, {}) ==
        ContractFault::early_out_of_range);
    EXPECT_TRUE(
        fault({.period = 125us, .presentation_offset_ns = std::numeric_limits<uint64_t>::max()}, {}) ==
        ContractFault::hold_too_long);
}

TEST(media_timer, a_tick_under_the_contract_is_told_its_scheduled_time_on_both_clocks)
{
    auto const late = wake_at(125us, 713us);
    auto const tick = media_tick(late, true);
    EXPECT_TRUE(tick.gptp == late.scheduled_time);
    EXPECT_TRUE(tick.raw == Raw::time_point{} + 7s + 125us);
    auto const early = media_tick(wake_at(250us, -300ns), true);
    EXPECT_TRUE(early.raw == Raw::time_point{} + 7s + 250us);
}

TEST(media_timer, a_tick_without_a_contract_is_told_when_it_woke)
{
    auto const wake = wake_at(125us, 713us);
    auto const tick = media_tick(wake, false);
    EXPECT_TRUE(tick.gptp == wake.actual_time);
    EXPECT_TRUE(tick.raw == wake.actual_raw);
}

TEST(media_timer, a_lateness_out_of_range_leaves_the_raw_time_as_read)
{
    auto wake = wake_at(0ns, 0ns);
    wake.error = realtime::Nanoseconds::min();
    EXPECT_TRUE(media_tick(wake, true).raw == wake.actual_raw);
}

TEST(media_timer, a_stall_within_the_contract_loses_no_sample_and_stretches_no_packet)
{
    auto const quiet = run_through(32us);
    EXPECT_EQ(quiet.short_of_margin, 0);
    auto const stalled = run_through(713us);
    EXPECT_EQ(stalled.samples, quiet.samples);
    EXPECT_EQ(stalled.largest_packet, uint32_t{6});
    EXPECT_EQ(stalled.least_margin_ns, int64_t{1'287'000});
    EXPECT_EQ(stalled.short_of_margin, 7);
}

// The evidence tells a late wake from a tick that worked too long.
TEST(media_timer, the_longest_tick_is_found_wherever_it_is)
{
    realtime::Evidence evidence{};
    EXPECT_FALSE(avb_entity::longest_tick(evidence).has_value());
    evidence.began = realtime::CallRecord{.cycle = 1, .duration = 713us};
    evidence.calls.at(0) = {.cycle = 2, .duration = 32us};
    evidence.count = 1;
    EXPECT_EQ(avb_entity::longest_tick(evidence)->cycle, int64_t{1});
    evidence.calls.at(1) = {.cycle = 3, .duration = 800us};
    EXPECT_EQ(avb_entity::longest_tick(evidence)->cycle, int64_t{1});  // not counted yet
    evidence.count = 2;
    EXPECT_EQ(avb_entity::longest_tick(evidence)->cycle, int64_t{3});
}

TEST(media_timer, a_count_too_large_for_a_log_line_is_said_as_the_largest)
{
    EXPECT_EQ(avb_entity::log_count(188), uint32_t{188});
    EXPECT_EQ(avb_entity::log_count(0xFFFFFFFFULL), uint32_t{0xFFFFFFFF});
    EXPECT_EQ(avb_entity::log_count(0x100000000ULL), uint32_t{0xFFFFFFFF});
}

TEST_MAIN(statusbar_avb_entity, avb_entity_media_timer_test)
