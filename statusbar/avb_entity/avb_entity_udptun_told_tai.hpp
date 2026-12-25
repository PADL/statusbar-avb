#pragma once
// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The tunnel's absolute time for a thread that is not the media thread, and
/// the rendezvous window that both ends of a tunnel work out from it.
///
/// The media thread's wake asks the entity's time reference and tells the
/// tunnel the TAI of its instant. The hole-punch worker needs the TAI too, on
/// its own thread and long after a wake: it gets the last pair told, carried
/// forward on CLOCK_MONOTONIC_RAW, which it reads itself. It reads no absolute
/// clock.
///
/// TunnelTai is what a wake is given: the time, whether the reference
/// vouches for it, and whether it is the held one (TunnelHold) in place of
/// a time of the reference's own.

#include "statusbar/avb_entity/avb_entity_udptun_watch.hpp"
#include "statusbar/realtime/realtime_clock.hpp"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <limits>
#include <optional>

namespace statusbar::avb_entity {

/// The tunnel's TAI at one instant, as the entity's tunnel clock gave it.
struct TunnelTai
{
    /// The time; nothing while there is none to give
    std::optional<realtime::TaiClock::time_point> time{};

    /// The reference's worst-case error for the time is within the tunnel's
    /// limit (Config::udptun_max_tai_error_ns). Never set with no time.
    bool certain{false};

    /// The time is the held one: the last the reference vouched for, carried
    /// on by CLOCK_MONOTONIC_RAW. Never set with no time, and never with
    /// `certain`.
    bool held{false};

    /// What a wake was given.
    enum class Kind : uint8_t
    {
        none,     ///< no time
        vouched,  ///< a time the reference vouches for
        held,     ///< the held time
        doubted,  ///< the reference's own time, not vouched for
    };

    /// Which of them this is.
    [[nodiscard]] constexpr auto kind() const noexcept -> Kind
    {
        if (!time.has_value()) {
            return Kind::none;
        }
        if (certain) {
            return Kind::vouched;
        }
        return held ? Kind::held : Kind::doubted;
    }

    /// A time the reference vouches for.
    [[nodiscard]] static constexpr auto vouched(realtime::TaiClock::time_point const tai) noexcept -> TunnelTai
    {
        return {.time = tai, .certain = true};
    }

    /// A time the reference gives and does not vouch for.
    [[nodiscard]] static constexpr auto doubted(realtime::TaiClock::time_point const tai) noexcept -> TunnelTai
    {
        return {.time = tai, .certain = false};
    }

    /// The held time, in place of one the reference vouches for.
    [[nodiscard]] static constexpr auto held_at(realtime::TaiClock::time_point const tai) noexcept -> TunnelTai
    {
        return {.time = tai, .certain = false, .held = true};
    }

    /// The same reading @p later on: a packet slot's time from its wake's. No time when this has
    /// none, and when the later time is out of the clock's reach.
    [[nodiscard]] constexpr auto later_by(realtime::Nanoseconds const later) const noexcept -> TunnelTai
    {
        auto const moved = time.has_value() ? realtime::checked_add(time->time_since_epoch(), later) : std::nullopt;
        return moved.has_value() ? TunnelTai{.time = realtime::TaiClock::time_point{*moved}, .certain = certain, .held = held}
                                 : TunnelTai{};
    }
};

/// TAI as a wake last told it, asked at any later instant from any thread.
/// One atomic holds TAI less CLOCK_MONOTONIC_RAW, so what is read is always
/// one wake's pair, whole. Between the wake and the asking the two clocks
/// drift apart by their rate difference only.
class ToldTunnelTai
{
  public:
    /// The media thread: the TAI @p tai belongs to the instant @p raw. A pair
    /// whose difference cannot be held changes nothing.
    void tell(TunnelInstant const raw, realtime::TaiClock::time_point const tai) noexcept
    {
        auto const ahead = realtime::checked_subtract(tai.time_since_epoch(), raw.time_since_epoch());
        if (ahead.has_value() && (ahead->count() != NONE)) {
            tai_less_raw_ns_.store(ahead->count(), std::memory_order_relaxed);
        }
    }
    /// The media thread, each wake: the wake at @p raw had the TAI @p tai. A
    /// wake with no time changes nothing: the pair told before goes on.
    void tell(TunnelInstant const raw, std::optional<realtime::TaiClock::time_point> const tai) noexcept
    {
        if (tai.has_value()) {
            tell(raw, *tai);
        }
    }

    /// The TAI at @p raw by the pair last told. Nothing before the first
    /// pair, and nothing for an instant whose TAI cannot be held. Any thread.
    [[nodiscard]] auto at(TunnelInstant const raw) const noexcept -> std::optional<realtime::TaiClock::time_point>
    {
        int64_t const ahead = tai_less_raw_ns_.load(std::memory_order_relaxed);
        if (ahead == NONE) {
            return std::nullopt;
        }
        auto const tai = realtime::checked_add(raw.time_since_epoch(), realtime::Nanoseconds{ahead});
        return tai.has_value() ? std::optional{realtime::TaiClock::from_ns(tai->count())} : std::nullopt;
    }

  private:
    static constexpr int64_t NONE{std::numeric_limits<int64_t>::min()};

    std::atomic<int64_t> tai_less_raw_ns_{NONE};
};

/// How long one rendezvous window is. Both ends try the same session
/// identifier within a window, and a new one in the next.
inline constexpr realtime::Nanoseconds PUNCH_WINDOW{15'000'000'000};

/// A rendezvous window: which one, and how long until the next begins.
struct PunchWindow
{
    int64_t number{0};
    realtime::Nanoseconds left{PUNCH_WINDOW};
};

/// The window that the TAI time @p now is in. A time at or before the epoch
/// is the first window, whole. The division and the remainder are by the
/// window's length, which is not zero, and what is left is within one window.
[[nodiscard]] constexpr auto punch_window_at(realtime::TaiClock::time_point const now) noexcept -> PunchWindow
{
    int64_t const ns = realtime::TaiClock::to_ns(now);
    if (ns <= 0) {
        return {};
    }
    return {.number = ns / PUNCH_WINDOW.count(), .left = PUNCH_WINDOW - realtime::Nanoseconds{ns % PUNCH_WINDOW.count()}};
}

/// How long a rendezvous may take in a window with @p left to go: what is
/// left less one second, and never under 3 s or over 12 s.
[[nodiscard]] constexpr auto punch_timeout_ms(realtime::Nanoseconds const left) noexcept -> uint32_t
{
    constexpr int64_t SECOND_NS{1'000'000'000};
    constexpr int64_t LEAST_NS{3 * SECOND_NS};
    constexpr int64_t MOST_NS{12 * SECOND_NS};
    // Bounded first, so the second comes off a length that is known to hold it.
    int64_t const bounded_ns = std::clamp<int64_t>(left.count(), LEAST_NS + SECOND_NS, MOST_NS + SECOND_NS);
    return static_cast<uint32_t>((bounded_ns - SECOND_NS) / 1'000'000);
}

/// What is left of a wait of @p left after sleeping @p slept of it: never
/// less than nothing.
[[nodiscard]] constexpr auto punch_wait_after(realtime::Nanoseconds const left, realtime::Nanoseconds const slept) noexcept
    -> realtime::Nanoseconds
{
    auto const rest = realtime::checked_subtract(left, slept);
    return (rest.has_value() && (*rest > realtime::Nanoseconds::zero())) ? *rest : realtime::Nanoseconds::zero();
}

}  // namespace statusbar::avb_entity
