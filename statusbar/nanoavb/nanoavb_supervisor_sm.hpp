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

namespace statusbar::nanoavb::supervisor_sm {

using namespace statusbar::sm;

struct Context;

struct Callbacks
{
    statusbar::sg14::inplace_function<void(Context&, TimePoint), 64> init_iface{};
    statusbar::sg14::inplace_function<void(Context&, TimePoint), 64> start_protocols{};
    statusbar::sg14::inplace_function<void(Context&, TimePoint), 64> enter_ready{};
    statusbar::sg14::inplace_function<void(Context&, TimePoint), 64> report_degraded{};
    statusbar::sg14::inplace_function<void(Context&, TimePoint), 64> report_relocked{};
    statusbar::sg14::inplace_function<void(Context&, TimePoint), 64> stop_all{};
    statusbar::sg14::inplace_function<void(Context&, TimePoint), 64>
        timeout_gptp{};  // Called each time the gPTP-lock watchdog expires in Init
};

struct Context
{
    Callbacks callbacks{};
    // facts
    bool link_up{false};
    bool gptp_locked{false};

    // diagnostics
};

// Lifecycle model: ADP/AECP/ACMP are independent and run from link-up
// (handled outside this SM). This SM gates the gPTP-dependent work — SRP
// (MVRP+MSRP) and streaming — purely on the gPTP lock state, with no VLAN
// registration gate:
//
//   Down --LinkUp--> Init (gPTP starting) --GptpLocked--> Ready (SRP+streaming)
//   Ready --GptpLost--> Degraded --GptpLocked--> Ready   (dynamic re-lock)
//   any --LinkDown--> Down;  Init --Timeout--> Init       (gPTP-lock watchdog)
//
// The watchdog only reports: without gPTP the entity keeps advertising and waits for a lock,
// which still brings it to Ready (Milan v1.3 Section 5.6.3, IEEE 1722.1-2021 Clause 6.2.2.16).
//
// Degraded is a reported state only: SRP and the streams stay up through a
// grandmaster loss (Milan v1.3 Annex B.1: the media clocks hold over across a
// grandmaster change and the streams keep flowing), and the return to Ready
// runs no bring-up again.
struct Def
{
    using Context = supervisor_sm::Context;

    enum class State : uint8_t
    {
        Start = 0,
        Down,
        Init,
        Ready,
        Degraded,
        Count
    };
    enum class Event : uint8_t
    {
        UCT = 0,
        LinkUp,
        LinkDown,
        GptpLocked,
        GptpLost,
        Timeout,  // gPTP-lock watchdog expired in Init: reported, nothing stops
        Count
    };
};

void init_iface(Context& ctx, TimePoint time);
void start_protocols(Context& ctx, TimePoint time);
void enter_ready(Context& ctx, TimePoint time);
void report_degraded(Context& ctx, TimePoint time);
void report_relocked(Context& ctx, TimePoint time);
void stop_all(Context& ctx, TimePoint time);
void timeout_gptp(Context& ctx, TimePoint time);

using Actions = DslActions<Def, init_iface, start_protocols, enter_ready, report_degraded, report_relocked, stop_all, timeout_gptp>;

inline constexpr auto table = parse_transition_table<Def, Actions>(R"(
    # Every arrival in Down stops all protocols. Also fires after init_iface
    # on the initial UCT edge (a no-op on a fresh context).
    state Down { entry: stop_all }

    Start    -> Down     : UCT        / init_iface

    Down     -> Init     : LinkUp     / start_protocols
    # LinkDown while already Down is ignored (no row): with the Down entry
    # hook, a self-loop would re-run stop_all and notify the observer on
    # every repeat.

    # gPTP lock alone enables SRP + streaming (no VLAN-registration gate).
    Init     -> Ready    : GptpLocked / enter_ready
    Init     -> Down     : LinkDown
    Init     -> Init     : Timeout    / timeout_gptp     # gPTP lock timeout: report, keep waiting

    # The grandmaster went away: report it; SRP and the streams stay up.
    Ready    -> Degraded : GptpLost   / report_degraded
    Ready    -> Down     : LinkDown

    # gPTP locked again: report it. Nothing was stopped, so nothing restarts.
    Degraded -> Ready    : GptpLocked / report_relocked
    Degraded -> Down     : LinkDown
)");

using Machine = StateMachine<Def, table>;

}  // namespace statusbar::nanoavb::supervisor_sm
