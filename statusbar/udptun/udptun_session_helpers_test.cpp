// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Regression tests for the RX-path hardening (session C1 fix):
//   - same_host(): the Layer 1 source-address gate predicate.
//   - presentation_time_plausible(): the Layer 2 wire-PT plausibility gate
//     that keeps an attacker-controlled presentation time from indexing the
//     redundancy slot map out of bounds / driving scan() ~forever.

#include "statusbar/udptun/udptun_session_helpers.hpp"

#include "statusbar/net/net.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/udptun/udptun_wire_time.hpp"

#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

using namespace statusbar;

TEST(session_helpers, same_host_matches_ipv4_ignoring_port)
{
    auto const a = net::SocketAddress::ipv4(192, 0, 2, 10, 17220);
    auto const b_same_ip_diff_port = net::SocketAddress::ipv4(192, 0, 2, 10, 40000);
    auto const c_diff_ip = net::SocketAddress::ipv4(192, 0, 2, 11, 17220);

    // NAT may rewrite the source port, so host-only match must hold.
    EXPECT_TRUE(udptun::same_host(a, b_same_ip_diff_port));
    EXPECT_FALSE(udptun::same_host(a, c_diff_ip));
}

TEST(session_helpers, same_host_rejects_family_mismatch_and_invalid)
{
    auto const v4 = net::SocketAddress::ipv4(198, 51, 100, 7, 17220);
    auto const v6 = net::SocketAddress::ipv6_loopback(17220);
    net::SocketAddress const invalid{};

    EXPECT_FALSE(udptun::same_host(v4, v6));
    EXPECT_FALSE(udptun::same_host(v4, invalid));
    EXPECT_FALSE(udptun::same_host(invalid, invalid));
}

TEST(session_helpers, same_host_matches_ipv6)
{
    auto const a = net::SocketAddress::ipv6_loopback(17220);
    auto const b = net::SocketAddress::ipv6_loopback(40000);
    EXPECT_TRUE(udptun::same_host(a, b));
}

TEST(session_helpers, presentation_time_rejects_negative)
{
    // The exact attack: a high-bit-set wire timestamp is negative and would
    // index the slot map out of bounds. Must be rejected at any rx clock.
    constexpr int64_t rx = 1'800'000'000'000'000'000;  // ~2026 TAI ns
    EXPECT_FALSE(udptun::presentation_time_plausible(-1, rx));
    EXPECT_FALSE(udptun::presentation_time_plausible(std::numeric_limits<int64_t>::min(), rx));
}

TEST(session_helpers, presentation_time_rejects_absurd_future)
{
    // INT64_MAX would make self_redundancy scan() iterate ~forever.
    constexpr int64_t rx = 1'800'000'000'000'000'000;
    EXPECT_FALSE(udptun::presentation_time_plausible(std::numeric_limits<int64_t>::max(), rx));
    // Just past the 5 s ceiling is rejected; just under is accepted.
    EXPECT_FALSE(udptun::presentation_time_plausible(rx + 5'000'000'001, rx));
    EXPECT_TRUE(udptun::presentation_time_plausible(rx + 4'999'999'999, rx));
}

TEST(session_helpers, presentation_time_accepts_realistic)
{
    constexpr int64_t rx = 1'800'000'000'000'000'000;
    // A frame slightly ahead of the local wire clock (WCL - transit) and
    // one slightly behind (normal lateness) are both plausible.
    EXPECT_TRUE(udptun::presentation_time_plausible(rx + 20'000'000, rx));   // +20 ms
    EXPECT_TRUE(udptun::presentation_time_plausible(rx - 100'000'000, rx));  // -100 ms
    EXPECT_TRUE(udptun::presentation_time_plausible(0, rx));
    EXPECT_TRUE(udptun::presentation_time_plausible(rx, rx));
}

TEST(session_helpers, the_wan_timer_locks_memory_on_its_own_setting_with_a_gptp_source)
{
    // No ptp4l setup locks the process for a gPTP-slave session: the
    // timer's wan_timer.lock_memory is the only say.
    udptun::TimeSourceConfig ts{};
    ts.kind = udptun::TimeSourceKind::GptpSlave;
    EXPECT_TRUE(udptun::wan_timer_locks_memory(ts, true));
    EXPECT_FALSE(udptun::wan_timer_locks_memory(ts, false));
    ts.kind = udptun::TimeSourceKind::Realtime;
    EXPECT_TRUE(udptun::wan_timer_locks_memory(ts, true));
}

TEST(session_helpers, ptp_no_mlock_keeps_the_wan_timer_from_locking_memory)
{
#if defined(__linux__)
    // The ptp4l setup locks the process once, or not at all with
    // ptp.no-mlock; the timer must not lock behind that flag.
    udptun::TimeSourceConfig ts{};
    ts.kind = udptun::TimeSourceKind::Ptp4l;
    ts.ptp4l.lock_memory = true;
    EXPECT_TRUE(udptun::wan_timer_locks_memory(ts, true));
    EXPECT_FALSE(udptun::wan_timer_locks_memory(ts, false));
    ts.ptp4l.lock_memory = false;
    EXPECT_FALSE(udptun::wan_timer_locks_memory(ts, true));
    EXPECT_FALSE(udptun::wan_timer_locks_memory(ts, false));
#else
    SKIP("the ptp4l time source is Linux-only");
#endif
}

//
// configure_multicast(): the options it sets, seen through its set_option
// seam, with no socket.
//

namespace {

/// One option as configure_multicast() set it.
struct SetOption
{
    int level{};
    int name{};
    socklen_t size{};
    int int_value{-1};     ///< for an int-sized option
    uint32_t group_be{0};  ///< for IP_ADD_MEMBERSHIP, the group, network order
};

/// What record_option() has seen, and the option name it refuses.
struct Recorder
{
    std::vector<SetOption> options{};
    int refused_name{-1};
};

auto recorder() -> Recorder&
{
    static Recorder r{};
    return r;
}

auto record_option(int /*fd*/, int level, int name, void const* value, socklen_t size) -> int
{
    SetOption seen{.level = level, .name = name, .size = size};
    if (size == sizeof(int)) {
        seen.int_value = *static_cast<int const*>(value);
    }
    if (name == IP_ADD_MEMBERSHIP) {
        seen.group_be = static_cast<ip_mreq const*>(value)->imr_multiaddr.s_addr;
    }
    recorder().options.push_back(seen);
    return name == recorder().refused_name ? -1 : 0;
}

auto find_option(int const name) -> SetOption const*
{
    for (auto const& o : recorder().options) {
        if (o.name == name && o.level == IPPROTO_IP) {
            return &o;
        }
    }
    return nullptr;
}

auto const kGroup = net::SocketAddress::ipv4(239, 255, 42, 7, 17220);

}  // namespace

TEST(session_helpers, configure_multicast_joins_the_group_then_sets_the_ttl_and_no_loopback)
{
    recorder() = Recorder{};
    EXPECT_TRUE(udptun::configure_multicast(3, "", kGroup, 5, &record_option));

    auto const* join = find_option(IP_ADD_MEMBERSHIP);
    auto const* ttl = find_option(IP_MULTICAST_TTL);
    auto const* loop = find_option(IP_MULTICAST_LOOP);
    EXPECT_TRUE(join != nullptr && join->group_be == htonl(0xEFFF2A07U));
    EXPECT_TRUE(ttl != nullptr && ttl->int_value == 5);
    EXPECT_TRUE(loop != nullptr && loop->int_value == 0);
    // No interface named: the kernel picks the one to send on.
    EXPECT_TRUE(find_option(IP_MULTICAST_IF) == nullptr);
    EXPECT_EQ(recorder().options.size(), size_t{3});
    EXPECT_EQ(recorder().options.front().name, IP_ADD_MEMBERSHIP);
}

TEST(session_helpers, configure_multicast_refused_the_group_sets_nothing_more_and_fails)
{
    recorder() = Recorder{.refused_name = IP_ADD_MEMBERSHIP};
    EXPECT_FALSE(udptun::configure_multicast(3, "", kGroup, 5, &record_option));
    EXPECT_EQ(recorder().options.size(), size_t{1});
}

TEST(session_helpers, configure_multicast_refused_the_ttl_still_turns_loopback_off)
{
    recorder() = Recorder{.refused_name = IP_MULTICAST_TTL};
    EXPECT_TRUE(udptun::configure_multicast(3, "", kGroup, 9, &record_option));
    auto const* loop = find_option(IP_MULTICAST_LOOP);
    EXPECT_TRUE(loop != nullptr && loop->int_value == 0);
}

// The window holds what it was asked for, between one anchor and its most.
static_assert(udptun::BridgeStabilityWindow{16, 0, 0}.size() == 16);
static_assert(udptun::BridgeStabilityWindow{0, 0, 0}.size() == 1);
static_assert(udptun::BridgeStabilityWindow{-5, 0, 0}.size() == 1);
static_assert(udptun::BridgeStabilityWindow{1000, 0, 0}.size() == udptun::BridgeStabilityWindow::MAX_SAMPLES);

// A steady bridge is stable on the first anchor after the window has filled, and no sooner.
TEST(bridge_stability, a_steady_bridge_is_stable_one_anchor_after_the_window_fills)
{
    udptun::BridgeStabilityWindow window{4, 3'000'000, 100'000};
    for (int64_t anchor = 1; anchor <= 4; ++anchor) {
        EXPECT_FALSE(window.add(anchor * 125'000'000, 50'000'000, 7'000'000'000));
    }
    // The rate and the offset are far from zero and steady: only their spread counts.
    EXPECT_TRUE(window.add(5 * 125'000'000, 50'000'000, 7'000'000'000));
}

// No anchor yet, or the anchor already taken, is not a sample: the window does not fill on it.
TEST(bridge_stability, the_same_anchor_twice_or_none_is_one_sample)
{
    udptun::BridgeStabilityWindow window{2, 3'000'000, 100'000};
    EXPECT_FALSE(window.add(0, 0, 0));
    EXPECT_FALSE(window.add(100, 0, 0));
    for (int i = 0; i < 10; ++i) {
        EXPECT_FALSE(window.add(100, 0, 0));
        EXPECT_FALSE(window.add(0, 0, 0));
    }
    EXPECT_FALSE(window.add(200, 0, 0));
    EXPECT_TRUE(window.add(300, 0, 0));
}

// A rate spread at the limit is stable and one part over it is not; the same for the offset.
TEST(bridge_stability, the_spreads_are_held_to_their_limits)
{
    auto const stable_with = [](int64_t const rate_step, int64_t const offset_step) -> bool {
        udptun::BridgeStabilityWindow window{3, 3'000'000, 100'000};
        (void)window.add(1, 0, 0);  // fills the window: the result is false by rule
        (void)window.add(2, 0, 0);
        (void)window.add(3, 0, 0);
        return window.add(4, rate_step, offset_step);
    };
    EXPECT_TRUE(stable_with(3'000'000, 100'000));
    EXPECT_FALSE(stable_with(3'000'001, 100'000));
    EXPECT_FALSE(stable_with(3'000'000, 100'001));
    EXPECT_TRUE(stable_with(-3'000'000, -100'000));
    EXPECT_FALSE(stable_with(-3'000'001, 0));
    EXPECT_FALSE(stable_with(0, -100'001));
}

// The window slides: a swing leaves it only when as many steady anchors as it holds have come after.
TEST(bridge_stability, a_swing_keeps_the_bridge_unstable_until_it_has_left_the_window)
{
    udptun::BridgeStabilityWindow window{3, 3'000'000, 100'000};
    int64_t anchor = 0;
    for (int i = 0; i < 4; ++i) {
        (void)window.add(++anchor, 0, 0);  // steady: stable on the fourth
    }
    EXPECT_FALSE(window.add(++anchor, 40'000'000, 0));  // a 40 ppm swing
    EXPECT_FALSE(window.add(++anchor, 0, 0));
    EXPECT_FALSE(window.add(++anchor, 0, 0));
    EXPECT_TRUE(window.add(++anchor, 0, 0));  // the swing is the fourth back and is out
}

// A window of one anchor compares each anchor with itself: stable from the second on.
TEST(bridge_stability, a_window_of_one_is_stable_from_the_second_anchor)
{
    udptun::BridgeStabilityWindow window{0, 0, 0};
    EXPECT_FALSE(window.add(1, 5'000'000, 900));
    EXPECT_TRUE(window.add(2, -5'000'000, -900));
}

// The typed form asks the same of two wire times.
TEST(session_helpers, a_wire_time_is_plausible_from_zero_to_five_seconds_past_the_arrival)
{
    using udptun::WireTimeline;
    auto const rx = WireTimeline::from_ns(1'800'000'000'000'000'000);
    EXPECT_TRUE(udptun::presentation_time_plausible(WireTimeline::from_ns(0), rx));
    EXPECT_TRUE(udptun::presentation_time_plausible(rx, rx));
    EXPECT_TRUE(udptun::presentation_time_plausible(rx + realtime::Nanoseconds{5'000'000'000}, rx));
    EXPECT_FALSE(udptun::presentation_time_plausible(rx + realtime::Nanoseconds{5'000'000'001}, rx));
    EXPECT_FALSE(udptun::presentation_time_plausible(WireTimeline::from_ns(-1), rx));
}

// An arrival within five seconds of the largest time there is: the ceiling cannot be held, and
// no sum is made that does not fit. Every time from zero up is before it.
TEST(session_helpers, the_ceiling_past_the_largest_time_is_not_summed)
{
    constexpr int64_t last = std::numeric_limits<int64_t>::max();
    EXPECT_TRUE(udptun::presentation_time_plausible(last, last));
    EXPECT_TRUE(udptun::presentation_time_plausible(last, last - 4'000'000'000));
    EXPECT_FALSE(udptun::presentation_time_plausible(last, last - 5'000'000'001));
    EXPECT_FALSE(udptun::presentation_time_plausible(-1, last));
}

// The grace for calling a packet missing is twice the longest round trip seen, and never under
// 100 ms.
TEST(session_helpers, the_grace_is_twice_the_longest_round_trip_with_a_floor)
{
    using realtime::Nanoseconds;
    EXPECT_TRUE(udptun::rtt_grace(Nanoseconds{0}) == Nanoseconds{100'000'000});
    EXPECT_TRUE(udptun::rtt_grace(Nanoseconds{-7}) == Nanoseconds{100'000'000});
    EXPECT_TRUE(udptun::rtt_grace(Nanoseconds::min()) == Nanoseconds{100'000'000});  // nothing below zero is doubled
    EXPECT_TRUE(udptun::rtt_grace(Nanoseconds{50'000'000}) == Nanoseconds{100'000'000});
    EXPECT_TRUE(udptun::rtt_grace(Nanoseconds{50'000'001}) == Nanoseconds{100'000'002});
    EXPECT_TRUE(udptun::rtt_grace(Nanoseconds{300'000'000}) == Nanoseconds{600'000'000});
    EXPECT_EQ(udptun::rtt_grace_ns(300'000'000), int64_t{600'000'000});
    EXPECT_EQ(udptun::rtt_grace_ns(0), int64_t{100'000'000});
}

// A round trip too long to double: the grace is the longest time there is, and nothing is
// doubled that does not fit.
TEST(session_helpers, a_round_trip_too_long_to_double_gives_the_longest_grace)
{
    using realtime::Nanoseconds;
    constexpr int64_t half = std::numeric_limits<int64_t>::max() / 2;
    EXPECT_TRUE(udptun::rtt_grace(Nanoseconds{half}) == Nanoseconds{2 * half});
    EXPECT_TRUE(udptun::rtt_grace(Nanoseconds{half + 1}) == Nanoseconds::max());
    EXPECT_TRUE(udptun::rtt_grace(Nanoseconds::max()) == Nanoseconds::max());
    EXPECT_EQ(udptun::rtt_grace_ns(std::numeric_limits<int64_t>::max()), std::numeric_limits<int64_t>::max());
}

TEST(session_helpers, a_setting_in_microseconds_becomes_a_length_of_time)
{
    using realtime::Nanoseconds;
    constexpr uint64_t most = static_cast<uint64_t>(std::numeric_limits<int64_t>::max()) / 1'000U;
    EXPECT_TRUE(udptun::interval_from_us(0) == Nanoseconds{0});
    EXPECT_TRUE(udptun::interval_from_us(1'000) == Nanoseconds{1'000'000});
    EXPECT_TRUE(udptun::interval_from_us(most) == Nanoseconds{static_cast<int64_t>(most * 1'000U)});
    EXPECT_TRUE(udptun::interval_from_us(most + 1) == Nanoseconds::max());
    EXPECT_TRUE(udptun::interval_from_us(std::numeric_limits<uint64_t>::max()) == Nanoseconds::max());
}

TEST(session_helpers, the_instant_after_another_stops_at_the_last_the_clock_holds)
{
    using realtime::MonotonicRawClock;
    using realtime::Nanoseconds;
    auto const at = MonotonicRawClock::from_ns(100);
    EXPECT_TRUE(udptun::instant_after(at, Nanoseconds{50}) == MonotonicRawClock::from_ns(150));
    EXPECT_TRUE(udptun::instant_after(at, Nanoseconds{-150}) == MonotonicRawClock::from_ns(-50));
    EXPECT_TRUE(udptun::instant_after(at, Nanoseconds::max()) == MonotonicRawClock::time_point::max());
    EXPECT_TRUE(
        udptun::instant_after(MonotonicRawClock::time_point::max(), Nanoseconds{1}) == MonotonicRawClock::time_point::max());
}

TEST(session_helpers, the_presentation_time_is_the_wire_time_and_the_latency_after_it)
{
    using realtime::Nanoseconds;
    using udptun::WireTimeline;
    auto const wire = WireTimeline::from_ns(1'800'000'000'000'000'000);
    auto const stamped = udptun::presentation_time_after(wire, Nanoseconds{5'000'000});
    EXPECT_TRUE(stamped.has_value());
    EXPECT_TRUE(*stamped == WireTimeline::from_ns(1'800'000'000'005'000'000));
    EXPECT_TRUE(*udptun::presentation_time_after(wire, Nanoseconds{0}) == wire);
    EXPECT_FALSE(udptun::presentation_time_after(wire, Nanoseconds::max()).has_value());
    EXPECT_FALSE(
        udptun::presentation_time_after(WireTimeline::from_ns(std::numeric_limits<int64_t>::max()), Nanoseconds{1}).has_value());
}

// From a packet's stamp to its arrival, with the latency its sender stamped ahead by put back.
TEST(session_helpers, the_time_on_the_way_is_the_arrival_less_the_stamp_plus_what_was_added)
{
    using realtime::Nanoseconds;
    using udptun::WireTimeline;
    auto const stamp = WireTimeline::from_ns(1'800'000'000'005'000'000);
    auto const arrival = WireTimeline::from_ns(1'800'000'000'003'000'000);  // 2 ms before its stamp
    EXPECT_TRUE(udptun::time_on_the_way(stamp, arrival, Nanoseconds{5'000'000}) == std::optional{Nanoseconds{3'000'000}});
    EXPECT_TRUE(udptun::time_on_the_way(stamp, arrival, Nanoseconds{0}) == std::optional{Nanoseconds{-2'000'000}});
    EXPECT_TRUE(udptun::time_on_the_way(arrival, stamp, Nanoseconds{0}) == std::optional{Nanoseconds{2'000'000}});
}

TEST(session_helpers, a_time_on_the_way_that_cannot_be_held_is_none)
{
    using realtime::Nanoseconds;
    using udptun::WireTimeline;
    auto const first = WireTimeline::from_ns(std::numeric_limits<int64_t>::min());
    auto const last = WireTimeline::from_ns(std::numeric_limits<int64_t>::max());
    EXPECT_FALSE(udptun::time_on_the_way(first, last, Nanoseconds{0}).has_value());  // the difference
    EXPECT_FALSE(udptun::time_on_the_way(last, first, Nanoseconds{0}).has_value());
    auto const stamp = WireTimeline::from_ns(1'000);
    auto const arrival = WireTimeline::from_ns(2'000);
    EXPECT_FALSE(udptun::time_on_the_way(stamp, arrival, Nanoseconds::max()).has_value());  // the sum
    EXPECT_TRUE(udptun::time_on_the_way(stamp, arrival, Nanoseconds::max() - Nanoseconds{1'000}).has_value());
}

TEST_MAIN(statusbar_udptun, udptun_session_helpers_test)
