#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The absolute time a tunnel session is handed.
///
/// A session measures every interval on CLOCK_MONOTONIC_RAW, which it reads
/// itself. What a RAW instant is in absolute time it asks a TimeReference:
/// the wire time there, how well that is known, and which of the reference's
/// timelines it is on. The session builds no time source and reads no
/// absolute clock. The references are the code that does: the gPTP slave's
/// bridge, the PHC that ptp4l keeps, the system clock, and the GPS-TAI
/// mapping on top of one of them. Each is in its own file, and a build
/// option decides whether the ones that need a platform's library are built.
///
/// A program offers the references it has to a TimeReferenceMenu under their
/// names, and its configuration picks one by name.

#include "statusbar/realtime/realtime.hpp"
#include "statusbar/realtime/realtime_clock_line.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/status/status.hpp"
#include "statusbar/udptun/udptun_wire_time.hpp"

#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace statusbar::udptun {

/// How well a time reference is known: what a session's gate judges and its
/// report prints.
struct TimeReferenceQuality
{
    /// The master link's quality: the gPTP slave's bridge, or the PHC
    /// bridge. Not looked at without one.
    realtime::ClockQuality link{};

    /// The system clock's quality, where the wire time is made from that
    /// clock. Not looked at otherwise.
    realtime::ClockQuality utc{};

    /// Whether there is a master link.
    bool has_link{false};

    /// Whether the wire time is made from the system clock.
    bool tracks_utc{false};

    /// Times the mapping to TAI found itself wrong and widened its own
    /// uncertainty. Zero without a mapping.
    uint64_t mapping_self_corrections{0};

    /// What the mapping to TAI added to the master's time at its last pair.
    /// Zero without a mapping, and before its first pair.
    realtime::Nanoseconds mapping_shift{0};

    /// Publishes of the link's line that replaced one nobody had read yet.
    /// Nothing without a link.
    std::optional<uint64_t> line_overruns{};
};

/// One source of absolute time, as a session uses it. The session calls
/// every member from its packet thread, apart from the calls it makes before
/// that thread starts and after it has stopped.
class TimeReference
{
  public:
    /// The clock of the line a realtime timer sleeps on (timer_line()).
    using TimerClock = realtime::GptpClock0;

    /// A published line from CLOCK_MONOTONIC_RAW to TimerClock.
    using TimerLine = realtime::PublishedLine<realtime::LineClock<TimerClock>::line_type>;

    TimeReference() = default;
    virtual ~TimeReference() = default;
    TimeReference(TimeReference const&) = delete;
    auto operator=(TimeReference const&) -> TimeReference& = delete;
    TimeReference(TimeReference&&) = delete;
    auto operator=(TimeReference&&) -> TimeReference& = delete;

    /// For the report and the log.
    [[nodiscard]] virtual auto name() const noexcept -> std::string_view = 0;

    /// The wire time at @p raw, its worst-case error, and the timeline it is
    /// on. A reference that knows no time yet claims no accuracy.
    /// @param raw The CLOCK_MONOTONIC_RAW instant the time is wanted at
    [[nodiscard]] virtual auto wire(realtime::MonotonicRawClock::time_point raw) noexcept -> BoundedWireTime = 0;

    /// The reference's own work, once in each pass of the session's loop:
    /// it serves its sockets and takes a reading when one is due.
    /// @param raw The CLOCK_MONOTONIC_RAW instant of the pass
    virtual void service(realtime::MonotonicRawClock::time_point raw) noexcept = 0;

    /// Whether the reference has settled enough for a realtime loop to start
    /// on it. Once true it stays true.
    [[nodiscard]] virtual auto ready() const noexcept -> bool = 0;

    /// How well the reference is known now.
    [[nodiscard]] virtual auto quality() const noexcept -> TimeReferenceQuality = 0;

    /// The sockets the session's poll() must wake on, so that service() is
    /// called when one has something to read. None for most references.
    [[nodiscard]] virtual auto wait_on() const noexcept -> std::span<int const> = 0;

    /// The run is over: the reference ends its own protocol work. wire() and
    /// quality() go on answering, coasting on what was known.
    virtual void stop() noexcept = 0;

    /// The line from CLOCK_MONOTONIC_RAW to the master's clock, for a
    /// realtime timer that sleeps on the master's time and a send cursor
    /// that runs on it. Null where the reference has no such line; the
    /// session then runs its polling loop. This part goes when the timer
    /// runs on CLOCK_MONOTONIC_RAW.
    [[nodiscard]] virtual auto timer_line() const noexcept -> TimerLine const* = 0;
};

/// The time references a program offers, each under a name. What is offered
/// is what the build has; the configuration picks one of them.
class TimeReferenceMenu
{
  public:
    /// Makes one reference, or says why it could not. A maker keeps only
    /// pointers to its settings, which must outlive the menu.
    using Maker = sg14::inplace_function<StatusValue<std::unique_ptr<TimeReference>>(), 32>;

    /// Offer @p maker under @p name. A name already offered keeps its first
    /// maker.
    void offer(std::string_view name, Maker maker);

    /// Whether @p name was offered.
    [[nodiscard]] auto offers(std::string_view name) const noexcept -> bool;

    /// Make the reference offered under @p name. A name that was not offered
    /// is std::errc::not_supported, and names() says what could be asked for.
    [[nodiscard]] auto make(std::string_view name) const -> StatusValue<std::unique_ptr<TimeReference>>;

    /// Every name offered, in the order offered, with ", " between them.
    [[nodiscard]] auto names() const -> std::string;

  private:
    struct Entry
    {
        std::string name;
        Maker maker;
    };

    [[nodiscard]] auto find(std::string_view name) const noexcept -> Entry const*;

    std::vector<Entry> entries_{};
};

}  // namespace statusbar::udptun
