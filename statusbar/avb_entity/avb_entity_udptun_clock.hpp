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
    explicit TunnelClock(std::unique_ptr<udptun::TimeReference> reference) noexcept
        : reference_{std::move(reference)}
    {}

    /// Another reference in place of the one held. Before the media thread
    /// starts, and never after.
    void replace(std::unique_ptr<udptun::TimeReference> reference) noexcept { reference_ = std::move(reference); }

    /// The reference's name, for the log.
    [[nodiscard]] auto name() const noexcept -> std::string_view { return reference_->name(); }

    /// The media thread, once in each wake that the tunnel has work in: the
    /// reference does its own work, then says the TAI of the wake's instant
    /// @p raw. Nothing while the reference is not ready, while its mapping is
    /// not settled, and while it claims no accuracy: such a wake is counted.
    [[nodiscard]] auto at_wake(TunnelInstant const raw) noexcept -> std::optional<realtime::TaiClock::time_point>
    {
        reference_->service(raw);
        auto const tai = usable() ? tai_at(raw) : std::nullopt;
        if (!tai.has_value()) {
            wakes_with_no_time_ = (wakes_with_no_time_ == UINT64_MAX) ? UINT64_MAX : (wakes_with_no_time_ + 1);
        }
        return tai;
    }

    /// Wakes that got no time (at_wake()). Media thread.
    [[nodiscard]] auto wakes_with_no_time() const noexcept -> uint64_t { return wakes_with_no_time_; }

  private:
    [[nodiscard]] auto usable() const noexcept -> bool { return reference_->ready() && reference_->quality().mapping_settled; }

    [[nodiscard]] auto tai_at(TunnelInstant const raw) noexcept -> std::optional<realtime::TaiClock::time_point>
    {
        auto const wire = reference_->wire(raw);
        if (!wire.is_bounded()) {
            return std::nullopt;
        }
        return realtime::TaiClock::from_ns(udptun::WireTimeline::to_ns(wire.time));
    }

    std::unique_ptr<udptun::TimeReference> reference_;
    uint64_t wakes_with_no_time_{0};
};

}  // namespace statusbar::avb_entity
