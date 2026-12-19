// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/srp/srp_mrp_timers.hpp"

#include "statusbar/seeded_random/seeded_random_global.hpp"

#include <algorithm>
#include <limits>

namespace statusbar::srp::mrp {

TimerScheduler::TimerScheduler(uint64_t const seed, TimerConfig const& config)
    : config_{config.valid() ? config : TimerConfig{}}
    , random_{(seed != 0) ? seed : seed_from_global()}
{}

auto TimerScheduler::randomized_leaveall_duration() noexcept -> std::chrono::milliseconds
{
    // IEEE 802.1Q 10.7.4.3: a random value from LeaveAllTime to 1.5 times it.
    // The configuration is valid: both ends are positive and the top is above
    // the bottom, so the width is positive and the subtraction cannot overflow.
    int64_t const width = config_.leave_all_time_max.count() - config_.leave_all_time_min.count();
    // One draw covers 2^32 - 1 ms, 49 days: a wider range is drawn from its first 49 days.
    auto const count = static_cast<uint32_t>(std::min<int64_t>(width, std::numeric_limits<uint32_t>::max()));
    return config_.leave_all_time_min + std::chrono::milliseconds{random_.below(count)};
}

//
// Idempotent starts — preserve existing deadline if already running.
//

void TimerScheduler::start_join(TimePoint now) noexcept
{
    if (!join_.has_value()) {
        join_ = now + config_.join_time;
    }
}

void TimerScheduler::start_leave(TimePoint now) noexcept
{
    start_leave_at(now + config_.leave_time);
}

void TimerScheduler::start_leave_at(TimePoint deadline) noexcept
{
    if (!leave_.has_value() || deadline < *leave_) {
        leave_ = deadline;
    }
}

void TimerScheduler::start_leaveall(TimePoint now)
{
    if (!leaveall_.has_value()) {
        leaveall_ = now + randomized_leaveall_duration();
    }
}

void TimerScheduler::start_periodic(TimePoint now) noexcept
{
    if (!periodic_.has_value()) {
        periodic_ = now + config_.periodic_time;
    }
}

//
// Force rearms — always reset the deadline.
//

void TimerScheduler::arm_join(TimePoint now) noexcept
{
    join_ = now + config_.join_time;
}

void TimerScheduler::arm_leave(TimePoint now) noexcept
{
    leave_ = now + config_.leave_time;
}

void TimerScheduler::arm_leaveall(TimePoint now)
{
    leaveall_ = now + randomized_leaveall_duration();
}

void TimerScheduler::arm_periodic(TimePoint now) noexcept
{
    periodic_ = now + config_.periodic_time;
}

//
// Queries and tick.
//

auto TimerScheduler::next_deadline() const noexcept -> TimePoint
{
    auto earliest = TimePoint::max();
    auto consider = [&earliest](std::optional<TimePoint> const& t) {
        if (t.has_value() && *t < earliest) {
            earliest = *t;
        }
    };
    consider(join_);
    consider(leave_);
    consider(leaveall_);
    consider(periodic_);
    return earliest;
}

auto TimerScheduler::tick(TimePoint now) noexcept -> Expired
{
    Expired e{};
    if (join_.has_value() && *join_ <= now) {
        e.join = true;
        join_.reset();
    }
    if (leave_.has_value() && *leave_ <= now) {
        e.leave = true;
        leave_.reset();
    }
    if (leaveall_.has_value() && *leaveall_ <= now) {
        e.leaveall = true;
        leaveall_.reset();
    }
    if (periodic_.has_value() && *periodic_ <= now) {
        e.periodic = true;
        periodic_.reset();
    }
    return e;
}

}  // namespace statusbar::srp::mrp
