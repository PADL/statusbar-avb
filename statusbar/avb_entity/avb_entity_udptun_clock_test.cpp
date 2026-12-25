// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
//
// The audio entity's tunnel clock: one time reference, served and asked by the
// wake. A made-up reference, on made-up time.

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

/// A tunnel clock over a made-up reference that the test keeps hold of.
struct Fixture
{
    Fixture()
    {
        auto made = std::make_unique<MadeUpReference>();
        reference = made.get();
        reference->ahead_of_raw = AHEAD;
        clock = std::make_unique<TunnelClock>(std::move(made));
    }

    MadeUpReference* reference{nullptr};
    std::unique_ptr<TunnelClock> clock{};
};

}  // namespace

TEST(udptun_tunnel_clock, a_wake_serves_the_reference_once_and_gets_the_tai_of_its_instant)
{
    Fixture fx{};
    auto const tai = fx.clock->at_wake(UP);
    EXPECT_TRUE(tai == Tai::from_ns(Raw::to_ns(UP) + AHEAD.count()));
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
    EXPECT_TRUE(fx.clock->at_wake(UP).has_value());
}

TEST(udptun_tunnel_clock, a_reference_that_is_not_ready_gives_no_time_and_is_still_served)
{
    Fixture fx{};
    fx.reference->is_ready = false;
    EXPECT_FALSE(fx.clock->at_wake(UP).has_value());
    EXPECT_FALSE(fx.clock->at_wake(UP + Nanoseconds{1'000'000}).has_value());
    EXPECT_EQ(fx.reference->services, 2);
    EXPECT_EQ(fx.reference->wires, 0);
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{2});
    fx.reference->is_ready = true;
    EXPECT_TRUE(fx.clock->at_wake(UP + Nanoseconds{2'000'000}).has_value());
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{2});
}

TEST(udptun_tunnel_clock, a_reference_whose_mapping_is_not_settled_gives_no_time)
{
    Fixture fx{};
    fx.reference->answers.mapping_settled = false;
    EXPECT_FALSE(fx.clock->at_wake(UP).has_value());
    EXPECT_EQ(fx.reference->wires, 0);
    EXPECT_EQ(fx.clock->wakes_with_no_time(), uint64_t{1});
    fx.reference->answers.mapping_settled = true;
    EXPECT_TRUE(fx.clock->at_wake(UP).has_value());
}

TEST(udptun_tunnel_clock, a_time_that_claims_no_accuracy_is_no_time)
{
    Fixture fx{};
    fx.reference->accuracy = realtime::UNBOUNDED_ACCURACY;
    EXPECT_FALSE(fx.clock->at_wake(UP).has_value());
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
    EXPECT_TRUE(fx.clock->at_wake(UP) == Tai::from_ns(Raw::to_ns(UP) + AHEAD.count() + 37'000'000'000));
    EXPECT_EQ(kept->services, 1);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_clock_test)
