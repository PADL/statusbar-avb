#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file
/// The timing contract of a PtpTimer whose calls each do all the work that is due, so that a call
/// that was missed needs no making up.

#include "statusbar/params/params_required.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_timing_contract.hpp"

#include <algorithm>
#include <chrono>
#include <expected>
#include <optional>

namespace statusbar::ptpclient {

/// How late a host is taken to wake a realtime thread at the most.
inline constexpr realtime::Nanoseconds TIMER_WAKE_LATEST{50'000};
/// How early a wake may come on account of the error of the clocks' relation.
inline constexpr realtime::Nanoseconds TIMER_WAKE_EARLIEST{5'000};
/// The longest period and stall that skip_contract() takes.
inline constexpr realtime::Nanoseconds SKIP_CONTRACT_LONGEST{std::chrono::seconds{100}};

/// What the contract is worked out from.
struct SkipContractNeeds
{
    params::Required<realtime::Nanoseconds> period;
    /// The longest stall passed over without the contract being blown.
    params::Required<realtime::Nanoseconds> longest_stall;
    /// The timer's own (PtpContractTimerParams::compensation). Shorter than the period.
    realtime::Nanoseconds compensation{0};
};

/// Whether @p needs can be worked with: a value from outside is checked before any arithmetic.
[[nodiscard]] constexpr auto skip_contract_fault(SkipContractNeeds const& needs) noexcept -> std::optional<realtime::ContractFault>
{
    using realtime::ContractFault;
    realtime::Nanoseconds const period = needs.period.value;
    if (period <= realtime::Nanoseconds{0}) {
        return ContractFault::period_not_positive;
    }
    if ((period > SKIP_CONTRACT_LONGEST) || (needs.longest_stall.value > SKIP_CONTRACT_LONGEST)) {
        return ContractFault::too_large;
    }
    if (needs.compensation >= period) {
        return ContractFault::wakes_too_late;
    }
    return needs.compensation <= -period ? std::optional{ContractFault::wakes_too_early} : std::nullopt;
}

/// The contract, or why there can be none. A call that is late by a period at the most is made at
/// once; a later one is left out, and the next on the schedule does its work. A call may take four
/// fifths of the period. A blown contract is told, and the timer goes on.
[[nodiscard]] constexpr auto skip_contract(SkipContractNeeds const& needs) noexcept
    -> std::expected<realtime::CheckedContract, realtime::ContractFault>
{
    using realtime::Nanoseconds;
    if (auto const fault = skip_contract_fault(needs)) {
        return std::unexpected{*fault};
    }
    constexpr Nanoseconds ZERO{0};
    Nanoseconds const period = needs.period.value;
    Nanoseconds const budget = period - (period / 5);
    realtime::WakeClaim const claim{
        .earliest = std::max(-needs.compensation, ZERO) + TIMER_WAKE_EARLIEST,
        .latest = std::max(needs.compensation, ZERO) + TIMER_WAKE_LATEST};
    return realtime::check_contract(
        {.period = period,
         .early = claim.earliest.value,
         .deadline = std::max(period, claim.latest.value) + budget,
         .budget = budget,
         // Calls that come one after the other are a period late at the most, and seven of them
         // with their whole budget take less than ten periods.
         .longest_hold = 10 * std::max(period, Nanoseconds{std::chrono::milliseconds{1}}),
         .late = realtime::SkipLate{.longest_stall = needs.longest_stall.value},
         .blown = realtime::BlownAction::tell_application},
        claim);
}

}  // namespace statusbar::ptpclient
