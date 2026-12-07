// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/sm/sm_test_support.hpp"
#include "statusbar/test/test.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

using TimePoint = statusbar::sm::TimePoint;
namespace sm_test = statusbar::sm::test;

//
// Supervisor State Machine Tests
//
namespace supervisor = statusbar::nanoavb::supervisor_sm;

TEST(nanoavb_supervisor_sm, initial_state)
{
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;

    // Initial state is Start
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Start);
}

TEST(nanoavb_supervisor_sm, uct_to_down)
{
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;
    bool init_called = false;
    ctx.callbacks.init_iface = [&](supervisor::Context&, TimePoint) { init_called = true; };

    // UCT transition to Down
    machine.handle_event(ctx, supervisor::Def::Event::UCT, TimePoint{});

    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Down);
    EXPECT_TRUE(init_called);
    EXPECT_EQ(machine.last_action, "init_iface");
}

TEST(nanoavb_supervisor_sm, link_up_to_init)
{
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;
    bool start_called = false;
    ctx.callbacks.init_iface = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.start_protocols = [&](supervisor::Context&, TimePoint) { start_called = true; };

    // Move to Down first
    machine.handle_event(ctx, supervisor::Def::Event::UCT, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Down);

    // LinkUp -> Init
    machine.handle_event(ctx, supervisor::Def::Event::LinkUp, TimePoint{});

    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Init);
    EXPECT_TRUE(start_called);
    EXPECT_EQ(machine.last_action, "start_protocols");
}

TEST(nanoavb_supervisor_sm, gptp_locked_to_ready)
{
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;
    bool ready_called = false;
    ctx.callbacks.init_iface = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.start_protocols = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.enter_ready = [&](supervisor::Context&, TimePoint) { ready_called = true; };

    // Down -> Init -> Ready (gPTP lock alone enables SRP+streaming; no VLAN gate)
    machine.handle_event(ctx, supervisor::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::LinkUp, TimePoint{});
    machine.last_action = "";
    machine.handle_event(ctx, supervisor::Def::Event::GptpLocked, TimePoint{});

    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Ready);
    EXPECT_TRUE(ready_called);
    EXPECT_EQ(machine.last_action, "enter_ready");  // the Init -> Ready action, not an entry hook
}

TEST(nanoavb_supervisor_sm, gptp_lost_then_relock_is_dynamic)
{
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;
    int ready_count = 0;
    int degrade_count = 0;
    int relock_count = 0;
    int stop_count = 0;
    ctx.callbacks.init_iface = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.start_protocols = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.enter_ready = [&](supervisor::Context&, TimePoint) { ++ready_count; };
    ctx.callbacks.report_degraded = [&](supervisor::Context&, TimePoint) { ++degrade_count; };
    ctx.callbacks.report_relocked = [&](supervisor::Context&, TimePoint) { ++relock_count; };
    ctx.callbacks.stop_all = [&](supervisor::Context&, TimePoint) { ++stop_count; };

    machine.handle_event(ctx, supervisor::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::LinkUp, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::GptpLocked, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Ready);
    EXPECT_EQ(ready_count, 1);
    stop_count = 0;  // the Down entry hook fired on the initial UCT

    // gPTP lost -> Degraded: reported only (Milan v1.3 Annex B.1, the streams hold over)
    machine.handle_event(ctx, supervisor::Def::Event::GptpLost, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Degraded);
    EXPECT_EQ(machine.last_action, "report_degraded");

    // gPTP re-locked -> Ready again, with no second bring-up
    machine.handle_event(ctx, supervisor::Def::Event::GptpLocked, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Ready);
    EXPECT_EQ(machine.last_action, "report_relocked");

    EXPECT_EQ(ready_count, 1);
    EXPECT_EQ(degrade_count, 1);
    EXPECT_EQ(relock_count, 1);
    EXPECT_EQ(stop_count, 0);
}

// Milan v1.3 5.6.3, Table 5.56: an interface leaves ADP on LINK_DOWN and SHUTDOWN alone. The gPTP-lock
// watchdog is neither: it is reported, each time it expires, and the interface waits in Init with its
// protocols running until gPTP locks.
TEST(nanoavb_supervisor_sm, timeout_in_init_is_reported_and_stops_nothing)
{
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;
    int timeouts_reported = 0;
    int stops = 0;
    int starts = 0;
    bool ready = false;
    ctx.callbacks.init_iface = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.start_protocols = [&](supervisor::Context&, TimePoint) { ++starts; };
    ctx.callbacks.enter_ready = [&](supervisor::Context&, TimePoint) { ready = true; };
    ctx.callbacks.timeout_gptp = [&](supervisor::Context&, TimePoint) { ++timeouts_reported; };
    ctx.callbacks.stop_all = [&](supervisor::Context&, TimePoint) { ++stops; };

    // Down -> Init
    machine.handle_event(ctx, supervisor::Def::Event::UCT, TimePoint{});
    stops = 0;  // the Down entry hook fires stop_all on the initial UCT
    machine.handle_event(ctx, supervisor::Def::Event::LinkUp, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Init);

    // The watchdog expires, twice: still in Init, nothing stopped, nothing started again.
    machine.handle_event(ctx, supervisor::Def::Event::Timeout, TimePoint{});
    EXPECT_EQ(machine.last_action, "timeout_gptp");
    machine.handle_event(ctx, supervisor::Def::Event::Timeout, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Init);
    EXPECT_EQ(timeouts_reported, 2);
    EXPECT_EQ(stops, 0);
    EXPECT_EQ(starts, 1);

    // gPTP locks late: Ready, as from any Init.
    machine.handle_event(ctx, supervisor::Def::Event::GptpLocked, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Ready);
    EXPECT_TRUE(ready);

    // The watchdog is of Init alone: in Ready it is nothing.
    machine.handle_event(ctx, supervisor::Def::Event::Timeout, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Ready);
    EXPECT_EQ(timeouts_reported, 2);
}

TEST(nanoavb_supervisor_sm, link_down_from_any_state_to_down)
{
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;
    int stop_count = 0;
    ctx.callbacks.init_iface = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.start_protocols = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.enter_ready = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.stop_all = [&](supervisor::Context&, TimePoint) { ++stop_count; };

    // Get to Ready (gPTP lock alone)
    machine.handle_event(ctx, supervisor::Def::Event::UCT, TimePoint{});
    stop_count = 0;  // the Down entry hook fires stop_all on the initial UCT
    machine.handle_event(ctx, supervisor::Def::Event::LinkUp, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::GptpLocked, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Ready);

    // LinkDown from Ready -> Down
    machine.handle_event(ctx, supervisor::Def::Event::LinkDown, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Down);
    EXPECT_EQ(stop_count, 1);
}

TEST(nanoavb_supervisor_sm, null_callbacks_no_crash)
{
    // All callbacks left as empty std::function — must not throw bad_function_call
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;

    // UCT -> Down (calls init_iface with null callback)
    machine.handle_event(ctx, supervisor::Def::Event::UCT, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Down);

    // LinkUp -> Init (calls start_protocols with null callback)
    machine.handle_event(ctx, supervisor::Def::Event::LinkUp, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Init);

    // Timeout in Init stays in Init (calls timeout_gptp with null callback)
    machine.handle_event(ctx, supervisor::Def::Event::Timeout, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Init);
}

TEST(nanoavb_supervisor_sm, gptp_lost_null_callbacks)
{
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;

    // Only set the callbacks needed to reach Ready; leave report_degraded and report_relocked null.
    ctx.callbacks.init_iface = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.start_protocols = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.enter_ready = [](supervisor::Context&, TimePoint) {};

    machine.handle_event(ctx, supervisor::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::LinkUp, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::GptpLocked, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Ready);

    // GptpLost in Ready -> Degraded (calls report_degraded, which is null — must not crash)
    machine.handle_event(ctx, supervisor::Def::Event::GptpLost, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Degraded);

    // GptpLocked in Degraded -> Ready (calls report_relocked, also null)
    machine.handle_event(ctx, supervisor::Def::Event::GptpLocked, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Ready);
}

//
// ACMP Listener State Machine Tests
//
namespace acmp_listener = statusbar::nanoavb::acmp_listener_sm;

TEST(nanoavb_acmp_listener_sm, link_down_while_disconnecting)
{
    // Regression test for issue 57d859f: Disconnecting state has no LinkDown
    // handler, causing the SM to get stuck if link goes down while waiting
    // for DisconnectOk.
    sm_test::Observed<acmp_listener::Def, acmp_listener::table> machine;
    acmp_listener::Context ctx;
    ctx.callbacks.init = [](acmp_listener::Context&, TimePoint) {};
    ctx.callbacks.send_connect_tx = [](acmp_listener::Context&, TimePoint) {};
    ctx.callbacks.mark_connected = [](acmp_listener::Context&, TimePoint) {};
    ctx.callbacks.send_disconnect_tx = [](acmp_listener::Context&, TimePoint) {};
    ctx.callbacks.mark_disconnected = [](acmp_listener::Context&, TimePoint) {};
    ctx.callbacks.mark_failed = [](acmp_listener::Context&, TimePoint) {};

    // Get to Connected state
    machine.handle_event(ctx, acmp_listener::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, acmp_listener::Def::Event::ConnectReq, TimePoint{});
    machine.handle_event(ctx, acmp_listener::Def::Event::ConnectOk, TimePoint{});
    EXPECT_EQ(machine.current_state(), acmp_listener::Def::State::Connected);

    // Disconnect request -> Disconnecting
    machine.handle_event(ctx, acmp_listener::Def::Event::DisconnectReq, TimePoint{});
    EXPECT_EQ(machine.current_state(), acmp_listener::Def::State::Disconnecting);

    // LinkDown while Disconnecting -> should go to Idle, not stay stuck
    machine.handle_event(ctx, acmp_listener::Def::Event::LinkDown, TimePoint{});
    EXPECT_EQ(machine.current_state(), acmp_listener::Def::State::Idle);
}

//
// MVRP State Machine Tests
//
namespace mvrp = statusbar::nanoavb::mvrp_sm;

TEST(nanoavb_mvrp_sm, initial_state)
{
    sm_test::Observed<mvrp::Def, mvrp::table> machine;
    mvrp::Context ctx;

    EXPECT_EQ(machine.current_state(), mvrp::Def::State::Start);
}

TEST(nanoavb_mvrp_sm, uct_to_not_joined)
{
    sm_test::Observed<mvrp::Def, mvrp::table> machine;
    mvrp::Context ctx;
    bool init_called = false;
    ctx.callbacks.init = [&](mvrp::Context&, TimePoint) { init_called = true; };

    machine.handle_event(ctx, mvrp::Def::Event::UCT, TimePoint{});

    EXPECT_EQ(machine.current_state(), mvrp::Def::State::NotJoined);
    EXPECT_TRUE(init_called);
    EXPECT_FALSE(ctx.joined);
    EXPECT_EQ(machine.last_action, "init");
}

TEST(nanoavb_mvrp_sm, acquire_to_joining)
{
    sm_test::Observed<mvrp::Def, mvrp::table> machine;
    mvrp::Context ctx;
    bool join_called = false;
    ctx.callbacks.init = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.send_join = [&](mvrp::Context&, TimePoint) { join_called = true; };

    machine.handle_event(ctx, mvrp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, mvrp::Def::Event::Acquire, TimePoint{});

    EXPECT_EQ(machine.current_state(), mvrp::Def::State::Joining);
    EXPECT_TRUE(join_called);
    EXPECT_EQ(machine.last_action, "send_join");
}

TEST(nanoavb_mvrp_sm, join_ok_to_joined)
{
    sm_test::Observed<mvrp::Def, mvrp::table> machine;
    mvrp::Context ctx;
    bool mark_joined_called = false;
    ctx.callbacks.init = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.send_join = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.mark_joined = [&](mvrp::Context&, TimePoint) { mark_joined_called = true; };

    machine.handle_event(ctx, mvrp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, mvrp::Def::Event::Acquire, TimePoint{});
    machine.handle_event(ctx, mvrp::Def::Event::JoinOk, TimePoint{});

    EXPECT_EQ(machine.current_state(), mvrp::Def::State::Joined);
    EXPECT_TRUE(mark_joined_called);
    EXPECT_TRUE(ctx.joined);
    EXPECT_EQ(machine.last_action, "mark_joined");
}

TEST(nanoavb_mvrp_sm, join_fail_to_error)
{
    sm_test::Observed<mvrp::Def, mvrp::table> machine;
    mvrp::Context ctx;
    bool mark_error_called = false;
    ctx.callbacks.init = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.send_join = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.mark_error = [&](mvrp::Context&, TimePoint) { mark_error_called = true; };

    machine.handle_event(ctx, mvrp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, mvrp::Def::Event::Acquire, TimePoint{});
    machine.last_action = "";
    machine.handle_event(ctx, mvrp::Def::Event::JoinFail, TimePoint{});

    EXPECT_EQ(machine.current_state(), mvrp::Def::State::Error);
    EXPECT_TRUE(mark_error_called);
    EXPECT_FALSE(ctx.joined);
    EXPECT_EQ(machine.last_action, "");  // mark_error moved to the Error entry hook
}

TEST(nanoavb_mvrp_sm, leave_fail_to_error)
{
    sm_test::Observed<mvrp::Def, mvrp::table> machine;
    mvrp::Context ctx;
    bool mark_error_called = false;
    ctx.callbacks.init = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.send_join = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.mark_joined = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.send_leave = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.mark_error = [&](mvrp::Context&, TimePoint) { mark_error_called = true; };

    // NotJoined -> Joining -> Joined -> Leaving -> Error
    machine.handle_event(ctx, mvrp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, mvrp::Def::Event::Acquire, TimePoint{});
    machine.handle_event(ctx, mvrp::Def::Event::JoinOk, TimePoint{});
    machine.handle_event(ctx, mvrp::Def::Event::ReleaseLast, TimePoint{});
    EXPECT_EQ(machine.current_state(), mvrp::Def::State::Leaving);

    machine.last_action = "";
    machine.handle_event(ctx, mvrp::Def::Event::LeaveFail, TimePoint{});

    EXPECT_EQ(machine.current_state(), mvrp::Def::State::Error);
    EXPECT_TRUE(mark_error_called);
    EXPECT_FALSE(ctx.joined);
    EXPECT_EQ(machine.last_action, "");  // mark_error moved to the Error entry hook
}

TEST(nanoavb_mvrp_sm, reset_from_error_to_not_joined)
{
    sm_test::Observed<mvrp::Def, mvrp::table> machine;
    mvrp::Context ctx;
    bool reset_called = false;
    ctx.callbacks.init = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.send_join = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.mark_error = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.reset = [&](mvrp::Context&, TimePoint) { reset_called = true; };

    // NotJoined -> Joining -> Error
    machine.handle_event(ctx, mvrp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, mvrp::Def::Event::Acquire, TimePoint{});
    machine.handle_event(ctx, mvrp::Def::Event::JoinFail, TimePoint{});
    EXPECT_EQ(machine.current_state(), mvrp::Def::State::Error);

    // Error -> NotJoined via Reset
    machine.handle_event(ctx, mvrp::Def::Event::Reset, TimePoint{});

    EXPECT_EQ(machine.current_state(), mvrp::Def::State::NotJoined);
    EXPECT_TRUE(reset_called);
    EXPECT_FALSE(ctx.joined);
    EXPECT_EQ(ctx.refcount, 0U);
    EXPECT_EQ(machine.last_action, "reset");
}

TEST(nanoavb_mvrp_sm, full_join_leave_cycle)
{
    sm_test::Observed<mvrp::Def, mvrp::table> machine;
    mvrp::Context ctx;
    ctx.callbacks.init = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.send_join = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.mark_joined = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.send_leave = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.mark_left = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.mark_error = [](mvrp::Context&, TimePoint) {};
    ctx.callbacks.reset = [](mvrp::Context&, TimePoint) {};

    // Full cycle: Start -> NotJoined -> Joining -> Joined -> Leaving -> NotJoined
    machine.handle_event(ctx, mvrp::Def::Event::UCT, TimePoint{});
    EXPECT_EQ(machine.current_state(), mvrp::Def::State::NotJoined);
    EXPECT_FALSE(ctx.joined);

    machine.handle_event(ctx, mvrp::Def::Event::Acquire, TimePoint{});
    EXPECT_EQ(machine.current_state(), mvrp::Def::State::Joining);

    machine.handle_event(ctx, mvrp::Def::Event::JoinOk, TimePoint{});
    EXPECT_EQ(machine.current_state(), mvrp::Def::State::Joined);
    EXPECT_TRUE(ctx.joined);

    machine.handle_event(ctx, mvrp::Def::Event::ReleaseLast, TimePoint{});
    EXPECT_EQ(machine.current_state(), mvrp::Def::State::Leaving);

    machine.handle_event(ctx, mvrp::Def::Event::LeaveOk, TimePoint{});
    EXPECT_EQ(machine.current_state(), mvrp::Def::State::NotJoined);
    EXPECT_FALSE(ctx.joined);
}

// ===========================================================================
// Supervisor SM — report_degraded / report_relocked direct tests
// ===========================================================================

TEST(nanoavb_supervisor_degrade, report_degraded_invokes_callback)
{
    supervisor::Context ctx;
    bool called = false;
    ctx.callbacks.report_degraded = [&](supervisor::Context&, TimePoint) { called = true; };
    statusbar::nanoavb::supervisor_sm::report_degraded(ctx, TimePoint{});
    EXPECT_TRUE(called);
}

TEST(nanoavb_supervisor_degrade, report_relocked_invokes_callback)
{
    supervisor::Context ctx;
    bool called = false;
    ctx.callbacks.report_relocked = [&](supervisor::Context&, TimePoint) { called = true; };
    statusbar::nanoavb::supervisor_sm::report_relocked(ctx, TimePoint{});
    EXPECT_TRUE(called);
}

TEST(nanoavb_supervisor_degrade, null_callback_no_crash)
{
    supervisor::Context ctx;
    // No callback installed: the action must guard against the empty callback
    // and return without crashing.
    statusbar::nanoavb::supervisor_sm::report_degraded(ctx, TimePoint{});
    statusbar::nanoavb::supervisor_sm::report_relocked(ctx, TimePoint{});
}

TEST(nanoavb_supervisor_degrade, gptp_lost_ready_triggers_degrade)
{
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;
    bool called = false;
    ctx.callbacks.init_iface = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.start_protocols = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.enter_ready = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.report_degraded = [&](supervisor::Context&, TimePoint) { called = true; };

    machine.handle_event(ctx, supervisor::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::LinkUp, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::GptpLocked, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::GptpLost, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Degraded);
    EXPECT_TRUE(called);
}

TEST(nanoavb_supervisor_degrade, degraded_recovers_on_gptp_lock)
{
    sm_test::Observed<supervisor::Def, supervisor::table> machine;
    supervisor::Context ctx;
    ctx.callbacks.init_iface = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.start_protocols = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.enter_ready = [](supervisor::Context&, TimePoint) {};
    ctx.callbacks.report_degraded = [](supervisor::Context&, TimePoint) {};

    machine.handle_event(ctx, supervisor::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::LinkUp, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::GptpLocked, TimePoint{});
    machine.handle_event(ctx, supervisor::Def::Event::GptpLost, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Degraded);

    // gPTP re-locks: straight back to Ready (no VLAN gate).
    machine.handle_event(ctx, supervisor::Def::Event::GptpLocked, TimePoint{});
    EXPECT_EQ(machine.current_state(), supervisor::Def::State::Ready);
}

//
// Test Runner
//
int statusbar_nanoavb_nanoavb_sm_test(int argc, char** argv)
{
    (void)argc;
    (void)argv;
    int result = 0;
    result |= ::statusbar::test::TestRegister::run_section("nanoavb_sm_test");
    return result;
}