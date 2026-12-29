// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/stun/stun_client_sm.hpp"

#include "statusbar/stun/stun_client.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cstdint>
#include <memory>
#include <new>

using namespace statusbar::stun;

TEST(stun_client_sm, idle_to_registering_on_start)
{
    ClientStateMachine sm{};
    ClientContext ctx{};
    EXPECT_EQ(static_cast<int>(sm.current_state()), static_cast<int>(ClientDef::State::Idle));
    sm.handle_event(ctx, ClientDef::Event::Start, statusbar::sm::TimePoint{});
    EXPECT_EQ(static_cast<int>(sm.current_state()), static_cast<int>(ClientDef::State::Registering));
    EXPECT_TRUE(ctx.emit_send);
    EXPECT_EQ(ctx.retransmits, 0);
}

TEST(stun_client_sm, rto_increments_retransmits)
{
    ClientStateMachine sm{};
    ClientContext ctx{};
    sm.handle_event(ctx, ClientDef::Event::Start, statusbar::sm::TimePoint{});
    ctx.emit_send = false;
    sm.handle_event(ctx, ClientDef::Event::Rto, statusbar::sm::TimePoint{});
    EXPECT_EQ(static_cast<int>(sm.current_state()), static_cast<int>(ClientDef::State::Registering));
    EXPECT_EQ(ctx.retransmits, 1);
    EXPECT_TRUE(ctx.emit_send);
}

TEST(stun_client_sm, retry_budget_exhausted_fails)
{
    ClientStateMachine sm{};
    ClientContext ctx{};
    sm.handle_event(ctx, ClientDef::Event::Start, statusbar::sm::TimePoint{});
    sm.handle_event(ctx, ClientDef::Event::RetryBudgetExhausted, statusbar::sm::TimePoint{});
    EXPECT_EQ(static_cast<int>(sm.current_state()), static_cast<int>(ClientDef::State::Failed));
    EXPECT_TRUE(ctx.emit_failure);
}

TEST(stun_client_sm, response_waiting_moves_to_waiting)
{
    ClientStateMachine sm{};
    ClientContext ctx{};
    sm.handle_event(ctx, ClientDef::Event::Start, statusbar::sm::TimePoint{});
    sm.handle_event(ctx, ClientDef::Event::ResponseWaiting, statusbar::sm::TimePoint{});
    EXPECT_EQ(static_cast<int>(sm.current_state()), static_cast<int>(ClientDef::State::Waiting));
    EXPECT_EQ(ctx.retransmits, 0);
}

TEST(stun_client_sm, refresh_tick_in_waiting_resends)
{
    ClientStateMachine sm{};
    ClientContext ctx{};
    sm.handle_event(ctx, ClientDef::Event::Start, statusbar::sm::TimePoint{});
    sm.handle_event(ctx, ClientDef::Event::ResponseWaiting, statusbar::sm::TimePoint{});
    ctx.emit_send = false;
    sm.handle_event(ctx, ClientDef::Event::RefreshTick, statusbar::sm::TimePoint{});
    EXPECT_EQ(static_cast<int>(sm.current_state()), static_cast<int>(ClientDef::State::Registering));
    EXPECT_TRUE(ctx.emit_send);
}

TEST(stun_client_sm, response_paired_moves_to_paired)
{
    ClientStateMachine sm{};
    ClientContext ctx{};
    sm.handle_event(ctx, ClientDef::Event::Start, statusbar::sm::TimePoint{});
    sm.handle_event(ctx, ClientDef::Event::ResponsePaired, statusbar::sm::TimePoint{});
    EXPECT_EQ(static_cast<int>(sm.current_state()), static_cast<int>(ClientDef::State::Paired));
    EXPECT_TRUE(ctx.reached_pairing);
}

TEST(stun_client_sm, paired_refresh_loop)
{
    ClientStateMachine sm{};
    ClientContext ctx{};
    sm.handle_event(ctx, ClientDef::Event::Start, statusbar::sm::TimePoint{});
    sm.handle_event(ctx, ClientDef::Event::ResponsePaired, statusbar::sm::TimePoint{});
    ctx.emit_send = false;
    sm.handle_event(ctx, ClientDef::Event::RefreshTick, statusbar::sm::TimePoint{});
    EXPECT_EQ(static_cast<int>(sm.current_state()), static_cast<int>(ClientDef::State::Registering));
    EXPECT_TRUE(ctx.emit_send);
    sm.handle_event(ctx, ClientDef::Event::ResponsePaired, statusbar::sm::TimePoint{});
    EXPECT_EQ(static_cast<int>(sm.current_state()), static_cast<int>(ClientDef::State::Paired));
}

TEST(stun_client_config, the_timeouts_are_the_constants_unless_they_are_given)
{
    // Built over memory that is not zero, as a config on a used stack is.
    alignas(ClientConfig) std::array<uint8_t, sizeof(ClientConfig)> room{};
    room.fill(0x11);
    auto* const config = new (room.data()) ClientConfig{.role = Role::Responder};
    EXPECT_EQ(config->initial_rto_ms, int64_t{500});
    EXPECT_EQ(config->max_retransmits, 6);
    std::destroy_at(config);
}

TEST_MAIN(statusbar_stun, stun_client_sm_test)
