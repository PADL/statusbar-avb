// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
//
// The tunnel's held time: the last time the reference vouched for, carried on
// by CLOCK_MONOTONIC_RAW at a rate measured while the reference vouched. On
// made-up time.

#include "statusbar/avb_entity/avb_entity_udptun_hold.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>

namespace {

using namespace statusbar;
using avb_entity::TunnelHold;
using realtime::Nanoseconds;
using Raw = realtime::MonotonicRawClock;
using Tai = realtime::TaiClock;

constexpr auto UP = Raw::from_ns(600'000'000'000LL);
constexpr auto T0 = Tai::from_ns(1'780'000'000'000'000'000LL);
constexpr Nanoseconds SPAN = TunnelHold::RATE_SPAN;
constexpr Nanoseconds SECOND{1'000'000'000};
constexpr Nanoseconds KNOWN_TO{1'000'000};

/// A time the reference vouched for, known to a millisecond, on @p timeline.
constexpr auto vouched(Tai::time_point const tai, uint64_t const timeline = 0) -> TunnelHold::Reading
{
    return {.time = tai, .accuracy = KNOWN_TO, .epoch = timeline};
}

/// What a clock that runs @p ppb fast of RAW gains over @p span.
constexpr auto gain(Nanoseconds const span, int64_t const ppb) -> Nanoseconds
{
    return Nanoseconds{(span.count() / 1'000'000'000) * ppb};
}

}  // namespace

TEST(udptun_tunnel_hold, nothing_is_held_before_a_time_is_kept)
{
    TunnelHold const hold{};
    EXPECT_FALSE(hold.holding());
    EXPECT_FALSE(hold.at(UP).is_bounded());
    EXPECT_FALSE(hold.rate_ppb().has_value());
    EXPECT_FALSE(hold.on_timeline(0));
}

// The timeline held is the one the last kept time was on.
TEST(udptun_tunnel_hold, the_timeline_held_is_the_last_kept_times)
{
    TunnelHold hold{};
    hold.keep(UP, vouched(T0, 3));
    EXPECT_TRUE(hold.on_timeline(3));
    EXPECT_FALSE(hold.on_timeline(0));
    hold.keep(UP + SECOND, vouched(T0 + SECOND, 4));
    EXPECT_TRUE(hold.on_timeline(4));
    EXPECT_FALSE(hold.on_timeline(3));
}

// Until a stretch has measured a rate the held time goes on at RAW's own, and its error grows
// by a crystal's tolerance.
TEST(udptun_tunnel_hold, a_kept_time_goes_on_at_raws_rate_until_one_is_measured)
{
    TunnelHold hold{};
    hold.keep(UP, vouched(T0, 3));
    EXPECT_TRUE(hold.holding());
    auto const later = hold.at(UP + (20 * SECOND));
    EXPECT_TRUE(later.time == T0 + (20 * SECOND));
    EXPECT_TRUE(later.accuracy == KNOWN_TO + Nanoseconds{2'000'000});  // 20 s at 100 ppm
    EXPECT_EQ(later.epoch, uint64_t{3});
    // At the instant kept it is the time kept, as well known as it was.
    EXPECT_TRUE(hold.at(UP).time == T0);
    EXPECT_TRUE(hold.at(UP).accuracy == KNOWN_TO);
}

// Each time kept moves the line's anchor: the error is counted from the last one.
TEST(udptun_tunnel_hold, the_line_is_anchored_at_the_last_time_kept)
{
    TunnelHold hold{};
    hold.keep(UP, vouched(T0));
    hold.keep(UP + SECOND, vouched(T0 + SECOND + Nanoseconds{700}));
    auto const later = hold.at(UP + (3 * SECOND));
    EXPECT_TRUE(later.time == T0 + (3 * SECOND) + Nanoseconds{700});
    EXPECT_TRUE(later.accuracy == KNOWN_TO + Nanoseconds{200'000});  // 2 s at 100 ppm
}

TEST(udptun_tunnel_hold, a_stretch_of_the_span_measures_the_rate)
{
    TunnelHold hold{};
    hold.keep(UP, vouched(T0));
    auto const end = T0 + SPAN + gain(SPAN, 40'000);
    hold.keep(UP + SPAN, vouched(end));
    EXPECT_TRUE(hold.rate_ppb() == int64_t{40'000});
    // The held time then runs at that rate, rounded down in the rate's own steps, and its error
    // grows by what a measured rate may wander.
    auto const later = hold.at(UP + SPAN + (10 * SECOND));
    EXPECT_TRUE(later.time == end + (10 * SECOND) + Nanoseconds{399'999});
    EXPECT_TRUE(later.accuracy == KNOWN_TO + Nanoseconds{100'000});  // 10 s at 10 ppm
}

TEST(udptun_tunnel_hold, a_clock_slow_of_raw_measures_a_rate_below_one)
{
    TunnelHold hold{};
    hold.keep(UP, vouched(T0));
    hold.keep(UP + SPAN, vouched(T0 + SPAN + gain(SPAN, -25'000)));
    EXPECT_TRUE(hold.rate_ppb() == int64_t{-25'000});
    auto const later = hold.at(UP + SPAN + (10 * SECOND));
    EXPECT_TRUE(later.time == T0 + SPAN + gain(SPAN, -25'000) + (10 * SECOND) - Nanoseconds{250'000});
}

TEST(udptun_tunnel_hold, a_stretch_a_nanosecond_short_of_the_span_measures_nothing)
{
    TunnelHold hold{};
    hold.keep(UP, vouched(T0));
    auto const short_of = SPAN - Nanoseconds{1};
    hold.keep(UP + short_of, vouched(T0 + short_of + Nanoseconds{1'200'000}));
    EXPECT_FALSE(hold.rate_ppb().has_value());
    // The stretch still runs from the first mark: one more nanosecond ends it.
    hold.keep(UP + SPAN, vouched(T0 + SPAN + gain(SPAN, 40'000)));
    EXPECT_TRUE(hold.rate_ppb() == int64_t{40'000});
}

// The next stretch starts where the last one ended, so each rate is measured over its own span.
TEST(udptun_tunnel_hold, the_next_stretch_starts_where_the_last_one_ended)
{
    TunnelHold hold{};
    hold.keep(UP, vouched(T0));
    auto const first_end = T0 + SPAN + gain(SPAN, 40'000);
    hold.keep(UP + SPAN, vouched(first_end));
    // Ten seconds on is not a stretch yet: the rate stays.
    hold.keep(UP + SPAN + (10 * SECOND), vouched(first_end + (10 * SECOND)));
    EXPECT_TRUE(hold.rate_ppb() == int64_t{40'000});
    hold.keep(UP + (2 * SPAN), vouched(first_end + SPAN + gain(SPAN, 20'000)));
    EXPECT_TRUE(hold.rate_ppb() == int64_t{20'000});
}

// A step of the reference's clock is a new timeline. No rate is measured across it: the stretch
// starts over at the first time kept on the new one, and the rate held stays meanwhile.
TEST(udptun_tunnel_hold, a_new_timeline_starts_the_stretch_over_and_keeps_the_rate)
{
    TunnelHold hold{};
    hold.keep(UP, vouched(T0));
    auto const first_end = T0 + SPAN + gain(SPAN, 40'000);
    hold.keep(UP + SPAN, vouched(first_end));
    // One second on, the clock is 5 ms ahead on a new timeline.
    auto const stepped = first_end + SECOND + Nanoseconds{5'000'000};
    hold.keep(UP + SPAN + SECOND, vouched(stepped, 1));
    EXPECT_TRUE(hold.rate_ppb() == int64_t{40'000});
    // The held time goes on from the stepped one, at the rate held.
    auto const later = hold.at(UP + SPAN + (11 * SECOND));
    EXPECT_TRUE(later.time == stepped + (10 * SECOND) + Nanoseconds{399'999});
    EXPECT_EQ(later.epoch, uint64_t{1});
    // A span after the old mark is not a span on the new timeline: nothing is measured.
    hold.keep(UP + (2 * SPAN), vouched(stepped + (SPAN - SECOND), 1));
    EXPECT_TRUE(hold.rate_ppb() == int64_t{40'000});
    // A span after the new timeline's first time is.
    hold.keep(UP + (2 * SPAN) + SECOND, vouched(stepped + SPAN + gain(SPAN, 10'000), 1));
    EXPECT_TRUE(hold.rate_ppb() == int64_t{10'000});
}

// A rate no crystal has was measured across something that moved: it is left out, the rate held
// stays, and the next stretch starts at its end all the same.
TEST(udptun_tunnel_hold, a_rate_that_is_not_plausible_is_left_out)
{
    TunnelHold hold{};
    hold.keep(UP, vouched(T0));
    auto const first_end = T0 + SPAN + gain(SPAN, 40'000);
    hold.keep(UP + SPAN, vouched(first_end));
    auto const second_end = first_end + SPAN + gain(SPAN, 600'000);
    hold.keep(UP + (2 * SPAN), vouched(second_end));
    EXPECT_TRUE(hold.rate_ppb() == int64_t{40'000});
    hold.keep(UP + (3 * SPAN), vouched(second_end + SPAN + gain(SPAN, 30'000)));
    EXPECT_TRUE(hold.rate_ppb() == int64_t{30'000});
}

// An instant the line cannot reach claims no accuracy: it is never a wrapped time.
TEST(udptun_tunnel_hold, an_instant_out_of_reach_claims_no_accuracy)
{
    TunnelHold hold{};
    hold.keep(UP, vouched(T0));
    EXPECT_FALSE(hold.at(Raw::from_ns(std::numeric_limits<int64_t>::min())).is_bounded());
    EXPECT_TRUE(hold.at(UP + SECOND).is_bounded());
}

// A held time whose error has grown past what can be told claims none.
TEST(udptun_tunnel_hold, a_time_that_claimed_no_accuracy_holds_none)
{
    TunnelHold hold{};
    hold.keep(UP, TunnelHold::Reading{.time = T0, .accuracy = realtime::UNBOUNDED_ACCURACY, .epoch = 0});
    EXPECT_FALSE(hold.at(UP + SECOND).is_bounded());
}

TEST(udptun_tunnel_hold, the_rate_over_a_span_is_what_the_clock_gained_on_raw)
{
    EXPECT_TRUE(TunnelHold::rate_ppb_over(SPAN, SPAN + Nanoseconds{1'200'000}) == int64_t{40'000});
    EXPECT_TRUE(TunnelHold::rate_ppb_over(SPAN, SPAN - Nanoseconds{600'000}) == int64_t{-20'000});
    EXPECT_TRUE(TunnelHold::rate_ppb_over(SPAN, SPAN) == int64_t{0});
    // The furthest rate that is taken, either way, and the first that is not.
    EXPECT_TRUE(TunnelHold::rate_ppb_over(SPAN, SPAN + Nanoseconds{15'000'000}) == int64_t{500'000});
    EXPECT_TRUE(TunnelHold::rate_ppb_over(SPAN, SPAN - Nanoseconds{15'000'000}) == int64_t{-500'000});
    EXPECT_FALSE(TunnelHold::rate_ppb_over(SPAN, SPAN + Nanoseconds{15'000'030}).has_value());
    EXPECT_FALSE(TunnelHold::rate_ppb_over(SPAN, SPAN - Nanoseconds{15'000'030}).has_value());
}

TEST(udptun_tunnel_hold, no_rate_over_a_span_that_is_not_positive_or_a_gain_that_does_not_fit)
{
    EXPECT_FALSE(TunnelHold::rate_ppb_over(Nanoseconds{0}, Nanoseconds{0}).has_value());
    EXPECT_FALSE(TunnelHold::rate_ppb_over(Nanoseconds{-1}, Nanoseconds{-1}).has_value());
    // Ten seconds gained cannot be scaled to parts per billion in 64 bits.
    EXPECT_FALSE(TunnelHold::rate_ppb_over(SPAN, SPAN + (10 * SECOND)).has_value());
    // A difference that cannot be held at all.
    EXPECT_FALSE(TunnelHold::rate_ppb_over(Nanoseconds{std::numeric_limits<int64_t>::min()}, Nanoseconds{1}).has_value());
    EXPECT_FALSE(TunnelHold::rate_ppb_over(Nanoseconds{1}, Nanoseconds{std::numeric_limits<int64_t>::min()}).has_value());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_hold_test)
