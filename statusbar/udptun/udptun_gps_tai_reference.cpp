// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_gps_tai_reference.hpp"

#include <utility>

namespace statusbar::udptun {

GpsTaiReference::GpsTaiReference(
    std::unique_ptr<TimeReference> master, std::unique_ptr<SystemClock> clock, GpsTaiReferenceSettings const& settings)
    : master_{std::move(master)}
    , clock_{std::move(clock)}
    , watch_{*clock_, {.drift_bound_ppb = settings.utc_holdover_drift_ppb, .fixed_error = settings.utc_fixed_error}}
    , name_{std::string{"gps-tai over "} + std::string{master_->name()}}
    , link_limit_{settings.max_link_error}
    , mapping_{ptpclient::GpsTaiTranslator::Config{
          .tai_minus_utc_ns = settings.tai_minus_utc.count(), .kalman = settings.mapping_filter}}
    , master_clock_{.line = [master = master_.get()](realtime::MonotonicRawClock::time_point const raw) noexcept {
        return master->wire(raw);
    }}
    , has_link_{master_->quality().has_link}
{}

void GpsTaiReference::service(realtime::MonotonicRawClock::time_point const raw) noexcept
{
    master_->service(raw);
    watch_.service(raw);
    realtime::AccuracyVerdict const link = judge_link(raw);
    if (link.timeline_changed) {
        mapping_.reset();
    }
    // A link outside its limit is not learned from: its time may be
    // anything, and the mapping would carry that long after the link came
    // back.
    if (link.usable && ((!mapping_.has_sample()) || pair_due(raw))) {
        take_pair(raw);
    }
}

auto GpsTaiReference::quality() const noexcept -> TimeReferenceQuality
{
    TimeReferenceQuality const of_master = master_->quality();
    return {
        .link = of_master.link,
        .utc = watch_.quality(),
        .has_link = of_master.has_link,
        .tracks_utc = true,
        .mapping_self_corrections = mapping_.self_corrections(),
        .mapping_shift = shift_,
        .line_overruns = of_master.line_overruns};
}

auto GpsTaiReference::judge_link(realtime::MonotonicRawClock::time_point const now) noexcept -> realtime::AccuracyVerdict
{
    return has_link_ ? link_limit_.judge(master_->quality().link, now) : NO_LINK;
}

auto GpsTaiReference::pair_due(realtime::MonotonicRawClock::time_point const now) const noexcept -> bool
{
    // A difference that cannot be held is a long time.
    auto const since = realtime::checked_subtract(now.time_since_epoch(), last_pair_at_.time_since_epoch());
    return (!since.has_value()) || (*since >= PAIR_INTERVAL);
}

void GpsTaiReference::take_pair(realtime::MonotonicRawClock::time_point const now) noexcept
{
    last_pair_at_ = now;
    learn(watch_.read_pair());
}

void GpsTaiReference::learn(realtime::ClockSample<realtime::UtcClock> const& pair) noexcept
{
    BoundedWireTime const master = master_at(pair);
    ptpclient::GpsTaiPairQuality const quality{
        .accuracy = accuracy_sum(pair.reading.accuracy, master.accuracy),
        .drift_bound_ppb = watch_.quality().drift_bound_ppb,
        .epoch = pair.reading.epoch};
    // A pair the mapping refuses changes nothing in it; the next one comes a quarter of a second later.
    (void)mapping_.add_sample(master.time, pair.reading.time, quality);
    int64_t const master_ns = WireTimeline::to_ns(master.time);
    auto const shift =
        realtime::checked_subtract(realtime::Nanoseconds{mapping_.tai_ns(master_ns)}, realtime::Nanoseconds{master_ns});
    shift_ = shift.value_or(realtime::Nanoseconds::zero());
}

auto GpsTaiReference::master_at(realtime::ClockSample<realtime::UtcClock> const& pair) noexcept -> BoundedWireTime
{
    // A master with no link is the system clock: its time at the pair is the pair's own reading.
    return has_link_ ? master_->wire(pair.raw) : as_wire_time(pair.reading);
}

}  // namespace statusbar::udptun
