// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_redundant_rx.hpp"

#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>

using namespace statusbar;

namespace {

constexpr int64_t slot_ns = 1'000'000;  // 1 ms (= sender's tx_interval)
constexpr int64_t capacity = static_cast<int64_t>(udptun::RedundantRxTracker::capacity);

/// The presentation time of slot @p slot.
constexpr auto pt_of(int64_t const slot) -> int64_t
{
    return slot * slot_ns;
}

}  // namespace

TEST(udptun_redundant_rx, primary_arrivals_count_received)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(10'000'000);  // PT = 10 ms
    t.on_primary(11'000'000);
    t.on_primary(12'000'000);
    EXPECT_EQ(t.primary_received(), uint64_t{3});
    EXPECT_EQ(t.recovered(), uint64_t{0});
    EXPECT_EQ(t.true_loss(), uint64_t{0});
    EXPECT_EQ(t.pending_count(), size_t{3});
}

TEST(udptun_redundant_rx, primary_then_redundant_for_same_pt_no_rescue)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(5'000'000);
    EXPECT_FALSE(t.on_redundant(5'000'000));  // primary already won
    EXPECT_EQ(t.primary_received(), uint64_t{1});
    EXPECT_EQ(t.redundant_received(), uint64_t{1});
    EXPECT_EQ(t.recovered(), uint64_t{0});
    EXPECT_EQ(t.true_loss(), uint64_t{0});
}

TEST(udptun_redundant_rx, redundant_only_at_pt_counts_recovered_after_scan)
{
    udptun::RedundantRxTracker t{slot_ns};
    EXPECT_TRUE(t.on_redundant(10'000'000));
    // latest=11ms past 10ms by exactly slot_width with grace=0 →
    // cursor retires slot 10 (the only one).
    t.scan(/*latest_pt*/ 11'000'000, /*grace*/ 0);
    EXPECT_EQ(t.recovered(), uint64_t{1});
    EXPECT_EQ(t.true_loss(), uint64_t{0});
}

TEST(udptun_redundant_rx, gap_with_no_redundant_counts_as_true_loss)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(10'000'000);
    t.on_primary(12'000'000);  // 11 ms slot is empty
    // latest=12ms is the highest PT we've observed; cursor retires
    // slots whose PT is at most 12-slot_width=11ms behind latest.
    t.scan(12'000'000, 0);
    EXPECT_EQ(t.true_loss(), uint64_t{1});  // 11 ms slot
    EXPECT_EQ(t.primary_received(), uint64_t{2});
    // The 12 ms slot is still pending — within grace window.
    EXPECT_EQ(t.pending_count(), size_t{1});
}

TEST(udptun_redundant_rx, redundant_before_primary_at_same_pt_primary_wins)
{
    udptun::RedundantRxTracker t{slot_ns};
    EXPECT_TRUE(t.on_redundant(10'000'000));  // first arrival → rescue at receive
    t.on_primary(10'000'000);                 // primary catches up; flips slot
    t.scan(11'000'000, 0);
    EXPECT_EQ(t.primary_received(), uint64_t{1});
    EXPECT_EQ(t.redundant_received(), uint64_t{1});
    EXPECT_EQ(t.recovered(), uint64_t{0});  // primary won at deadline
    EXPECT_EQ(t.true_loss(), uint64_t{0});
}

TEST(udptun_redundant_rx, redundant_only_no_primary_counts_recovered)
{
    udptun::RedundantRxTracker t{slot_ns};
    EXPECT_TRUE(t.on_redundant(20'000'000));
    t.scan(21'000'000, 0);
    EXPECT_EQ(t.recovered(), uint64_t{1});
    EXPECT_EQ(t.true_loss(), uint64_t{0});
}

TEST(udptun_redundant_rx, scan_respects_grace_window)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(10'000'000);
    t.on_primary(12'000'000);  // gap at 11 ms
    // grace=5ms with latest=12ms → cutoff=7ms; cursor at 10ms can't retire.
    t.scan(12'000'000, 5'000'000);
    EXPECT_EQ(t.true_loss(), uint64_t{0});
    EXPECT_EQ(t.pending_count(), size_t{2});
    // grace=0 with latest=13ms → cutoff=13ms; cursor walks 10, 11, 12.
    t.scan(13'000'000, 0);
    EXPECT_EQ(t.true_loss(), uint64_t{1});  // 11 ms slot
    EXPECT_EQ(t.primary_received(), uint64_t{2});
}

TEST(udptun_redundant_rx, flush_all_finalizes_remaining_slots)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(10'000'000);
    t.on_primary(13'000'000);                 // 11, 12 missing
    EXPECT_TRUE(t.on_redundant(12'000'000));  // 12 rescued
    t.flush_all(/*end_pt*/ 13'000'000);
    EXPECT_EQ(t.recovered(), uint64_t{1});  // 12
    EXPECT_EQ(t.true_loss(), uint64_t{1});  // 11
    EXPECT_EQ(t.primary_received(), uint64_t{2});
}

TEST(udptun_redundant_rx, flush_all_with_no_observations_is_noop)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.flush_all(100'000'000);
    EXPECT_EQ(t.true_loss(), uint64_t{0});
    EXPECT_EQ(t.recovered(), uint64_t{0});
    EXPECT_EQ(t.primary_received(), uint64_t{0});
}

TEST(udptun_redundant_rx, duplicate_primary_does_not_double_count)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(10'000'000);
    t.on_primary(10'000'000);
    EXPECT_EQ(t.primary_received(), uint64_t{1});
}

TEST(udptun_redundant_rx, duplicate_redundant_does_not_double_rescue)
{
    udptun::RedundantRxTracker t{slot_ns};
    EXPECT_TRUE(t.on_redundant(10'000'000));
    EXPECT_FALSE(t.on_redundant(10'000'000));
    EXPECT_EQ(t.redundant_received(), uint64_t{1});
}

TEST(udptun_redundant_rx, scan_with_no_observations_is_noop)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.scan(100'000'000, 1'000'000);
    EXPECT_EQ(t.true_loss(), uint64_t{0});
    EXPECT_EQ(t.recovered(), uint64_t{0});
    EXPECT_EQ(t.primary_received(), uint64_t{0});
}

TEST(udptun_redundant_rx, repeat_scan_does_not_re_retire)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(10'000'000);
    t.on_primary(12'000'000);  // gap at 11
    t.scan(15'000'000, 0);
    auto const tl1 = t.true_loss();
    auto const pr1 = t.primary_received();
    t.scan(15'000'000, 0);  // cursor already past everything
    EXPECT_EQ(t.true_loss(), tl1);
    EXPECT_EQ(t.primary_received(), pr1);
}

TEST(udptun_redundant_rx, mid_slot_pt_quantizes_to_slot_boundary)
{
    // Two PTs in [10ms, 11ms) land in the same slot (jitter <
    // slot_width). Second on_primary is treated as a duplicate.
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(10'250'000);  // mid-slot
    t.on_primary(10'500'000);  // same slot
    EXPECT_EQ(t.primary_received(), uint64_t{1});
}

TEST(udptun_redundant_rx, large_gap_retires_each_missing_slot)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(10'000'000);
    t.on_primary(15'000'000);  // 11..14 missing (4 slots)
    t.scan(15'000'000, 0);
    EXPECT_EQ(t.true_loss(), uint64_t{4});
    EXPECT_EQ(t.primary_received(), uint64_t{2});
}

TEST(udptun_redundant_rx, redundant_filled_in_gap_then_primary_arrives_late)
{
    // Realistic ST 2022-7 sequence: redundant arrives in a gap, then
    // late primary catches up before deadline → primary wins, not
    // counted as recovered.
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(10'000'000);
    t.on_primary(12'000'000);                 // 11 missing for now
    EXPECT_TRUE(t.on_redundant(11'000'000));  // rescues
    t.on_primary(11'000'000);                 // late primary arrives
    t.scan(13'000'000, 0);
    EXPECT_EQ(t.primary_received(), uint64_t{3});
    EXPECT_EQ(t.recovered(), uint64_t{0});
    EXPECT_EQ(t.true_loss(), uint64_t{0});
}

// The latest presentation time is 57 years past the cursor, as when the clock the packets are
// stamped from moves to a timeline with a later epoch. Every slot between is counted, and the
// work done is that of one ring of slots: walked one by one this would take 20 minutes.
TEST(udptun_redundant_rx, a_gap_of_years_is_counted_without_walking_it)
{
    udptun::RedundantRxTracker t{slot_ns};
    int64_t const gap_slots = 1'798'151'843'000;  // 57 years of milliseconds
    t.on_primary(pt_of(10));
    t.scan(pt_of(10 + gap_slots), 0);
    EXPECT_EQ(t.true_loss(), static_cast<uint64_t>(gap_slots - 1));  // every slot but the one that came
    EXPECT_EQ(t.primary_received(), uint64_t{1});
    EXPECT_EQ(t.pending_count(), size_t{0});
}

// What the slots near the cursor hold is counted as it would be slot by slot, however long the
// gap after them is.
TEST(udptun_redundant_rx, a_long_gap_still_counts_what_the_slots_before_it_hold)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(pt_of(10));
    EXPECT_TRUE(t.on_redundant(pt_of(11)));  // rescued
    t.on_primary(pt_of(13));                 // 12 missing
    t.scan(pt_of(10 + (3 * capacity)), 0);
    EXPECT_EQ(t.recovered(), uint64_t{1});
    EXPECT_EQ(t.primary_received(), uint64_t{2});
    EXPECT_EQ(t.true_loss(), static_cast<uint64_t>((3 * capacity) - 3));
    EXPECT_EQ(t.pending_count(), size_t{0});
}

TEST(udptun_redundant_rx, a_gap_of_exactly_the_ring_is_counted_slot_by_slot)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(pt_of(10));
    t.on_primary(pt_of(10 + capacity - 1));  // the last slot the ring holds beside the first
    t.scan(pt_of(10 + capacity), 0);
    EXPECT_EQ(t.primary_received(), uint64_t{2});
    EXPECT_EQ(t.true_loss(), static_cast<uint64_t>(capacity - 2));
    EXPECT_EQ(t.pending_count(), size_t{0});
}

// A packet a whole ring ahead of the cursor lands on the place a slot not yet retired holds.
// That slot is retired first, so its outcome is counted and not overwritten.
TEST(udptun_redundant_rx, an_arrival_a_ring_ahead_retires_the_slot_it_would_overwrite)
{
    udptun::RedundantRxTracker t{slot_ns};
    EXPECT_TRUE(t.on_redundant(pt_of(10)));  // rescued, not yet retired
    t.on_primary(pt_of(10 + capacity));      // the same place in the ring
    EXPECT_EQ(t.recovered(), uint64_t{1});
    EXPECT_EQ(t.true_loss(), uint64_t{0});
    t.scan(pt_of(11 + capacity), 0);
    EXPECT_EQ(t.recovered(), uint64_t{1});
    EXPECT_EQ(t.primary_received(), uint64_t{1});
    EXPECT_EQ(t.true_loss(), static_cast<uint64_t>(capacity - 1));  // 11 up to the arrival
}

// Only the slots an arrival would overwrite are retired early: the others wait for their grace.
TEST(udptun_redundant_rx, an_arrival_a_ring_ahead_leaves_the_slots_it_does_not_reach)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(pt_of(10));
    EXPECT_TRUE(t.on_redundant(pt_of(12)));
    t.on_primary(pt_of(10 + capacity));  // retires 10 only: the place it lands on
    EXPECT_EQ(t.true_loss(), uint64_t{0});
    EXPECT_EQ(t.recovered(), uint64_t{0});
    t.on_primary(pt_of(12));  // the late primary still wins slot 12
    t.scan(pt_of(11 + capacity), 0);
    EXPECT_EQ(t.recovered(), uint64_t{0});
    EXPECT_EQ(t.primary_received(), uint64_t{3});
    EXPECT_EQ(t.true_loss(), static_cast<uint64_t>(capacity - 2));  // 11, and 13 up to the arrival
}

// An arrival years ahead retires everything before it in one bounded step and is itself held.
TEST(udptun_redundant_rx, an_arrival_years_ahead_is_held_and_what_is_before_it_is_counted)
{
    udptun::RedundantRxTracker t{slot_ns};
    int64_t const gap_slots = 1'798'151'843'000;
    t.on_primary(pt_of(10));
    t.on_primary(pt_of(10 + gap_slots));
    EXPECT_EQ(t.pending_count(), size_t{1});
    t.flush_all(pt_of(10 + gap_slots));
    EXPECT_EQ(t.primary_received(), uint64_t{2});
    EXPECT_EQ(t.true_loss(), static_cast<uint64_t>(gap_slots - 1));
    EXPECT_EQ(t.pending_count(), size_t{0});
}

TEST(udptun_redundant_rx, the_final_flush_of_a_gap_of_years_is_counted_without_walking_it)
{
    udptun::RedundantRxTracker t{slot_ns};
    int64_t const gap_slots = 1'798'151'843'000;
    t.on_primary(pt_of(10));
    t.flush_all(pt_of(10 + gap_slots));
    EXPECT_EQ(t.true_loss(), static_cast<uint64_t>(gap_slots));  // the end slot is included
}

// The largest times there are: nothing is summed that does not fit.
TEST(udptun_redundant_rx, the_largest_times_are_scanned_and_flushed)
{
    udptun::RedundantRxTracker scanned{slot_ns};
    scanned.on_primary(pt_of(10));
    scanned.scan(std::numeric_limits<int64_t>::max(), std::numeric_limits<int64_t>::min());  // the cutoff does not fit
    EXPECT_EQ(scanned.true_loss(), uint64_t{0});
    scanned.scan(std::numeric_limits<int64_t>::max(), 0);
    EXPECT_EQ(scanned.true_loss(), static_cast<uint64_t>((std::numeric_limits<int64_t>::max() / slot_ns) - 11));
    udptun::RedundantRxTracker flushed{1};  // slots of one nanosecond: the last slot is the last number
    flushed.on_primary(10);
    flushed.flush_all(std::numeric_limits<int64_t>::max());
    EXPECT_EQ(flushed.true_loss(), static_cast<uint64_t>(std::numeric_limits<int64_t>::max() - 11));
}

TEST(udptun_redundant_rx, a_cutoff_or_an_end_before_time_zero_retires_nothing)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(pt_of(0));
    t.scan(pt_of(1), pt_of(5));  // the cutoff is before time zero
    t.flush_all(-1);
    EXPECT_EQ(t.pending_count(), size_t{1});
    EXPECT_EQ(t.true_loss(), uint64_t{0});
}

// The clock the packets are stamped from moved to another timeline. What the tracker held is
// forgotten without being counted, the counts stay, and the next arrival starts the cursor
// afresh wherever the new timeline is: here years earlier.
TEST(udptun_redundant_rx, a_restart_forgets_the_slots_and_keeps_the_counts)
{
    udptun::RedundantRxTracker t{slot_ns};
    int64_t const far_slot = 1'798'151'843'000;
    t.on_primary(pt_of(far_slot));
    t.on_primary(pt_of(far_slot + 2));                 // far_slot + 1 missing
    EXPECT_TRUE(t.on_redundant(pt_of(far_slot + 3)));  // not yet retired
    t.scan(pt_of(far_slot + 2), 0);
    EXPECT_EQ(t.true_loss(), uint64_t{1});
    t.restart();
    EXPECT_EQ(t.pending_count(), size_t{0});
    EXPECT_EQ(t.true_loss(), uint64_t{1});
    EXPECT_EQ(t.recovered(), uint64_t{0});
    EXPECT_EQ(t.primary_received(), uint64_t{2});
    t.on_primary(pt_of(10));
    t.on_primary(pt_of(12));  // 11 missing
    t.scan(pt_of(13), 0);
    EXPECT_EQ(t.true_loss(), uint64_t{2});
    EXPECT_EQ(t.primary_received(), uint64_t{4});
}

// After a restart nothing is retired until a packet arrives, whatever the scan is told.
TEST(udptun_redundant_rx, a_scan_after_a_restart_waits_for_the_first_arrival)
{
    udptun::RedundantRxTracker t{slot_ns};
    t.on_primary(pt_of(10));
    t.restart();
    t.scan(pt_of(5'000), 0);
    t.flush_all(pt_of(5'000));
    EXPECT_EQ(t.true_loss(), uint64_t{0});
}

// The typed forms: presentation times on the wire's timeline and lengths of time. They are the
// same tracker as the counted forms.
TEST(udptun_redundant_rx, arrivals_and_scans_by_a_wire_time)
{
    using udptun::WireTimeline;
    udptun::RedundantRxTracker t{realtime::Nanoseconds{slot_ns}};
    t.on_primary(WireTimeline::from_ns(pt_of(10)));
    EXPECT_TRUE(t.on_redundant(WireTimeline::from_ns(pt_of(11))));
    t.on_primary(WireTimeline::from_ns(pt_of(13)));                             // 12 missing
    t.scan(WireTimeline::from_ns(pt_of(13)), realtime::Nanoseconds{pt_of(2)});  // cutoff 11: only 10 retired
    EXPECT_EQ(t.pending_count(), size_t{2});
    t.scan(WireTimeline::from_ns(pt_of(13)), realtime::Nanoseconds{0});
    EXPECT_EQ(t.recovered(), uint64_t{1});
    EXPECT_EQ(t.true_loss(), uint64_t{1});
    t.flush_all(WireTimeline::from_ns(pt_of(14)));  // 13 held, 14 never came
    EXPECT_EQ(t.primary_received(), uint64_t{2});
    EXPECT_EQ(t.true_loss(), uint64_t{2});
    EXPECT_EQ(t.pending_count(), size_t{0});
}

TEST_MAIN(statusbar_udptun, udptun_redundant_rx_test)
