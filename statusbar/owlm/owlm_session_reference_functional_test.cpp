// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file owlm_session_reference_functional_test.cpp
/// @brief A whole tunnel session, with the OWLM codec, on real UDP sockets over loopback and a
/// made-up time reference: what the session does with what the reference tells it.
///
/// The session runs on the test's own thread. The reference is called once in each pass of the
/// session's loop, and the test does its part of the pass there: it reads what the session sent,
/// sends the session a packet, changes what the reference says, and stops the run. Nothing
/// sleeps and no elapsed time is asserted; each run ends when it has seen what it waits for, or
/// at a pass limit that fails the test.

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/net/net.hpp"
#include "statusbar/net/net_posix_util.hpp"
#include "statusbar/owlm/owlm_codec.hpp"
#include "statusbar/owlm/owlm_eui64.hpp"
#include "statusbar/owlm/owlm_packet.hpp"
#include "statusbar/owlm/owlm_tx_identity.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/udptun/udptun_session.hpp"
#include "statusbar/udptun/udptun_time_reference_test_support.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <utility>
#include <vector>

#include <net/if.h>
#include <sys/socket.h>

using namespace statusbar;

namespace {

using realtime::MonotonicRawClock;
using realtime::Nanoseconds;
using Session = udptun::Session<owlm::OwlmCodec>;

constexpr int64_t SECOND = 1'000'000'000;
constexpr int64_t MILLISECOND = 1'000'000;
constexpr int64_t WIRE_AHEAD = 5'000 * SECOND;  ///< the made-up wire time ahead of RAW
constexpr int64_t LINK_LIMIT = 100'000;         ///< the session's limit on its master link
constexpr int64_t WORST_CASE_LATENCY = 5 * MILLISECOND;
constexpr int PASS_LIMIT = 20'000;  ///< a run that has not ended by then has failed
constexpr ieee::Eui48 THEIR_MAC{0x02, 0x00, 0x00, 0x00, 0x00, 0x0b};

/// A link synchronized now on timeline @p epoch, wrong by @p bound at most and not growing.
auto link_quality(int64_t const bound, uint64_t const epoch) -> realtime::ClockQuality
{
    return {.synced_at = realtime::read_monotonic_raw(), .bound_at_sync = Nanoseconds{bound}, .epoch = epoch, .drift_bound_ppb = 0};
}

/// The name of an interface that has a MAC address, which a session needs to name itself.
auto interface_with_a_mac() -> std::optional<std::string>
{
    std::optional<std::string> found{};
    struct if_nameindex* const all = ::if_nameindex();
    for (struct if_nameindex const* each = all; (each != nullptr) && (each->if_index != 0) && !found; ++each) {
        if (net::read_interface_mac(each->if_name).has_value()) {
            found = each->if_name;
        }
    }
    ::if_freenameindex(all);
    return found;
}

/// A UDP socket bound to a port of the system's choosing on loopback.
struct LoopbackSocket
{
    net::FileDescriptor fd{};
    uint16_t port{0};

    LoopbackSocket()
    {
        auto made = net::create_udp_socket(net::SocketAddress::ipv4(127, 0, 0, 1, 0), /*do_bind=*/true);
        EXPECT_TRUE(made.has_value());
        fd = std::move(*made);
        sockaddr_in bound{};
        socklen_t size = sizeof(bound);
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast) the sockets API's own overlay
        EXPECT_EQ(::getsockname(fd.get(), reinterpret_cast<sockaddr*>(&bound), &size), 0);
        port = ntohs(bound.sin_port);
    }
};

/// The far end of the tunnel: it counts what the session sends and sends the session packets of
/// its own, stamped from the same reference the session has.
struct FarEnd
{
    LoopbackSocket socket{};
    net::SocketAddress session_address{};
    owlm::OwlmCodec codec{};
    uint32_t sequence{0};
    int received{0};
    int64_t last_stamp{0};          ///< the presentation time of the last packet the session sent
    std::vector<int64_t> stamps{};  ///< the presentation time of every packet the session sent, in order

    FarEnd() { EXPECT_TRUE(net::set_nonblocking(socket.fd.get()).has_value()); }

    /// Reads every datagram waiting. Each one must be a packet of the session's own.
    void receive_all(ieee::Eui64 const& from)
    {
        std::array<uint8_t, 256> bytes{};
        for (ssize_t got = ::recv(socket.fd.get(), bytes.data(), bytes.size(), 0); got > 0;
             got = ::recv(socket.fd.get(), bytes.data(), bytes.size(), 0)) {
            auto const packet = codec.decode(std::span<uint8_t const>{bytes.data(), static_cast<size_t>(got)});
            EXPECT_TRUE(packet.has_value() && (packet->sender_eui64 == from));
            last_stamp = packet.has_value() ? packet->tx_gptp_ns : last_stamp;
            stamps.push_back(last_stamp);
            ++received;
        }
    }

    /// Sends the session one packet, stamped @p wire and the worst-case latency after it.
    void send_one(udptun::WireTime const wire)
    {
        std::array<uint8_t, owlm::OwlmPacket::HEADER_SIZE> bytes{};
        int64_t const stamp = udptun::WireTimeline::to_ns(wire) + WORST_CASE_LATENCY;
        (void)codec.encode(bytes, owlm::make_owlm_eui64(THEIR_MAC, owlm::PRIMARY_MID_BYTES), sequence++, stamp, 1'000);
        (void)::sendto(  // a datagram the loopback drops is one the session never sees; the run waits for the next
            socket.fd.get(),
            bytes.data(),
            bytes.size(),
            0,
            session_address.sockaddr(),
            session_address.length());
    }
};

/// What a test sets of a Rig before its session is made.
struct RigSettings
{
    int64_t wan_timer_period_ns{0};  ///< the realtime timer's period, or zero for the polling loop
    uint64_t tx_interval_us{1'000};
    /// What the reference says of itself. The session asks once, when it is made, whether there
    /// is a master link and whether the wire time is made from the system clock.
    udptun::TimeReferenceQuality answers{.link = link_quality(1'000, 0), .has_link = true};
};

/// A session over loopback with a made-up reference, and the far end it talks to.
struct Rig
{
    udptun::MadeUpReference reference{};
    FarEnd far{};
    itc::StopToken stop{};
    std::unique_ptr<Session> session{};
    int passes{0};
    bool ran_out_of_passes{false};

    explicit Rig(std::string const& mac_interface, RigSettings const& settings = {})
    {
        reference.ahead_of_raw = Nanoseconds{WIRE_AHEAD};
        reference.answers = settings.answers;
        LoopbackSocket ours{};
        far.session_address = net::SocketAddress::ipv4(127, 0, 0, 1, ours.port);
        udptun::SessionConfig cfg{};
        cfg.peer_host = "127.0.0.1";
        cfg.peer_port = far.socket.port;
        cfg.tx_interval_us = settings.tx_interval_us;
        cfg.report_interval_us = 3'600'000'000ULL;  // no report during a test
        cfg.worst_case_latency_ns = WORST_CASE_LATENCY;
        cfg.max_clock_error_ns = LINK_LIMIT;
        cfg.mac_interface = mac_interface;
        cfg.preopened_udp = std::move(ours.fd);
        cfg.wan_timer = {.period_ns = settings.wan_timer_period_ns, .cpu = -1, .lock_memory = false};
        session = std::make_unique<Session>(std::move(cfg), owlm::OwlmCodec{}, reference, [](ieee::Eui48 const& mac) {
            return owlm::build_tx_identity(mac, {.redundant = false});
        });
    }

    /// Packets of the far end's that the session has measured.
    [[nodiscard]] auto measured() const -> uint64_t
    {
        uint64_t count = 0;
        for (auto const& source : session->tracker().sources()) {
            count += source.in_use.load() ? source.received_count.load() : 0;
        }
        return count;
    }

    /// The far end's part of every pass, then @p scenario; the run stops when @p scenario returns
    /// true, and at the pass limit.
    template <typename Scenario>
    void run(Scenario scenario)
    {
        reference.each_pass = [this, scenario]() mutable {
            ++passes;
            far.receive_all(session->tx_state().primary_id);
            far.send_one(reference.wire(reference.last_service).time);
            ran_out_of_passes = (passes >= PASS_LIMIT);
            if (scenario() || ran_out_of_passes) {
                stop.request_stop();
            }
        };
        session->run(stop);
        EXPECT_FALSE(ran_out_of_passes);
    }
};

/// While the reference's link is outside the session's limit nothing is sent and nothing that
/// arrives is measured. Both start again when the link is back inside.
/// @param interface An interface with a MAC address
/// @param wan_timer_period_ns The realtime timer's period, or zero for the polling loop
/// A change to what a made-up reference says of itself.
using Change = void (*)(udptun::MadeUpReference&);

/// The session sends and measures, then @p unfit makes the reference unfit to measure by for 40
/// passes, in which nothing is sent or measured, and @p fit_again brings both back.
void stops_while_the_reference_is_unfit(
    std::string const& interface, int64_t const wan_timer_period_ns, Change const unfit, Change const fit_again)
{
    Rig rig{interface, {.wan_timer_period_ns = wan_timer_period_ns}};
    enum class Phase
    {
        inside,
        outside,
        back_inside
    };
    Phase phase = Phase::inside;
    int outside_until_pass = 0;
    uint32_t sent_going_outside = 0;
    uint64_t measured_going_outside = 0;
    uint32_t sent_while_outside = 0;
    uint64_t measured_while_outside = 0;

    rig.run([&]() {
        if ((phase == Phase::inside) && (rig.far.received >= 3) && (rig.measured() >= 2)) {
            // This pass is judged after this call returns, so it is already unfit.
            unfit(rig.reference);
            sent_going_outside = rig.session->sent_count();
            measured_going_outside = rig.measured();
            outside_until_pass = rig.passes + 40;
            phase = Phase::outside;
        } else if ((phase == Phase::outside) && (rig.passes >= outside_until_pass)) {
            sent_while_outside = rig.session->sent_count() - sent_going_outside;
            measured_while_outside = rig.measured() - measured_going_outside;
            fit_again(rig.reference);
            phase = Phase::back_inside;
        }
        return (phase == Phase::back_inside) && (rig.session->sent_count() >= (sent_going_outside + 3)) &&
            (rig.measured() >= (measured_going_outside + 2));
    });

    EXPECT_TRUE(phase == Phase::back_inside);
    EXPECT_EQ(sent_while_outside, uint32_t{0});
    EXPECT_EQ(measured_while_outside, uint64_t{0});
    EXPECT_TRUE(rig.session->sent_count() >= (sent_going_outside + 3));
    EXPECT_TRUE(rig.measured() >= (measured_going_outside + 2));
}

void stops_while_the_reference_is_outside_the_limit(std::string const& interface, int64_t const wan_timer_period_ns)
{
    stops_while_the_reference_is_unfit(
        interface,
        wan_timer_period_ns,
        [](udptun::MadeUpReference& reference) { reference.answers.link = link_quality(LINK_LIMIT + 1, 0); },
        [](udptun::MadeUpReference& reference) { reference.answers.link = link_quality(1'000, 0); });
}

/// The link stays inside its limit throughout: only the reference's word on its mapping changes.
void stops_while_the_mapping_is_not_settled(std::string const& interface, int64_t const wan_timer_period_ns)
{
    stops_while_the_reference_is_unfit(
        interface,
        wan_timer_period_ns,
        [](udptun::MadeUpReference& reference) { reference.answers.mapping_settled = false; },
        [](udptun::MadeUpReference& reference) { reference.answers.mapping_settled = true; });
}

/// The reference moves to a new timeline @p step away. The session goes on sending, stamped on
/// the new timeline, and goes on measuring what arrives stamped on it.
/// @param interface An interface with a MAC address
/// @param wan_timer_period_ns The realtime timer's period, or zero for the polling loop
/// @param step How far the new timeline is ahead of the old one; behind it when negative
void follows_a_new_timeline(std::string const& interface, int64_t const wan_timer_period_ns, int64_t const step)
{
    Rig rig{interface, {.wan_timer_period_ns = wan_timer_period_ns}};
    bool moved = false;
    uint32_t sent_at_the_move = 0;
    uint64_t measured_at_the_move = 0;
    int64_t stamp_before_the_move = 0;

    rig.run([&]() {
        if (!moved && (rig.far.received >= 3) && (rig.measured() >= 2)) {
            stamp_before_the_move = rig.far.last_stamp;
            sent_at_the_move = rig.session->sent_count();
            measured_at_the_move = rig.measured();
            rig.reference.ahead_of_raw = Nanoseconds{WIRE_AHEAD + step};
            rig.reference.epoch = 1;
            rig.reference.answers.link = link_quality(1'000, 1);
            moved = true;
        }
        // Three more sent and all of them read by the far end, so the last stamp read is a new one.
        return moved && (rig.session->sent_count() >= (sent_at_the_move + 3)) &&
            (rig.far.received >= static_cast<int>(sent_at_the_move + 3)) && (rig.measured() >= (measured_at_the_move + 2));
    });

    EXPECT_TRUE(moved);
    EXPECT_TRUE(rig.far.last_stamp >= (stamp_before_the_move + step));
    EXPECT_TRUE(rig.far.last_stamp < (stamp_before_the_move + step + (600 * SECOND)));
    EXPECT_TRUE(rig.measured() >= (measured_at_the_move + 2));
}

/// The live report gives the wire time the session last made, as `gptp_ns=` on each source's
/// line: a time on the reference's timeline, no later than now.
/// @param interface An interface with a MAC address
/// @param wan_timer_period_ns The realtime timer's period, or zero for the polling loop
void reports_the_wire_time(std::string const& interface, int64_t const wan_timer_period_ns)
{
    Rig rig{interface, {.wan_timer_period_ns = wan_timer_period_ns}};
    rig.run([&rig]() { return (rig.far.received >= 5) && (rig.measured() >= 3); });

    std::ostringstream report{};
    rig.session->print_live_report(report);
    std::string const text = report.str();
    std::string const label{"gptp_ns="};
    size_t const found = text.find(label);
    EXPECT_TRUE(found != std::string::npos);
    int64_t const reported = std::stoll(text.substr(found + label.size()));
    int64_t const now_on_the_wire = MonotonicRawClock::to_ns(realtime::read_monotonic_raw()) + WIRE_AHEAD;
    EXPECT_TRUE(reported > WIRE_AHEAD);
    EXPECT_TRUE(reported <= now_on_the_wire);
    EXPECT_TRUE(reported >= (rig.far.stamps.front() - WORST_CASE_LATENCY));
}

}  // namespace

TEST(owlm_session_reference, a_reference_inside_the_limit_is_sent_and_measured_by)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    Rig rig{*interface};
    rig.reference.answers.mapping_self_corrections = 7;
    rig.reference.answers.mapping_steps = 2;
    rig.reference.answers.mapping_far_pairs = 5;
    rig.run([&rig]() { return (rig.far.received >= 5) && (rig.measured() >= 3); });

    // The report carries what the reference said of itself, and the gate's verdict on it.
    auto const report = rig.session->clock_report();
    EXPECT_TRUE(report.has_link);
    EXPECT_FALSE(report.tracks_utc);
    EXPECT_TRUE(report.usable);
    EXPECT_EQ(report.link_limit_ns, LINK_LIMIT);
    EXPECT_EQ(report.tai_self_corrections, uint64_t{7});
    EXPECT_EQ(report.mapping_steps, uint64_t{2});
    EXPECT_EQ(report.mapping_far_pairs, uint64_t{5});
    EXPECT_TRUE(report.mapping_settled);
    EXPECT_TRUE(rig.session->sent_count() >= 5);
    EXPECT_EQ(rig.session->tx_failures(), uint64_t{0});
    EXPECT_TRUE(rig.reference.services >= rig.passes);
    // What the session sent is stamped from the reference: its time there, and the latency after.
    int64_t const now_on_the_wire = MonotonicRawClock::to_ns(realtime::read_monotonic_raw()) + WIRE_AHEAD + WORST_CASE_LATENCY;
    EXPECT_TRUE(rig.far.last_stamp > WIRE_AHEAD);
    EXPECT_TRUE(rig.far.last_stamp <= now_on_the_wire);
}

TEST(owlm_session_reference, a_reference_outside_the_limit_stops_the_session_until_it_is_back_inside)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    stops_while_the_reference_is_outside_the_limit(*interface, /*wan_timer_period_ns=*/0);
}

TEST(owlm_session_reference, a_reference_outside_the_limit_stops_the_realtime_loop_until_it_is_back_inside)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    stops_while_the_reference_is_outside_the_limit(*interface, MILLISECOND);
}

// A reference whose mapping is not settled gives a time that may be anywhere. Its link is inside
// the limit all the while, and still nothing is sent or measured until the mapping holds again.
TEST(owlm_session_reference, a_reference_whose_mapping_is_not_settled_is_not_measured_by)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    stops_while_the_mapping_is_not_settled(*interface, /*wan_timer_period_ns=*/0);
}

TEST(owlm_session_reference, a_mapping_that_is_not_settled_stops_the_realtime_loop_too)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    stops_while_the_mapping_is_not_settled(*interface, MILLISECOND);
}

TEST(owlm_session_reference, a_new_timeline_of_the_reference_is_followed)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    follows_a_new_timeline(*interface, /*wan_timer_period_ns=*/0, 1'000 * SECOND);
}

TEST(owlm_session_reference, a_new_timeline_behind_the_old_one_is_followed)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    follows_a_new_timeline(*interface, /*wan_timer_period_ns=*/0, -1'000 * SECOND);
}

// The realtime loop's sends are counted on the wire time, so a wire time that jumps ahead brings
// one packet at once and the cadence goes on from there.
TEST(owlm_session_reference, the_realtime_loop_follows_a_new_timeline)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    follows_a_new_timeline(*interface, MILLISECOND, 1'000 * SECOND);
}

// A wire time that jumps back leaves the next send a thousand seconds away on the old count. The
// realtime loop counts again from the new time.
TEST(owlm_session_reference, the_realtime_loop_follows_a_new_timeline_behind_the_old_one)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    follows_a_new_timeline(*interface, MILLISECOND, -1'000 * SECOND);
}

// With a timer period above zero the session runs its realtime loop, and that loop does not start
// until the reference says it is ready: until then the session serves the reference from the
// thread that called run(), and sends nothing.
TEST(owlm_session_reference, the_realtime_loop_waits_for_the_reference_to_be_ready)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    Rig rig{*interface, {.wan_timer_period_ns = MILLISECOND}};
    rig.reference.is_ready = false;
    constexpr int READY_AT_PASS = 8;
    uint32_t sent_before_ready = 0;
    int received_before_ready = 0;

    rig.run([&]() {
        if (rig.passes == READY_AT_PASS) {
            sent_before_ready = rig.session->sent_count();
            received_before_ready = rig.far.received;
            rig.reference.is_ready = true;
        }
        return rig.reference.is_ready && (rig.session->sent_count() >= 3) && (rig.measured() >= 2);
    });

    EXPECT_TRUE(rig.passes > READY_AT_PASS);
    EXPECT_EQ(sent_before_ready, uint32_t{0});
    EXPECT_EQ(received_before_ready, 0);
    EXPECT_TRUE(rig.session->sent_count() >= 3);
    EXPECT_TRUE(rig.session->latest_wake_stats().has_value());
}

// The realtime loop's timer is on CLOCK_MONOTONIC_RAW and a packet leaves at the first wake at
// or after a multiple of the interval in wire time. Here the wire time's multiples fall half an
// interval from CLOCK_MONOTONIC_RAW's, the interval is twenty wakes long, and every stamp is a
// send time with the worst-case latency after it. So each packet is in a later interval than the
// one before it, and the packet that left soonest after its multiple left within a quarter of an
// interval of it, which is five wakes: a send counted on CLOCK_MONOTONIC_RAW would never be
// nearer than half an interval.
TEST(owlm_session_reference, the_realtime_loop_sends_on_the_wire_times_multiples_of_the_interval)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    constexpr int64_t INTERVAL = 20 * MILLISECOND;
    Rig rig{*interface, {.wan_timer_period_ns = MILLISECOND, .tx_interval_us = 20'000}};
    rig.reference.ahead_of_raw = Nanoseconds{WIRE_AHEAD + (INTERVAL / 2)};

    rig.run([&rig]() { return rig.far.stamps.size() >= 6; });

    int64_t soonest_after_its_multiple = INTERVAL;
    int64_t interval_before = 0;
    for (int64_t const stamp : rig.far.stamps) {
        int64_t const sent = stamp - WORST_CASE_LATENCY;
        EXPECT_TRUE((sent / INTERVAL) > interval_before);
        interval_before = sent / INTERVAL;
        soonest_after_its_multiple = std::min(soonest_after_its_multiple, sent % INTERVAL);
    }
    EXPECT_TRUE(rig.far.stamps.size() >= 6);
    EXPECT_TRUE(soonest_after_its_multiple < (INTERVAL / 4));
}

// A reference with no master link, whose wire time is made from the system clock, runs the
// realtime loop like any other.
TEST(owlm_session_reference, the_realtime_loop_runs_on_a_reference_with_no_master_link)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    Rig rig{
        *interface,
        {.wan_timer_period_ns = MILLISECOND, .answers = {.utc = link_quality(1'000, 0), .has_link = false, .tracks_utc = true}}};

    rig.run([&rig]() { return (rig.far.received >= 5) && (rig.measured() >= 3); });

    auto const report = rig.session->clock_report();
    EXPECT_FALSE(report.has_link);
    EXPECT_TRUE(report.tracks_utc);
    EXPECT_TRUE(rig.session->sent_count() >= 5);
    EXPECT_TRUE(rig.measured() >= 3);
    EXPECT_TRUE(rig.session->latest_wake_stats().has_value());
}

TEST(owlm_session_reference, the_report_gives_the_wire_time_last_made)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    reports_the_wire_time(*interface, /*wan_timer_period_ns=*/0);
}

TEST(owlm_session_reference, the_realtime_loops_report_gives_the_wire_time_last_made)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    reports_the_wire_time(*interface, MILLISECOND);
}

TEST(owlm_session_reference, the_run_ends_by_stopping_the_reference_and_it_still_answers)
{
    auto const interface = interface_with_a_mac();
    if (!interface.has_value()) {
        SKIP("no interface with a MAC address to name the session from");
    }
    Rig rig{*interface};
    EXPECT_FALSE(rig.session->bridge_buffer_stats().available);
    rig.reference.answers.line_overruns = 4;
    EXPECT_TRUE(rig.session->bridge_buffer_stats().available);
    EXPECT_EQ(rig.session->bridge_buffer_stats().overruns, uint64_t{4});
    rig.run([&rig]() { return rig.far.received >= 2; });
    EXPECT_EQ(rig.reference.stops, 0);
    rig.reference.each_pass = {};
    rig.session->drain_after_stop(Nanoseconds{2 * MILLISECOND});
    EXPECT_EQ(rig.reference.stops, 1);
}

TEST_MAIN(statusbar_owlm, owlm_session_reference_functional_test)
