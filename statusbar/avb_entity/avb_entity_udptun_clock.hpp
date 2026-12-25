#pragma once
// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The audio entity's absolute time for its inter-site tunnel: one time
/// reference, served and asked by the media thread's wake.
///
/// The tunnel's wire time is TAI. The reference is whatever the target has
/// that gives it: by default the system clock, kept by NTP from GPS, carried
/// on CLOCK_MONOTONIC_RAW through a mapping and moved by TAI minus UTC. A
/// program whose hardware has a better clock hands in another before the
/// entity starts. Nothing here reads a clock: the wake is told its instant
/// and the reference does its own reading when it is served.
///
/// The tunnel's audio runs by the time this gives. While the reference
/// vouches for its time, that is the time. While it does not, because it has
/// none or its worst-case error is over the tunnel's limit, the tunnel goes
/// on by the last time that was vouched for, held on CLOCK_MONOTONIC_RAW
/// (TunnelHold), for as long as that is the better known of the two. Once
/// the reference's own time is the better known, it is the one given until
/// the reference vouches again: the two may be milliseconds apart, and the
/// audio is not taken from one to the other and back. Such a time is given
/// and not vouched for. Before anything was vouched for there is nothing
/// held: the reference's own time is given if it has one.
///
/// A reference whose clock was set wrong goes on vouching for it until its
/// own error figure catches up, which takes a time daemon's poll. So a new
/// timeline of the reference's is not followed at once. The tunnel goes on
/// by the held time until the new timeline has been vouched for in every
/// wake for NEW_TIMELINE_RUN, or until the held time's own worst-case error
/// is over the limit, whichever is first. A timeline that is given up
/// before that moved no audio.

#include "statusbar/avb_entity/avb_entity_udptun_hold.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_told_tai.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_watch.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/udptun/udptun_time_reference.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <string_view>
#include <utility>

namespace statusbar::avb_entity {

class TunnelClock
{
  public:
    /// @param reference The tunnel's time reference, whose wire time is TAI
    /// @param limit The largest worst-case error of a time that is vouched for
    /// How long a new timeline of the reference's is vouched for, wake after wake, before the
    /// tunnel follows it. Longer than the time daemon's poll, which is when a clock that was set
    /// wrong stops being vouched for.
    static constexpr realtime::Nanoseconds NEW_TIMELINE_RUN{10'000'000'000};

    TunnelClock(std::unique_ptr<udptun::TimeReference> reference, realtime::Nanoseconds const limit) noexcept
        : reference_{std::move(reference)}
        , limit_{limit}
    {}

    /// Another reference in place of the one held. Before the media thread
    /// starts, and never after.
    void replace(std::unique_ptr<udptun::TimeReference> reference) noexcept { reference_ = std::move(reference); }

    /// The reference's name, for the log.
    [[nodiscard]] auto name() const noexcept -> std::string_view { return reference_->name(); }

    /// The media thread, once in each wake that the tunnel has work in: the
    /// reference does its own work, then says the TAI of the wake's instant
    /// @p raw. The reference has no time of its own while it is not ready,
    /// while its mapping is not settled, and while it claims no accuracy. A
    /// time of its own within the limit is vouched for, and is held from then
    /// on, unless it is on a new timeline that the tunnel does not follow yet
    /// (follows()). In any other wake the time given is the better known of the held
    /// one and the reference's own, not vouched for, and the reference's own
    /// from the first wake it was the better known in; no time when there is
    /// neither. The kinds of wake are counted.
    [[nodiscard]] auto at_wake(TunnelInstant const raw) noexcept -> TunnelTai
    {
        reference_->service(raw);
        auto const own = usable() ? own_at(raw) : TunnelHold::Reading{};
        auto const tai = follows(raw, own) ? vouched(raw, own) : unvouched(raw, own);
        count(tai);
        return tai;
    }

    /// Wakes that got no time (at_wake()). Media thread.
    [[nodiscard]] auto wakes_with_no_time() const noexcept -> uint64_t { return wakes_with_no_time_; }

    /// Wakes that got a time that was not vouched for, held or the reference's own (at_wake()). Media thread.
    [[nodiscard]] auto wakes_uncertain() const noexcept -> uint64_t { return wakes_uncertain_; }

    /// Those of them that got the held time (at_wake()). Media thread.
    [[nodiscard]] auto wakes_held() const noexcept -> uint64_t { return wakes_held_; }

    /// The time held, for tests and diagnostics. Media thread.
    [[nodiscard]] auto hold() const noexcept -> TunnelHold const& { return hold_; }

  private:
    [[nodiscard]] auto usable() const noexcept -> bool { return reference_->ready() && reference_->quality().mapping_settled; }

    /// The reference's own time at @p raw on the tunnel's TAI timeline, as well known as it says.
    [[nodiscard]] auto own_at(TunnelInstant const raw) noexcept -> TunnelHold::Reading
    {
        auto const wire = reference_->wire(raw);
        return {
            .time = realtime::TaiClock::from_ns(udptun::WireTimeline::to_ns(wire.time)),
            .accuracy = wire.accuracy,
            .epoch = wire.epoch};
    }

    /// Whether the tunnel goes by @p own at @p raw as a vouched time. It does not while @p own is
    /// over the limit. Within the limit it does at once when @p own is on the timeline held, and
    /// when the held time is not within the limit itself, as when nothing is held. On any other
    /// new timeline it does once the timeline has run long enough.
    [[nodiscard]] auto follows(TunnelInstant const raw, TunnelHold::Reading const& own) noexcept -> bool
    {
        if (!own.within(limit_)) {
            run_.reset();
            return false;
        }
        bool const no_wait = hold_.on_timeline(own.epoch) || (!hold_.at(raw).within(limit_));
        if (no_wait) {
            run_.reset();
            return true;
        }
        return has_run(raw, own.epoch);
    }

    /// Whether the new timeline @p epoch has been within the limit in every wake for
    /// NEW_TIMELINE_RUN up to this one at @p raw. The run starts at the first such wake, and
    /// over at a wake on another timeline.
    [[nodiscard]] auto has_run(TunnelInstant const raw, uint64_t const epoch) noexcept -> bool
    {
        bool const goes_on = run_.has_value() && (run_->epoch == epoch);
        if (!goes_on) {
            run_ = Run{.since = raw, .epoch = epoch};
        }
        auto const length = realtime::checked_subtract(raw.time_since_epoch(), run_->since.time_since_epoch());
        return length.has_value() && (*length >= NEW_TIMELINE_RUN);
    }

    /// The reference vouches for @p own at @p raw: it is the time, and it is held from here on.
    [[nodiscard]] auto vouched(TunnelInstant const raw, TunnelHold::Reading const& own) noexcept -> TunnelTai
    {
        hold_.keep(raw, own);
        own_taken_ = false;
        return TunnelTai::vouched(own.time);
    }

    /// The tunnel does not go by @p own at @p raw as a vouched time, or there is none: the better
    /// known of the held time and @p own. An equal claim goes to the held one, which no clock on
    /// the move is in. Once @p own was taken it is taken in every wake that has one, until the
    /// next vouched time. An @p own within the limit is here on a new timeline that has not run
    /// long enough: the held time is the one, whatever that timeline claims.
    [[nodiscard]] auto unvouched(TunnelInstant const raw, TunnelHold::Reading const& own) noexcept -> TunnelTai
    {
        auto const held = hold_.at(raw);
        bool const held_is_better = own.within(limit_) || ((!own_taken_) && (held.accuracy <= own.accuracy));
        bool const by_hold = held.is_bounded() && ((!own.is_bounded()) || held_is_better);
        if (by_hold) {
            return TunnelTai::held_at(held.time);
        }
        own_taken_ = own.is_bounded();
        return own.is_bounded() ? TunnelTai::doubted(own.time) : TunnelTai{};
    }

    /// One more wake of each kind @p tai is that is counted.
    void count(TunnelTai const& tai) noexcept
    {
        if (!tai.time.has_value()) {
            one_more(wakes_with_no_time_);
        } else if (!tai.certain) {
            one_more(wakes_uncertain_);
        }
        if (tai.held) {
            one_more(wakes_held_);
        }
    }

    /// @p count and one, held at the most it can show.
    static void one_more(uint64_t& count) noexcept { count = (count == UINT64_MAX) ? UINT64_MAX : (count + 1); }

    std::unique_ptr<udptun::TimeReference> reference_;
    realtime::Nanoseconds limit_;
    /// A new timeline of the reference's, and the wake it has been within the limit since.
    struct Run
    {
        TunnelInstant since{};
        uint64_t epoch{0};
    };

    TunnelHold hold_{};
    /// The reference's own time was given in place of the held one since it last vouched.
    bool own_taken_{false};
    /// The run of the new timeline the tunnel is not following yet.
    std::optional<Run> run_{};
    uint64_t wakes_with_no_time_{0};
    uint64_t wakes_uncertain_{0};
    uint64_t wakes_held_{0};
};

}  // namespace statusbar::avb_entity
