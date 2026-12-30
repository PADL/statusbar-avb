// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_service_timer.hpp"

#include "statusbar/realtime/realtime_timing_contract.hpp"
#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>
#include <limits>

namespace {

using namespace statusbar;
using namespace std::chrono_literals;
using avb_entity::service_timer_contract;

constexpr uint64_t OFFSET_2MS = 2'000'000;

}  // namespace

TEST(service_timer, a_stall_of_half_the_presentation_offset_is_passed_over)
{
    auto const contract = service_timer_contract({.period = 50us, .presentation_offset_ns = OFFSET_2MS});
    EXPECT_TRUE(contract.has_value());
    EXPECT_FALSE(contract->catches_up());
    EXPECT_TRUE(contract->longest_stall() == 1ms);
}

// stream_rx.period_us takes 5 to 1000. Clocks that may wake 5 us early leave no room at 5 us.
TEST(service_timer, every_period_the_options_take_but_the_shortest_has_a_contract)
{
    for (int64_t us = 6; us <= 1000; ++us) {
        EXPECT_TRUE(
            service_timer_contract({.period = std::chrono::microseconds{us}, .presentation_offset_ns = OFFSET_2MS}).has_value());
    }
    EXPECT_FALSE(service_timer_contract({.period = 5us, .presentation_offset_ns = OFFSET_2MS}).has_value());
}

TEST(service_timer, values_of_any_size_are_taken_or_refused)
{
    constexpr auto MOST = realtime::Nanoseconds::max();
    EXPECT_FALSE(service_timer_contract({.period = 50us, .presentation_offset_ns = OFFSET_2MS, .compensation = MOST}).has_value());
    EXPECT_TRUE(
        service_timer_contract({.period = 50us, .presentation_offset_ns = std::numeric_limits<uint64_t>::max()}).has_value());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_service_timer_test)
