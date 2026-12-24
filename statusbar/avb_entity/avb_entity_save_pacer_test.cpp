// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_save_pacer.hpp"

#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

constexpr int64_t SECOND = 1'000'000'000;
constexpr int64_t MS = 1'000'000;
constexpr int64_t START = 1'795'000'000 * SECOND;

/// The saves a pacer of one second makes when a change comes each @p every_ns and it is looked at with each,
/// from START until @p for_ns has passed.
constexpr auto saves_of_changes(int64_t const every_ns, int64_t const for_ns) -> int
{
    SavePacer pacer{SECOND};
    int saves = 0;
    for (int64_t t = 0; t <= for_ns; t += every_ns) {
        pacer.note_change();
        saves += pacer.take_due(START + t) ? 1 : 0;
    }
    return saves;
}

}  // namespace

// However fast the changes come, no more than one save a period: a change every 10 ms for 10 s is saved at the
// first and once each second after.
static_assert(saves_of_changes(10 * MS, 10 * SECOND) == 11);
static_assert(saves_of_changes(1 * MS, 3 * SECOND) == 4);
// Changes further apart than the period are each saved as they come.
static_assert(saves_of_changes(2 * SECOND, 10 * SECOND) == 6);

TEST(save_pacer, nothing_is_saved_while_nothing_has_changed)
{
    SavePacer pacer{SECOND};
    EXPECT_FALSE(pacer.waiting());
    EXPECT_FALSE(pacer.take_due(START));
    EXPECT_FALSE(pacer.take_due(START + (100 * SECOND)));
    EXPECT_FALSE(pacer.take_waiting());
}

TEST(save_pacer, the_first_change_is_saved_at_the_next_look)
{
    SavePacer pacer{SECOND};
    pacer.note_change();
    EXPECT_TRUE(pacer.waiting());
    EXPECT_TRUE(pacer.take_due(START));
    EXPECT_FALSE(pacer.waiting());
    EXPECT_FALSE(pacer.take_due(START));  // saved: nothing waits
}

TEST(save_pacer, a_change_within_the_period_of_a_save_waits_for_the_period_to_end_and_is_then_saved)
{
    SavePacer pacer{SECOND};
    pacer.note_change();
    EXPECT_TRUE(pacer.take_due(START));
    pacer.note_change();
    EXPECT_FALSE(pacer.take_due(START + (10 * MS)));
    pacer.note_change();  // many changes wait as one
    EXPECT_FALSE(pacer.take_due(START + SECOND - 1));
    EXPECT_TRUE(pacer.waiting());
    EXPECT_TRUE(pacer.take_due(START + SECOND));
    EXPECT_FALSE(pacer.take_due(START + SECOND + (10 * MS)));
    // The period runs from the save made, not from the change.
    pacer.note_change();
    EXPECT_FALSE(pacer.take_due(START + (2 * SECOND) - 1));
    EXPECT_TRUE(pacer.take_due(START + (2 * SECOND)));
}

TEST(save_pacer, a_change_long_after_the_last_save_is_saved_at_once)
{
    SavePacer pacer{SECOND};
    pacer.note_change();
    EXPECT_TRUE(pacer.take_due(START));
    pacer.note_change();
    EXPECT_TRUE(pacer.take_due(START + (5 * SECOND)));
}

TEST(save_pacer, what_waits_at_a_stop_is_saved_whatever_the_time)
{
    SavePacer pacer{SECOND};
    pacer.note_change();
    EXPECT_TRUE(pacer.take_due(START));
    pacer.note_change();
    EXPECT_FALSE(pacer.take_due(START + MS));
    EXPECT_TRUE(pacer.take_waiting());
    EXPECT_FALSE(pacer.take_waiting());
    EXPECT_FALSE(pacer.take_due(START + (10 * SECOND)));
}

TEST(save_pacer, a_reset_pacer_is_as_made)
{
    SavePacer pacer{SECOND};
    pacer.note_change();
    EXPECT_TRUE(pacer.take_due(START));
    pacer.note_change();
    pacer.reset();
    EXPECT_FALSE(pacer.waiting());
    EXPECT_FALSE(pacer.take_due(START + (10 * SECOND)));
    pacer.note_change();
    EXPECT_TRUE(pacer.take_due(START + MS));  // no save is remembered: not held back
}

//
// The period as a length of time
//

namespace {

/// The saves @p pacer makes when a change comes each @p every_ns and it is looked at with each, until
/// @p for_ns has passed.
constexpr auto saves_of(SavePacer pacer, int64_t const every_ns, int64_t const for_ns) -> int
{
    int saves = 0;
    for (int64_t t = 0; t <= for_ns; t += every_ns) {
        pacer.note_change();
        saves += pacer.take_due(START + t) ? 1 : 0;
    }
    return saves;
}

}  // namespace

// A pacer made with its period as a length of time paces as one made with the count.
static_assert(saves_of(SavePacer{realtime::Nanoseconds{SECOND}}, 10 * MS, 10 * SECOND) == 11);
static_assert(saves_of(SavePacer{std::chrono::milliseconds{250}}, 10 * MS, 1 * SECOND) == 5);
static_assert(
    saves_of(SavePacer{std::chrono::milliseconds{250}}, 10 * MS, 1 * SECOND) == saves_of(SavePacer{250 * MS}, 10 * MS, 1 * SECOND));
static_assert(
    saves_of(SavePacer{std::chrono::seconds{3}}, 1 * SECOND, 9 * SECOND) ==
    saves_of(SavePacer{3 * SECOND}, 1 * SECOND, 9 * SECOND));
static_assert(saves_of(SavePacer{std::chrono::seconds{3}}, 1 * SECOND, 9 * SECOND) == 4);

TEST_MAIN(statusbar_avb_entity, avb_entity_save_pacer_test)
