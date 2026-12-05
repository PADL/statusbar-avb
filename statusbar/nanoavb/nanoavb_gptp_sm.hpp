#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/sm/sm_dsl.hpp"

#include <chrono>
#include <cstdint>
#include <functional>
#include <string>

namespace statusbar::nanoavb::gptp_sm {

using namespace statusbar::sm;

struct Context;

struct Callbacks
{
    statusbar::sg14::inplace_function<void(Context& ctx, TimePoint), 64> init{};
    statusbar::sg14::inplace_function<void(Context& ctx, TimePoint), 64> start_servo{};
    statusbar::sg14::inplace_function<void(Context& ctx, TimePoint), 64> report_locked{};
    statusbar::sg14::inplace_function<void(Context& ctx, TimePoint), 64> report_unlocked{};
};

struct Context
{
    Callbacks callbacks{};
    bool as_capable{false};
    bool time_locked{false};
};

struct Def
{
    using Context = gptp_sm::Context;
    enum class State : uint8_t
    {
        Start = 0,
        Unlocked,
        Acquiring,
        Locked,
        Count
    };
    enum class Event : uint8_t
    {
        UCT = 0,
        AsCapableUp,
        AsCapableDown,
        LockedStable,
        LockLost,
        Count
    };
};

inline void init(Context& ctx, TimePoint time)
{
    ctx.callbacks.init(ctx, time);
}

void start_servo(Context& ctx, TimePoint time);
void report_locked(Context& ctx, TimePoint time);
void report_unlocked(Context& ctx, TimePoint time);

using Actions = DslActions<Def, init, start_servo, report_locked, report_unlocked>;

inline constexpr auto table = parse_transition_table<Def, Actions>(R"(
    # Entering Acquiring always (re)starts the servo.
    state Acquiring { entry: start_servo }

    Start     -> Unlocked  : UCT           / init

    Unlocked  -> Acquiring : AsCapableUp
    Acquiring -> Locked    : LockedStable  / report_locked
    Acquiring -> Unlocked  : AsCapableDown / report_unlocked

    Locked    -> Unlocked  : AsCapableDown / report_unlocked
    # The grandmaster went away: say so (the supervisor reports Degraded and
    # holds the streams over) and go back to acquiring a lock.
    Locked    -> Acquiring : LockLost      / report_unlocked
)");

using Machine = StateMachine<Def, table>;

}  // namespace statusbar::nanoavb::gptp_sm
