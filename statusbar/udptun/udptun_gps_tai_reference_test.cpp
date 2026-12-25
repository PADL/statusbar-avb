// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file udptun_gps_tai_reference_test.cpp
/// @brief The GPS-TAI reference over a made-up master and a made-up system clock: when it takes
/// a pair, what it refuses to learn from, and what its wire time is. All on made-up time.

#include "statusbar/udptun/udptun_gps_tai_reference.hpp"

#include "statusbar/realtime/realtime.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/udptun/udptun_time_reference_test_support.hpp"

#include <cstdint>
#include <cstdlib>
#include <memory>
#include <utility>

using namespace statusbar;

namespace {

using realtime::MonotonicRawClock;
using realtime::Nanoseconds;

constexpr int64_t SECOND = 1'000'000'000;
constexpr int64_t MILLISECOND = 1'000'000;
constexpr int64_t UTC_AHEAD = 1'700'000'000 * SECOND;  ///< the system clock ahead of RAW
constexpr int64_t MASTER_AHEAD = 5'000 * SECOND;       ///< the master ahead of RAW
constexpr int64_t TAI_MINUS_UTC = 38 * SECOND;         ///< not the default, so the setting is seen to arrive
constexpr int64_t LINK_LIMIT = 10'000;
constexpr int64_t START = 100 * SECOND;

constexpr auto raw_at(int64_t const ns) -> MonotonicRawClock::time_point
{
    return MonotonicRawClock::from_ns(ns);
}

/// A link synchronized at START on timeline @p epoch, wrong by @p bound at most and not growing.
constexpr auto link_quality(int64_t const bound, uint64_t const epoch) -> realtime::ClockQuality
{
    return {.synced_at = raw_at(START), .bound_at_sync = Nanoseconds{bound}, .epoch = epoch, .drift_bound_ppb = 0};
}

/// A GPS-TAI reference over a made-up master and system clock, with both kept in reach.
struct Rig
{
    udptun::MadeUpReference* master{nullptr};
    udptun::MadeUpSystemClock* clock{nullptr};
    std::unique_ptr<udptun::GpsTaiReference> reference{};

    explicit Rig(bool const has_link = true)
    {
        auto made_up_master = std::make_unique<udptun::MadeUpReference>();
        master = made_up_master.get();
        master->ahead_of_raw = Nanoseconds{MASTER_AHEAD};
        master->accuracy = Nanoseconds{400};
        master->epoch = 2;
        master->answers = {.link = link_quality(400, 2), .has_link = has_link};
        auto made_up_clock = std::make_unique<udptun::MadeUpSystemClock>();
        clock = made_up_clock.get();
        clock->utc_ahead_of_raw = Nanoseconds{UTC_AHEAD};
        reference = std::make_unique<udptun::GpsTaiReference>(
            std::move(made_up_master),
            std::move(made_up_clock),
            udptun::GpsTaiReferenceSettings{
                .tai_minus_utc = Nanoseconds{TAI_MINUS_UTC}, .max_link_error = Nanoseconds{LINK_LIMIT}});
    }

    /// One pass of the owner's loop at @p ns, with the system clock read at that instant.
    void pass(int64_t const ns)
    {
        clock->raw = raw_at(ns);
        reference->service(raw_at(ns));
    }

    /// Pairs the mapping took: every pair read, less the one that goes with each ask of the keeper.
    [[nodiscard]] auto pairs_learned() const -> int { return clock->pairs_read - clock->reports_read; }

    /// How far the wire time at @p ns is from TAI there.
    [[nodiscard]] auto off_tai(int64_t const ns) const -> int64_t
    {
        return udptun::WireTimeline::to_ns(reference->wire(raw_at(ns)).time) - (ns + UTC_AHEAD + TAI_MINUS_UTC);
    }
};

}  // namespace

TEST(gps_tai_reference, before_its_first_pair_the_time_is_the_masters_and_nothing_is_claimed)
{
    Rig rig{};
    auto const wire = rig.reference->wire(raw_at(START));
    EXPECT_EQ(udptun::WireTimeline::to_ns(wire.time), START + MASTER_AHEAD);
    EXPECT_TRUE(wire.accuracy == realtime::UNBOUNDED_ACCURACY);
    EXPECT_EQ(wire.epoch, uint64_t{2});
    EXPECT_EQ(rig.reference->name(), std::string_view{"gps-tai over made-up"});
    EXPECT_EQ(rig.reference->quality().mapping_shift.count(), int64_t{0});
}

// One pair gives the offset and no rate, so the time is TAI and the mapping claims nothing yet.
// The second pair gives the rate, and from then on the error is bounded.
TEST(gps_tai_reference, the_first_pass_takes_a_pair_and_the_second_pair_bounds_the_wire_time)
{
    Rig rig{};
    rig.pass(START);
    EXPECT_EQ(rig.master->services, 1);
    EXPECT_EQ(rig.pairs_learned(), 1);
    EXPECT_TRUE(std::abs(rig.off_tai(START + MILLISECOND)) <= 1);
    EXPECT_TRUE(rig.reference->wire(raw_at(START + MILLISECOND)).accuracy == realtime::UNBOUNDED_ACCURACY);

    rig.pass(START + (250 * MILLISECOND));
    auto const wire = rig.reference->wire(raw_at(START + (251 * MILLISECOND)));
    EXPECT_TRUE(std::abs(rig.off_tai(START + (251 * MILLISECOND))) <= 1);
    EXPECT_TRUE(wire.accuracy != realtime::UNBOUNDED_ACCURACY);
    // The master's error is in it twice, at the pair the mapping learned from and at the instant
    // asked for, and the system clock's once.
    EXPECT_TRUE(wire.accuracy >= Nanoseconds{400 + 1'000 + 400});
    EXPECT_EQ(wire.epoch, uint64_t{0});  // the timeline is the system clock's

    auto const quality = rig.reference->quality();
    EXPECT_TRUE(quality.has_link);
    EXPECT_TRUE(quality.tracks_utc);
    EXPECT_TRUE(std::abs(quality.mapping_shift.count() - (UTC_AHEAD + TAI_MINUS_UTC - MASTER_AHEAD)) <= 1);
    EXPECT_EQ(quality.link.bound_at_sync.count(), int64_t{400});
    EXPECT_EQ(quality.utc.bound_at_sync.count(), int64_t{1'000});
}

TEST(gps_tai_reference, a_pair_is_taken_every_quarter_second_and_no_sooner)
{
    Rig rig{};
    rig.pass(START);
    EXPECT_EQ(rig.pairs_learned(), 1);
    rig.pass(START + MILLISECOND);
    rig.pass(START + (250 * MILLISECOND) - 1);
    EXPECT_EQ(rig.pairs_learned(), 1);
    rig.pass(START + (250 * MILLISECOND));
    EXPECT_EQ(rig.pairs_learned(), 2);
    rig.pass(START + (400 * MILLISECOND));
    EXPECT_EQ(rig.pairs_learned(), 2);
    rig.pass(START + (500 * MILLISECOND));
    EXPECT_EQ(rig.pairs_learned(), 3);
    EXPECT_TRUE(std::abs(rig.off_tai(START + (500 * MILLISECOND))) <= 1);
}

TEST(gps_tai_reference, a_link_outside_the_limit_is_not_learned_from)
{
    Rig rig{};
    rig.master->answers.link = link_quality(LINK_LIMIT + 1, 2);
    rig.pass(START);
    rig.pass(START + SECOND);
    EXPECT_EQ(rig.pairs_learned(), 0);
    EXPECT_TRUE(rig.reference->wire(raw_at(START + SECOND)).accuracy == realtime::UNBOUNDED_ACCURACY);

    // At the limit it is learned from, at once.
    rig.master->answers.link = link_quality(LINK_LIMIT, 2);
    rig.pass(START + SECOND + MILLISECOND);
    EXPECT_EQ(rig.pairs_learned(), 1);
    EXPECT_TRUE(std::abs(rig.off_tai(START + SECOND + MILLISECOND)) <= 1);
}

TEST(gps_tai_reference, a_link_that_goes_outside_the_limit_stops_the_pairs_and_keeps_the_mapping)
{
    Rig rig{};
    rig.pass(START);
    rig.pass(START + (250 * MILLISECOND));
    rig.master->answers.link = link_quality(LINK_LIMIT + 1, 2);
    // The master's time is now anything: here it is a second off. None of it reaches the mapping.
    rig.master->ahead_of_raw = Nanoseconds{MASTER_AHEAD + SECOND};
    rig.pass(START + SECOND);
    rig.pass(START + (2 * SECOND));
    EXPECT_EQ(rig.pairs_learned(), 2);
    rig.master->ahead_of_raw = Nanoseconds{MASTER_AHEAD};
    EXPECT_TRUE(std::abs(rig.off_tai(START + (2 * SECOND))) <= 1);
    EXPECT_TRUE(rig.reference->wire(raw_at(START + (2 * SECOND))).accuracy != realtime::UNBOUNDED_ACCURACY);

    rig.master->answers.link = link_quality(400, 2);
    rig.pass(START + (2 * SECOND) + MILLISECOND);
    EXPECT_EQ(rig.pairs_learned(), 3);
}

// A new grandmaster has a new offset from the system clock. The mapping is dropped and learned
// again from the first pair on the new timeline, which is taken without waiting for one to be due.
TEST(gps_tai_reference, a_new_timeline_drops_the_mapping_and_learns_it_again_at_once)
{
    Rig rig{};
    rig.pass(START);
    rig.pass(START + (250 * MILLISECOND));
    EXPECT_EQ(rig.pairs_learned(), 2);

    rig.master->ahead_of_raw = Nanoseconds{MASTER_AHEAD + (1'000 * SECOND)};
    rig.master->epoch = 3;
    rig.master->answers.link = link_quality(400, 3);
    rig.pass(START + (260 * MILLISECOND));
    EXPECT_EQ(rig.pairs_learned(), 3);
    EXPECT_TRUE(std::abs(rig.off_tai(START + (260 * MILLISECOND))) <= 1);
    // It is a first pair again: the mapping that was bounded claims nothing until the next.
    EXPECT_TRUE(rig.reference->wire(raw_at(START + (260 * MILLISECOND))).accuracy == realtime::UNBOUNDED_ACCURACY);
    rig.pass(START + (510 * MILLISECOND));
    EXPECT_EQ(rig.pairs_learned(), 4);
    EXPECT_TRUE(rig.reference->wire(raw_at(START + (510 * MILLISECOND))).accuracy != realtime::UNBOUNDED_ACCURACY);
}

TEST(gps_tai_reference, a_new_timeline_outside_the_limit_claims_nothing_until_the_link_is_inside)
{
    Rig rig{};
    rig.pass(START);
    rig.master->ahead_of_raw = Nanoseconds{MASTER_AHEAD + (1'000 * SECOND)};
    rig.master->epoch = 3;
    rig.master->answers.link = link_quality(LINK_LIMIT + 1, 3);
    rig.pass(START + SECOND);
    EXPECT_EQ(rig.pairs_learned(), 1);
    EXPECT_TRUE(rig.reference->wire(raw_at(START + SECOND)).accuracy == realtime::UNBOUNDED_ACCURACY);

    rig.master->answers.link = link_quality(400, 3);
    rig.pass(START + SECOND + MILLISECOND);
    EXPECT_EQ(rig.pairs_learned(), 2);
    EXPECT_TRUE(std::abs(rig.off_tai(START + SECOND + MILLISECOND)) <= 1);
}

// A master with no link is the system clock itself: there is no link to wait for, and its time
// at a pair is the pair's own reading.
TEST(gps_tai_reference, a_master_with_no_link_is_learned_from_the_pair_itself)
{
    Rig rig{/*has_link=*/false};
    rig.master->ahead_of_raw = Nanoseconds{UTC_AHEAD};
    rig.master->answers.link = {};  // never synchronized: it is not looked at
    rig.pass(START);
    EXPECT_EQ(rig.pairs_learned(), 1);
    EXPECT_EQ(rig.master->wires, 0);  // the master was not asked: the pair is its time
    EXPECT_TRUE(std::abs(rig.off_tai(START + MILLISECOND)) <= 1);
    auto const quality = rig.reference->quality();
    EXPECT_FALSE(quality.has_link);
    EXPECT_TRUE(quality.tracks_utc);
    EXPECT_TRUE(std::abs(quality.mapping_shift.count() - TAI_MINUS_UTC) <= 1);
}

// Two rigs that differ only in the master's error: the claim differs by that error twice over,
// once for the pair the mapping learned from and once for the instant asked for.
TEST(gps_tai_reference, the_masters_error_is_in_the_claim_at_the_pair_and_at_the_instant)
{
    constexpr int64_t MORE = 3'000;
    Rig fine{};
    Rig coarse{};
    coarse.master->accuracy = Nanoseconds{400 + MORE};
    for (Rig* const rig : {&fine, &coarse}) {
        rig->pass(START);
        rig->pass(START + (250 * MILLISECOND));
    }
    auto const at = raw_at(START + (251 * MILLISECOND));
    auto const fine_claim = fine.reference->wire(at).accuracy;
    auto const coarse_claim = coarse.reference->wire(at).accuracy;
    EXPECT_TRUE(fine_claim != realtime::UNBOUNDED_ACCURACY);
    EXPECT_EQ((coarse_claim - fine_claim).count(), 2 * MORE);
}

TEST(gps_tai_reference, the_system_clocks_growth_and_hidden_error_are_its_settings)
{
    auto clock = std::make_unique<udptun::MadeUpSystemClock>();
    clock->raw = raw_at(START);
    udptun::GpsTaiReference reference{
        std::make_unique<udptun::MadeUpReference>(),
        std::move(clock),
        {.utc_holdover_drift_ppb = 2'000, .utc_fixed_error = Nanoseconds{300}}};
    reference.service(raw_at(START));
    EXPECT_EQ(reference.quality().utc.bound_at_sync.count(), int64_t{1'000 + 300});
    EXPECT_EQ(reference.quality().utc.drift_bound_ppb, uint32_t{2'000});
}

TEST(gps_tai_reference, the_masters_own_parts_pass_through)
{
    Rig rig{};
    realtime::PublishedLine<realtime::LineClock<udptun::TimeReference::TimerClock>::line_type> const line{};
    rig.master->sockets = {7, 9};
    rig.master->line = &line;
    rig.master->is_ready = false;
    rig.master->answers.line_overruns = 4;

    EXPECT_FALSE(rig.reference->ready());
    rig.master->is_ready = true;
    EXPECT_TRUE(rig.reference->ready());
    EXPECT_EQ(rig.reference->wait_on().size(), size_t{2});
    EXPECT_EQ(rig.reference->wait_on()[1], 9);
    EXPECT_TRUE(rig.reference->timer_line() == &line);
    EXPECT_TRUE(rig.reference->quality().line_overruns == std::optional<uint64_t>{4});

    rig.pass(START);
    EXPECT_TRUE(rig.master->last_service == raw_at(START));
    rig.reference->stop();
    EXPECT_EQ(rig.master->stops, 1);
}

TEST_MAIN(statusbar_udptun, udptun_gps_tai_reference_test)
