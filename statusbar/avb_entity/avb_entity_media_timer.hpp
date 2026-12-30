#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_media_timer.hpp
/// @brief The timing contract of an entity's media timer: its terms, the time each tick is told,
///        and what is said of it. No thread and no clock.

#include "statusbar/args/args.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/ptpclient/ptpclient_setup.hpp"
#include "statusbar/ptpclient/ptpclient_skip_contract.hpp"
#include "statusbar/ptpclient/ptpclient_timer.hpp"
#include "statusbar/realtime/realtime_call_history.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_late_decider.hpp"
#include "statusbar/realtime/realtime_timing_contract.hpp"
#include "statusbar/safe_arith/safe_arith.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <expected>
#include <limits>
#include <optional>
#include <string_view>

namespace statusbar::avb_entity {

/// What a user may set of the media timer's contract.
struct MediaTimerOptions
{
    /// False: the timer runs without a contract. A tick more than a period late is then dropped,
    /// and the media clock makes up for it by one sample a tick.
    bool contract{true};
    /// The longest one tick is expected to work, in microseconds. 0: four fifths of the period.
    uint32_t budget_us{0};
    /// The longest stall caught up with, in microseconds. 0: half of the presentation offset.
    uint32_t longest_stall_us{0};
};

/// The most the options above take: a second.
inline constexpr uint64_t MOST_MEDIA_TIMER_US = 1'000'000;

/// The media timer's contract on the command line.
inline void add_media_timer_arg_specs(args::ArgumentSpecs& specs, MediaTimerOptions& options)
{
    specs.add<bool>(
        "media_timer.contract",
        "Hold the media timer to a timing contract: ticks that a stall held up are all made, each for its own time, "
        "and a stall is reported with the ticks around it. Default true",
        options.contract,
        [&options](auto v) { options.contract = v; });
    specs.add<uint64_t>(
        "media_timer.budget_us",
        "Longest a media tick is expected to work, in microseconds; less than the timer's period. Default 0: four "
        "fifths of the period",
        uint64_t{options.budget_us},
        [&options](auto v) { options.budget_us = static_cast<uint32_t>(std::min<uint64_t>(v, MOST_MEDIA_TIMER_US)); });
    specs.add<uint64_t>(
        "media_timer.longest_stall_us",
        "Longest stall of the media timer that is caught up with, in microseconds; after a longer one the ticks held "
        "up are dropped. Default 0: half of the presentation offset",
        uint64_t{options.longest_stall_us},
        [&options](auto v) { options.longest_stall_us = static_cast<uint32_t>(std::min<uint64_t>(v, MOST_MEDIA_TIMER_US)); });
}

/// What the contract is worked out from.
struct MediaTimerNeeds
{
    params::Required<realtime::Nanoseconds> period;
    /// How far ahead of its tick a sample is presented: what a late tick is late against.
    params::Required<uint64_t> presentation_offset_ns;
    /// Added to each wake time (ptp.compensation).
    realtime::Nanoseconds compensation{0};
};

/// How late an entity's host is taken to wake the media thread at the most.
inline constexpr realtime::Nanoseconds MEDIA_WAKE_LATEST{ptpclient::TIMER_WAKE_LATEST};
/// How early a wake may come on account of the error of the clocks' relation.
inline constexpr realtime::Nanoseconds MEDIA_WAKE_EARLIEST{ptpclient::TIMER_WAKE_EARLIEST};
/// The longest that ticks made one after the other may keep the media core. With the budget at its
/// default, catching up takes four times the stall and one tick: this is room for a stall of 2 ms.
inline constexpr realtime::Nanoseconds MEDIA_LONGEST_HOLD{10'000'000};

/// The longest stall the options and the presentation offset lead to: half of the offset leaves
/// the other half for the network and the listener.
[[nodiscard]] constexpr auto media_longest_stall(MediaTimerNeeds const& needs, MediaTimerOptions const& options) noexcept
    -> realtime::Nanoseconds
{
    if (options.longest_stall_us != 0) {
        return std::chrono::microseconds{options.longest_stall_us};
    }
    constexpr uint64_t MOST_NS = MOST_MEDIA_TIMER_US * 1'000;
    return realtime::Nanoseconds{static_cast<int64_t>(std::min(needs.presentation_offset_ns.value / 2, MOST_NS))};
}

/// How early and how late the media thread is taken to wake with @p needs' compensation. Their
/// period bounds a compensation of any size; check_contract() refuses one as long as the period.
[[nodiscard]] constexpr auto media_wake_claim(MediaTimerNeeds const& needs) noexcept -> realtime::WakeClaim
{
    constexpr realtime::Nanoseconds ZERO{0};
    auto const limit = std::clamp(needs.period.value, ZERO, realtime::Nanoseconds{std::chrono::microseconds{MOST_MEDIA_TIMER_US}});
    auto const shift = std::clamp(needs.compensation, -limit, limit);
    return {.earliest = std::max(-shift, ZERO) + MEDIA_WAKE_EARLIEST, .latest = std::max(shift, ZERO) + MEDIA_WAKE_LATEST};
}

/// The media timer's contract, or why it can have none. A blown one is told and never stops the
/// audio: the media clock finds its place again by itself.
[[nodiscard]] constexpr auto media_timer_contract(MediaTimerNeeds const& needs, MediaTimerOptions const& options) noexcept
    -> std::expected<realtime::CheckedContract, realtime::ContractFault>
{
    using realtime::Nanoseconds;
    Nanoseconds const period = needs.period.value;
    auto const claim = media_wake_claim(needs);
    Nanoseconds const stall = media_longest_stall(needs, options);
    return realtime::check_contract(
        {.period = period,
         .early = claim.earliest.value,
         .deadline = std::max(stall, period),
         .budget = options.budget_us != 0 ? Nanoseconds{std::chrono::microseconds{options.budget_us}} : period - (period / 5),
         .longest_hold = MEDIA_LONGEST_HOLD,
         .late = realtime::CatchUp{.longest_stall = stall},
         .blown = realtime::BlownAction::tell_application},
        claim);
}

/// The time a media tick is told, on the two clocks it works by.
struct MediaTick
{
    realtime::GptpClock0::time_point gptp;
    realtime::MonotonicRawClock::time_point raw;
};

/// The tick @p wake is for. Ticks made to catch up come one straight after the other: each is told
/// its scheduled time, on both clocks, so that it makes the packet and takes the departure that
/// were its own. Without a contract no such ticks come, and a tick is told when it woke.
[[nodiscard]] constexpr auto media_tick(ptpclient::TimerWakeInfo const& wake, bool const contract) noexcept -> MediaTick
{
    if (!contract) {
        return {.gptp = wake.actual_time, .raw = wake.actual_raw};
    }
    auto const actual = wake.actual_raw.time_since_epoch().count();
    bool const fits = can_subtract(actual, wake.error.count());
    return {.gptp = wake.scheduled_time, .raw = fits ? wake.actual_raw - wake.error : wake.actual_raw};
}

/// @p ns as whole microseconds, as the lines below print times.
[[nodiscard]] constexpr auto whole_us(realtime::Nanoseconds const ns) noexcept -> int64_t
{
    return std::chrono::duration_cast<std::chrono::microseconds>(ns).count();
}

/// What a timer of an entity is made with, beside its context.
struct EntityTimerSetup
{
    /// Empty: a timer without a contract, of @ref period.
    params::Required<std::optional<realtime::CheckedContract>> contract;
    params::Required<realtime::Nanoseconds> period;
    params::Required<int> cpu;
};

/// A PTP timer on the clock of @p ctx, with its compensation and realtime setting, that keeps the
/// contract of @p setup where it has one. A blown one is counted by the timer: the main loop says
/// it, with the calls that led up to it.
template <typename Wake>
[[nodiscard]] auto make_entity_timer(ptpclient::PtpAppContext const& ctx, EntityTimerSetup const& setup, Wake wake)
{
    realtime::Nanoseconds const compensation{ctx.compensation_ns};
    if (auto const& contract = setup.contract.value) {
        return ptpclient::make_ptp_timer(
            *ctx.bridge,
            ptpclient::PtpContractTimerParams{
                .contract = *contract,
                .blown = [](realtime::ContractBlown<realtime::GptpClock0> const&) {},
                .compensation = compensation,
                .realtime_priority = ctx.enable_realtime,
                .cpu = setup.cpu.value},
            wake);
    }
    return ptpclient::make_ptp_timer(
        *ctx.bridge,
        ptpclient::PtpTimerParams{
            .period = setup.period.value,
            .compensation = compensation,
            .realtime_priority = ctx.enable_realtime,
            .cpu = setup.cpu.value},
        wake);
}

/// One line at the start: the terms the media timer keeps, or why it keeps none.
inline void log_media_contract(
    logging::Logger log, std::expected<realtime::CheckedContract, realtime::ContractFault> const& contract)
{
    if (!contract) {
        log.warning(
            "Media timer: no timing contract: {} (media_timer.budget_us, media_timer.longest_stall_us)",
            logging::static_str(realtime::describe(contract.error())));
        return;
    }
    log.status(
        "Media timer: contract period={}us budget={}us catches up a stall of {}us in {} ticks at most",
        whole_us(contract->period()),
        whole_us(contract->budget()),
        whole_us(contract->longest_stall()),
        contract->catch_up_calls());
}

/// The media timer's contract as @p options ask for it, said on the console with why there is none
/// when it can have none. Empty, and nothing said, when they ask for no contract.
[[nodiscard]] inline auto take_media_contract(MediaTimerNeeds const& needs, MediaTimerOptions const& options)
    -> std::optional<realtime::CheckedContract>
{
    if (!options.contract) {
        return std::nullopt;
    }
    auto const checked = media_timer_contract(needs, options);
    log_media_contract(logging::console(), checked);
    return checked ? std::optional{*checked} : std::nullopt;
}

/// @p count in the four bytes a log line has room for: the largest there is where it needs more.
[[nodiscard]] constexpr auto log_count(uint64_t const count) noexcept -> uint32_t
{
    return static_cast<uint32_t>(std::min<uint64_t>(count, std::numeric_limits<uint32_t>::max()));
}

/// The counts of @p record as one line, for the timer called @p name, a string literal.
inline void log_timer_record(logging::Logger log, std::string_view const name, realtime::LateRecord const& record)
{
    log.status(
        "[{}] over_budget={} episodes={} caught_up={} longest={} almost_blown={} blown={} dropped={} latest={}us",
        logging::static_str(name),
        log_count(record.over_budget),
        log_count(record.catch_up_episodes),
        log_count(record.catch_up_calls),
        record.longest_episode,
        log_count(record.almost_blown),
        log_count(record.blown),
        log_count(record.missed),
        whole_us(record.latest));
}

/// The counts of the media timer's @p record.
inline void log_media_record(logging::Logger log, realtime::LateRecord const& record)
{
    log_timer_record(log, "media timer", record);
}

/// The tick that worked longest among those of @p evidence, the one it began with included: where
/// a stall inside a tick shows. Empty when no tick was made.
[[nodiscard]] constexpr auto longest_tick(realtime::Evidence const& evidence) noexcept -> std::optional<realtime::CallRecord>
{
    std::optional<realtime::CallRecord> longest = evidence.began;
    for (size_t i = 0; i < std::min(evidence.count, evidence.calls.size()); ++i) {
        if ((!longest) || (evidence.calls.at(i).duration > longest->duration)) {
            longest = evidence.calls.at(i);
        }
    }
    return longest;
}

/// What led up to a contract that was blown, or nearly so: whether the thread was woken late or a
/// call worked too long. @p name is the timer's, a string literal.
inline void log_timer_evidence(logging::Logger log, std::string_view const name, realtime::Evidence const& evidence)
{
    auto const longest = longest_tick(evidence).value_or(realtime::CallRecord{});
    auto const began = evidence.began.value_or(realtime::CallRecord{});
    log.warning(
        "[{}] contract {}: began {}us late and worked {}us; longest tick {}us, {}us late; dropped {}",
        logging::static_str(name),
        logging::static_str(evidence.reason == realtime::EvidenceReason::blown ? "blown" : "almost blown"),
        whole_us(began.lateness),
        whole_us(began.duration),
        whole_us(longest.duration),
        whole_us(longest.lateness),
        evidence.ended.missed);
}

/// What led up to the media timer's contract being blown, or nearly so.
inline void log_media_evidence(logging::Logger log, realtime::Evidence const& evidence)
{
    log_timer_evidence(log, "media timer", evidence);
}

}  // namespace statusbar::avb_entity
