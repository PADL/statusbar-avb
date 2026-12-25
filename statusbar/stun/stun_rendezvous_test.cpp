// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file stun_rendezvous_test.cpp
/// @brief When a rendezvous has waited long enough: the time that has passed against the timeout,
/// for the usual timeouts and for ones no clock could reach.

#include "statusbar/stun/stun_rendezvous.hpp"

#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>
#include <limits>

using namespace statusbar;

namespace {

using Elapsed = std::chrono::steady_clock::duration;
using std::chrono::milliseconds;
using std::chrono::nanoseconds;

constexpr int64_t MOST = std::numeric_limits<int64_t>::max();

}  // namespace

TEST(rendezvous_timeout, a_wait_shorter_than_the_timeout_goes_on)
{
    static_assert(!stun::rendezvous_timed_out(Elapsed::zero(), 60'000));
    static_assert(!stun::rendezvous_timed_out(milliseconds{59'999}, 60'000));
    static_assert(!stun::rendezvous_timed_out(milliseconds{60'000} - nanoseconds{1}, 60'000));
}

TEST(rendezvous_timeout, a_wait_as_long_as_the_timeout_is_over)
{
    static_assert(stun::rendezvous_timed_out(milliseconds{60'000}, 60'000));
    static_assert(stun::rendezvous_timed_out(milliseconds{60'001}, 60'000));
    static_assert(stun::rendezvous_timed_out(std::chrono::hours{1}, 60'000));
}

TEST(rendezvous_timeout, no_timeout_at_all_is_over_at_once)
{
    static_assert(stun::rendezvous_timed_out(Elapsed::zero(), 0));
    static_assert(stun::rendezvous_timed_out(Elapsed::zero(), -1));
    static_assert(stun::rendezvous_timed_out(milliseconds{5}, std::numeric_limits<int64_t>::min()));
}

TEST(rendezvous_timeout, the_longest_timeout_there_is_does_not_overflow)
{
    // As nanoseconds this timeout is far past what a count can hold. It is
    // never made into nanoseconds, and no wait a clock can measure reaches it.
    static_assert(!stun::rendezvous_timed_out(Elapsed::zero(), MOST));
    static_assert(!stun::rendezvous_timed_out(std::chrono::hours{24 * 365}, MOST));
    static_assert(!stun::rendezvous_timed_out(Elapsed::max(), MOST));
    static_assert(!stun::rendezvous_timed_out(Elapsed::max(), MOST / 1'000));
}

TEST_MAIN(statusbar_stun, stun_rendezvous_test)
