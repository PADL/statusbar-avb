// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/nanoavb/nanoavb_gptp_sm.hpp"

#include "statusbar/gptp/gptp_messages.hpp"
#include "statusbar/nanoavb/nanoavb_components.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/sm/sm_test_support.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <string>
#include <vector>

using TimePoint = statusbar::sm::TimePoint;
namespace sm_test = statusbar::sm::test;

namespace gptp = statusbar::nanoavb::gptp_sm;

// Helper: create a Context with no-op callbacks (avoids bad_function_call)
static auto make_ctx() -> gptp::Context
{
    gptp::Context ctx;
    ctx.callbacks.init = [](gptp::Context&, TimePoint) {};
    ctx.callbacks.start_servo = [](gptp::Context&, TimePoint) {};
    ctx.callbacks.report_locked = [](gptp::Context&, TimePoint) {};
    ctx.callbacks.report_unlocked = [](gptp::Context&, TimePoint) {};
    return ctx;
}

//
// Construction and initial state
//

TEST(nanoavb_gptp_sm, initial_state)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Start);
}

//
// UCT transition: Start -> Unlocked
//

TEST(nanoavb_gptp_sm, uct_to_unlocked)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();
    bool init_called = false;
    ctx.callbacks.init = [&](gptp::Context&, TimePoint) { init_called = true; };

    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});

    EXPECT_EQ(machine.current_state(), gptp::Def::State::Unlocked);
    EXPECT_TRUE(init_called);
    EXPECT_EQ(machine.last_action, "init");
}

//
// Unlocked -> Acquiring on AsCapableUp
//

TEST(nanoavb_gptp_sm, as_capable_up_to_acquiring)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();
    bool servo_called = false;
    ctx.callbacks.start_servo = [&](gptp::Context&, TimePoint) { servo_called = true; };

    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Unlocked);

    machine.last_action = "";
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});

    EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);
    EXPECT_TRUE(servo_called);
    EXPECT_EQ(machine.last_action, "");  // start_servo moved to the Acquiring entry hook
    EXPECT_FALSE(ctx.time_locked);
}

//
// Acquiring -> Locked on LockedStable
//

TEST(nanoavb_gptp_sm, locked_stable_to_locked)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();
    bool locked_called = false;
    ctx.callbacks.report_locked = [&](gptp::Context&, TimePoint) { locked_called = true; };

    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);

    machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});

    EXPECT_EQ(machine.current_state(), gptp::Def::State::Locked);
    EXPECT_TRUE(locked_called);
    EXPECT_EQ(machine.last_action, "report_locked");
    EXPECT_TRUE(ctx.time_locked);
}

//
// Acquiring -> Unlocked on AsCapableDown
//

TEST(nanoavb_gptp_sm, as_capable_down_from_acquiring)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();
    bool unlocked_called = false;
    ctx.callbacks.report_unlocked = [&](gptp::Context&, TimePoint) { unlocked_called = true; };

    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);

    machine.handle_event(ctx, gptp::Def::Event::AsCapableDown, TimePoint{});

    EXPECT_EQ(machine.current_state(), gptp::Def::State::Unlocked);
    EXPECT_TRUE(unlocked_called);
    EXPECT_EQ(machine.last_action, "report_unlocked");
    EXPECT_FALSE(ctx.time_locked);
}

//
// Locked -> Unlocked on AsCapableDown
//

TEST(nanoavb_gptp_sm, as_capable_down_from_locked)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();
    bool unlocked_called = false;
    ctx.callbacks.report_unlocked = [&](gptp::Context&, TimePoint) { unlocked_called = true; };

    // Start -> Unlocked -> Acquiring -> Locked
    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Locked);
    EXPECT_TRUE(ctx.time_locked);

    machine.handle_event(ctx, gptp::Def::Event::AsCapableDown, TimePoint{});

    EXPECT_EQ(machine.current_state(), gptp::Def::State::Unlocked);
    EXPECT_TRUE(unlocked_called);
    EXPECT_EQ(machine.last_action, "report_unlocked");
    EXPECT_FALSE(ctx.time_locked);
}

//
// Locked -> Acquiring on LockLost
//

TEST(nanoavb_gptp_sm, lock_lost_to_acquiring)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();
    int servo_count = 0;
    int unlocked_count = 0;
    ctx.callbacks.start_servo = [&](gptp::Context&, TimePoint) { ++servo_count; };
    ctx.callbacks.report_unlocked = [&](gptp::Context&, TimePoint) { ++unlocked_count; };

    // Start -> Unlocked -> Acquiring -> Locked
    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    EXPECT_EQ(servo_count, 1);
    machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Locked);
    EXPECT_EQ(unlocked_count, 0);

    machine.last_action = "";
    machine.handle_event(ctx, gptp::Def::Event::LockLost, TimePoint{});

    // The loss is reported (the supervisor's GptpLost), then the servo restarts.
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);
    EXPECT_EQ(unlocked_count, 1);
    EXPECT_EQ(servo_count, 2);
    EXPECT_EQ(machine.last_action, "report_unlocked");  // start_servo is the Acquiring entry hook
    EXPECT_FALSE(ctx.time_locked);
}

//
// Full lifecycle: lock, lose, reacquire, link down
//

TEST(nanoavb_gptp_sm, full_lock_cycle)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();

    // Start -> Unlocked (UCT)
    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Unlocked);

    // Unlocked -> Acquiring
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);
    EXPECT_FALSE(ctx.time_locked);

    // Acquiring -> Locked
    machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Locked);
    EXPECT_TRUE(ctx.time_locked);

    // Locked -> Acquiring (LockLost)
    machine.handle_event(ctx, gptp::Def::Event::LockLost, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);
    EXPECT_FALSE(ctx.time_locked);

    // Acquiring -> Locked again
    machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Locked);
    EXPECT_TRUE(ctx.time_locked);

    // Locked -> Unlocked (AsCapableDown)
    machine.handle_event(ctx, gptp::Def::Event::AsCapableDown, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Unlocked);
    EXPECT_FALSE(ctx.time_locked);
}

//
// Unexpected events: no transition, state unchanged
//

TEST(nanoavb_gptp_sm, unexpected_event_in_unlocked)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();

    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Unlocked);
    machine.last_action = "";

    // LockedStable is not valid in Unlocked
    machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Unlocked);
    EXPECT_EQ(machine.last_action, "");

    // LockLost is not valid in Unlocked
    machine.handle_event(ctx, gptp::Def::Event::LockLost, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Unlocked);
    EXPECT_EQ(machine.last_action, "");

    // AsCapableDown is not valid in Unlocked
    machine.handle_event(ctx, gptp::Def::Event::AsCapableDown, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Unlocked);
    EXPECT_EQ(machine.last_action, "");
}

TEST(nanoavb_gptp_sm, unexpected_event_in_acquiring)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();

    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);
    machine.last_action = "";

    // AsCapableUp is not valid in Acquiring (already acquiring)
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);
    EXPECT_EQ(machine.last_action, "");

    // LockLost is not valid in Acquiring
    machine.handle_event(ctx, gptp::Def::Event::LockLost, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);
    EXPECT_EQ(machine.last_action, "");
}

TEST(nanoavb_gptp_sm, unexpected_event_in_locked)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();

    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Locked);
    machine.last_action = "";

    // AsCapableUp is not valid in Locked
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Locked);
    EXPECT_EQ(machine.last_action, "");

    // LockedStable is not valid in Locked (already locked)
    machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Locked);
    EXPECT_EQ(machine.last_action, "");
}

//
// Repeated events: re-acquiring after multiple lock losses
//

TEST(nanoavb_gptp_sm, repeated_lock_lost)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();
    int servo_count = 0;
    ctx.callbacks.start_servo = [&](gptp::Context&, TimePoint) { ++servo_count; };

    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    EXPECT_EQ(servo_count, 1);

    // Lock and lose multiple times
    for (int i = 0; i < 3; ++i) {
        machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});
        EXPECT_EQ(machine.current_state(), gptp::Def::State::Locked);
        EXPECT_TRUE(ctx.time_locked);

        machine.handle_event(ctx, gptp::Def::Event::LockLost, TimePoint{});
        EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);
        EXPECT_FALSE(ctx.time_locked);
    }

    // start_servo called once for initial + 3 more for lock losses
    EXPECT_EQ(servo_count, 4);
}

//
// Transition table well-formedness
//

TEST(nanoavb_gptp_sm, table_state_count)
{
    // Verify expected number of states and events
    EXPECT_EQ(gptp::Machine::num_states, 4U);
    EXPECT_EQ(gptp::Machine::num_events, 5U);
}

TEST(nanoavb_gptp_sm, table_has_uct)
{
    EXPECT_TRUE(gptp::Machine::has_uct_event);
}

TEST(nanoavb_gptp_sm, table_start_has_uct_transition)
{
    auto const& t = gptp::table.get(gptp::Def::State::Start, gptp::Def::Event::UCT);
    EXPECT_TRUE(t.is_valid());
    EXPECT_EQ(t.next_state, gptp::Def::State::Unlocked);
}

TEST(nanoavb_gptp_sm, table_all_transitions_valid)
{
    // Verify that each defined transition has a valid action and target state
    using S = gptp::Def::State;
    using E = gptp::Def::Event;

    // Start: only UCT defined
    EXPECT_TRUE(gptp::table.get(S::Start, E::UCT).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Start, E::AsCapableUp).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Start, E::AsCapableDown).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Start, E::LockedStable).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Start, E::LockLost).is_valid());

    // Unlocked: only AsCapableUp
    EXPECT_FALSE(gptp::table.get(S::Unlocked, E::UCT).is_valid());
    EXPECT_TRUE(gptp::table.get(S::Unlocked, E::AsCapableUp).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Unlocked, E::AsCapableDown).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Unlocked, E::LockedStable).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Unlocked, E::LockLost).is_valid());

    // Acquiring: LockedStable and AsCapableDown
    EXPECT_FALSE(gptp::table.get(S::Acquiring, E::UCT).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Acquiring, E::AsCapableUp).is_valid());
    EXPECT_TRUE(gptp::table.get(S::Acquiring, E::AsCapableDown).is_valid());
    EXPECT_TRUE(gptp::table.get(S::Acquiring, E::LockedStable).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Acquiring, E::LockLost).is_valid());

    // Locked: AsCapableDown and LockLost
    EXPECT_FALSE(gptp::table.get(S::Locked, E::UCT).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Locked, E::AsCapableUp).is_valid());
    EXPECT_TRUE(gptp::table.get(S::Locked, E::AsCapableDown).is_valid());
    EXPECT_FALSE(gptp::table.get(S::Locked, E::LockedStable).is_valid());
    EXPECT_TRUE(gptp::table.get(S::Locked, E::LockLost).is_valid());
}

//
// Reset functionality
//

TEST(nanoavb_gptp_sm, reset_returns_to_start)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();

    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Acquiring);

    machine.reset();
    EXPECT_EQ(machine.current_state(), gptp::Def::State::Start);
}

//
// Context state tracking
//

TEST(nanoavb_gptp_sm, context_time_locked_tracks_state)
{
    sm_test::Observed<gptp::Def, gptp::table> machine;
    auto ctx = make_ctx();

    EXPECT_FALSE(ctx.time_locked);

    machine.handle_event(ctx, gptp::Def::Event::UCT, TimePoint{});
    EXPECT_FALSE(ctx.time_locked);

    machine.handle_event(ctx, gptp::Def::Event::AsCapableUp, TimePoint{});
    EXPECT_FALSE(ctx.time_locked);

    machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});
    EXPECT_TRUE(ctx.time_locked);

    machine.handle_event(ctx, gptp::Def::Event::LockLost, TimePoint{});
    EXPECT_FALSE(ctx.time_locked);

    machine.handle_event(ctx, gptp::Def::Event::LockedStable, TimePoint{});
    EXPECT_TRUE(ctx.time_locked);

    machine.handle_event(ctx, gptp::Def::Event::AsCapableDown, TimePoint{});
    EXPECT_FALSE(ctx.time_locked);
}

//
// Test Runner
//

// The Announce's PATH_TRACE TLV (IEEE 802.1AS-2020 10.6.3.3) is the AS path
// GET_AS_PATH reports (Milan v1.2 Section 5.4.2.24); its changes, and its
// clearing when the grandmaster is lost, are reported once each.
TEST(nanoavb_gptp_announce, path_trace_from_the_tlv)
{
    using statusbar::ieee::Eui64;
    ::statusbar::gptp::AnnounceMessage announce{};
    announce.init();
    announce.grandmaster_identity = ::statusbar::gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL};
    announce.header.log_message_interval = 0;
    // The Announce, a PATH_TRACE TLV of two identities, and messageLength over both.
    std::array<uint8_t, ::statusbar::gptp::AnnounceMessage::LENGTH + 4 + 16> frame{};
    announce.header.message_length = static_cast<uint16_t>(frame.size());
    statusbar::span_store(std::span{frame}.first(::statusbar::gptp::AnnounceMessage::LENGTH), announce);
    auto tlv = std::span{frame}.subspan(::statusbar::gptp::AnnounceMessage::LENGTH);
    tlv[0] = 0x00;
    tlv[1] = 0x08;  // PATH_TRACE
    tlv[2] = 0x00;
    tlv[3] = 16;
    std::array<uint8_t, 8> const gm{0x00, 0x11, 0x22, 0xFF, 0xFE, 0x33, 0x44, 0x55};
    std::array<uint8_t, 8> const bridge{0x00, 0x1B, 0x21, 0xFF, 0xFE, 0x00, 0x00, 0x02};
    std::copy(gm.begin(), gm.end(), tlv.begin() + 4);
    std::copy(bridge.begin(), bridge.end(), tlv.begin() + 12);

    auto const path = statusbar::nanoavb::parse_announce_path_trace(frame);
    EXPECT_EQ(path.size(), size_t{2});
    EXPECT_EQ(path[0].to_uint64(), 0x0011'22FF'FE33'4455ULL);
    EXPECT_EQ(path[1].to_uint64(), 0x001B'21FF'FE00'0002ULL);
    // A TLV that runs past messageLength is not read.
    std::array<uint8_t, frame.size()> cut = frame;
    cut[2] = 0;
    cut[3] = static_cast<uint8_t>(::statusbar::gptp::AnnounceMessage::LENGTH + 4 + 8);
    EXPECT_TRUE(statusbar::nanoavb::parse_announce_path_trace(cut).empty());

    int changes = 0;
    statusbar::nanoavb::GptpAnnounceHandler handler{"nanoavb-announce-test0"};
    handler.set_on_path_trace_changed([&](int64_t) { ++changes; });
    constexpr int64_t t0 = 100'000'000'000;
    handler.observe_announce(t0, announce, path);
    EXPECT_EQ(changes, 1);
    EXPECT_EQ(handler.path_trace().size(), size_t{2});
    handler.observe_announce(t0 + 1'000'000'000, announce, path);  // the same path
    EXPECT_EQ(changes, 1);
    // Without the TLV: the grandmaster alone.
    handler.observe_announce(t0 + 2'000'000'000, announce);
    EXPECT_EQ(changes, 2);
    EXPECT_EQ(handler.path_trace().size(), size_t{1});
    EXPECT_EQ(handler.path_trace()[0].to_uint64(), 0x0011'22FF'FE33'4455ULL);
    // Lost: empty.
    handler.tick(t0 + 10'000'000'000);
    EXPECT_FALSE(handler.has_grandmaster());
    EXPECT_TRUE(handler.path_trace().empty());
    EXPECT_EQ(changes, 3);
}

// The Announce handler as a gPTP state source: its state is the grandmaster, domain and path the Announces
// name, and its observer is told each change once, with the state before it; a repeat tells nothing.
TEST(nanoavb_gptp_announce, the_announces_give_the_gptp_state_and_tell_each_change)
{
    ::statusbar::gptp::AnnounceMessage announce{};
    announce.init();
    announce.header.domain_number = 3;
    announce.header.log_message_interval = 0;
    announce.grandmaster_identity = ::statusbar::gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL};
    statusbar::nanoavb::GptpAnnounceHandler handler{"nanoavb-announce-test2"};
    std::vector<statusbar::nanoavb::GptpState> befores;
    handler.set_on_gptp_state_changed([&](int64_t, statusbar::nanoavb::GptpState const& before) { befores.push_back(before); });
    constexpr int64_t t0 = 100'000'000'000;

    handler.observe_announce(t0, announce);
    EXPECT_EQ(befores.size(), size_t{1});
    EXPECT_FALSE(befores[0].grandmaster.is_set());
    auto const state = handler.gptp_state();
    EXPECT_EQ(state.grandmaster.to_uint64(), 0x0011'22FF'FE33'4455ULL);
    EXPECT_EQ(state.domain_number, 3);
    EXPECT_EQ(state.path_trace.size(), size_t{1});
    EXPECT_FALSE(state.own_grandmaster);

    handler.observe_announce(t0 + 1'000'000'000, announce);  // the same: nothing to tell
    EXPECT_EQ(befores.size(), size_t{1});
    handler.tick(t0 + 10'000'000'000);  // lost
    EXPECT_EQ(befores.size(), size_t{2});
    EXPECT_TRUE(befores[1] == state);
    EXPECT_FALSE(handler.gptp_state().grandmaster.is_set());
    EXPECT_TRUE(handler.gptp_state().path_trace.empty());
}

// The raw socket receives the host gPTP instance's own Announces too. Alone they count: the host is the
// grandmaster. While a better grandmaster is in force they are ignored (IEEE 802.1AS-2020 Clauses
// 10.3.11.2.1 (a), 10.3.5) and change neither the state nor the path; once that one times out they count again.
TEST(nanoavb_gptp_announce, an_own_announce_is_ignored_while_a_better_grandmaster_is_in_force)
{
    using ::statusbar::gptp::AnnounceMessage;
    using ::statusbar::gptp::ClockIdentity;
    constexpr uint64_t OWN = 0x0200'00FF'FE00'00C1ULL;
    constexpr uint64_t OTHER = 0x0011'22FF'FE33'4455ULL;
    AnnounceMessage own{};
    own.init();
    own.header.log_message_interval = 0;
    own.header.source_port_identity = ::statusbar::gptp::SourcePortIdentity{ClockIdentity{OWN}, 1};
    own.grandmaster_identity = ClockIdentity{OWN};
    own.grandmaster_priority1 = 128;
    AnnounceMessage other = own;
    other.header.source_port_identity = ::statusbar::gptp::SourcePortIdentity{ClockIdentity{OTHER}, 1};
    other.grandmaster_identity = ClockIdentity{OTHER};
    other.grandmaster_priority1 = 100;  // better than the host's

    statusbar::nanoavb::GptpAnnounceHandler handler{"nanoavb-announce-test3"};
    handler.set_own_clock_identity(ClockIdentity{OWN});
    int changes = 0;
    int path_changes = 0;
    handler.set_on_gptp_state_changed([&](int64_t, statusbar::nanoavb::GptpState const&) { ++changes; });
    handler.set_on_path_trace_changed([&](int64_t) { ++path_changes; });
    constexpr int64_t t0 = 100'000'000'000;
    handler.observe_announce(t0, own);
    EXPECT_EQ(handler.grandmaster_identity().to_uint64(), OWN);  // alone: the host is the grandmaster

    handler.observe_announce(t0 + 500'000'000, other);
    EXPECT_EQ(handler.grandmaster_identity().to_uint64(), OTHER);
    EXPECT_EQ(changes, 2);
    EXPECT_EQ(path_changes, 2);
    for (int64_t n = 1; n <= 4; ++n) {
        handler.observe_announce(t0 + 500'000'000 + (n * 250'000'000), n % 2 == 1 ? own : other);
    }
    EXPECT_EQ(changes, 2);
    EXPECT_EQ(path_changes, 2);
    EXPECT_EQ(handler.path_trace()[0].to_uint64(), OTHER);
    EXPECT_EQ(handler.last_announce()->grandmaster_identity.to_uint64(), OTHER);

    handler.tick(t0 + 10'000'000'000);  // the other grandmaster's Announces stopped
    handler.observe_announce(t0 + 10'500'000'000, own);
    EXPECT_EQ(handler.grandmaster_identity().to_uint64(), OWN);
}

// A supplied gPTP state tells its observer each change once, with the state before it; the same state again
// tells nothing.
TEST(nanoavb_gptp_state, a_supplied_state_tells_each_change_once)
{
    statusbar::nanoavb::SuppliedGptpState supplied;
    std::vector<statusbar::nanoavb::GptpState> befores;
    supplied.set_on_gptp_state_changed([&](int64_t, statusbar::nanoavb::GptpState const& before) { befores.push_back(before); });
    statusbar::nanoavb::GptpState named{
        .grandmaster = ::statusbar::gptp::ClockIdentity{0x0011'22FF'FE33'4455ULL}, .domain_number = 0};
    named.path_trace.push_back(statusbar::ieee::Eui64{}.from_uint64(0x0011'22FF'FE33'4455ULL));
    supplied.supply(1, named);
    supplied.supply(2, named);
    EXPECT_EQ(befores.size(), size_t{1});
    EXPECT_TRUE(supplied.gptp_state() == named);
    auto longer = named;
    longer.path_trace.push_back(statusbar::ieee::Eui64{}.from_uint64(0x001B'21FF'FE00'0002ULL));
    supplied.supply(3, longer);
    EXPECT_EQ(befores.size(), size_t{2});
    EXPECT_TRUE(befores[1] == named);
    supplied.supply(4, {});
    EXPECT_EQ(befores.size(), size_t{3});
    EXPECT_FALSE(supplied.gptp_state().grandmaster.is_set());
}

// At a Link Up a bridge may still pass on a stale grandmaster's Announce, worse than the host's own. The host's own
// Announce that follows wins at once (IEEE 802.1AS-2020 Clause 10.3.5), and the stale one's next does not win it back.
TEST(nanoavb_gptp_announce, an_own_announce_wins_at_once_over_a_worse_grandmaster)
{
    using ::statusbar::gptp::AnnounceMessage;
    using ::statusbar::gptp::ClockIdentity;
    constexpr uint64_t OWN = 0x0200'00FF'FE00'00C1ULL;
    constexpr uint64_t STALE = 0x0011'22FF'FE33'4455ULL;
    AnnounceMessage own{};
    own.init();
    own.header.log_message_interval = 0;
    own.header.source_port_identity = ::statusbar::gptp::SourcePortIdentity{ClockIdentity{OWN}, 1};
    own.grandmaster_identity = ClockIdentity{OWN};
    own.grandmaster_priority1 = 128;
    AnnounceMessage stale = own;
    stale.header.source_port_identity = ::statusbar::gptp::SourcePortIdentity{ClockIdentity{0x001B'21FF'FE00'0002ULL}, 3};
    stale.grandmaster_identity = ClockIdentity{STALE};
    stale.grandmaster_priority1 = 248;  // a Milan end station's: worse than the host's

    statusbar::nanoavb::GptpAnnounceHandler handler{"nanoavb-announce-test4"};
    handler.set_own_clock_identity(ClockIdentity{OWN});
    constexpr int64_t t0 = 100'000'000'000;
    handler.observe_announce(t0, stale);
    EXPECT_EQ(handler.grandmaster_identity().to_uint64(), STALE);
    handler.observe_announce(t0 + 125'000'000, own);
    EXPECT_EQ(handler.grandmaster_identity().to_uint64(), OWN);
    EXPECT_TRUE(handler.gptp_state().own_grandmaster);
    EXPECT_EQ(handler.path_trace()[0].to_uint64(), OWN);
    handler.observe_announce(t0 + 250'000'000, stale);
    EXPECT_EQ(handler.grandmaster_identity().to_uint64(), OWN);
    EXPECT_EQ(handler.path_trace()[0].to_uint64(), OWN);
}

// A relaying host's own Announces name the grandmaster it follows. When that one fails over to a worse one, the
// host's Announces naming the new one are its choice, not a contender: they are followed with no loss in between
// (IEEE 802.1AS-2020 Clause 10.3.5 ranks a contender only against this system's own clock).
TEST(nanoavb_gptp_announce, an_own_announce_relaying_a_worse_grandmaster_is_followed)
{
    using ::statusbar::gptp::AnnounceMessage;
    using ::statusbar::gptp::ClockIdentity;
    constexpr uint64_t OWN = 0x0200'00FF'FE00'00C1ULL;
    constexpr uint64_t FIRST = 0x0011'22FF'FE33'4455ULL;
    constexpr uint64_t SECOND = 0x0011'22FF'FE33'6677ULL;
    AnnounceMessage relayed{};
    relayed.init();
    relayed.header.log_message_interval = 0;
    relayed.header.source_port_identity = ::statusbar::gptp::SourcePortIdentity{ClockIdentity{OWN}, 2};
    relayed.grandmaster_identity = ClockIdentity{FIRST};
    relayed.grandmaster_priority1 = 100;
    AnnounceMessage worse_relayed = relayed;
    worse_relayed.grandmaster_identity = ClockIdentity{SECOND};
    worse_relayed.grandmaster_priority1 = 200;  // worse than the first

    statusbar::nanoavb::GptpAnnounceHandler handler{"nanoavb-announce-test5"};
    handler.set_own_clock_identity(ClockIdentity{OWN});
    std::vector<statusbar::nanoavb::GptpState> befores;
    handler.set_on_gptp_state_changed([&](int64_t, statusbar::nanoavb::GptpState const& before) { befores.push_back(before); });
    int lost = 0;
    handler.set_callbacks({.grandmaster_lost = [&](int64_t) { ++lost; }});
    constexpr int64_t t0 = 100'000'000'000;
    handler.observe_announce(t0, relayed);
    EXPECT_EQ(handler.grandmaster_identity().to_uint64(), FIRST);
    handler.observe_announce(t0 + 1'000'000'000, worse_relayed);
    EXPECT_EQ(handler.grandmaster_identity().to_uint64(), SECOND);
    EXPECT_EQ(handler.path_trace()[0].to_uint64(), SECOND);
    EXPECT_FALSE(handler.gptp_state().own_grandmaster);
    EXPECT_EQ(befores.size(), size_t{2});
    EXPECT_EQ(befores[1].grandmaster.to_uint64(), FIRST);  // straight from the first to the second
    handler.tick(t0 + 3'500'000'000);                      // the first's receipt timeout, had it been kept: nothing lost
    EXPECT_EQ(lost, 0);
    EXPECT_EQ(handler.grandmaster_identity().to_uint64(), SECOND);
}

TEST_MAIN(statusbar_nanoavb, nanoavb_gptp_sm_test)
