#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Socket / multicast / poll-fd helpers used by the udptun session
/// loop. Codec-agnostic; live in their own header so the templated
/// session code (udptun_session.hpp) doesn't drag the syscall surface
/// into every consumer.
///
/// Periodic timing in the session uses udptun::DeadlineTimer (computed
/// deadlines + poll() timeouts), not kernel timerfds — the loop is now
/// portable across Linux / macOS / BSD without needing per-OS timer fds.

#include "statusbar/net/net.hpp"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/udptun/udptun_time_source.hpp"
#include "statusbar/udptun/udptun_wire_time.hpp"

#include <poll.h>

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>

#include <sys/socket.h>

#if defined(__linux__)
namespace statusbar::gptp {
class SlaveSession;
}
#endif

namespace statusbar::udptun {

/// Apply a per-OS bind-to-interface sockopt to `fd` for `iface`. Empty
/// `iface` is a no-op. Linux uses SO_BINDTODEVICE; macOS / BSD use
/// IP_BOUND_IF / IPV6_BOUND_IF (chosen by `family`). Logs a warning to
/// stderr on failure but does not throw.
void bind_to_interface(int fd, int family, std::string const& iface);

/// Backwards-compatible alias for `bind_to_interface(fd, AF_INET, iface)`.
inline void bind_to_device(int fd, std::string const& iface)
{
    bind_to_interface(fd, AF_INET, iface);
}

/// True iff `addr` is in the IPv4 224.0.0.0/4 multicast range. AF_INET6
/// always returns false (IPv6 multicast not yet supported by these
/// helpers).
[[nodiscard]] auto is_ipv4_multicast(net::SocketAddress const& addr) -> bool;

/// True iff `a` and `b` share the same host IP address, ignoring port.
/// Used as a source-address gate on the RX path: NAT may rewrite the
/// peer's source port, so only the host is compared. Families must match;
/// AF_INET compares the 32-bit address, AF_INET6 the 128-bit address.
/// Any other / mismatched family returns false.
[[nodiscard]] auto same_host(net::SocketAddress const& a, net::SocketAddress const& b) -> bool;

/// Plausibility gate for an attacker-controlled wire presentation time
/// (Layer 2 of the RX hardening). The PT keys the redundancy slot map
/// (a negative value would index it out of bounds) and drives
/// self-redundancy scan() via last_rx_pt (an absurdly-future value would
/// loop ~forever). Real PTs are shared GPS-TAI ns close to the local
/// wire clock, so accept only `0 <= pt <= rx_wire + 5 s`. The 5 s ceiling
/// is far above any worst-case-latency window yet rejects INT64-scale
/// garbage; `rx_wire` is the receiver's local wire-clock ns for the
/// datagram.
[[nodiscard]] constexpr auto presentation_time_plausible(WireTime const pt, WireTime const rx_wire) noexcept -> bool
{
    constexpr realtime::Nanoseconds MAX_AHEAD{5'000'000'000};  // 5 s
    if (pt.time_since_epoch() < realtime::Nanoseconds::zero()) {
        return false;
    }
    // With no latest time that can be held, every time that can be is before it.
    auto const latest = realtime::checked_add(rx_wire.time_since_epoch(), MAX_AHEAD);
    return !latest.has_value() || (pt.time_since_epoch() <= *latest);
}

/// The same question in counts of nanoseconds, the form that came first.
[[nodiscard]] constexpr auto presentation_time_plausible(int64_t const pt_ns, int64_t const rx_wire_ns) noexcept -> bool
{
    return presentation_time_plausible(WireTimeline::from_ns(pt_ns), WireTimeline::from_ns(rx_wire_ns));
}

/// Join an IPv4 multicast group on `fd` and configure outgoing TTL +
/// loopback-suppression. `iface` selects the interface for the join;
/// if empty the kernel chooses. Returns true on success.
[[nodiscard]] auto configure_multicast(int fd, std::string const& iface, net::SocketAddress const& group, int ttl) -> bool;

/// The setsockopt() configure_multicast() sets each option with:
/// ::setsockopt, or a test's own, which sees each option without a socket.
using SetSocketOptionFn = int (*)(int fd, int level, int name, void const* value, socklen_t size);

/// configure_multicast(), each option set through @p set_option.
[[nodiscard]] auto configure_multicast(
    int fd, std::string const& iface, net::SocketAddress const& group, int ttl, SetSocketOptionFn set_option) -> bool;

/// The pollfd set for one session loop iteration. Capped at 2 (gptp +
/// udp); the templated session loop drives its periodic ticks via
/// DeadlineTimer rather than additional poll fds.
using SessionPollFds = sg14::inplace_vector<pollfd, 2>;

#if defined(__linux__)
/// Build the pollfd set for a session loop iteration. Order is:
/// gPTP session fds (if any), then udp_fd.
[[nodiscard]] auto build_pollfds(std::optional<gptp::SlaveSession> const& session, int udp_fd) noexcept -> SessionPollFds;
#endif

/// gPTP-less variant for non-Linux builds and Linux --no-gptp runs.
/// Always returns exactly one entry: udp_fd.
[[nodiscard]] auto build_pollfds_udp_only(int udp_fd) noexcept -> SessionPollFds;

/// Choose a grace window for "missing" packet accounting based on the
/// observed max RTT. Two RTTs of headroom catches normal jitter while
/// a 100 ms floor keeps the live counter stable on the very first
/// report tick before any RTT samples have been recorded.
[[nodiscard]] constexpr auto rtt_grace(realtime::Nanoseconds const observed_max_rtt) noexcept -> realtime::Nanoseconds
{
    constexpr realtime::Nanoseconds FLOOR{100'000'000};  // 100 ms
    if (observed_max_rtt <= realtime::Nanoseconds::zero()) {
        return FLOOR;
    }
    // Twice a round trip that cannot be doubled is the longest time there is.
    auto const doubled = realtime::checked_add(observed_max_rtt, observed_max_rtt);
    return std::max(doubled.value_or(realtime::Nanoseconds::max()), FLOOR);
}

/// The same in counts of nanoseconds, the form that came first.
[[nodiscard]] constexpr auto rtt_grace_ns(int64_t const observed_max_rtt_ns) noexcept -> int64_t
{
    return rtt_grace(realtime::Nanoseconds{observed_max_rtt_ns}).count();
}

/// A length of time a setting gives in microseconds. One too long to hold
/// in nanoseconds is the longest time there is.
[[nodiscard]] constexpr auto interval_from_us(uint64_t const microseconds) noexcept -> realtime::Nanoseconds
{
    constexpr uint64_t MOST = static_cast<uint64_t>(realtime::Nanoseconds::max().count()) / 1'000U;
    return (microseconds > MOST) ? realtime::Nanoseconds::max()
                                 : realtime::Nanoseconds{static_cast<int64_t>(microseconds * 1'000U)};
}

/// The instant @p by after @p at. Where the clock cannot hold it, the last
/// instant it can: a deadline there never comes.
[[nodiscard]] constexpr auto instant_after(
    realtime::MonotonicRawClock::time_point const at, realtime::Nanoseconds const by) noexcept
    -> realtime::MonotonicRawClock::time_point
{
    auto const sum = realtime::checked_add(at.time_since_epoch(), by);
    return sum ? realtime::MonotonicRawClock::time_point{*sum} : realtime::MonotonicRawClock::time_point::max();
}

/// The presentation time a packet is stamped with: the wire time it is
/// sent at and the worst-case latency after it. Nothing when the wire's
/// timeline cannot hold it.
[[nodiscard]] constexpr auto presentation_time_after(WireTime const wire, realtime::Nanoseconds const worst_case_latency) noexcept
    -> std::optional<WireTime>
{
    auto const sum = realtime::checked_add(wire.time_since_epoch(), worst_case_latency);
    return sum ? std::optional<WireTime>{WireTime{*sum}} : std::nullopt;
}

/// How long after its stamp @p presentation_time a packet arrived at
/// @p arrival, with @p added put back: the worst-case latency the sender
/// stamped ahead by, which makes it the time on the way. Below zero when
/// the packet was early. Nothing when the figure cannot be held.
[[nodiscard]] constexpr auto time_on_the_way(
    WireTime const presentation_time, WireTime const arrival, realtime::Nanoseconds const added) noexcept
    -> std::optional<realtime::Nanoseconds>
{
    auto const lateness = realtime::checked_subtract(arrival.time_since_epoch(), presentation_time.time_since_epoch());
    return lateness ? realtime::checked_add(*lateness, added) : std::nullopt;
}

/// Whether the WAN timer's thread locks the process's memory when it
/// starts (realtime::TimerConfig::lock_memory). @p wan_timer_lock_memory
/// is the timer's own setting (wan_timer.lock_memory). With the ptp4l time
/// source, memory locking is the PTP setup's: it locks the whole process
/// once unless told not to (ptp.no-mlock), and a timer that locked again
/// behind that flag would undo it, so the flag rules there. The other
/// sources have no such step and the timer's own setting stands.
[[nodiscard]] inline auto wan_timer_locks_memory(TimeSourceConfig const& time_source, bool const wan_timer_lock_memory) noexcept
    -> bool
{
#if defined(__linux__)
    if (time_source.kind == TimeSourceKind::Ptp4l) {
        return wan_timer_lock_memory && time_source.ptp4l.lock_memory;
    }
#endif
    (void)time_source;
    return wan_timer_lock_memory;
}

/// The warm-up rule for a gPTP slave's time bridge: it is stable once the window is full of
/// anchors and the next one finds the window's rates within @p rate_spread_ppt of each other and
/// its offsets within @p offset_spread_ns. During the servo's pull-in the bridge's rate swings by
/// tens of ppm from one anchor to the next, and a time made through it then is wrong by far more
/// than a measurement can stand.
class BridgeStabilityWindow
{
  public:
    static constexpr size_t MAX_SAMPLES = 128;

    /// @param samples how many anchors the window holds: at least 1, at most MAX_SAMPLES.
    constexpr BridgeStabilityWindow(int const samples, int64_t const rate_spread_ppt, int64_t const offset_spread_ns) noexcept
        : size_{static_cast<size_t>(std::clamp(samples, 1, static_cast<int>(MAX_SAMPLES)))}
        , rate_spread_ppt_{rate_spread_ppt}
        , offset_spread_ns_{offset_spread_ns}
    {}

    /// Takes what the bridge says now. An anchor of 0, or the one last taken, is no new sample.
    /// @return true when this anchor is a new one, the window was already full, and its spreads
    /// with this anchor in it are inside the limits.
    [[nodiscard]] constexpr auto add(int64_t const anchor_gptp_ns, int64_t const rate_ppt, int64_t const offset_ns) noexcept -> bool
    {
        if ((anchor_gptp_ns == 0) || (anchor_gptp_ns == last_anchor_gptp_ns_)) {
            return false;
        }
        last_anchor_gptp_ns_ = anchor_gptp_ns;
        rates_ppt_[next_] = rate_ppt;
        offsets_ns_[next_] = offset_ns;
        next_ = (next_ + 1) % size_;
        return was_full() && spreads_inside();
    }

    [[nodiscard]] constexpr auto size() const noexcept -> size_t { return size_; }

  private:
    /// Whether the window was full before this sample; counts the sample when it was not.
    [[nodiscard]] constexpr auto was_full() noexcept -> bool
    {
        if (filled_ < size_) {
            ++filled_;
            return false;
        }
        return true;
    }

    [[nodiscard]] constexpr auto spreads_inside() const noexcept -> bool
    {
        auto const rates = std::span{rates_ppt_}.first(size_);
        auto const offsets = std::span{offsets_ns_}.first(size_);
        auto const [rate_min, rate_max] = std::minmax_element(rates.begin(), rates.end());
        auto const [offset_min, offset_max] = std::minmax_element(offsets.begin(), offsets.end());
        return ((*rate_max - *rate_min) <= rate_spread_ppt_) && ((*offset_max - *offset_min) <= offset_spread_ns_);
    }

    size_t size_;
    int64_t rate_spread_ppt_;
    int64_t offset_spread_ns_;
    std::array<int64_t, MAX_SAMPLES> rates_ppt_{};
    std::array<int64_t, MAX_SAMPLES> offsets_ns_{};
    size_t next_{0};
    size_t filled_{0};
    int64_t last_anchor_gptp_ns_{0};
};

}  // namespace statusbar::udptun
