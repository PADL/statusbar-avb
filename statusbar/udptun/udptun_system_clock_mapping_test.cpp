// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file udptun_system_clock_mapping_test.cpp
/// @brief The mapping from CLOCK_MONOTONIC_RAW to the system clock, on made-up time: near pairs,
/// far pairs, steps, a clock on the move, pairs that cannot be used, and what the wire time claims.

#include "statusbar/udptun/udptun_system_clock_mapping.hpp"

#include "statusbar/realtime/realtime.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <limits>

using namespace statusbar;

namespace {

using realtime::MonotonicRawClock;
using realtime::Nanoseconds;
using udptun::SystemClockMapping;

constexpr int64_t SECOND = 1'000'000'000;
constexpr int64_t MILLISECOND = 1'000'000;
constexpr int64_t MICROSECOND = 1'000;
constexpr int64_t PAIR_GAP = 250 * MILLISECOND;
constexpr int64_t START = 100 * SECOND;
constexpr int64_t UTC_AHEAD = 1'700'000'000 * SECOND;
constexpr int64_t GAIN_PPB = 20'000;  // the system clock gains 20 ppm on RAW
constexpr int64_t FAR = 5 * MILLISECOND;

constexpr auto raw_at(int64_t const ns) -> MonotonicRawClock::time_point
{
    return MonotonicRawClock::from_ns(ns);
}

/// The RAW instant of pair @p k.
constexpr auto raw_of(int const k) -> int64_t
{
    return START + (PAIR_GAP * k);
}

/// What the system clock reads at RAW instant @p raw_ns: UTC_AHEAD ahead at START, gaining GAIN_PPB.
constexpr auto utc_at(int64_t const raw_ns) -> int64_t
{
    return raw_ns + UTC_AHEAD + (((raw_ns - START) / 1'000) * GAIN_PPB / 1'000'000);
}

/// The keeper's word: within 1 us at RAW instant @p synced_ns, growing at @p drift_ppb.
constexpr auto known(int64_t const synced_ns = START, uint32_t const drift_ppb = 0, uint64_t const epoch = 0)
    -> realtime::ClockQuality
{
    return {
        .synced_at = raw_at(synced_ns),
        .bound_at_sync = Nanoseconds{MICROSECOND},
        .epoch = epoch,
        .drift_bound_ppb = drift_ppb,
        .time_source = realtime::TimeSource::internal_oscillator};
}

/// Pair @p k, with the system clock @p moved from its line and the read known to @p read_error.
auto pair_of(int const k, int64_t const moved = 0, int64_t const read_error = 0) -> SystemClockMapping::Pair
{
    return {
        .when = {.time = raw_at(raw_of(k)), .accuracy = Nanoseconds{read_error}, .epoch = 0},
        .value = realtime::UtcClock::from_ns(utc_at(raw_of(k)) + moved)};
}

/// A mapping told pairs 0 to @p pairs - 1, each on the line.
auto told(int const pairs, SystemClockMapping::Config const& config = {}) -> SystemClockMapping
{
    SystemClockMapping mapping{config};
    for (int k = 0; k < pairs; ++k) {
        mapping.tell(pair_of(k), known());
    }
    return mapping;
}

/// How far the mapping's wire time at RAW instant @p raw_ns is from the system clock's line moved by @p moved.
auto off_the_line(SystemClockMapping const& mapping, int64_t const raw_ns, int64_t const moved = 0) -> int64_t
{
    return std::llabs(udptun::WireTimeline::to_ns(mapping.wire(raw_at(raw_ns)).time) - (utc_at(raw_ns) + moved));
}

auto claims_nothing(udptun::BoundedWireTime const& time) -> bool
{
    return time.accuracy == realtime::UNBOUNDED_ACCURACY;
}

}  // namespace

TEST(system_clock_mapping, before_its_first_pair_there_is_no_time_and_nothing_is_claimed)
{
    SystemClockMapping const mapping{};
    auto const time = mapping.wire(raw_at(START));
    EXPECT_EQ(udptun::WireTimeline::to_ns(time.time), int64_t{0});
    EXPECT_TRUE(claims_nothing(time));
    EXPECT_EQ(time.epoch, uint64_t{0});
    EXPECT_FALSE(mapping.settled());
    EXPECT_FALSE(mapping.ready());
}

// One pair gives the offset and no rate: the time is the pair's, and nothing is claimed.
TEST(system_clock_mapping, the_first_pair_gives_the_time_and_claims_nothing)
{
    auto const mapping = told(1);
    auto const time = mapping.wire(raw_at(raw_of(0)));
    EXPECT_EQ(udptun::WireTimeline::to_ns(time.time), utc_at(raw_of(0)));
    EXPECT_TRUE(claims_nothing(time));
    EXPECT_FALSE(mapping.settled());
    EXPECT_FALSE(mapping.ready());
}

// The second pair gives the rate, so the mapping holds. The third makes it ready.
TEST(system_clock_mapping, two_pairs_settle_it_and_three_make_it_ready)
{
    auto two = told(2);
    EXPECT_TRUE(two.settled());
    EXPECT_FALSE(two.ready());
    EXPECT_FALSE(claims_nothing(two.wire(raw_at(raw_of(1)))));

    two.tell(pair_of(2), known());
    EXPECT_TRUE(two.settled());
    EXPECT_TRUE(two.ready());
    EXPECT_EQ(two.steps(), uint64_t{0});
    EXPECT_EQ(two.far_pairs(), uint64_t{0});
    EXPECT_EQ(two.refused_pairs(), uint64_t{0});
}

// The wire time is the system clock's, at the pairs and between them, before the last pair and
// after it: RAW carried at the rate the mapping learned.
TEST(system_clock_mapping, the_wire_time_is_the_system_clocks_at_any_instant)
{
    auto const mapping = told(400);
    EXPECT_TRUE(off_the_line(mapping, raw_of(399)) <= 20);
    EXPECT_TRUE(off_the_line(mapping, raw_of(399) + (50 * MILLISECOND)) <= 20);
    EXPECT_TRUE(off_the_line(mapping, raw_of(399) - (125 * MILLISECOND)) <= 20);
    // Two seconds on, a clock gaining 20 ppm has moved 40 us from RAW, and the mapping with it.
    EXPECT_TRUE(off_the_line(mapping, raw_of(399) + (2 * SECOND)) <= 100);
    EXPECT_EQ(mapping.wire(raw_at(raw_of(399))).epoch, uint64_t{0});
}

TEST(system_clock_mapping, the_wire_offset_is_added_to_the_system_clocks_time)
{
    constexpr int64_t TAI_MINUS_UTC = 37 * SECOND;
    auto const mapping = told(400, {.wire_offset = Nanoseconds{TAI_MINUS_UTC}});
    EXPECT_TRUE(off_the_line(mapping, raw_of(399), TAI_MINUS_UTC) <= 20);
    EXPECT_TRUE(off_the_line(mapping, raw_of(399) + (50 * MILLISECOND), TAI_MINUS_UTC) <= 20);
}

// One pair 5 ms from the line did not happen: the time stays on the line, the claim is not
// widened by it, no step is made and the timeline is the same. The pair is counted.
TEST(system_clock_mapping, one_far_pair_changes_nothing_and_is_counted)
{
    auto mapping = told(400);
    Nanoseconds const claimed_before = mapping.wire(raw_at(raw_of(399))).accuracy;
    mapping.tell(pair_of(400, FAR), known());
    EXPECT_EQ(mapping.far_pairs(), uint64_t{1});
    EXPECT_EQ(mapping.steps(), uint64_t{0});
    EXPECT_EQ(mapping.epoch(), uint64_t{0});
    EXPECT_TRUE(mapping.settled());
    EXPECT_TRUE(off_the_line(mapping, raw_of(400)) <= 20);
    EXPECT_TRUE(mapping.wire(raw_at(raw_of(400))).accuracy < (claimed_before + Nanoseconds{MICROSECOND}));
    EXPECT_TRUE(mapping.residual() < Nanoseconds{MICROSECOND});

    mapping.tell(pair_of(401), known());
    EXPECT_TRUE(off_the_line(mapping, raw_of(401)) <= 20);
    EXPECT_EQ(mapping.far_pairs(), uint64_t{1});
}

// Two far pairs and then one on the line: the clock came back, and nothing changed.
TEST(system_clock_mapping, two_far_pairs_that_come_back_make_no_step)
{
    auto mapping = told(400);
    mapping.tell(pair_of(400, FAR), known());
    mapping.tell(pair_of(401, FAR), known());
    EXPECT_TRUE(mapping.settled());
    EXPECT_TRUE(off_the_line(mapping, raw_of(401)) <= 20);
    mapping.tell(pair_of(402), known());
    EXPECT_EQ(mapping.steps(), uint64_t{0});
    EXPECT_EQ(mapping.far_pairs(), uint64_t{2});
    EXPECT_EQ(mapping.epoch(), uint64_t{0});
    EXPECT_TRUE(off_the_line(mapping, raw_of(402)) <= 20);
}

// Three far pairs at one new offset are a step of the system clock: the mapping moves there and
// names a new timeline. It has no rate at the step, and holds again from the next pair.
TEST(system_clock_mapping, three_far_pairs_at_one_offset_are_a_step_and_a_new_timeline)
{
    auto mapping = told(400);
    mapping.tell(pair_of(400, FAR), known());
    mapping.tell(pair_of(401, FAR), known());
    EXPECT_EQ(mapping.epoch(), uint64_t{0});
    mapping.tell(pair_of(402, FAR), known());
    EXPECT_EQ(mapping.steps(), uint64_t{1});
    EXPECT_EQ(mapping.far_pairs(), uint64_t{2});
    EXPECT_EQ(mapping.epoch(), uint64_t{1});
    EXPECT_EQ(mapping.wire(raw_at(raw_of(402))).epoch, uint64_t{1});
    EXPECT_FALSE(mapping.settled());
    EXPECT_FALSE(mapping.ready());
    EXPECT_TRUE(claims_nothing(mapping.wire(raw_at(raw_of(402)))));
    EXPECT_TRUE(off_the_line(mapping, raw_of(402), FAR) <= 20);

    mapping.tell(pair_of(403, FAR), known());
    EXPECT_TRUE(mapping.settled());
    EXPECT_FALSE(claims_nothing(mapping.wire(raw_at(raw_of(403)))));
    mapping.tell(pair_of(404, FAR), known());
    EXPECT_TRUE(mapping.ready());
    for (int k = 405; k < 800; ++k) {
        mapping.tell(pair_of(k, FAR), known());
    }
    EXPECT_TRUE(off_the_line(mapping, raw_of(799) + (50 * MILLISECOND), FAR) <= 20);
    EXPECT_EQ(mapping.epoch(), uint64_t{1});
}

// A step back is a step.
TEST(system_clock_mapping, a_step_back_is_followed_too)
{
    auto mapping = told(400);
    for (int k = 400; k < 404; ++k) {
        mapping.tell(pair_of(k, -FAR), known());
    }
    EXPECT_EQ(mapping.steps(), uint64_t{1});
    EXPECT_TRUE(mapping.settled());
    EXPECT_TRUE(off_the_line(mapping, raw_of(403), -FAR) <= 100);
}

// A clock on the move, 20 ms further off at each pair: after three pairs the mapping is not
// settled and claims nothing, and no step is made while the clock moves. Three pairs at one
// offset then make the step, and the pair after that settles it.
TEST(system_clock_mapping, a_clock_on_the_move_is_not_settled_until_its_pairs_agree)
{
    auto mapping = told(400);
    auto const moved = [](int const k) { return (20 * MILLISECOND) * std::min(k - 399, 10); };  // still from pair 409
    mapping.tell(pair_of(400, moved(400)), known());
    mapping.tell(pair_of(401, moved(401)), known());
    EXPECT_TRUE(mapping.settled());
    for (int k = 402; k <= 410; ++k) {
        mapping.tell(pair_of(k, moved(k)), known());
        EXPECT_FALSE(mapping.settled());
        EXPECT_TRUE(claims_nothing(mapping.wire(raw_at(raw_of(k)))));
        EXPECT_EQ(mapping.steps(), uint64_t{0});
        EXPECT_EQ(mapping.epoch(), uint64_t{0});
    }
    mapping.tell(pair_of(411, moved(411)), known());  // pairs 409, 410 and 411 agree
    EXPECT_EQ(mapping.steps(), uint64_t{1});
    EXPECT_EQ(mapping.epoch(), uint64_t{1});
    mapping.tell(pair_of(412, moved(412)), known());
    EXPECT_TRUE(mapping.settled());
    EXPECT_TRUE(off_the_line(mapping, raw_of(412), 200 * MILLISECOND) <= 100);
}

// A read that was interrupted places its reading on RAW only to within its bracket. A pair 5 ms
// from the line whose read is known to 6 ms is not far, and is no part of a step.
TEST(system_clock_mapping, a_pair_inside_its_own_bracket_is_not_far)
{
    auto mapping = told(400);
    for (int k = 400; k < 404; ++k) {
        mapping.tell(pair_of(k, FAR, 6 * MILLISECOND), known());
    }
    EXPECT_EQ(mapping.far_pairs(), uint64_t{0});
    EXPECT_EQ(mapping.steps(), uint64_t{0});
    EXPECT_EQ(mapping.epoch(), uint64_t{0});
    EXPECT_TRUE(mapping.settled());

    auto exact = told(400);
    exact.tell(pair_of(400, FAR, 100 * MICROSECOND), known());
    EXPECT_EQ(exact.far_pairs(), uint64_t{1});
}

// A pair that cannot be used changes nothing and is counted: a read with no bracket to speak of,
// a RAW instant that is not after the last pair's, and two times too far apart to subtract.
TEST(system_clock_mapping, a_pair_that_cannot_be_used_is_refused)
{
    auto mapping = told(400);
    auto const before = mapping.wire(raw_at(raw_of(399)));

    auto unplaced = pair_of(400, FAR);
    unplaced.when.accuracy = realtime::UNBOUNDED_ACCURACY;
    mapping.tell(unplaced, known());
    auto backwards = pair_of(400);
    backwards.when.accuracy = Nanoseconds{-1};
    mapping.tell(backwards, known());
    mapping.tell(pair_of(399), known());  // the same instant again
    mapping.tell(pair_of(200), known());  // an earlier one
    SystemClockMapping::Pair const apart{
        .when = {.time = MonotonicRawClock::time_point::max(), .accuracy = Nanoseconds{0}, .epoch = 0},
        .value = realtime::UtcClock::time_point::min()};
    mapping.tell(apart, known());

    EXPECT_EQ(mapping.refused_pairs(), uint64_t{5});
    EXPECT_EQ(mapping.far_pairs(), uint64_t{0});
    EXPECT_TRUE(mapping.wire(raw_at(raw_of(399))) == before);
    mapping.tell(pair_of(400), known());
    EXPECT_TRUE(off_the_line(mapping, raw_of(400)) <= 20);
    EXPECT_EQ(mapping.refused_pairs(), uint64_t{5});
}

// What the wire time claims at a pair is the keeper's word, the read's bracket and how far the
// pair was from the mapping. Away from the pair it grows at the keeper's rate at least.
TEST(system_clock_mapping, the_claim_is_the_keepers_and_the_reads_and_grows_with_distance)
{
    auto mapping = told(400);
    mapping.tell(pair_of(400, 0, 300), known(raw_of(400), 2'000));
    int64_t const at_pair = mapping.wire(raw_at(raw_of(400))).accuracy.count();
    EXPECT_TRUE(at_pair >= (MICROSECOND + 300));
    EXPECT_TRUE(at_pair <= (MICROSECOND + 300 + 20));
    EXPECT_TRUE(mapping.residual().count() <= 20);

    int64_t const a_second_on = mapping.wire(raw_at(raw_of(400) + SECOND)).accuracy.count();
    EXPECT_TRUE(a_second_on >= (at_pair + 2'000));
    EXPECT_TRUE(a_second_on <= (at_pair + 2'000 + 1'000));
    int64_t const a_second_before = mapping.wire(raw_at(raw_of(400) - SECOND)).accuracy.count();
    EXPECT_EQ(a_second_before, a_second_on);
}

// A pair the filter keeps out, 200 us from the line and too near for a far pair, is in the claim:
// the mapping says how far its own time is from the clock it was told.
TEST(system_clock_mapping, a_pair_off_the_mapping_but_not_far_widens_the_claim)
{
    auto mapping = told(400);
    mapping.tell(pair_of(400, 200 * MICROSECOND), known());
    EXPECT_EQ(mapping.far_pairs(), uint64_t{0});
    EXPECT_TRUE(mapping.residual().count() >= (190 * MICROSECOND));
    EXPECT_TRUE(mapping.wire(raw_at(raw_of(400))).accuracy.count() >= (190 * MICROSECOND));
    EXPECT_TRUE(off_the_line(mapping, raw_of(400)) <= (10 * MICROSECOND));
}

// A system clock whose keeper claims nothing is still mapped: the mapping holds, the time is
// right, and nothing is claimed for it.
TEST(system_clock_mapping, a_keeper_that_claims_nothing_gives_a_time_that_claims_nothing)
{
    SystemClockMapping mapping{};
    for (int k = 0; k < 400; ++k) {
        mapping.tell(pair_of(k), realtime::ClockQuality{});
    }
    EXPECT_TRUE(mapping.settled());
    EXPECT_TRUE(mapping.ready());
    EXPECT_TRUE(claims_nothing(mapping.wire(raw_at(raw_of(399)))));
    EXPECT_TRUE(off_the_line(mapping, raw_of(399)) <= 20);
}

// The timeline is the keeper's own count and one more for each step.
TEST(system_clock_mapping, the_timeline_is_the_keepers_and_one_more_for_each_step)
{
    SystemClockMapping mapping{};
    for (int k = 0; k < 400; ++k) {
        mapping.tell(pair_of(k), known(START, 0, 7));
    }
    EXPECT_EQ(mapping.epoch(), uint64_t{7});
    for (int k = 400; k < 403; ++k) {
        mapping.tell(pair_of(k, FAR), known(START, 0, 7));
    }
    EXPECT_EQ(mapping.epoch(), uint64_t{8});
    mapping.tell(pair_of(403, FAR), known(START, 0, std::numeric_limits<uint64_t>::max()));
    EXPECT_EQ(mapping.epoch(), std::numeric_limits<uint64_t>::max());
}

TEST(system_clock_mapping, an_instant_that_cannot_be_reached_from_the_last_pair_claims_nothing)
{
    auto const mapping = told(400);
    auto const time = mapping.wire(MonotonicRawClock::time_point::min());
    EXPECT_TRUE(claims_nothing(time));
    EXPECT_EQ(udptun::WireTimeline::to_ns(time.time), int64_t{0});
    EXPECT_TRUE(claims_nothing(mapping.wire(MonotonicRawClock::time_point::max())));
}

// A time daemon moves the system clock by a few microseconds at each of its updates. With the
// slow tuning those corrections stay out of the wire time, which keeps RAW's steadiness.
TEST(system_clock_mapping, a_time_daemons_corrections_do_not_reach_the_wire_time)
{
    SystemClockMapping mapping{};
    auto const corrected = [](int const k) { return (((k / 16) % 2) == 0) ? (2 * MICROSECOND) : -(2 * MICROSECOND); };
    for (int k = 0; k < 2'400; ++k) {
        mapping.tell(pair_of(k, corrected(k)), known());
    }
    EXPECT_EQ(mapping.far_pairs(), uint64_t{0});
    EXPECT_EQ(mapping.self_corrections(), uint64_t{0});
    for (int k = 2'400; k < 2'464; ++k) {
        mapping.tell(pair_of(k, corrected(k)), known());
        EXPECT_TRUE(off_the_line(mapping, raw_of(k)) <= 500);
    }
}

TEST_MAIN(statusbar_udptun, udptun_system_clock_mapping_test)
