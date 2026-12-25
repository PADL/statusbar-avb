// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_system_clock_mapping.hpp"

#include "statusbar/safe_arith/safe_arith.hpp"

#include <cmath>
#include <limits>

namespace statusbar::udptun {

namespace {

/// Whether the read of @p pair says where on RAW its reading belongs.
[[nodiscard]] auto placed(SystemClockMapping::Pair const& pair) noexcept -> bool
{
    return (pair.when.accuracy >= realtime::Nanoseconds::zero()) && (pair.when.accuracy != realtime::UNBOUNDED_ACCURACY);
}

}  // namespace

void SystemClockMapping::tell(Pair const& pair, realtime::ClockQuality const& quality) noexcept
{
    auto const offset = realtime::checked_subtract(pair.when.time.time_since_epoch(), pair.value.time_since_epoch());
    auto const gap_s = gap_before(pair);
    if ((!offset.has_value()) || (!gap_s.has_value()) || (!placed(pair))) {
        refused_ = can_add(refused_, uint64_t{1}) ? (refused_ + 1U) : refused_;
        return;
    }
    learn(pair, quality, *offset, *gap_s);
}

auto SystemClockMapping::wire(realtime::MonotonicRawClock::time_point const raw) const noexcept -> BoundedWireTime
{
    auto const time = learned_.have_sample ? wire_time_at(raw) : std::optional<WireTime>{};
    if (!time.has_value()) {
        return {.time = WireTime{}, .accuracy = realtime::UNBOUNDED_ACCURACY, .epoch = epoch()};
    }
    return {
        .time = *time, .accuracy = ptpclient::tai_accuracy(learned_, realtime::MonotonicRawClock::to_ns(raw)), .epoch = epoch()};
}

auto SystemClockMapping::epoch() const noexcept -> uint64_t
{
    uint64_t const steps = filter_.steps();
    return can_add(learned_.pair.epoch, steps) ? (learned_.pair.epoch + steps) : std::numeric_limits<uint64_t>::max();
}

/// The RAW time from the last pair to @p pair, in seconds, which the first
/// pair has none of. Nothing where @p pair is not after the last one, or
/// the time between them cannot be held.
auto SystemClockMapping::gap_before(Pair const& pair) const noexcept -> std::optional<double>
{
    if (!learned_.have_sample) {
        return 0.0;
    }
    auto const gap = realtime::checked_subtract(pair.when.time.time_since_epoch(), last_raw_.time_since_epoch());
    if ((!gap.has_value()) || (*gap <= realtime::Nanoseconds::zero())) {
        return std::nullopt;
    }
    return static_cast<double>(gap->count()) * 1e-9;
}

/// The filter takes the pair, and the mapping takes what the filter made
/// of it. A far pair leaves the claim where the last near pair put it,
/// grown to this instant: the pair did not happen.
void SystemClockMapping::learn(
    Pair const& pair, realtime::ClockQuality const& quality, realtime::Nanoseconds const offset, double const gap_s) noexcept
{
    uint64_t const far_before = filter_.far_samples();
    uint64_t const steps_before = filter_.steps();
    filter_.add(offset.count(), gap_s, static_cast<double>(pair.when.accuracy.count()));
    bool const far = filter_.far_samples() != far_before;
    bool const near = (!far) && (filter_.steps() == steps_before);
    adopt(pair.when.time, far ? carried_claim(pair.when.time) : claim_of(pair, quality, offset), near);
}

/// What the mapping can claim at a pair the filter took: the keeper's word
/// on the clock, the read's bracket, and how far the pair is from where the
/// filter puts it. That last is kept as the residual.
auto SystemClockMapping::claim_of(
    Pair const& pair, realtime::ClockQuality const& quality, realtime::Nanoseconds const offset) noexcept
    -> ptpclient::GpsTaiPairQuality
{
    auto const apart = ptpclient::time_apart(realtime::Nanoseconds{filter_.estimate().filtered_offset_ns}, offset);
    residual_ = apart.value_or(realtime::UNBOUNDED_ACCURACY);
    realtime::Nanoseconds const read = accuracy_sum(quality.uncertainty(pair.when.time), pair.when.accuracy);
    return {.accuracy = accuracy_sum(read, residual_), .drift_bound_ppb = quality.drift_bound_ppb, .epoch = quality.epoch};
}

auto SystemClockMapping::carried_claim(realtime::MonotonicRawClock::time_point const raw) const noexcept
    -> ptpclient::GpsTaiPairQuality
{
    ptpclient::GpsTaiPairQuality claim = learned_.pair;
    claim.accuracy = ptpclient::tai_accuracy(learned_, realtime::MonotonicRawClock::to_ns(raw));
    return claim;
}

void SystemClockMapping::adopt(
    realtime::MonotonicRawClock::time_point const raw, ptpclient::GpsTaiPairQuality const& claim, bool const near) noexcept
{
    ptpclient::RatioEstimate const est = filter_.estimate();
    learned_ = {
        .have_sample = true,
        .valid = est.valid,
        .filtered_offset_ns = est.filtered_offset_ns,
        .r = est.r,
        .drift_ppm_per_hr = est.drift_ppm_per_hr,
        .last_master_ns = realtime::MonotonicRawClock::to_ns(raw),
        .tai_minus_utc_ns = 0,
        .tai_usable = false,
        .pair = claim,
        .freq_uncertainty_ppb = est.freq_uncertainty_ppb};
    last_raw_ = raw;
    uint8_t const one_more = (near_in_a_row_ < READY_RUN) ? static_cast<uint8_t>(near_in_a_row_ + 1U) : READY_RUN;
    near_in_a_row_ = (near && est.valid) ? one_more : uint8_t{0};
}

/// RAW less the system clock at @p away from the last pair: the filter's
/// offset there, carried at its rate and its drift. A mapping with no rate
/// yet holds the offset still. Nothing where the change is no time at all.
auto SystemClockMapping::offset_after(realtime::Nanoseconds const away) const noexcept -> std::optional<realtime::Nanoseconds>
{
    realtime::Nanoseconds const at_pair{learned_.filtered_offset_ns};
    if (!learned_.valid) {
        return at_pair;
    }
    double const dt_s = static_cast<double>(away.count()) * 1e-9;
    double const moved = ((learned_.r - 1.0) * 1e9 * dt_s) + (0.5 * (learned_.drift_ppm_per_hr / 3.6) * dt_s * dt_s);
    if (!(std::abs(moved) < MOST_MOVED_NS)) {
        return std::nullopt;
    }
    return realtime::checked_add(at_pair, realtime::Nanoseconds{std::llround(moved)});
}

auto SystemClockMapping::wire_time_at(realtime::MonotonicRawClock::time_point const raw) const noexcept -> std::optional<WireTime>
{
    auto const away = realtime::checked_subtract(raw.time_since_epoch(), last_raw_.time_since_epoch());
    auto const offset = away.has_value() ? offset_after(*away) : std::nullopt;
    auto const utc = offset.has_value() ? realtime::checked_subtract(raw.time_since_epoch(), *offset) : std::nullopt;
    auto const wire = utc.has_value() ? realtime::checked_add(*utc, wire_offset_) : std::nullopt;
    return wire.has_value() ? std::optional<WireTime>{WireTime{*wire}} : std::nullopt;
}

}  // namespace statusbar::udptun
