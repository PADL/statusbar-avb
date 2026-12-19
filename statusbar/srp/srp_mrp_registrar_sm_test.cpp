// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/srp/srp_mrp_registrar_sm.hpp"

#include "statusbar/test/test.hpp"

using namespace statusbar;
using namespace statusbar::srp::mrp::registrar_sm;

namespace {

struct Walker
{
    Machine machine{};
    Context ctx{};

    void fire(Def::Event event)
    {
        ctx.clear_outputs();
        machine.handle_event(ctx, event, statusbar::sm::TimePoint{});
    }
};

}  // namespace

//
// Initialization
//

TEST(mrp_registrar_sm, initial_state_is_start_then_uct_to_mt)
{
    Walker w{};
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::Start));
    // Firing any event triggers UCT first, landing in Mt.
    w.fire(Def::Event::LvTimer);  // LvTimer from Mt is a no-op
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::Mt));
}

//
// rNew always emits notify=New and lands in In
//

TEST(mrp_registrar_sm, rnew_from_mt_to_in_notifies_new)
{
    Walker w{};
    w.fire(Def::Event::UCT);  // Start -> Mt
    w.fire(Def::Event::RNew);
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::In));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::New));
    EXPECT_FALSE(w.ctx.lvtimer_request);
}

TEST(mrp_registrar_sm, rnew_from_in_self_loop_still_notifies_new)
{
    Walker w{};
    w.fire(Def::Event::UCT);   // -> Mt
    w.fire(Def::Event::RNew);  // Mt -> In
    // Second rNew from In: self-loop, but notify still set.
    w.fire(Def::Event::RNew);
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::In));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::New));
}

//
// rJoinIn / rJoinMt: silent refresh from In (no notify)
//

TEST(mrp_registrar_sm, rjoinin_from_in_is_silent_refresh)
{
    Walker w{};
    w.fire(Def::Event::UCT);   // -> Mt
    w.fire(Def::Event::RNew);  // Mt -> In  (notify=New)
    w.fire(Def::Event::RJoinIn);
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::In));
    // Silent — no notify.
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::None));
}

TEST(mrp_registrar_sm, rjoinin_from_mt_to_in_notifies_join)
{
    Walker w{};
    w.fire(Def::Event::UCT);  // -> Mt
    w.fire(Def::Event::RJoinIn);
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::In));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::Join));
}

//
// rLv from In: transition to Lv and request the lvtimer, with no Lv
// indication: the registration ends when the leavetimer expires
// (IEEE 802.1Q-2022 Table 10-4)
//

TEST(mrp_registrar_sm, rleave_from_in_to_lv_arms_timer_without_notifying)
{
    Walker w{};
    w.fire(Def::Event::UCT);   // -> Mt
    w.fire(Def::Event::RNew);  // Mt -> In
    w.fire(Def::Event::RLeave);
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::Lv));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::None));
    EXPECT_TRUE(w.ctx.lvtimer_request);
}

// rLv in Lv or Mt does nothing (Table 10-4: -x-)
TEST(mrp_registrar_sm, rleave_in_lv_or_mt_does_nothing)
{
    Walker w{};
    w.fire(Def::Event::UCT);     // -> Mt
    w.fire(Def::Event::RLeave);  // Mt: nothing
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::Mt));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::None));
    EXPECT_FALSE(w.ctx.lvtimer_request);
    w.fire(Def::Event::RNew);    // Mt -> In
    w.fire(Def::Event::RLeave);  // In -> Lv
    w.fire(Def::Event::RLeave);  // Lv: nothing
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::Lv));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::None));
    EXPECT_FALSE(w.ctx.lvtimer_request);
}

//
// LvTimer from Lv: transition to Mt with notify Leave
//

TEST(mrp_registrar_sm, lvtimer_from_lv_to_mt_notifies_leave)
{
    Walker w{};
    w.fire(Def::Event::UCT);
    w.fire(Def::Event::RNew);    // Mt -> In
    w.fire(Def::Event::RLeave);  // In -> Lv
    w.fire(Def::Event::LvTimer);
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::Mt));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::Leave));
}

//
// TxLeaveAll / RLeaveAll / Redeclare from In: silent (no notify), arm lvtimer, -> Lv
//

TEST(mrp_registrar_sm, txleaveall_from_in_to_lv_no_notify)
{
    Walker w{};
    w.fire(Def::Event::UCT);
    w.fire(Def::Event::RNew);  // -> In
    w.fire(Def::Event::TxLeaveAll);
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::Lv));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::None));
    EXPECT_TRUE(w.ctx.lvtimer_request);
}

TEST(mrp_registrar_sm, rleaveall_from_mt_is_noop)
{
    Walker w{};
    w.fire(Def::Event::UCT);
    w.fire(Def::Event::RLeaveAll);
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::Mt));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::None));
}

//
// Flush: all states -> Mt with notify Leave
//

TEST(mrp_registrar_sm, flush_from_in_to_mt_notifies_leave)
{
    Walker w{};
    w.fire(Def::Event::UCT);
    w.fire(Def::Event::RNew);  // -> In
    w.fire(Def::Event::Flush);
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::Mt));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::Leave));
}

// Flush in Mt: nothing was registered, so nothing ends (Table 10-4)
TEST(mrp_registrar_sm, flush_in_mt_does_not_notify)
{
    Walker w{};
    w.fire(Def::Event::UCT);  // -> Mt
    w.fire(Def::Event::Flush);
    EXPECT_EQ(static_cast<int>(w.machine.current_state()), static_cast<int>(Def::State::Mt));
    EXPECT_EQ(static_cast<int>(w.ctx.notify), static_cast<int>(Notify::None));
}

TEST_MAIN(statusbar_srp, srp_mrp_registrar_sm_test)
