#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file
/// The timing contract of an entity's service timers: the one that drains the stream inputs
/// (stream_rx.rt_timer) and the one that sends the held frames (stream_tx.kicker). Each call does
/// all the work that is due, so a call that was missed needs no making up: they skip late calls.

#include "statusbar/avb_entity/avb_entity_media_timer.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/params/params_required.hpp"
#include "statusbar/ptpclient/ptpclient_setup.hpp"
#include "statusbar/ptpclient/ptpclient_skip_contract.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_late_decider.hpp"
#include "statusbar/realtime/realtime_timing_contract.hpp"

#include <expected>
#include <optional>
#include <string_view>
#include <utility>

namespace statusbar::avb_entity {

/// A service timer's contract (ptpclient::skip_contract), or why it can have none. The longest
/// stall is the media timer's default: a longer one makes audio late.
[[nodiscard]] constexpr auto service_timer_contract(MediaTimerNeeds const& needs) noexcept
    -> std::expected<realtime::CheckedContract, realtime::ContractFault>
{
    return ptpclient::skip_contract(
        {.period = needs.period.value,
         .longest_stall = media_longest_stall(needs, MediaTimerOptions{}),
         .compensation = needs.compensation});
}

/// What a service timer is made with, beside its context.
struct ServiceTimerSetup
{
    params::Required<std::string_view> name;  ///< for the log; a string literal
    params::Required<realtime::Nanoseconds> period;
    params::Required<uint64_t> presentation_offset_ns;
    params::Required<int> cpu;
};

/// A service timer on the clock of @p ctx that calls @p wake and keeps its contract. One whose
/// period allows no contract is said on the console, and is made without.
template <typename Wake>
[[nodiscard]] auto make_service_timer(ptpclient::PtpAppContext const& ctx, ServiceTimerSetup const& setup, Wake wake)
{
    auto const contract = service_timer_contract(
        {.period = setup.period.value,
         .presentation_offset_ns = setup.presentation_offset_ns.value,
         .compensation = realtime::Nanoseconds{ctx.compensation_ns}});
    if (!contract) {
        logging::console().warning(
            "[{}] no timing contract: {}",
            logging::static_str(setup.name.value),
            logging::static_str(realtime::describe(contract.error())));
    }
    return make_entity_timer(
        ctx,
        {.contract = contract ? std::optional{*contract} : std::nullopt, .period = setup.period.value, .cpu = setup.cpu.value},
        std::move(wake));
}

/// Say what led up to the contract of @p timer being blown, or nearly so, when that happened since
/// the last look. For the main loop, each time round. @p name is a string literal.
template <typename Timer>
void report_timer_evidence(std::string_view const name, Timer& timer)
{
    if (auto const evidence = timer.take_evidence()) {
        log_timer_evidence(logging::console(), name, *evidence);
    }
}

/// Say the counts of @p timer: nothing for one that never ran, or that keeps no contract.
template <typename Timer>
void report_timer_record(std::string_view const name, Timer const& timer)
{
    if (auto const record = timer.late_record(); record.calls != 0) {
        log_timer_record(logging::console(), name, record);
    }
}

}  // namespace statusbar::avb_entity
