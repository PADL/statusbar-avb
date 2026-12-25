#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_udptun_watch.hpp
/// @brief How the inter-site tunnel measures elapsed time, and the marks its two watchdogs keep.
///
/// The tunnel has two kinds of time. Absolute time, on its TAI timeline, stamps audio and
/// numbers the rendezvous window. Elapsed time is measured between two instants of
/// CLOCK_MONOTONIC_RAW that the media thread's wakes tell: the keepalive's rate limit, the
/// watch on what the peer sends, the window in which a source counts as streaming, and the
/// egress self-heal. A step of the system clock moves the first kind and none of the second.
///
/// Nothing here reads a clock or touches a socket.

#include "statusbar/realtime/realtime_clock.hpp"

#include <concepts>
#include <cstdint>
#include <optional>
#include <type_traits>

namespace statusbar::avb_entity {

/// An instant the tunnel measures elapsed time from or to.
using TunnelInstant = realtime::MonotonicRawClock::time_point;

/// A time point whose distance from another of its clock can be asked about.
template <typename T>
concept UdptunTimePoint = requires(T const& t) {
    { t.time_since_epoch() } -> std::convertible_to<realtime::Nanoseconds>;
};

/// Less than @p window has passed from @p mark to @p now. No mark is not within any window, and
/// neither is a pair of times too far apart for their difference to fit.
template <UdptunTimePoint TimePoint>
[[nodiscard]] constexpr auto udptun_within(
    std::optional<std::type_identity_t<TimePoint>> const mark, TimePoint const now, realtime::Nanoseconds const window) noexcept
    -> bool
{
    if (!mark.has_value()) {
        return false;
    }
    auto const since = realtime::checked_subtract(now.time_since_epoch(), mark->time_since_epoch());
    return since.has_value() && (*since < window);
}

/// More than @p limit has passed from @p mark to @p now. No mark counts as long ago, and so does
/// a pair of times too far apart for their difference to fit: what cannot be measured is not
/// taken as recent.
template <UdptunTimePoint TimePoint>
[[nodiscard]] constexpr auto udptun_longer_than(
    std::optional<std::type_identity_t<TimePoint>> const mark, TimePoint const now, realtime::Nanoseconds const limit) noexcept
    -> bool
{
    if (!mark.has_value()) {
        return true;
    }
    auto const since = realtime::checked_subtract(now.time_since_epoch(), mark->time_since_epoch());
    return !since.has_value() || (*since > limit);
}

/// The media thread's marks on one tunnel socket: when it came into use, when the peer was last
/// heard, and when a keepalive last went. UdptunTransport::service() keeps one and acts on what
/// it says.
///
/// A hole punched through a home NAT can take tens of seconds to open even when it will, so the
/// first datagram has a long grace. Once the peer has been heard, a much shorter silence means
/// the tunnel is gone.
class UdptunTunnelWatch
{
  public:
    /// The first datagram must come within this of the socket's coming into use.
    static constexpr realtime::Nanoseconds GRACE{45'000'000'000LL};
    /// A peer that was heard and then sends nothing for longer than this is gone.
    static constexpr realtime::Nanoseconds STALL{8'000'000'000LL};
    /// An idle source sends a keepalive when more than this has passed since the last. About
    /// 1 ms: a slow keepalive refreshes a NAT mapping but does not reliably open one.
    static constexpr realtime::Nanoseconds KEEPALIVE_GAP{1'000'000};

    /// A socket came into use at @p now, when @p any_rx datagrams had been counted. @p heard is
    /// set for a socket that is up from the start and has no first datagram to wait for.
    constexpr void install(TunnelInstant const now, uint64_t const any_rx, bool const heard) noexcept
    {
        installed_ = now;
        last_rx_ = now;
        rx_baseline_ = any_rx;
        heard_ = heard;
    }
    /// The socket is gone: nothing is watched until another comes into use.
    constexpr void clear() noexcept { installed_.reset(); }
    /// A socket is in use.
    [[nodiscard]] constexpr auto installed() const noexcept -> bool { return installed_.has_value(); }

    /// A keepalive is due at @p now, and is marked as sent then. None is due while the source
    /// is @p streaming: its audio keeps the pinhole open.
    [[nodiscard]] constexpr auto take_keepalive(bool const streaming, TunnelInstant const now) noexcept -> bool
    {
        if (streaming || !udptun_longer_than(last_keepalive_, now, KEEPALIVE_GAP)) {
            return false;
        }
        last_keepalive_ = now;
        return true;
    }

    /// @p any_rx datagrams have been counted by @p now: a count that moved means the peer was heard.
    constexpr void note_received(uint64_t const any_rx, TunnelInstant const now) noexcept
    {
        if (any_rx != rx_baseline_) {
            rx_baseline_ = any_rx;
            last_rx_ = now;
            heard_ = true;
        }
    }

    /// At @p now the tunnel is gone: no first datagram within GRACE, or a peer that was heard
    /// and has been silent for longer than STALL. A watch with no socket is never gone.
    [[nodiscard]] constexpr auto dead(TunnelInstant const now) const noexcept -> bool
    {
        if (!installed_.has_value()) {
            return false;
        }
        return heard_ ? udptun_longer_than(last_rx_, now, STALL) : udptun_longer_than(installed_, now, GRACE);
    }

  private:
    std::optional<TunnelInstant> installed_{};
    std::optional<TunnelInstant> last_rx_{};
    std::optional<TunnelInstant> last_keepalive_{};
    uint64_t rx_baseline_{0};
    bool heard_{false};
};

/// The egress self-heal's marks and its rule. It catches decoded tunnel audio arriving while the
/// egress plays none of it for a sustained time: a stale playout timeline, as the race between
/// the punch and the egress at start-up can leave. It is gated on decoded audio and not on
/// keepalives, so an idle tunnel does not trip it, and the start-up gap of the playout buffer is
/// far shorter than SILENT_LIMIT.
///
/// One reset of the playout anchor recovers the start-up race. If decoded audio keeps arriving
/// and the egress still plays nothing after several resets, the timeline itself cannot work, as
/// when the far end restarted onto a path with more latency than the playout buffer holds. Only
/// a fresh tunnel fixes that, and the transport's watch never asks for one because datagrams
/// still flow: so the rule escalates.
class UdptunEgressHeal
{
  public:
    /// What judge() found.
    enum class Verdict : uint8_t
    {
        healthy,  ///< nothing to do
        reset,    ///< reset the playout anchor
        escalate  ///< resets did not help: ask for a fresh tunnel
    };

    /// Decoded audio counts as arriving for this long after the last of it.
    static constexpr realtime::Nanoseconds AUDIO_WINDOW{1'000'000'000};
    /// Audio arriving and none played for longer than this is a stale timeline. It is also the
    /// wait from one reset to the next.
    static constexpr realtime::Nanoseconds SILENT_LIMIT{2'000'000'000};
    /// This many resets in a row with no audio played escalate.
    static constexpr int ESCALATE_AFTER = 3;

    /// A fresh tunnel socket at @p now, when the egress had played @p real_frames real frames.
    constexpr void fresh_tunnel(TunnelInstant const now, uint64_t const real_frames) noexcept
    {
        play_baseline_ = real_frames;
        last_play_ = now;
    }

    /// The media thread, each wake: by @p now, @p audio_rx audio datagrams have been decoded and
    /// @p real_frames real frames played. @p allow_escalate is clear where nothing can make a
    /// fresh tunnel; the rule then resets and never escalates.
    [[nodiscard]] constexpr auto judge(
        TunnelInstant const now, uint64_t const audio_rx, uint64_t const real_frames, bool const allow_escalate) noexcept -> Verdict
    {
        if (audio_rx != audio_rx_baseline_) {
            audio_rx_baseline_ = audio_rx;
            last_audio_ = now;
        }
        if (real_frames != play_baseline_) {
            return played(now, real_frames);
        }
        if (!udptun_within(last_audio_, now, AUDIO_WINDOW) || !udptun_longer_than(last_play_, now, SILENT_LIMIT)) {
            return Verdict::healthy;
        }
        last_play_ = now;  // the wait before the next look
        return (allow_escalate && escalates()) ? Verdict::escalate : Verdict::reset;
    }

  private:
    /// The egress played audio: the run of resets is over.
    constexpr auto played(TunnelInstant const now, uint64_t const real_frames) noexcept -> Verdict
    {
        play_baseline_ = real_frames;
        last_play_ = now;
        reset_streak_ = 0;
        return Verdict::healthy;
    }
    /// Counts one more reset with nothing played, and says whether that is enough of them.
    constexpr auto escalates() noexcept -> bool
    {
        reset_streak_ += 1;
        if (reset_streak_ < ESCALATE_AFTER) {
            return false;
        }
        reset_streak_ = 0;
        return true;
    }

    std::optional<TunnelInstant> last_play_{};   ///< when real egress frames last advanced
    std::optional<TunnelInstant> last_audio_{};  ///< when decoded tunnel audio last arrived
    uint64_t play_baseline_{0};                  ///< the real frames counted at last_play_
    uint64_t audio_rx_baseline_{0};              ///< the audio datagrams counted at last_audio_
    int reset_streak_{0};                        ///< resets in a row with nothing played
};

}  // namespace statusbar::avb_entity
