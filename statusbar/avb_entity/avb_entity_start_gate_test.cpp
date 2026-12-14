// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// StartGate: the media holds until gPTP is live and the clock has settled, the
// first packet after a hold anchors the media clock, and lateness alone never
// anchors it again. All on synthetic time.

#include "statusbar/avb_entity/avb_entity_start_gate.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <optional>

using statusbar::avb_entity::PacketAction;
using statusbar::avb_entity::StartGate;

namespace {

constexpr int64_t MS = 1'000'000;
constexpr int64_t SETTLE = 2'000 * MS;
constexpr int64_t LATE_LIMIT = MS / 10;

[[nodiscard]] auto gate() -> StartGate
{
    return StartGate{StartGate::Config{.settle_ns = SETTLE, .late_limit_ns = LATE_LIMIT}};
}

/// A gate that went live at 1 s and has settled by 3 s, its media anchored at 3 s.
[[nodiscard]] auto running_gate() -> StartGate
{
    auto g = gate();
    g.gptp_live(true, 1'000 * MS);
    (void)g.action(3'000 * MS, std::nullopt);  // the anchor: tested on its own below
    return g;
}

}  // namespace

TEST(avb_entity_start_gate, holds_until_gptp_is_live)
{
    auto g = gate();
    for (int64_t t = 0; t < 10'000 * MS; t += 500 * MS) {
        EXPECT_EQ(g.action(t, std::nullopt), PacketAction::hold);
        EXPECT_EQ(g.action(t, 0), PacketAction::hold);
    }
    EXPECT_FALSE(g.settled(10'000 * MS));
}

TEST(avb_entity_start_gate, holds_for_the_settle_time_after_going_live)
{
    auto g = gate();
    g.gptp_live(true, 1'000 * MS);
    EXPECT_EQ(g.action(1'000 * MS, std::nullopt), PacketAction::hold);
    EXPECT_EQ(g.action(1'000 * MS + SETTLE - 1, std::nullopt), PacketAction::hold);
    EXPECT_TRUE(g.settled(1'000 * MS + SETTLE));
}

TEST(avb_entity_start_gate, a_change_of_the_clock_holds_again_for_the_settle_time)
{
    auto g = gate();
    g.gptp_live(true, 0);
    g.clock_changed(1'500 * MS);  // the calibration's step, after going live
    EXPECT_FALSE(g.settled(SETTLE));
    EXPECT_FALSE(g.settled(1'500 * MS + SETTLE - 1));
    EXPECT_TRUE(g.settled(1'500 * MS + SETTLE));
}

TEST(avb_entity_start_gate, the_first_packet_after_a_hold_anchors_once)
{
    auto g = gate();
    g.gptp_live(true, 0);
    EXPECT_EQ(g.action(SETTLE, std::nullopt), PacketAction::anchor);
    EXPECT_TRUE(g.anchored());
    EXPECT_EQ(g.action(SETTLE + MS, -10'000), PacketAction::wait);
    EXPECT_EQ(g.action(SETTLE + 2 * MS, 0), PacketAction::send);
}

TEST(avb_entity_start_gate, a_stale_due_time_after_a_hold_anchors)
{
    // The media clock still holds its old timeline after a hold: its due time is seconds old.
    auto g = running_gate();
    g.clock_changed(4'000 * MS);
    EXPECT_EQ(g.action(4'000 * MS, 0), PacketAction::hold);
    EXPECT_FALSE(g.anchored());
    EXPECT_EQ(g.action(4'000 * MS + SETTLE, 2'000 * MS), PacketAction::anchor);
    EXPECT_EQ(g.action(4'000 * MS + SETTLE + MS, 0), PacketAction::send);
}

TEST(avb_entity_start_gate, lateness_alone_never_anchors_again)
{
    auto g = running_gate();
    int64_t t = 3'001 * MS;
    for (int64_t const late : {int64_t{0}, LATE_LIMIT - 1, LATE_LIMIT, 10 * MS, 5'000 * MS}) {
        PacketAction const expected = late >= LATE_LIMIT ? PacketAction::drop_late : PacketAction::send;
        EXPECT_EQ(g.action(t, late), expected);
        t += MS;
    }
    EXPECT_TRUE(g.anchored());
}

TEST(avb_entity_start_gate, gptp_lost_holds_until_live_and_settled_again)
{
    auto g = running_gate();
    g.gptp_live(false, 5'000 * MS);
    EXPECT_EQ(g.action(5'000 * MS, 0), PacketAction::hold);
    g.gptp_live(true, 6'000 * MS);
    EXPECT_EQ(g.action(6'000 * MS + SETTLE - 1, 0), PacketAction::hold);
    EXPECT_EQ(g.action(6'000 * MS + SETTLE, 1'000 * MS), PacketAction::anchor);
}

TEST(avb_entity_start_gate, going_live_twice_keeps_the_first_start_of_the_settle_time)
{
    auto g = gate();
    g.gptp_live(true, 0);
    g.gptp_live(true, 1'000 * MS);  // told again, still live: not a change
    EXPECT_TRUE(g.settled(SETTLE));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_start_gate_test)
