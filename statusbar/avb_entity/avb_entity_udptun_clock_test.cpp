// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
//
// The audio entity's tunnel clock: one time reference, served and asked by the
// wake, and the last time it vouched for held on CLOCK_MONOTONIC_RAW for the
// wakes it does not vouch for. A made-up reference, on made-up time.

#include "statusbar/avb_entity/avb_entity_udptun_clock.hpp"

#include "statusbar/test/test.hpp"
#include "statusbar/udptun/udptun_time_reference_test_support.hpp"

#include <cstdint>
#include <memory>

namespace {

using namespace statusbar;
using avb_entity::TunnelClock;
using realtime::Nanoseconds;
using udptun::MadeUpReference;
using Raw = realtime::MonotonicRawClock;
using Tai = realtime::TaiClock;

constexpr auto UP = Raw::from_ns(600'000'000'000LL);
constexpr Nanoseconds AHEAD{1'779'999'400'000'000'000LL};
/// The largest worst-case error of a time the tunnel's clock vouches for.
constexpr Nanoseconds LIMIT{3'000'000};

/// A tunnel clock over a made-up reference that the test keeps hold of.
struct Fixture
{
    Fixture()
    {
        auto made = std::make_unique<MadeUpReference>();
        reference = made.get();
        reference->ahead_of_raw = AHEAD;
        clock = std::make_unique<TunnelClock>(std::move(made), LIMIT);
    }

    MadeUpReference* reference{nullptr};
    std::unique_ptr<TunnelClock> clock{};
};

}  // namespace

TEST(udptun_tunnel_clock, a_wake_serves_the_reference_once_and_gets_the_tai_of_its_instant)
{
    Fixture fx{};
    auto const tai = fx.clock->at_wake(UP);
    EXPECT_TRUE(tai.time == Tai::from_ns(Raw::to_ns(UP) + AHEAD.count()));
    EXPECT_TRUE(tai.certain);
    EXPECT_EQ(fx.reference->services, 1);
    EXPECT_TRUE(fx.reference->last_service == UP);
    EXPECT_EQ(fx.reference->wires, 1);
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{0});
}

TEST(udptun_tunnel_clock, the_reference_is_served_before_it_is_asked)
{
    Fixture fx{};
    fx.reference->is_ready = false;
    fx.reference->each_pass = [&fx] { fx.reference->is_ready = true; };
    EXPECT_TRUE(fx.clock->at_wake(UP).time.has_value());
}

TEST(udptun_tunnel_clock, a_reference_that_is_not_ready_gives_no_time_and_is_still_served)
{
    Fixture fx{};
    fx.reference->is_ready = false;
    EXPECT_FALSE(fx.clock->at_wake(UP).time.has_value());
    EXPECT_FALSE(fx.clock->at_wake(UP + Nanoseconds{1'000'000}).time.has_value());
    EXPECT_EQ(fx.reference->services, 2);
    EXPECT_EQ(fx.reference->wires, 0);
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{2});
    fx.reference->is_ready = true;
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{2'000'000}).time.has_value());
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{2});
}

TEST(udptun_tunnel_clock, a_reference_whose_mapping_is_not_settled_gives_no_time)
{
    Fixture fx{};
    fx.reference->answers.mapping_settled = false;
    EXPECT_FALSE(fx.clock->at_wake(UP).time.has_value());
    EXPECT_EQ(fx.reference->wires, 0);
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{1});
    fx.reference->answers.mapping_settled = true;
    EXPECT_TRUE(fx.clock->at_wake(UP).time.has_value());
}

TEST(udptun_tunnel_clock, a_time_that_claims_no_accuracy_is_no_time)
{
    Fixture fx{};
    fx.reference->accuracy = realtime::UNBOUNDED_ACCURACY;
    EXPECT_FALSE(fx.clock->at_wake(UP).time.has_value());
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{1});
}

// A time is vouched for while its worst-case error is within the limit, the limit itself included.
TEST(udptun_tunnel_clock, a_time_within_the_limit_is_vouched_for)
{
    Fixture fx{};
    fx.reference->accuracy = LIMIT;
    auto const tai = fx.clock->at_wake(UP);
    EXPECT_TRUE(tai.certain);
    EXPECT_FALSE(tai.held);
    EXPECT_TRUE(tai.time == Tai::from_ns(Raw::to_ns(UP) + AHEAD.count()));
    EXPECT_EQ(fx.clock->wakes_uncertain(), uint64_t{0});
    EXPECT_EQ(fx.clock->wakes_held(), uint64_t{0});
}

// Before anything was vouched for nothing is held. A time of the reference's whose error is over
// the limit is then given all the same, not vouched for, and counted apart from the wakes that
// got no time.
TEST(udptun_tunnel_clock, a_time_over_the_limit_is_given_and_not_vouched_for_while_nothing_is_held)
{
    Fixture fx{};
    fx.reference->accuracy = LIMIT + Nanoseconds{1};
    auto const tai = fx.clock->at_wake(UP);
    EXPECT_TRUE(tai.time == Tai::from_ns(Raw::to_ns(UP) + AHEAD.count()));
    EXPECT_FALSE(tai.certain);
    EXPECT_FALSE(tai.held);
    EXPECT_FALSE(fx.clock->hold().holding());
    EXPECT_EQ(fx.clock->wakes_uncertain(), uint64_t{1});
    EXPECT_EQ(fx.clock->wakes_held(), uint64_t{0});
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{0});
    // When the error is back within the limit the time is vouched for again.
    fx.reference->accuracy = LIMIT;
    EXPECT_TRUE(fx.clock->at_wake(UP).certain);
    EXPECT_EQ(fx.clock->wakes_uncertain(), uint64_t{1});
}

// The time the reference vouches for is held. A wake in which the reference has no time then
// gets the held one: the vouched time carried on by RAW.
TEST(udptun_tunnel_clock, a_wake_with_no_time_of_the_references_gets_the_held_time)
{
    Fixture fx{};
    EXPECT_TRUE(fx.clock->at_wake(UP).certain);
    EXPECT_TRUE(fx.clock->hold().holding());
    fx.reference->answers.mapping_settled = false;
    auto const tai = fx.clock->at_wake(UP + Nanoseconds{2'000'000'000});
    EXPECT_TRUE(tai.time == Tai::from_ns(Raw::to_ns(UP) + 2'000'000'000 + AHEAD.count()));
    EXPECT_TRUE(tai.held);
    EXPECT_FALSE(tai.certain);
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{0});
    EXPECT_EQ(fx.clock->wakes_uncertain(), uint64_t{1});
    EXPECT_EQ(fx.clock->wakes_held(), uint64_t{1});
    // The same for a reference that claims no accuracy.
    fx.reference->answers.mapping_settled = true;
    fx.reference->accuracy = realtime::UNBOUNDED_ACCURACY;
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{3'000'000'000}).held);
    EXPECT_EQ(fx.clock->wakes_held(), uint64_t{2});
}

// A clock on the move: the reference's own time is 5 ms off and its error is over the limit. The
// held time is the better known, so the tunnel goes by it and the move does not reach the audio.
TEST(udptun_tunnel_clock, a_doubted_time_gives_way_to_a_held_one_that_is_better_known)
{
    Fixture fx{};
    EXPECT_TRUE(fx.clock->at_wake(UP).certain);
    fx.reference->ahead_of_raw = AHEAD + Nanoseconds{5'000'000};
    fx.reference->accuracy = Nanoseconds{6'000'000};
    auto const tai = fx.clock->at_wake(UP + Nanoseconds{1'000'000'000});
    EXPECT_TRUE(tai.time == Tai::from_ns(Raw::to_ns(UP) + 1'000'000'000 + AHEAD.count()));
    EXPECT_TRUE(tai.held);
    EXPECT_FALSE(tai.certain);
}

// The held time's error grows with the time since it was vouched for. Once the reference's own
// time is the better known of the two, that is the one given, still not vouched for.
TEST(udptun_tunnel_clock, a_held_time_gives_way_once_the_references_own_is_better_known)
{
    Fixture fx{};
    EXPECT_TRUE(fx.clock->at_wake(UP).certain);  // held from here, known to 100 ns
    fx.reference->ahead_of_raw = AHEAD + Nanoseconds{5'000'000};
    fx.reference->accuracy = Nanoseconds{5'000'000};
    // 30 s on the held time is known to 100 ns and 30 s at 100 ppm: 3.0001 ms.
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{30'000'000'000}).held);
    // An equal claim goes to the held time.
    fx.reference->accuracy = Nanoseconds{3'000'100};
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{30'000'000'000}).held);
    // A nanosecond better and the reference's own time is given.
    fx.reference->accuracy = Nanoseconds{3'000'099};
    auto const own = fx.clock->at_wake(UP + Nanoseconds{30'000'000'000});
    EXPECT_FALSE(own.held);
    EXPECT_FALSE(own.certain);
    EXPECT_TRUE(own.time == Tai::from_ns(Raw::to_ns(UP) + 30'000'000'000 + AHEAD.count() + 5'000'000));
    EXPECT_EQ(fx.clock->wakes_uncertain(), uint64_t{3});
    EXPECT_EQ(fx.clock->wakes_held(), uint64_t{2});
}

// The held time and the reference's own may be milliseconds apart, so the audio is taken from one
// to the other once: from the wake the reference's own was given in, it is the one given, also
// when its error is the larger again. A wake in which it has none gets the held one.
TEST(udptun_tunnel_clock, once_the_references_own_time_is_given_it_stays_the_one_given)
{
    Fixture fx{};
    EXPECT_TRUE(fx.clock->at_wake(UP).certain);
    fx.reference->ahead_of_raw = AHEAD + Nanoseconds{5'000'000};
    fx.reference->accuracy = Nanoseconds{3'000'099};
    EXPECT_FALSE(fx.clock->at_wake(UP + Nanoseconds{30'000'000'000}).held);
    fx.reference->accuracy = Nanoseconds{9'000'000};
    auto const own = fx.clock->at_wake(UP + Nanoseconds{30'000'125'000});
    EXPECT_FALSE(own.held);
    EXPECT_FALSE(own.certain);
    EXPECT_TRUE(own.time == Tai::from_ns(Raw::to_ns(UP) + 30'000'125'000 + AHEAD.count() + 5'000'000));
    fx.reference->answers.mapping_settled = false;
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{30'000'250'000}).held);
    fx.reference->answers.mapping_settled = true;
    EXPECT_FALSE(fx.clock->at_wake(UP + Nanoseconds{30'000'375'000}).held);
    // A vouched time ends that: the next doubted one is weighed against the held time afresh.
    fx.reference->accuracy = Nanoseconds{100};
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{31'000'000'000}).certain);
    fx.reference->accuracy = Nanoseconds{9'000'000};
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{31'000'125'000}).held);
}

// When the reference vouches again its own time is the time, and the hold moves to it.
TEST(udptun_tunnel_clock, a_vouched_time_after_a_held_spell_is_the_references_own_and_is_held_from_then)
{
    Fixture fx{};
    EXPECT_TRUE(fx.clock->at_wake(UP).certain);
    fx.reference->answers.mapping_settled = false;
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{1'000'000'000}).held);
    // Settled again, on a clock that is 2 ms from where it was.
    fx.reference->answers.mapping_settled = true;
    fx.reference->ahead_of_raw = AHEAD + Nanoseconds{2'000'000};
    fx.reference->epoch = 1;
    auto const back = fx.clock->at_wake(UP + Nanoseconds{2'000'000'000});
    EXPECT_TRUE(back.certain);
    EXPECT_FALSE(back.held);
    EXPECT_TRUE(back.time == Tai::from_ns(Raw::to_ns(UP) + 2'000'000'000 + AHEAD.count() + 2'000'000));
    // What is held is that reading whole: its timeline and how well it was known.
    auto const kept = fx.clock->hold().at(UP + Nanoseconds{2'000'000'000});
    EXPECT_TRUE(kept.epoch == fx.reference->epoch);
    EXPECT_TRUE(kept.accuracy == fx.reference->accuracy);
    fx.reference->answers.mapping_settled = false;
    auto const held = fx.clock->at_wake(UP + Nanoseconds{3'000'000'000});
    EXPECT_TRUE(held.held);
    EXPECT_TRUE(held.time == Tai::from_ns(Raw::to_ns(UP) + 3'000'000'000 + AHEAD.count() + 2'000'000));
}

// A time that is not vouched for is never held: the hold stays at the last vouched one.
TEST(udptun_tunnel_clock, only_a_vouched_time_is_held)
{
    Fixture fx{};
    fx.reference->accuracy = LIMIT + Nanoseconds{1};
    EXPECT_FALSE(fx.clock->at_wake(UP).certain);
    EXPECT_FALSE(fx.clock->hold().holding());
    fx.reference->accuracy = Nanoseconds{100};
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{1'000'000'000}).certain);
    // A doubted time 5 ms off, then no time: the held one is still the vouched one.
    fx.reference->ahead_of_raw = AHEAD + Nanoseconds{5'000'000};
    fx.reference->accuracy = Nanoseconds{6'000'000};
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{2'000'000'000}).held);
    fx.reference->answers.mapping_settled = false;
    auto const held = fx.clock->at_wake(UP + Nanoseconds{3'000'000'000});
    EXPECT_TRUE(held.time == Tai::from_ns(Raw::to_ns(UP) + 3'000'000'000 + AHEAD.count()));
}

// No time is never vouched for, and is not counted as a time that was doubted.
TEST(udptun_tunnel_clock, a_wake_with_no_time_is_not_vouched_for)
{
    Fixture fx{};
    fx.reference->is_ready = false;
    auto const tai = fx.clock->at_wake(UP);
    EXPECT_FALSE(tai.time.has_value());
    EXPECT_FALSE(tai.certain);
    EXPECT_EQ(fx.clock->wakes_uncertain(), uint64_t{0});
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{1});
}

TEST(udptun_tunnel_clock, another_reference_takes_the_place_of_the_one_held)
{
    Fixture fx{};
    auto other = std::make_unique<MadeUpReference>();
    auto* const kept = other.get();
    other->ahead_of_raw = AHEAD + Nanoseconds{37'000'000'000};
    fx.clock->replace(std::move(other));
    EXPECT_TRUE(fx.clock->name() == "made-up");
    EXPECT_TRUE(fx.clock->at_wake(UP).time == Tai::from_ns(Raw::to_ns(UP) + AHEAD.count() + 37'000'000'000));
    EXPECT_EQ(kept->services, 1);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_clock_test)
