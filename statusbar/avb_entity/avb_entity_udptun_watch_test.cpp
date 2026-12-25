// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The tunnel's elapsed-time rules and the marks of its two watchdogs, on instants a
// test makes up. Nothing here reads a clock.

#include "statusbar/avb_entity/avb_entity_udptun_watch.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>
#include <optional>

using namespace statusbar;
using avb_entity::TunnelInstant;
using avb_entity::udptun_longer_than;
using avb_entity::udptun_within;
using avb_entity::UdptunEgressHeal;
using avb_entity::UdptunTunnelWatch;
using realtime::Nanoseconds;

namespace {

using Raw = realtime::MonotonicRawClock;
using Verdict = UdptunEgressHeal::Verdict;

/// A machine that has been up for a day.
constexpr TunnelInstant UP = Raw::from_ns(86'400'000'000'000LL);
constexpr Nanoseconds NS{1};
constexpr Nanoseconds MS{1'000'000};
constexpr Nanoseconds SECOND{1'000'000'000};
/// One wake of the media timer at 8000 wakes a second.
constexpr Nanoseconds WAKE{125'000};
constexpr TunnelInstant OUT_OF_REACH = Raw::from_ns(std::numeric_limits<int64_t>::min());

}  // namespace

TEST(udptun_watch, within_is_less_than_the_window_after_a_mark)
{
    std::optional<TunnelInstant> const none{};
    EXPECT_FALSE(udptun_within(none, UP, SECOND));
    EXPECT_TRUE(udptun_within(UP, UP, SECOND));
    EXPECT_TRUE(udptun_within(UP, UP + SECOND - NS, SECOND));
    EXPECT_FALSE(udptun_within(UP, UP + SECOND, SECOND));
    // Too far apart to subtract: not within any window.
    EXPECT_FALSE(udptun_within(OUT_OF_REACH, UP, SECOND));
}

TEST(udptun_watch, longer_than_is_more_than_the_limit_after_a_mark)
{
    std::optional<TunnelInstant> const none{};
    EXPECT_TRUE(udptun_longer_than(none, UP, SECOND));
    EXPECT_FALSE(udptun_longer_than(UP, UP, SECOND));
    EXPECT_FALSE(udptun_longer_than(UP, UP + SECOND, SECOND));
    EXPECT_TRUE(udptun_longer_than(UP, UP + SECOND + NS, SECOND));
    // Too far apart to subtract: what cannot be measured is not taken as recent.
    EXPECT_TRUE(udptun_longer_than(OUT_OF_REACH, UP, SECOND));
}

// The two rules hold for any one clock's time points, and the tunnel's TAI times are such.
TEST(udptun_watch, the_rules_take_time_points_of_any_one_clock)
{
    auto const tai = realtime::TaiClock::from_ns(1'780'000'000'000'000'000LL);
    EXPECT_TRUE(udptun_within(tai, tai + MS, SECOND));
    EXPECT_TRUE(udptun_longer_than(tai, tai + (2 * SECOND), SECOND));
}

//
// UdptunTunnelWatch
//

// The limits the tunnel has run with on the fleet.
TEST(udptun_tunnel_watch, the_limits_are_45_s_8_s_and_1_ms)
{
    EXPECT_EQ(UdptunTunnelWatch::GRACE.count(), int64_t{45'000'000'000});
    EXPECT_EQ(UdptunTunnelWatch::STALL.count(), int64_t{8'000'000'000});
    EXPECT_EQ(UdptunTunnelWatch::KEEPALIVE_GAP.count(), int64_t{1'000'000});
}

TEST(udptun_tunnel_watch, a_watch_with_no_socket_is_never_gone)
{
    UdptunTunnelWatch watch{};
    EXPECT_FALSE(watch.installed());
    EXPECT_FALSE(watch.dead(UP));
    EXPECT_FALSE(watch.dead(UP + (1000 * SECOND)));
}

// A punched socket has the grace for its first datagram, to the nanosecond.
TEST(udptun_tunnel_watch, the_first_datagram_has_the_grace)
{
    UdptunTunnelWatch watch{};
    watch.install(UP, 5, /*heard=*/false);
    EXPECT_TRUE(watch.installed());
    EXPECT_FALSE(watch.dead(UP));
    EXPECT_FALSE(watch.dead(UP + UdptunTunnelWatch::GRACE));
    EXPECT_TRUE(watch.dead(UP + UdptunTunnelWatch::GRACE + NS));
    // A count that did not move is no datagram: the grace still runs, and no stall does.
    watch.note_received(5, UP + SECOND);
    EXPECT_FALSE(watch.dead(UP + (20 * SECOND)));
    EXPECT_TRUE(watch.dead(UP + UdptunTunnelWatch::GRACE + NS));
}

// Once the peer was heard, the shorter limit runs from the last datagram.
TEST(udptun_tunnel_watch, a_heard_peer_is_gone_after_the_stall)
{
    UdptunTunnelWatch watch{};
    watch.install(UP, 0, /*heard=*/false);
    auto const heard = UP + (44 * SECOND);
    watch.note_received(1, heard);
    EXPECT_FALSE(watch.dead(UP + UdptunTunnelWatch::GRACE + NS));  // the grace no longer counts
    EXPECT_FALSE(watch.dead(heard + UdptunTunnelWatch::STALL));
    EXPECT_TRUE(watch.dead(heard + UdptunTunnelWatch::STALL + NS));
    // Each datagram starts the limit again.
    watch.note_received(2, heard + (7 * SECOND));
    EXPECT_FALSE(watch.dead(heard + UdptunTunnelWatch::STALL + NS));
    EXPECT_TRUE(watch.dead(heard + (7 * SECOND) + UdptunTunnelWatch::STALL + NS));
}

// A socket that is up from the start has no grace: the stall runs from its install.
TEST(udptun_tunnel_watch, a_socket_that_is_up_from_the_start_has_no_grace)
{
    UdptunTunnelWatch watch{};
    watch.install(UP, 0, /*heard=*/true);
    EXPECT_FALSE(watch.dead(UP + UdptunTunnelWatch::STALL));
    EXPECT_TRUE(watch.dead(UP + UdptunTunnelWatch::STALL + NS));
}

TEST(udptun_tunnel_watch, a_cleared_watch_watches_nothing_until_the_next_socket)
{
    UdptunTunnelWatch watch{};
    watch.install(UP, 0, /*heard=*/false);
    watch.clear();
    EXPECT_FALSE(watch.installed());
    EXPECT_FALSE(watch.dead(UP + (1000 * SECOND)));
    // The next socket has its own grace, from its own install.
    auto const again = UP + (2000 * SECOND);
    watch.install(again, 9, /*heard=*/false);
    EXPECT_FALSE(watch.dead(again + UdptunTunnelWatch::GRACE));
    EXPECT_TRUE(watch.dead(again + UdptunTunnelWatch::GRACE + NS));
}

// The first keepalive is due at once, and the next when more than the gap has passed.
TEST(udptun_tunnel_watch, a_keepalive_is_due_more_than_the_gap_after_the_last)
{
    UdptunTunnelWatch watch{};
    EXPECT_TRUE(watch.take_keepalive(/*streaming=*/false, UP));
    EXPECT_FALSE(watch.take_keepalive(false, UP));
    EXPECT_FALSE(watch.take_keepalive(false, UP + UdptunTunnelWatch::KEEPALIVE_GAP));
    EXPECT_TRUE(watch.take_keepalive(false, UP + UdptunTunnelWatch::KEEPALIVE_GAP + NS));
}

// A streaming source sends none, and leaves the mark where it was.
TEST(udptun_tunnel_watch, a_streaming_source_sends_no_keepalive)
{
    UdptunTunnelWatch watch{};
    EXPECT_TRUE(watch.take_keepalive(false, UP));
    auto const later = UP + (5 * MS);
    EXPECT_FALSE(watch.take_keepalive(/*streaming=*/true, later));
    EXPECT_TRUE(watch.take_keepalive(false, later));  // due by the mark from before
}

// An idle source woken 8000 times a second sends one keepalive every ninth wake.
TEST(udptun_tunnel_watch, a_second_of_wakes_sends_889_keepalives)
{
    UdptunTunnelWatch watch{};
    int sent = 0;
    for (int64_t wake = 0; wake < 8000; ++wake) {
        sent += watch.take_keepalive(false, UP + (wake * WAKE)) ? 1 : 0;
    }
    EXPECT_EQ(sent, 889);
}

//
// UdptunEgressHeal
//

namespace {

/// A heal rule told of a fresh tunnel at UP, with nothing played and nothing decoded.
auto fresh() -> UdptunEgressHeal
{
    UdptunEgressHeal heal{};
    heal.fresh_tunnel(UP, 0);
    return heal;
}

}  // namespace

TEST(udptun_egress_heal, the_limits_are_1_s_2_s_and_three_resets)
{
    EXPECT_EQ(UdptunEgressHeal::AUDIO_WINDOW.count(), int64_t{1'000'000'000});
    EXPECT_EQ(UdptunEgressHeal::SILENT_LIMIT.count(), int64_t{2'000'000'000});
    EXPECT_EQ(UdptunEgressHeal::ESCALATE_AFTER, 3);
}

TEST(udptun_egress_heal, an_idle_tunnel_is_healthy_for_ever)
{
    auto heal = fresh();
    for (int64_t s = 0; s < 100; ++s) {
        EXPECT_TRUE(heal.judge(UP + (s * SECOND), 0, 0, true) == Verdict::healthy);
    }
}

TEST(udptun_egress_heal, audio_that_is_played_is_healthy)
{
    auto heal = fresh();
    for (int64_t ms = 1; ms < 5000; ++ms) {
        auto const count = static_cast<uint64_t>(ms);
        EXPECT_TRUE(heal.judge(UP + (ms * MS), count, 44 * count, true) == Verdict::healthy);
    }
}

// Audio arrives and none is played: the anchor is reset when more than the limit has passed
// since the fresh tunnel, and again each limit after that.
TEST(udptun_egress_heal, audio_arriving_with_none_played_resets_after_the_limit)
{
    auto heal = fresh();
    uint64_t rx = 0;
    EXPECT_TRUE(heal.judge(UP + UdptunEgressHeal::SILENT_LIMIT, ++rx, 0, false) == Verdict::healthy);
    auto const first = UP + UdptunEgressHeal::SILENT_LIMIT + NS;
    EXPECT_TRUE(heal.judge(first, ++rx, 0, false) == Verdict::reset);
    EXPECT_TRUE(heal.judge(first + UdptunEgressHeal::SILENT_LIMIT, ++rx, 0, false) == Verdict::healthy);
    EXPECT_TRUE(heal.judge(first + UdptunEgressHeal::SILENT_LIMIT + NS, ++rx, 0, false) == Verdict::reset);
}

// The third reset in a row with nothing played escalates, where escalating is allowed.
TEST(udptun_egress_heal, the_third_fruitless_reset_escalates)
{
    auto heal = fresh();
    auto const step = UdptunEgressHeal::SILENT_LIMIT + NS;
    EXPECT_TRUE(heal.judge(UP + step, 1, 0, true) == Verdict::reset);
    EXPECT_TRUE(heal.judge(UP + (2 * step), 2, 0, true) == Verdict::reset);
    EXPECT_TRUE(heal.judge(UP + (3 * step), 3, 0, true) == Verdict::escalate);
    // The count starts again after it.
    EXPECT_TRUE(heal.judge(UP + (4 * step), 4, 0, true) == Verdict::reset);
}

// Where nothing can make a fresh tunnel the rule resets and never escalates.
TEST(udptun_egress_heal, nothing_escalates_where_it_is_not_allowed)
{
    auto heal = fresh();
    auto const step = UdptunEgressHeal::SILENT_LIMIT + NS;
    for (int64_t n = 1; n <= 10; ++n) {
        EXPECT_TRUE(heal.judge(UP + (n * step), static_cast<uint64_t>(n), 0, false) == Verdict::reset);
    }
}

// Audio played between resets ends the run of them.
TEST(udptun_egress_heal, audio_played_ends_the_run_of_resets)
{
    auto heal = fresh();
    auto const step = UdptunEgressHeal::SILENT_LIMIT + NS;
    EXPECT_TRUE(heal.judge(UP + step, 1, 0, true) == Verdict::reset);
    EXPECT_TRUE(heal.judge(UP + (2 * step), 2, 0, true) == Verdict::reset);
    EXPECT_TRUE(heal.judge(UP + (2 * step) + MS, 3, 44, true) == Verdict::healthy);
    EXPECT_TRUE(heal.judge(UP + (3 * step) + MS, 4, 44, true) == Verdict::reset);
    EXPECT_TRUE(heal.judge(UP + (4 * step) + MS, 5, 44, true) == Verdict::reset);
    EXPECT_TRUE(heal.judge(UP + (5 * step) + MS, 6, 44, true) == Verdict::escalate);
}

// Audio that stopped arriving a window ago is an idle tunnel, however long nothing played.
TEST(udptun_egress_heal, audio_that_stopped_does_not_reset)
{
    auto heal = fresh();
    EXPECT_TRUE(heal.judge(UP + MS, 1, 0, true) == Verdict::healthy);
    EXPECT_TRUE(heal.judge(UP + MS + UdptunEgressHeal::AUDIO_WINDOW, 1, 0, true) == Verdict::healthy);
    EXPECT_TRUE(heal.judge(UP + (100 * SECOND), 1, 0, true) == Verdict::healthy);
}

// A fresh tunnel gives the egress the whole limit again.
TEST(udptun_egress_heal, a_fresh_tunnel_starts_the_limit_again)
{
    auto heal = fresh();
    auto const later = UP + (10 * SECOND);
    heal.fresh_tunnel(later, 0);
    EXPECT_TRUE(heal.judge(later + UdptunEgressHeal::SILENT_LIMIT, 1, 0, true) == Verdict::healthy);
    EXPECT_TRUE(heal.judge(later + UdptunEgressHeal::SILENT_LIMIT + NS, 2, 0, true) == Verdict::reset);
}

// The frames played before a fresh tunnel are not audio played on it.
TEST(udptun_egress_heal, frames_played_before_a_fresh_tunnel_do_not_count_as_played_on_it)
{
    UdptunEgressHeal heal{};
    heal.fresh_tunnel(UP, 500);
    EXPECT_TRUE(heal.judge(UP + MS, 1, 500, true) == Verdict::healthy);
    EXPECT_TRUE(heal.judge(UP + UdptunEgressHeal::SILENT_LIMIT + NS, 2, 500, true) == Verdict::reset);
}

// A rule never told of a fresh tunnel, as on a socket that is up from the start, has no
// mark to wait from: the first audio with none played resets at once.
TEST(udptun_egress_heal, with_no_fresh_tunnel_told_the_first_audio_resets_at_once)
{
    UdptunEgressHeal heal{};
    EXPECT_TRUE(heal.judge(UP, 0, 0, false) == Verdict::healthy);
    EXPECT_TRUE(heal.judge(UP + MS, 1, 0, false) == Verdict::reset);
    EXPECT_TRUE(heal.judge(UP + (2 * MS), 2, 0, false) == Verdict::healthy);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_watch_test)
