// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// GptpOffsetTracker: the offset of one AVB interface's gPTP time from interface 0's, from pairs of
// readings at one instant (Milan v1.3 8.3.4), on synthetic readings.

#include "statusbar/avb_entity/avb_entity_gptp_offset.hpp"

#include "statusbar/test/test.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>

using statusbar::avb_entity::GptpOffsetTracker;

namespace {

/// Interface 0's gPTP time of the @p k-th reading: well past the epoch, as a PHC's is.
constexpr int64_t at(int64_t const k)
{
    return 1'765'000'000'000'000'000 + (k * 1'000'000);
}

}  // namespace

// Before a reading there is no offset; the first reading is the offset.
TEST(gptp_offset, the_first_reading_is_the_offset)
{
    GptpOffsetTracker tracker{};
    EXPECT_FALSE(tracker.offset_ns().has_value());
    EXPECT_EQ(tracker.tell(at(0), at(0) + 2'500), int64_t{2'500});
    EXPECT_TRUE(tracker.offset_ns() == std::optional<int64_t>{2'500});
}

// The readings jitter: the offset in force is their median, a reading far off on its own moves it not.
TEST(gptp_offset, the_offset_is_the_median_of_the_last_readings)
{
    GptpOffsetTracker tracker{};
    int64_t const jitter[] = {-300, 0, 0, 100, -100, 40'000, 300, -200, 200};
    int64_t k = 0;
    for (auto const j : jitter) {
        (void)tracker.tell(at(k), at(k) + 10'000 + j);
        ++k;
    }
    EXPECT_EQ(tracker.offset_ns().value_or(0), int64_t{10'000});
    EXPECT_EQ(tracker.steps(), uint64_t{0});
    // One more drops the oldest (-300): the median of the nine now is the 100 among them.
    EXPECT_EQ(tracker.tell(at(k), at(k) + 10'500), int64_t{10'100});
    ++k;
    // The window keeps the last WINDOW readings: nine more at 12 us move the median there.
    for (size_t n = 0; n < GptpOffsetTracker::WINDOW; ++n) {
        (void)tracker.tell(at(k), at(k) + 12'000);
        ++k;
    }
    EXPECT_EQ(tracker.offset_ns().value_or(0), int64_t{12'000});
}

// One reading far from the offset in force may be merely wrong: it is as if it had never come. The
// offset, the window behind it and the count of steps are as they were.
TEST(gptp_offset, a_lone_far_reading_is_left_out)
{
    GptpOffsetTracker tracker{};
    int64_t k = 0;
    for (; k < 9; ++k) {
        (void)tracker.tell(at(k), at(k) + 37'000 + (k * 10));
    }
    int64_t const before = tracker.offset_ns().value_or(0);
    EXPECT_EQ(before, int64_t{37'040});
    for (int64_t const wrong : {int64_t{5'000'000}, int64_t{-37'000'000}, int64_t{3'600'000'000'000}}) {
        EXPECT_EQ(tracker.tell(at(k), at(k) + 37'000 + wrong), before);
        ++k;
        // A good reading between two wrong ones: the window still holds the nine before the wrong one.
        EXPECT_EQ(tracker.tell(at(k), at(k) + 37'040), before);
        ++k;
    }
    EXPECT_EQ(tracker.steps(), uint64_t{0});
}

// A grandmaster change on one network steps the offset. The first two readings at the new place change
// nothing; the third is the step, counted once, and the offset is where they are.
TEST(gptp_offset, far_readings_in_a_row_are_a_step)
{
    GptpOffsetTracker tracker{};
    for (int64_t k = 0; k < 9; ++k) {
        (void)tracker.tell(at(k), at(k) + 5'000);
    }
    EXPECT_EQ(tracker.tell(at(9), at(9) - 37'000'100), int64_t{5'000});
    EXPECT_EQ(tracker.tell(at(10), at(10) - 37'000'000), int64_t{5'000});
    EXPECT_EQ(tracker.steps(), uint64_t{0});
    EXPECT_EQ(tracker.tell(at(11), at(11) - 36'999'900), int64_t{-37'000'000});
    EXPECT_EQ(tracker.steps(), uint64_t{1});
    // The readings before the step are gone: the next one is the median of four with the three.
    EXPECT_EQ(tracker.tell(at(12), at(12) - 36'999'800), int64_t{-36'999'900});
    EXPECT_EQ(tracker.steps(), uint64_t{1});
    EXPECT_EQ(GptpOffsetTracker::CONFIRMING, size_t{3});
}

// Far readings that do not go on from each other are each on their own, however many come.
TEST(gptp_offset, far_readings_apart_from_each_other_are_no_step)
{
    GptpOffsetTracker tracker{};
    (void)tracker.tell(at(0), at(0) + 5'000);
    int64_t k = 1;
    for (int64_t const wrong :
         {int64_t{5'000'000}, int64_t{-8'000'000}, int64_t{20'000'000}, int64_t{12'000'000}, int64_t{-3'000'000}}) {
        EXPECT_EQ(tracker.tell(at(k), at(k) + wrong), int64_t{5'000});
        ++k;
    }
    EXPECT_EQ(tracker.steps(), uint64_t{0});
    // Two that agree, then one that does not: the row begins again with it, and takes two more.
    EXPECT_EQ(tracker.tell(at(k), at(k) + 9'000'000), int64_t{5'000});
    EXPECT_EQ(tracker.tell(at(k + 1), at(k + 1) + 9'000'000), int64_t{5'000});
    EXPECT_EQ(tracker.tell(at(k + 2), at(k + 2) + 30'000'000), int64_t{5'000});
    EXPECT_EQ(tracker.tell(at(k + 3), at(k + 3) + 30'000'000), int64_t{5'000});
    EXPECT_EQ(tracker.tell(at(k + 4), at(k + 4) + 30'000'000), int64_t{30'000'000});
    EXPECT_EQ(tracker.steps(), uint64_t{1});
}

// A reading near the offset in force between far ones begins their row again: the far ones before it
// do not count toward a step.
TEST(gptp_offset, a_near_reading_begins_the_row_again)
{
    GptpOffsetTracker tracker{};
    (void)tracker.tell(at(0), at(0) + 5'000);
    EXPECT_EQ(tracker.tell(at(1), at(1) + 9'000'000), int64_t{5'000});
    EXPECT_EQ(tracker.tell(at(2), at(2) + 9'000'000), int64_t{5'000});
    EXPECT_EQ(tracker.tell(at(3), at(3) + 5'000), int64_t{5'000});
    EXPECT_EQ(tracker.tell(at(4), at(4) + 9'000'000), int64_t{5'000});
    EXPECT_EQ(tracker.tell(at(5), at(5) + 9'000'000), int64_t{5'000});
    EXPECT_EQ(tracker.steps(), uint64_t{0});
    EXPECT_EQ(tracker.tell(at(6), at(6) + 9'000'000), int64_t{9'000'000});
    EXPECT_EQ(tracker.steps(), uint64_t{1});
}

// A reading one step's worth exactly from the offset in force is not far, either way, and one a
// nanosecond past it is. Readings as far apart as two can be are compared without overflow.
TEST(gptp_offset, how_far_is_far)
{
    GptpOffsetTracker edge{};
    (void)edge.tell(at(0), at(0));
    EXPECT_EQ(edge.tell(at(1), at(1) + GptpOffsetTracker::STEP_NS), GptpOffsetTracker::STEP_NS);  // the median of two: the upper
    (void)edge.tell(at(2), at(2));
    EXPECT_EQ(edge.tell(at(3), at(3) - GptpOffsetTracker::STEP_NS), int64_t{0});
    EXPECT_EQ(edge.tell(at(4), at(4) + GptpOffsetTracker::STEP_NS + 1), int64_t{0});
    EXPECT_EQ(edge.tell(at(5), at(5) - GptpOffsetTracker::STEP_NS - 1), int64_t{0});
    EXPECT_EQ(edge.steps(), uint64_t{0});

    GptpOffsetTracker wide{};
    int64_t const most = std::numeric_limits<int64_t>::max();
    (void)wide.tell(0, most);
    EXPECT_EQ(wide.tell(0, -most), most);
    EXPECT_EQ(wide.tell(0, -most), most);
    EXPECT_EQ(wide.tell(0, -most), -most);
    EXPECT_EQ(wide.steps(), uint64_t{1});
}

// The readings as the gPTP instants they are give the offset as a duration, the same one the bare
// counts give. There is none before the first, and a pair whose difference cannot be held is left out.
TEST(gptp_offset, readings_told_as_instants_give_the_offset_as_a_duration)
{
    using statusbar::realtime::GptpClock0;
    using statusbar::realtime::Nanoseconds;
    GptpOffsetTracker typed{};
    GptpOffsetTracker bare{};
    EXPECT_FALSE(typed.offset().has_value());
    int64_t const jitter[] = {
        -300, 0, 0, 100, -100, 40'000, 300, -200, 200, 5'000'000, 150, 9'000'000, 9'000'100, 9'000'050, 9'000'000};
    int64_t k = 0;
    for (auto const j : jitter) {
        auto const told = typed.tell(GptpClock0::from_ns(at(k)), GptpClock0::from_ns(at(k) + 10'000 + j));
        int64_t const bare_ns = bare.tell(at(k), at(k) + 10'000 + j);
        EXPECT_TRUE(told == std::optional{Nanoseconds{bare_ns}});
        EXPECT_TRUE(typed.offset() == told);
        ++k;
    }
    EXPECT_EQ(typed.steps(), uint64_t{1});
    EXPECT_EQ(typed.steps(), bare.steps());

    // The two ends of time are further apart than a duration holds: that pair is as if it had not come.
    GptpOffsetTracker wide{};
    auto const first = GptpClock0::from_ns(std::numeric_limits<int64_t>::min());
    auto const last = GptpClock0::from_ns(std::numeric_limits<int64_t>::max());
    EXPECT_FALSE(wide.tell(first, last).has_value());
    EXPECT_TRUE(wide.tell(GptpClock0::from_ns(at(0)), GptpClock0::from_ns(at(0) + 2'500)) == std::optional{Nanoseconds{2'500}});
    EXPECT_TRUE(wide.tell(last, first) == std::optional{Nanoseconds{2'500}});
    EXPECT_EQ(wide.steps(), uint64_t{0});
}

// Interface 0's time stepped by a size its owner knows (its time bridge reported it): told, the offset in force moves
// by the step at once, either way, and no step is counted; the readings after it follow on from the moved ones. An
// untold jump of the same size is a step once CONFIRMING readings agree, as before.
TEST(gptp_offset, a_told_step_of_interface_0_moves_the_offset_and_counts_no_step)
{
    using statusbar::realtime::Nanoseconds;
    constexpr int64_t step_ns = 37'000'000;
    for (int64_t const step : {step_ns, -step_ns}) {
        GptpOffsetTracker tracker{};
        for (int64_t k = 0; k < 9; ++k) {
            (void)tracker.tell(at(k), at(k) + 5'000);
        }
        EXPECT_TRUE(tracker.tell_reference_step(Nanoseconds{step}) == std::optional{Nanoseconds{5'000 - step}});
        EXPECT_EQ(tracker.steps(), uint64_t{0});
        // Interface 0 reads `step` later from now on, interface 1 as before.
        EXPECT_EQ(tracker.tell(at(9) + step, at(9) + 5'200), 5'000 - step);
        EXPECT_EQ(tracker.steps(), uint64_t{0});

        GptpOffsetTracker untold{};
        for (int64_t k = 0; k < 9; ++k) {
            (void)untold.tell(at(k), at(k) + 5'000);
        }
        for (int64_t k = 9; k < 9 + static_cast<int64_t>(GptpOffsetTracker::CONFIRMING); ++k) {
            (void)untold.tell(at(k) + step, at(k) + 5'000);
        }
        EXPECT_EQ(untold.offset_ns().value_or(0), 5'000 - step);
        EXPECT_EQ(untold.steps(), uint64_t{1});
    }
}

// The far readings held when a step is told are dropped, whichever side of it they were read on: one read after the
// step and told first, or two of a step of interface 1 still short of CONFIRMING. A step of interface 1 after it
// needs CONFIRMING readings of its own, and the told step counts none.
TEST(gptp_offset, the_far_readings_held_at_a_told_step_are_dropped)
{
    using statusbar::realtime::Nanoseconds;
    constexpr int64_t step = 37'000'000;
    GptpOffsetTracker tracker{};
    for (int64_t k = 0; k < 9; ++k) {
        (void)tracker.tell(at(k), at(k) + 5'000);
    }
    EXPECT_EQ(tracker.tell(at(9) + step, at(9) + 5'000), int64_t{5'000});  // after the step, told first: far
    EXPECT_TRUE(tracker.tell_reference_step(Nanoseconds{step}) == std::optional{Nanoseconds{5'000 - step}});
    for (int64_t k = 10; k < 14; ++k) {
        EXPECT_EQ(tracker.tell(at(k) + step, at(k) + 5'000), 5'000 - step);
    }
    // Interface 1 steps by 9 ms; two readings of it are held when interface 0's step is told.
    constexpr int64_t jump = 9'000'000;
    EXPECT_EQ(tracker.tell(at(14) + step, at(14) + 5'000 + jump), 5'000 - step);
    EXPECT_EQ(tracker.tell(at(15) + step, at(15) + 5'000 + jump), 5'000 - step);
    EXPECT_TRUE(tracker.tell_reference_step(Nanoseconds{-step}) == std::optional{Nanoseconds{5'000}});
    for (int64_t k = 16; k < 18; ++k) {
        EXPECT_EQ(tracker.tell(at(k), at(k) + 5'000 + jump), int64_t{5'000});  // the row begins again
    }
    EXPECT_EQ(tracker.tell(at(18), at(18) + 5'000 + jump), 5'000 + jump);
    EXPECT_EQ(tracker.steps(), uint64_t{1});  // interface 1's, not the told ones
}

// A told step before any reading changes nothing, and nor does one the readings cannot be moved by.
TEST(gptp_offset, a_told_step_before_the_first_reading_or_past_the_range_changes_nothing)
{
    using statusbar::realtime::Nanoseconds;
    GptpOffsetTracker tracker{};
    EXPECT_FALSE(tracker.tell_reference_step(Nanoseconds{1'000'000'000}).has_value());
    EXPECT_FALSE(tracker.offset_ns().has_value());
    EXPECT_EQ(tracker.tell(at(0), at(0) + 2'500), int64_t{2'500});
    EXPECT_TRUE(tracker.tell_reference_step(Nanoseconds{std::numeric_limits<int64_t>::min()}) == std::optional{Nanoseconds{2'500}});
    EXPECT_EQ(tracker.steps(), uint64_t{0});
    // The offset could move but a reading in the window could not: nothing moves.
    constexpr int64_t most_negative = std::numeric_limits<int64_t>::min();
    GptpOffsetTracker edge{};
    (void)edge.tell(0, most_negative);
    (void)edge.tell(0, most_negative + 600);
    (void)edge.tell(0, most_negative + 600);
    EXPECT_EQ(edge.offset_ns().value_or(0), most_negative + 600);
    EXPECT_TRUE(edge.tell_reference_step(Nanoseconds{500}) == std::optional{Nanoseconds{most_negative + 600}});
}

// Milan v1.3 Annex D: a redundant pair renders whichever network's AVTPDU comes first. An interface whose
// offset is not yet to be trusted is kept from the pairs: until the offset has been measured on one
// unchanged basis for the hold.
TEST(gptp_offset_gate, an_interface_is_usable_once_its_offset_has_stood_for_the_hold)
{
    using statusbar::avb_entity::GptpOffsetGate;
    constexpr int64_t HOLD = GptpOffsetGate::HOLD_NS;
    constexpr int64_t T0 = 5'000'000'000;
    GptpOffsetGate gate{};
    GptpOffsetGate::Basis const basis{.steps = 0, .grandmaster_0 = 0xA0, .grandmaster = 0xB0};

    EXPECT_FALSE(gate.tell(T0, false, basis));  // not measured yet
    EXPECT_FALSE(gate.tell(T0 + 1'000, true, basis));
    EXPECT_FALSE(gate.tell(T0 + 1'000 + HOLD - 1, true, basis));
    EXPECT_TRUE(gate.tell(T0 + 1'000 + HOLD, true, basis));
    EXPECT_TRUE(gate.tell(T0 + (3 * HOLD), true, basis));

    // A cycle with no measurement (a clock not healthy, or no grandmaster): held at once, and the hold
    // starts again from the next measurement.
    EXPECT_FALSE(gate.tell(T0 + (4 * HOLD), false, basis));
    EXPECT_FALSE(gate.tell(T0 + (4 * HOLD) + 10, true, basis));
    EXPECT_FALSE(gate.tell(T0 + (5 * HOLD) + 9, true, basis));
    EXPECT_TRUE(gate.tell(T0 + (5 * HOLD) + 10, true, basis));
}

// The offset's basis changes with a step the tracker followed and with a grandmaster that comes into
// force on either network; each starts the hold again. A grandmaster change is known before the clock
// moves, and the step that follows it starts the hold once more.
TEST(gptp_offset_gate, a_step_or_a_grandmaster_change_on_either_network_starts_the_hold_again)
{
    using statusbar::avb_entity::GptpOffsetGate;
    constexpr int64_t HOLD = GptpOffsetGate::HOLD_NS;
    GptpOffsetGate::Basis basis{.steps = 2, .grandmaster_0 = 0xA0, .grandmaster = 0xB0};
    auto const usable_after_hold = [HOLD](GptpOffsetGate& gate, int64_t const from, GptpOffsetGate::Basis const& b) {
        bool const held_at_once = !gate.tell(from, true, b);
        bool const held_just_before = !gate.tell(from + HOLD - 1, true, b);
        return held_at_once && held_just_before && gate.tell(from + HOLD, true, b);
    };
    GptpOffsetGate gate{};
    EXPECT_TRUE(usable_after_hold(gate, 0, basis));

    basis.grandmaster = 0xB1;  // interface 1's grandmaster changed
    EXPECT_TRUE(usable_after_hold(gate, 10 * HOLD, basis));
    basis.steps = 3;  // its clock stepped to the new one
    EXPECT_TRUE(usable_after_hold(gate, 20 * HOLD, basis));
    basis.grandmaster_0 = 0xA1;  // interface 0's grandmaster changed: the timeline itself is moving
    EXPECT_TRUE(usable_after_hold(gate, 30 * HOLD, basis));

    // A change inside a hold starts it from there, not from the first.
    basis.steps = 4;
    EXPECT_FALSE(gate.tell(40 * HOLD, true, basis));
    basis.steps = 5;
    EXPECT_FALSE(gate.tell((40 * HOLD) + (HOLD / 2), true, basis));
    EXPECT_FALSE(gate.tell(41 * HOLD, true, basis));
    EXPECT_TRUE(gate.tell((41 * HOLD) + (HOLD / 2), true, basis));
}

// Interface 0's network fails: its grandmaster is lost and interface 1's leg is the only one its pairs
// have. Interface 0's clock runs on unstepped, so the offset stands and interface 1 stays usable
// through the loss, for as long as it lasts.
TEST(gptp_offset_gate, interface_0_losing_its_grandmaster_holds_nothing)
{
    using statusbar::avb_entity::GptpOffsetGate;
    constexpr int64_t HOLD = GptpOffsetGate::HOLD_NS;
    GptpOffsetGate::Basis basis{.steps = 0, .grandmaster_0 = 0xA0, .grandmaster = 0xB0};
    GptpOffsetGate gate{};
    EXPECT_FALSE(gate.tell(0, true, basis));
    EXPECT_TRUE(gate.tell(HOLD, true, basis));

    basis.grandmaster_0 = 0;  // interface 0 lost its grandmaster
    EXPECT_TRUE(gate.tell(HOLD + 1, true, basis));
    EXPECT_TRUE(gate.tell(HOLD + (HOLD / 2), true, basis));
    EXPECT_TRUE(gate.tell(50 * HOLD, true, basis));
}

// The grandmaster interface 0 follows after a loss starts the hold, whether it is the one it had or
// another: its clock is about to be moved onto that grandmaster's time.
TEST(gptp_offset_gate, the_grandmaster_interface_0_follows_after_a_loss_starts_the_hold)
{
    using statusbar::avb_entity::GptpOffsetGate;
    constexpr int64_t HOLD = GptpOffsetGate::HOLD_NS;
    for (uint64_t const next : {uint64_t{0xA0}, uint64_t{0xA1}}) {
        GptpOffsetGate::Basis basis{.steps = 0, .grandmaster_0 = 0xA0, .grandmaster = 0xB0};
        GptpOffsetGate gate{};
        EXPECT_FALSE(gate.tell(0, true, basis));
        EXPECT_TRUE(gate.tell(HOLD, true, basis));
        basis.grandmaster_0 = 0;
        EXPECT_TRUE(gate.tell(2 * HOLD, true, basis));

        basis.grandmaster_0 = next;
        EXPECT_FALSE(gate.tell(3 * HOLD, true, basis));
        EXPECT_FALSE(gate.tell((4 * HOLD) - 1, true, basis));
        EXPECT_TRUE(gate.tell(4 * HOLD, true, basis));
    }
}

// A hold that was running when interface 0 lost its grandmaster runs on to its end from where it
// started: the loss neither ends it early nor starts it again.
TEST(gptp_offset_gate, a_hold_under_way_runs_on_through_interface_0s_loss)
{
    using statusbar::avb_entity::GptpOffsetGate;
    constexpr int64_t HOLD = GptpOffsetGate::HOLD_NS;
    GptpOffsetGate::Basis basis{.steps = 0, .grandmaster_0 = 0xA0, .grandmaster = 0xB0};
    GptpOffsetGate gate{};
    EXPECT_FALSE(gate.tell(0, true, basis));
    EXPECT_TRUE(gate.tell(HOLD, true, basis));

    basis.steps = 1;  // a step followed: a hold starts
    EXPECT_FALSE(gate.tell(10 * HOLD, true, basis));
    basis.grandmaster_0 = 0;  // and interface 0 loses its grandmaster half way through it
    EXPECT_FALSE(gate.tell((10 * HOLD) + (HOLD / 2), true, basis));
    EXPECT_FALSE(gate.tell((11 * HOLD) - 1, true, basis));
    EXPECT_TRUE(gate.tell(11 * HOLD, true, basis));
}

// Interface 1 losing its own grandmaster is another matter: its clock no longer follows the network
// its streams are on. The runner tells the gate no measurement then; told the basis alone, the gate
// holds as for any change of that grandmaster.
TEST(gptp_offset_gate, the_interface_losing_its_own_grandmaster_starts_the_hold)
{
    using statusbar::avb_entity::GptpOffsetGate;
    constexpr int64_t HOLD = GptpOffsetGate::HOLD_NS;
    GptpOffsetGate::Basis basis{.steps = 0, .grandmaster_0 = 0xA0, .grandmaster = 0xB0};
    GptpOffsetGate gate{};
    EXPECT_FALSE(gate.tell(0, true, basis));
    EXPECT_TRUE(gate.tell(HOLD, true, basis));

    basis.grandmaster = 0;
    EXPECT_FALSE(gate.tell(2 * HOLD, true, basis));
    EXPECT_FALSE(gate.tell((3 * HOLD) - 1, true, basis));
    EXPECT_TRUE(gate.tell(3 * HOLD, true, basis));
}

// An owner that tells the tracker every step of interface 0's time may turn interface 0's grandmaster rule off: a
// grandmaster coming into force there starts no hold, while a counted step and the interface's own grandmaster still do.
TEST(gptp_offset_gate, with_the_interface_0_rule_off_only_steps_and_its_own_grandmaster_hold)
{
    using statusbar::avb_entity::GptpOffsetGate;
    constexpr int64_t HOLD = GptpOffsetGate::HOLD_NS;
    GptpOffsetGate::Basis basis{.steps = 0, .grandmaster_0 = 0xA0, .grandmaster = 0xB0};
    GptpOffsetGate gate{GptpOffsetGate::Rules{.hold_on_interface_0_grandmaster = false}};
    EXPECT_FALSE(gate.tell(0, true, basis));
    EXPECT_TRUE(gate.tell(HOLD, true, basis));

    basis.grandmaster_0 = 0xA1;  // interface 0 follows another grandmaster: no hold
    EXPECT_TRUE(gate.tell(2 * HOLD, true, basis));
    basis.steps = 1;  // a counted step: held
    EXPECT_FALSE(gate.tell(3 * HOLD, true, basis));
    EXPECT_TRUE(gate.tell(4 * HOLD, true, basis));
    basis.grandmaster = 0xB1;  // its own grandmaster: held
    EXPECT_FALSE(gate.tell(5 * HOLD, true, basis));
    EXPECT_TRUE(gate.tell(6 * HOLD, true, basis));

    GptpOffsetGate defaults{};  // the default rule holds on interface 0's grandmaster, as before
    GptpOffsetGate::Basis first{.steps = 0, .grandmaster_0 = 0xA0, .grandmaster = 0xB0};
    EXPECT_FALSE(defaults.tell(0, true, first));
    EXPECT_TRUE(defaults.tell(HOLD, true, first));
    first.grandmaster_0 = 0xA1;
    EXPECT_FALSE(defaults.tell(2 * HOLD, true, first));
}

// usable_at_ns() is the instant tell() first says usable on a standing basis, so an owner told by events arms one timer
// there; a change of basis moves it, and an unmeasured cycle clears it.
TEST(gptp_offset_gate, usable_at_is_when_tell_first_says_usable)
{
    using statusbar::avb_entity::GptpOffsetGate;
    constexpr int64_t HOLD = GptpOffsetGate::HOLD_NS;
    constexpr int64_t T0 = 7'000'000'000;
    GptpOffsetGate::Basis basis{.steps = 0, .grandmaster_0 = 0xA0, .grandmaster = 0xB0};
    GptpOffsetGate gate{};
    EXPECT_FALSE(gate.usable_at_ns().has_value());
    EXPECT_FALSE(gate.tell(T0, true, basis));
    EXPECT_TRUE(gate.usable_at_ns() == std::optional<int64_t>{T0 + HOLD});
    EXPECT_FALSE(gate.tell(T0 + HOLD - 1, true, basis));
    EXPECT_TRUE(gate.tell(gate.usable_at_ns().value_or(0), true, basis));

    basis.steps = 1;
    EXPECT_FALSE(gate.tell(T0 + (2 * HOLD), true, basis));
    EXPECT_TRUE(gate.usable_at_ns() == std::optional<int64_t>{T0 + (3 * HOLD)});
    EXPECT_FALSE(gate.tell(T0 + (2 * HOLD) + 5, false, basis));
    EXPECT_FALSE(gate.usable_at_ns().has_value());
}

TEST_MAIN(statusbar_avb_entity, avb_entity_gptp_offset_test)
