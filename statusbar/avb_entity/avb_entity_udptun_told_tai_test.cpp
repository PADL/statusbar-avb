// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
//
// The tunnel's TAI for the hole-punch worker: the pair a wake last told, carried
// forward on CLOCK_MONOTONIC_RAW, and the rendezvous window worked out from it.
// All on made-up time.

#include "statusbar/avb_entity/avb_entity_udptun_told_tai.hpp"

#include "statusbar/avb_entity/avb_entity_udptun_transport.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <limits>

namespace {

using namespace statusbar;
using avb_entity::punch_client_eui;
using avb_entity::punch_session_id;
using avb_entity::punch_timeout_ms;
using avb_entity::punch_wait_after;
using avb_entity::PUNCH_WINDOW;
using avb_entity::punch_window_at;
using avb_entity::ToldTunnelTai;
using realtime::Nanoseconds;
using Raw = realtime::MonotonicRawClock;
using Tai = realtime::TaiClock;

constexpr auto UP = Raw::from_ns(600'000'000'000LL);
constexpr auto SESSION = Tai::from_ns(1'780'000'000'000'000'000LL);
constexpr int64_t MOST = std::numeric_limits<int64_t>::max();
constexpr int64_t LEAST = std::numeric_limits<int64_t>::min();

}  // namespace

TEST(udptun_told_tai, before_a_wake_has_told_there_is_no_time)
{
    ToldTunnelTai const told{};
    EXPECT_FALSE(told.at(UP).has_value());
}

TEST(udptun_told_tai, the_pair_told_is_carried_forward_and_back_on_raw)
{
    ToldTunnelTai told{};
    told.tell(UP, SESSION);
    EXPECT_TRUE(told.at(UP) == SESSION);
    EXPECT_TRUE(told.at(UP + Nanoseconds{15'000'000'000}) == SESSION + Nanoseconds{15'000'000'000});
    EXPECT_TRUE(told.at(UP - Nanoseconds{1}) == SESSION - Nanoseconds{1});
}

// A wake with no time leaves the pair told before as it is, and before any pair there is still none.
TEST(udptun_told_tai, a_wake_with_no_time_changes_nothing)
{
    ToldTunnelTai told{};
    told.tell(UP, std::optional<Tai::time_point>{});
    EXPECT_FALSE(told.at(UP).has_value());
    told.tell(UP, SESSION);
    told.tell(UP + Nanoseconds{1'000'000}, std::optional<Tai::time_point>{});
    auto const later = told.at(UP + Nanoseconds{2'000'000});
    EXPECT_TRUE(later.has_value());
    EXPECT_EQ(Tai::to_ns(*later), Tai::to_ns(SESSION) + 2'000'000);
}

TEST(udptun_told_tai, a_later_pair_replaces_the_one_before)
{
    ToldTunnelTai told{};
    told.tell(UP, SESSION);
    told.tell(UP + Nanoseconds{1'000'000}, std::optional{SESSION + Nanoseconds{6'000'000}});  // the reference stepped 5 ms
    EXPECT_TRUE(told.at(UP + Nanoseconds{2'000'000}) == SESSION + Nanoseconds{7'000'000});
}

TEST(udptun_told_tai, a_pair_whose_difference_cannot_be_held_changes_nothing)
{
    ToldTunnelTai told{};
    told.tell(Raw::from_ns(MOST), Tai::from_ns(LEAST));
    EXPECT_FALSE(told.at(UP).has_value());
    told.tell(UP, SESSION);
    told.tell(Raw::from_ns(LEAST), Tai::from_ns(MOST));
    EXPECT_TRUE(told.at(UP) == SESSION);
    // The one difference that stands for "none" is not stored either.
    told.tell(Raw::from_ns(0), Tai::from_ns(LEAST));
    EXPECT_TRUE(told.at(UP) == SESSION);
}

TEST(udptun_told_tai, an_instant_whose_time_cannot_be_held_has_none)
{
    ToldTunnelTai told{};
    told.tell(UP, SESSION);
    EXPECT_FALSE(told.at(Raw::from_ns(MOST)).has_value());
}

TEST(udptun_punch_window, a_time_is_in_the_window_of_its_fifteen_seconds)
{
    auto const start = Tai::from_ns(PUNCH_WINDOW.count() * 7);
    EXPECT_EQ(punch_window_at(start).number, int64_t{7});
    EXPECT_TRUE(punch_window_at(start).left == PUNCH_WINDOW);
    auto const inside = start + Nanoseconds{4'000'000'000};
    EXPECT_EQ(punch_window_at(inside).number, int64_t{7});
    EXPECT_TRUE(punch_window_at(inside).left == Nanoseconds{11'000'000'000});
    auto const last = start + PUNCH_WINDOW - Nanoseconds{1};
    EXPECT_EQ(punch_window_at(last).number, int64_t{7});
    EXPECT_TRUE(punch_window_at(last).left == Nanoseconds{1});
    EXPECT_EQ(punch_window_at(start + PUNCH_WINDOW).number, int64_t{8});
}

TEST(udptun_punch_window, both_ends_a_little_apart_are_in_one_window)
{
    auto const here = SESSION + Nanoseconds{3'000'000'000};
    auto const there = here + Nanoseconds{5'000'000};  // a peer whose clock is 5 ms ahead
    EXPECT_EQ(punch_window_at(here).number, punch_window_at(there).number);
}

TEST(udptun_punch_window, a_time_at_or_before_the_epoch_is_the_first_window_whole)
{
    EXPECT_EQ(punch_window_at(Tai::from_ns(0)).number, int64_t{0});
    EXPECT_TRUE(punch_window_at(Tai::from_ns(0)).left == PUNCH_WINDOW);
    EXPECT_EQ(punch_window_at(Tai::from_ns(LEAST)).number, int64_t{0});
    EXPECT_TRUE(punch_window_at(Tai::from_ns(LEAST)).left == PUNCH_WINDOW);
}

TEST(udptun_punch_window, the_last_time_there_is_has_a_window)
{
    auto const window = punch_window_at(Tai::from_ns(MOST));
    EXPECT_EQ(window.number, MOST / PUNCH_WINDOW.count());
    EXPECT_TRUE((window.left > Nanoseconds::zero()) && (window.left <= PUNCH_WINDOW));
}

TEST(udptun_punch_window, a_rendezvous_has_what_is_left_less_a_second_within_three_and_twelve)
{
    EXPECT_EQ(punch_timeout_ms(Nanoseconds{8'000'000'000}), uint32_t{7000});
    EXPECT_EQ(punch_timeout_ms(PUNCH_WINDOW), uint32_t{12000});
    EXPECT_EQ(punch_timeout_ms(Nanoseconds{13'000'000'000}), uint32_t{12000});
    EXPECT_EQ(punch_timeout_ms(Nanoseconds{4'000'000'000}), uint32_t{3000});
    EXPECT_EQ(punch_timeout_ms(Nanoseconds{1}), uint32_t{3000});
    EXPECT_EQ(punch_timeout_ms(Nanoseconds{0}), uint32_t{3000});
    // A length that is no part of a window is taken as the nearest end of one.
    EXPECT_EQ(punch_timeout_ms(Nanoseconds{LEAST}), uint32_t{3000});
    EXPECT_EQ(punch_timeout_ms(Nanoseconds{MOST}), uint32_t{12000});
}

TEST(udptun_punch_window, a_wait_shrinks_by_what_was_slept_and_never_below_nothing)
{
    EXPECT_TRUE(punch_wait_after(Nanoseconds{500'000'000}, Nanoseconds{200'000'000}) == Nanoseconds{300'000'000});
    EXPECT_TRUE(punch_wait_after(Nanoseconds{200'000'000}, Nanoseconds{200'000'000}) == Nanoseconds::zero());
    EXPECT_TRUE(punch_wait_after(Nanoseconds{100}, Nanoseconds{200}) == Nanoseconds::zero());
    EXPECT_TRUE(punch_wait_after(Nanoseconds{LEAST}, Nanoseconds{MOST}) == Nanoseconds::zero());
    EXPECT_TRUE(punch_wait_after(Nanoseconds{MOST}, Nanoseconds{LEAST}) == Nanoseconds::zero());
}

TEST(udptun_punch_window, the_session_identifier_carries_the_windows_number_first)
{
    stun::SessionId base{};
    for (size_t i = 0; i < base.bytes.size(); ++i) {
        base.bytes[i] = static_cast<uint8_t>(0xA0 + i);
    }
    auto const sid = punch_session_id(base, 0x0102030405060708LL);
    for (size_t i = 0; i < 8; ++i) {
        EXPECT_EQ(sid.bytes[i], static_cast<uint8_t>(i + 1));
    }
    for (size_t i = 8; i < sid.bytes.size(); ++i) {
        EXPECT_EQ(sid.bytes[i], base.bytes[i]);
    }
    EXPECT_FALSE(punch_session_id(base, 7) == punch_session_id(base, 8));
}

TEST(udptun_punch_window, the_two_ends_show_the_server_identifiers_that_differ_in_the_role)
{
    auto const sid = punch_session_id(stun::SessionId{}, 0x1122334455667788LL);
    auto const initiator = punch_client_eui(sid, false);
    auto const responder = punch_client_eui(sid, true);
    EXPECT_EQ(initiator.span()[0], uint8_t{0x01});
    EXPECT_EQ(responder.span()[0], uint8_t{0x02});
    for (size_t i = 1; i < initiator.span().size(); ++i) {
        EXPECT_EQ(initiator.span()[i], sid.bytes[i]);
        EXPECT_EQ(responder.span()[i], sid.bytes[i]);
    }
}

// TunnelTai: the tunnel clock's time at an instant, whether the reference vouches for it, and
// whether it is the held one.
TEST(udptun_tunnel_tai, no_time_is_not_vouched_for)
{
    avb_entity::TunnelTai const none{};
    EXPECT_FALSE(none.time.has_value());
    EXPECT_FALSE(none.certain);
    EXPECT_FALSE(none.held);
}

TEST(udptun_tunnel_tai, a_vouched_time_is_given_as_one)
{
    auto const at = realtime::TaiClock::from_ns(1'780'000'000'000'000'000LL);
    auto const tai = avb_entity::TunnelTai::vouched(at);
    EXPECT_TRUE(tai.time == at);
    EXPECT_TRUE(tai.certain);
    EXPECT_FALSE(tai.held);
}

TEST(udptun_tunnel_tai, a_doubted_time_is_given_and_is_not_vouched_for)
{
    auto const at = realtime::TaiClock::from_ns(1'780'000'000'000'000'000LL);
    auto const tai = avb_entity::TunnelTai::doubted(at);
    EXPECT_TRUE(tai.time == at);
    EXPECT_FALSE(tai.certain);
    EXPECT_FALSE(tai.held);
}

TEST(udptun_tunnel_tai, a_held_time_is_given_and_is_not_vouched_for)
{
    auto const at = realtime::TaiClock::from_ns(1'780'000'000'000'000'000LL);
    auto const tai = avb_entity::TunnelTai::held_at(at);
    EXPECT_TRUE(tai.time == at);
    EXPECT_FALSE(tai.certain);
    EXPECT_TRUE(tai.held);
}

// A packet slot's time is its wake's moved on, vouched for as the wake's was.
TEST(udptun_tunnel_tai, a_later_time_keeps_what_the_reference_said_of_it)
{
    auto const at = realtime::TaiClock::from_ns(1'780'000'000'000'000'000LL);
    auto const slot = avb_entity::TunnelTai::vouched(at).later_by(realtime::Nanoseconds{375'000});
    EXPECT_TRUE(slot.time == at + realtime::Nanoseconds{375'000});
    EXPECT_TRUE(slot.certain);
    auto const doubted = avb_entity::TunnelTai::doubted(at).later_by(realtime::Nanoseconds{125'000});
    EXPECT_TRUE(doubted.time == at + realtime::Nanoseconds{125'000});
    EXPECT_FALSE(doubted.certain);
    EXPECT_FALSE(doubted.held);
    auto const held = avb_entity::TunnelTai::held_at(at).later_by(realtime::Nanoseconds{125'000});
    EXPECT_TRUE(held.time == at + realtime::Nanoseconds{125'000});
    EXPECT_TRUE(held.held);
    EXPECT_FALSE(held.certain);
    EXPECT_FALSE(avb_entity::TunnelTai{}.later_by(realtime::Nanoseconds{125'000}).time.has_value());
}

// A later time the clock cannot hold is no time, and nothing is vouched for.
TEST(udptun_tunnel_tai, a_later_time_out_of_reach_is_no_time)
{
    auto const last = realtime::TaiClock::from_ns(std::numeric_limits<int64_t>::max() - 10);
    auto const slot = avb_entity::TunnelTai::vouched(last).later_by(realtime::Nanoseconds{125'000});
    EXPECT_FALSE(slot.time.has_value());
    EXPECT_FALSE(slot.certain);
    EXPECT_FALSE(avb_entity::TunnelTai::held_at(last).later_by(realtime::Nanoseconds{125'000}).held);
}

// The four kinds of time a wake is given.
TEST(udptun_tunnel_tai, a_time_says_which_kind_it_is)
{
    auto const at = realtime::TaiClock::from_ns(1'780'000'000'000'000'000LL);
    EXPECT_TRUE(avb_entity::TunnelTai{}.kind() == avb_entity::TunnelTai::Kind::none);
    EXPECT_TRUE(avb_entity::TunnelTai::vouched(at).kind() == avb_entity::TunnelTai::Kind::vouched);
    EXPECT_TRUE(avb_entity::TunnelTai::held_at(at).kind() == avb_entity::TunnelTai::Kind::held);
    EXPECT_TRUE(avb_entity::TunnelTai::doubted(at).kind() == avb_entity::TunnelTai::Kind::doubted);
    // A slot's time is the kind its wake's is.
    EXPECT_TRUE(
        avb_entity::TunnelTai::held_at(at).later_by(realtime::Nanoseconds{125'000}).kind() == avb_entity::TunnelTai::Kind::held);
}

TEST_MAIN(statusbar_avb_entity, avb_entity_udptun_told_tai_test)
