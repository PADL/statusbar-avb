// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/nanoavb/nanoavb_srp_port.hpp"

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_stop_token.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/srp/srp_msrp_participant.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <span>
#include <utility>
#include <vector>

using namespace statusbar::nanoavb;
using statusbar::ieee::Eui48;
using statusbar::srp::msrp::ListenerDeclaration;
using TimePoint = statusbar::sm::TimePoint;

namespace {

/// The last Listener declaration an observer was told of; none before the first.
auto last_received(std::vector<ListenerDeclaration> const& received) -> std::optional<ListenerDeclaration>
{
    return received.empty() ? std::nullopt : std::optional{received.back()};
}

using Pdus = std::vector<std::vector<uint8_t>>;

auto collect(Pdus& out) -> SrpPort::SendFn
{
    return [&out](std::span<uint8_t const> p) {
        out.emplace_back(p.begin(), p.end());
        return true;
    };
}

auto discard() -> SrpPort::SendFn
{
    return [](std::span<uint8_t const>) { return true; };
}

auto stream_id(uint16_t const uid) -> StreamId
{
    StreamId sid{};
    sid.set_system_address(Eui48{0x00, 0x1b, 0x21, 0x01, 0x02, 0x03});
    sid.set_unique_id(uid);
    return sid;
}

Eui48 const GROUP{0x01, 0x00, 0x5e, 0x0a, 0x0b, 0x0c};

auto talker(uint16_t const uid) -> SrpTalker
{
    return SrpTalker{.stream_id = stream_id(uid), .destination = GROUP, .max_frame_size = 185, .max_interval_frames = 1};
}

/// Two SrpPorts on one link: the talker's MSRPDUs reach the listener and back.
struct Link
{
    TimePoint now{std::chrono::seconds{1}};
    Pdus t_out{};
    Pdus l_out{};
    SrpPort t{SrpPortConfig{}};
    SrpPort l{SrpPortConfig{}};

    Link()
    {
        t.set_senders(collect(t_out), discard());
        l.set_senders(collect(l_out), discard());
        (void)t.declare_domain(now);
        (void)l.declare_domain(now);
    }

    void run(int const rounds)
    {
        for (int i = 0; i < rounds; ++i) {
            now += std::chrono::milliseconds{250};
            t.tick(now);
            l.tick(now);
            for (auto const& p : std::exchange(t_out, {})) {
                l.receive_msrp(p, now);
            }
            for (auto const& p : std::exchange(l_out, {})) {
                t.receive_msrp(p, now);
            }
        }
    }
};

/// A bare MSRP participant standing in for a bridge port, wired to one SrpPort.
struct Bridge
{
    TimePoint now{std::chrono::seconds{1}};
    Pdus port_out{};
    Pdus bridge_out{};
    SrpPort port;
    statusbar::srp::msrp::MsrpParticipant bridge{
        statusbar::srp::msrp::MsrpConfig{.max_talker_advertise = 64, .max_talker_failed = 32, .max_listeners = 64}, 0x5eed};

    explicit Bridge(DomainInfo const& domain = {})
        : port{SrpPortConfig{.domain = domain}}
    {
        port.set_senders(collect(port_out), discard());
        bridge.set_send_pdu([this](std::span<uint8_t const> p) {
            bridge_out.emplace_back(p.begin(), p.end());
            return true;
        });
        bridge.start(now);
    }

    void run(int const rounds)
    {
        for (int i = 0; i < rounds; ++i) {
            now += std::chrono::milliseconds{250};
            port.tick(now);
            bridge.tick(now);
            for (auto const& p : std::exchange(port_out, {})) {
                bridge.receive_pdu(p, now);
            }
            for (auto const& p : std::exchange(bridge_out, {})) {
                port.receive_msrp(p, now);
            }
            EXPECT_EQ(bridge.malformed_pdu_count(), 0U);       // every PDU sent is read whole
            EXPECT_EQ(port.msrp().malformed_pdu_count(), 0U);  // every PDU sent is read whole
        }
    }

    static auto domain(uint16_t const vid, uint8_t const priority = 3, uint8_t const sr_class = statusbar::srp::msrp::SR_CLASS_A)
        -> statusbar::srp::msrp::DomainFirstValue
    {
        statusbar::srp::msrp::DomainFirstValue fv{};
        fv.sr_class_id = sr_class;
        fv.sr_class_priority = priority;
        fv.sr_class_vid = vid;
        return fv;
    }
};

}  // namespace

// IEEE 802.1Q-2022 Clause 35.2.2.9: each port declares the Class A Domain, so each sees the
// other's registered and reports it once.
TEST(nanoavb_srp_port, the_peers_domain_registers)
{
    Link link{};
    int t_reports = 0;
    bool t_registered = false;
    link.t.set_observer(SrpPortObserver{.on_domain = [&](DomainInfo const& d, bool const registered) {
        ++t_reports;
        t_registered = registered;
        EXPECT_EQ(d.sr_class_vid, 2);
    }});
    EXPECT_FALSE(link.t.peer_domain_registered());
    link.run(8);
    EXPECT_TRUE(link.t.peer_domain_registered());
    EXPECT_TRUE(link.l.peer_domain_registered());
    EXPECT_EQ(t_reports, 1);
    EXPECT_TRUE(t_registered);
}

// The listener matches the talker's advertise by destination and VID (Clause 35.2.2.8.3), declares
// Ready for its StreamID, and the talker sees the declaration; the talker leaving withdraws it.
TEST(nanoavb_srp_port, a_listener_found_by_destination_reaches_the_talker)
{
    Link link{};
    std::vector<StreamId> advertised{};
    std::vector<ListenerReservationState> states{};
    int leaves = 0;
    link.l.set_observer(SrpPortObserver{
        .on_talker_advertise = [&](auto const& fv) { advertised.push_back(fv.stream_id); },
        .on_talker_leave = [&](StreamId const&) { ++leaves; },
        .on_listener_state = [&](StreamId const&, ListenerReservationState const s) { states.push_back(s); },
    });
    std::vector<ListenerDeclaration> received{};
    link.t.set_observer(
        SrpPortObserver{.on_listener = [&](StreamId const&, ListenerDeclaration const d) { received.push_back(d); }});

    EXPECT_TRUE(link.t.declare_talker(talker(7), link.now).has_value());
    link.run(4);
    EXPECT_EQ(advertised.size(), size_t{1});
    auto const* fv = link.l.find_registered_talker_advertise(GROUP, link.l.domain().sr_class_vid);
    EXPECT_NE(fv, nullptr);
    if (fv == nullptr) {
        return;
    }
    EXPECT_TRUE(fv->stream_id == stream_id(7));
    EXPECT_EQ(fv->max_frame_size.get(), 185);
    EXPECT_EQ(fv->get_priority(), 3);

    auto const attached = link.l.attach_listener(fv->stream_id, link.now);
    EXPECT_TRUE(attached.has_value() && *attached == ListenerReservationState::Ready);
    link.run(4);
    EXPECT_TRUE(link.t.registered_listener(stream_id(7)) == ListenerDeclaration::Ready);
    EXPECT_FALSE(received.empty());
    EXPECT_TRUE(last_received(received) == std::optional{ListenerDeclaration::Ready});

    EXPECT_TRUE(link.t.withdraw_talker(stream_id(7), link.now).has_value());
    link.run(12);
    EXPECT_EQ(leaves, 1);
    EXPECT_TRUE(!states.empty() && states.back() == ListenerReservationState::Waiting);
    EXPECT_EQ(link.l.find_registered_talker_advertise(GROUP, 2), nullptr);
    EXPECT_TRUE(link.t.registered_listener(stream_id(7)) == ListenerDeclaration::Ignore);
    EXPECT_TRUE(last_received(received) == std::optional{ListenerDeclaration::Ignore});
}

// A Talker Failed is reported with its failure code and found by destination; a listener attached
// to it declares Asking Failed (Clause 35.2.4.4).
TEST(nanoavb_srp_port, a_talker_failed_is_reported_and_asked_for)
{
    Bridge b{};
    std::vector<statusbar::srp::msrp::FailureCode> codes{};
    b.port.set_observer(SrpPortObserver{.on_talker_failed = [&](auto const& fv) { codes.push_back(fv.get_failure_code()); }});
    statusbar::srp::msrp::TalkerFailedFirstValue failed{};
    failed.advertise.stream_id = stream_id(9);
    failed.advertise.destination_address = GROUP;
    failed.advertise.vlan_identifier = 2;
    failed.set_failure_code(statusbar::srp::msrp::FailureCode::InsufficientBandwidth);
    (void)b.bridge.declare_talker_failed(failed, b.now);
    b.run(4);
    EXPECT_EQ(codes.size(), size_t{1});
    EXPECT_EQ(b.port.find_registered_talker_advertise(GROUP, 2), nullptr);
    EXPECT_NE(b.port.find_registered_talker_failed(GROUP, 2), nullptr);
    auto const attached = b.port.attach_listener(stream_id(9), b.now);
    EXPECT_TRUE(attached.has_value() && *attached == ListenerReservationState::AskingFailed);
}

// Milan v1.3 Section 4.2.7.2.1: the bridge's Class A VID is adopted; the port moves its MVRP join
// and re-advertises its talker on it, and declare_domain() (link up) returns to the configured VID.
TEST(nanoavb_srp_port, an_adopted_vid_moves_the_vlan_and_the_talkers)
{
    Bridge b{};
    std::vector<std::pair<uint16_t, bool>> reports{};
    b.port.set_observer(
        SrpPortObserver{.on_domain = [&](DomainInfo const& d, bool const r) { reports.emplace_back(d.sr_class_vid, r); }});
    EXPECT_TRUE(b.port.declare_domain(b.now).has_value());
    EXPECT_TRUE(b.port.declare_talker(talker(3), b.now).has_value());
    EXPECT_TRUE(b.port.mvrp().get_vlan_state(2) != VlanState::Unregistered);
    (void)b.bridge.declare_domain(Bridge::domain(7), b.now);
    b.run(8);
    EXPECT_EQ(b.port.domain().sr_class_vid, 7);
    EXPECT_TRUE(b.port.peer_domain_registered());
    EXPECT_TRUE(b.port.mvrp().get_vlan_state(7) != VlanState::Unregistered);
    EXPECT_TRUE(b.port.mvrp().get_vlan_state(2) == VlanState::Unregistered);
    b.run(124);  // a changed Talker Advertise is held two LeaveAll periods (IEEE 802.1Q-2022 Clause 35.2.2.8)
    auto const* fv = b.bridge.find_registered_talker_advertise(stream_id(3));
    EXPECT_TRUE(fv != nullptr && fv->vlan_identifier.get() == 7);
    using Reports = std::vector<std::pair<uint16_t, bool>>;
    EXPECT_TRUE(reports == Reports({{7, true}}));  // one report, the final state

    EXPECT_TRUE(b.port.declare_domain(b.now).has_value());
    EXPECT_EQ(b.port.domain().sr_class_vid, 2);
    EXPECT_TRUE(reports == Reports({{7, true}, {2, true}}));
    EXPECT_TRUE(b.port.mvrp().get_vlan_state(2) != VlanState::Unregistered);
    EXPECT_TRUE(b.port.msrp().get_talker_stream(stream_id(3))->vlan_id == 2);
}

// Milan v1.3 Section 4.2.7.2.1: a peer's Class A Domain at another SRclassPriority is adopted
// whole, priority and VID, and reported once as registered.
TEST(nanoavb_srp_port, a_peer_domain_at_another_priority_is_adopted)
{
    Bridge b{};
    std::vector<std::pair<uint16_t, bool>> reports{};
    b.port.set_observer(
        SrpPortObserver{.on_domain = [&](DomainInfo const& d, bool const r) { reports.emplace_back(d.sr_class_vid, r); }});
    EXPECT_TRUE(b.port.declare_domain(b.now).has_value());
    EXPECT_TRUE(b.port.declare_talker(talker(3), b.now).has_value());
    (void)b.bridge.declare_domain(Bridge::domain(7, 2), b.now);
    b.run(8);
    EXPECT_TRUE(b.port.peer_domain_registered());
    EXPECT_EQ(b.port.domain().sr_class_priority, 2);
    EXPECT_EQ(b.port.domain().sr_class_vid, 7);
    using Reports = std::vector<std::pair<uint16_t, bool>>;
    EXPECT_TRUE(reports == Reports({{7, true}}));
    b.run(124);  // a changed Talker Advertise is held two LeaveAll periods (IEEE 802.1Q-2022 Clause 35.2.2.8)
    auto const* fv = b.bridge.find_registered_talker_advertise(stream_id(3));
    EXPECT_FALSE(fv == nullptr || fv->get_priority() != 2 || fv->vlan_identifier.get() != 7);
}

// A Class B port (IEEE 802.1Q-2022 Clause 35.2.2.9) declares SRclassID 5 at priority 2, counts only the
// peer's Class B Domain, adopts its VID, and advertises its talkers at priority 2.
TEST(nanoavb_srp_port, a_class_b_port_follows_the_class_b_domain)
{
    Bridge b{CLASS_B_DOMAIN};
    EXPECT_TRUE(b.port.declare_domain(b.now).has_value());
    EXPECT_TRUE(b.port.declare_talker(talker(4), b.now).has_value());
    (void)b.bridge.declare_domain(Bridge::domain(7), b.now);  // Class A only: still a boundary
    b.run(8);
    EXPECT_FALSE(b.port.peer_domain_registered());
    EXPECT_EQ(b.port.domain().sr_class_vid, 2);
    (void)b.bridge.declare_domain(Bridge::domain(7, 2, statusbar::srp::msrp::SR_CLASS_B), b.now);
    b.run(8);
    EXPECT_TRUE(b.port.peer_domain_registered());
    EXPECT_EQ(b.port.domain().sr_class_id, statusbar::srp::msrp::SR_CLASS_B);
    EXPECT_EQ(b.port.domain().sr_class_vid, 7);
    b.run(124);  // a changed Talker Advertise is held two LeaveAll periods (IEEE 802.1Q-2022 Clause 35.2.2.8)
    auto const* fv = b.bridge.find_registered_talker_advertise(stream_id(4));
    EXPECT_TRUE(fv != nullptr && fv->get_priority() == 2 && fv->vlan_identifier.get() == 7);
}

// Each class's port adopts its own class's priority alone (Milan v1.3 Section 4.2.7.2.1): its talkers
// are declared again at it and the Domain reported, the VID kept; declare_domain() at link up restores it.
TEST(nanoavb_srp_port, a_priority_only_domain_is_adopted_by_its_class_and_reset)
{
    for (auto const& configured : {DomainInfo{}, CLASS_B_DOMAIN}) {
        Bridge b{configured};
        std::vector<std::pair<uint8_t, bool>> reports{};
        b.port.set_observer(
            SrpPortObserver{.on_domain = [&](DomainInfo const& d, bool const r) { reports.emplace_back(d.sr_class_priority, r); }});
        EXPECT_TRUE(b.port.declare_domain(b.now).has_value());
        EXPECT_TRUE(b.port.declare_talker(talker(5), b.now).has_value());
        auto const other = static_cast<uint8_t>(configured.sr_class_priority == 3 ? 4 : 1);
        (void)b.bridge.declare_domain(Bridge::domain(configured.sr_class_vid, other, configured.sr_class_id), b.now);
        b.run(8);
        EXPECT_EQ(b.port.domain().sr_class_priority, other);
        EXPECT_EQ(b.port.domain().sr_class_vid, configured.sr_class_vid);
        EXPECT_FALSE(reports.empty() || reports.back().first != other || !reports.back().second);
        b.run(124);  // a changed Talker Advertise is held two LeaveAll periods (IEEE 802.1Q-2022 Clause 35.2.2.8)
        auto const* fv = b.bridge.find_registered_talker_advertise(stream_id(5));
        EXPECT_FALSE(fv == nullptr || fv->get_priority() != other);
        EXPECT_TRUE(b.port.declare_domain(b.now).has_value());  // a link up
        EXPECT_EQ(b.port.domain().sr_class_priority, configured.sr_class_priority);
        EXPECT_EQ(b.port.msrp().get_talker_stream(stream_id(5))->priority, configured.sr_class_priority);
    }
}

// After a link down and up, as the AVB entity's Link Up (IEEE 802.1Q-2022 Clauses 10.7.5.2, 10.7.5.3):
// restart_port() forgets every peer registration, each reported, and sends our Domain and Talkers at once, with a
// LeaveAll the peer answers by declaring its own again; our Listener follows the peer's Talker when it is back
TEST(nanoavb_srp_port, a_restarted_port_forgets_the_peer_and_declares_again_at_once)
{
    Bridge b{};
    std::vector<ListenerDeclaration> received{};
    int leaves = 0;
    b.port.set_observer(SrpPortObserver{
        .on_talker_leave = [&](StreamId const&) { ++leaves; },
        .on_listener = [&](StreamId const&, ListenerDeclaration const d) { received.push_back(d); },
    });
    EXPECT_TRUE(b.port.declare_domain(b.now).has_value());
    EXPECT_TRUE(b.port.declare_talker(talker(2), b.now).has_value());
    (void)b.bridge.declare_domain(Bridge::domain(2), b.now);
    (void)b.bridge.declare_listener(stream_id(2), ListenerDeclaration::Ready, b.now);
    statusbar::srp::msrp::TalkerAdvertiseFirstValue fv{};
    fv.stream_id = stream_id(6);
    fv.destination_address = GROUP;
    fv.vlan_identifier = 2;
    fv.max_frame_size = 185;
    fv.max_interval_frames = 1;
    (void)b.bridge.declare_talker_advertise(fv, b.now);
    b.run(8);
    auto const attached = b.port.attach_listener(stream_id(6), b.now);
    EXPECT_TRUE(attached.has_value() && *attached == ListenerReservationState::Ready);
    b.run(8);
    EXPECT_TRUE(b.port.registered_listener(stream_id(2)) == ListenerDeclaration::Ready);

    b.port_out.clear();
    b.port.restart_port(b.now);
    EXPECT_TRUE(b.port.registered_listener(stream_id(2)) == ListenerDeclaration::Ignore);
    EXPECT_TRUE(last_received(received) == std::optional{ListenerDeclaration::Ignore});
    EXPECT_EQ(b.port.find_registered_talker_advertise(GROUP, 2), nullptr);
    EXPECT_EQ(leaves, 1);
    EXPECT_FALSE(b.port.peer_domain_registered());
    // On the wire at once, before any timer: a peer that has begun afresh registers all of ours from it.
    statusbar::srp::msrp::MsrpParticipant fresh{
        statusbar::srp::msrp::MsrpConfig{.max_talker_advertise = 64, .max_talker_failed = 32, .max_listeners = 64}, 0x5eed};
    fresh.start(b.now);
    for (auto const& p : b.port_out) {
        fresh.receive_pdu(p, b.now);
    }
    EXPECT_NE(fresh.find_domain(statusbar::srp::msrp::SR_CLASS_A), nullptr);
    EXPECT_NE(fresh.find_registered_talker_advertise(stream_id(2)), nullptr);
    auto const* waiting = fresh.find_listener(stream_id(6));  // ours waits for the peer's Talker Advertise again
    EXPECT_TRUE(waiting == nullptr || !waiting->registrar_is_registered());
    b.run(8);
    EXPECT_TRUE(b.port.registered_listener(stream_id(2)) == ListenerDeclaration::Ready);
    EXPECT_NE(b.port.find_registered_talker_advertise(GROUP, 2), nullptr);
    EXPECT_TRUE(b.port.peer_domain_registered());
    auto const* listener = b.bridge.find_listener(stream_id(6));
    EXPECT_TRUE(listener != nullptr && listener->registrar_is_registered());  // ours, declared again with it
}

// A talker whose Advertise turns into a Talker Failed has not left: on_talker_leave comes once,
// when neither attribute is registered.
TEST(nanoavb_srp_port, a_talker_leaves_once_when_neither_attribute_is_registered)
{
    Bridge b{};
    int leaves = 0;
    b.port.set_observer(SrpPortObserver{.on_talker_leave = [&](StreamId const&) { ++leaves; }});
    statusbar::srp::msrp::TalkerAdvertiseFirstValue fv{};
    fv.stream_id = stream_id(5);
    fv.destination_address = GROUP;
    fv.vlan_identifier = 2;
    fv.max_frame_size = 185;
    fv.max_interval_frames = 1;
    (void)b.bridge.declare_talker_advertise(fv, b.now);
    b.run(4);
    statusbar::srp::msrp::TalkerFailedFirstValue failed{};
    failed.advertise = fv;
    failed.set_failure_code(statusbar::srp::msrp::FailureCode::InsufficientBandwidth);
    (void)b.bridge.withdraw_talker(fv.stream_id, b.now);
    (void)b.bridge.declare_talker_failed(failed, b.now);
    b.run(12);
    EXPECT_NE(b.port.find_registered_talker_failed(GROUP, 2), nullptr);
    EXPECT_EQ(b.port.find_registered_talker_advertise(GROUP, 2), nullptr);
    EXPECT_EQ(leaves, 0);
    (void)b.bridge.withdraw_talker(fv.stream_id, b.now);
    b.run(12);
    EXPECT_EQ(leaves, 1);
}

// An Advertise and a Talker Failed for one StreamID leaving in one pass are one talker leaving.
TEST(nanoavb_srp_port, a_talker_with_both_attributes_leaves_once)
{
    Bridge b{};
    int leaves = 0;
    b.port.set_observer(SrpPortObserver{.on_talker_leave = [&](StreamId const&) { ++leaves; }});
    statusbar::srp::msrp::TalkerFailedFirstValue failed{};
    failed.advertise.stream_id = stream_id(6);
    failed.advertise.destination_address = GROUP;
    failed.advertise.vlan_identifier = 2;
    failed.advertise.max_frame_size = 185;
    failed.advertise.max_interval_frames = 1;
    failed.set_failure_code(statusbar::srp::msrp::FailureCode::InsufficientBandwidth);
    (void)b.bridge.declare_talker_advertise(failed.advertise, b.now);
    (void)b.bridge.declare_talker_failed(failed, b.now);
    b.run(4);
    EXPECT_EQ(b.port.find_registered_talker_advertise(GROUP, 2), nullptr);  // replaced (IEEE 802.1Q-2022 Clause 35.2.6)
    EXPECT_NE(b.port.find_registered_talker_failed(GROUP, 2), nullptr);
    (void)b.bridge.withdraw_talker(failed.advertise.stream_id, b.now);
    b.run(12);
    EXPECT_EQ(b.port.find_registered_talker_failed(GROUP, 2), nullptr);
    EXPECT_EQ(leaves, 1);
}

// A peer's leave (rLv!) is reported when the registration ends, at the leavetimer's expiry: the
// registrar holds the attribute Leaving until then (IEEE 802.1Q-2022 Clause 10.7.7).
TEST(nanoavb_srp_port, a_talker_leave_is_reported_when_its_registration_ends)
{
    Bridge b{};
    int leaves = 0;
    b.port.set_observer(SrpPortObserver{.on_talker_leave = [&](StreamId const&) { ++leaves; }});
    statusbar::srp::msrp::TalkerAdvertiseFirstValue fv{};
    fv.stream_id = stream_id(7);
    fv.destination_address = GROUP;
    fv.vlan_identifier = 2;
    fv.max_frame_size = 185;
    fv.max_interval_frames = 1;
    (void)b.bridge.declare_talker_advertise(fv, b.now);
    b.run(4);
    (void)b.bridge.withdraw_talker(fv.stream_id, b.now);
    b.run(2);
    EXPECT_NE(b.port.find_registered_talker_advertise(GROUP, 2), nullptr);  // still Leaving
    EXPECT_EQ(leaves, 0);
    b.run(12);
    EXPECT_EQ(leaves, 1);
}

// A reported leave is forgotten once its LeaveTime has run out (IEEE 802.1Q-2022 Clause 10.7.7), so
// more StreamIDs than the port holds attributes for each leave, and each leave is reported once.
TEST(nanoavb_srp_port, every_one_of_more_talkers_than_the_table_holds_leaves_once)
{
    Bridge b{};
    int leaves = 0;
    b.port.set_observer(SrpPortObserver{.on_talker_leave = [&](StreamId const&) { ++leaves; }});
    constexpr int TALKERS = 520;  // more than the 512 talker attributes the port holds
    int registered = 0;           // a declaration the bridge's full PDU deferred may not arrive in time
    for (int uid = 0; uid < TALKERS; ++uid) {
        statusbar::srp::msrp::TalkerAdvertiseFirstValue fv{};
        fv.stream_id = stream_id(static_cast<uint16_t>(0x200 + uid));
        fv.destination_address = GROUP;
        fv.vlan_identifier = 2;
        fv.max_frame_size = 185;
        fv.max_interval_frames = 1;
        (void)b.bridge.declare_talker_advertise(fv, b.now);
        b.run(4);
        registered += b.port.msrp().peer_talker_advertise(fv.stream_id) != nullptr ? 1 : 0;
        (void)b.bridge.withdraw_talker(fv.stream_id, b.now);
        b.run(8);
    }
    EXPECT_TRUE(registered > 512);
    EXPECT_EQ(leaves, registered);
}

// The port's participant holds every advertise a bridge propagates (Clause 35.2.2.8.3 discovery):
// the stream wanted is found after 39 others.
TEST(nanoavb_srp_port, a_stream_is_found_among_forty_foreign_advertises)
{
    Bridge b{};
    for (uint16_t uid = 0; uid < 40; ++uid) {
        statusbar::srp::msrp::TalkerAdvertiseFirstValue fv{};
        fv.stream_id = stream_id(static_cast<uint16_t>(0x100 + uid));
        fv.destination_address = Eui48{0x91, 0xe0, 0xf0, 0x00, 0x10, static_cast<uint8_t>(uid)};
        fv.vlan_identifier = 2;
        fv.max_frame_size = 185;
        fv.max_interval_frames = 1;
        if (uid == 39) {
            fv.destination_address = GROUP;
        }
        EXPECT_TRUE(b.bridge.declare_talker_advertise(fv, b.now).has_value());
    }
    b.run(12);
    auto const* found = b.port.find_registered_talker_advertise(GROUP, 2);
    EXPECT_NE(found, nullptr);
    EXPECT_TRUE(found != nullptr && found->stream_id == stream_id(0x100 + 39));
}

// withdraw_all() sends the Leaves at once: with the port silent after it, the bridge's registrations
// of its talker and listener age out by the bridge's leave timer, not at its next LeaveAll.
TEST(nanoavb_srp_port, withdraw_all_sends_the_leaves_at_once)
{
    Bridge b{};
    statusbar::srp::msrp::TalkerAdvertiseFirstValue fv{};
    fv.stream_id = stream_id(8);
    fv.destination_address = Eui48{0x91, 0xe0, 0xf0, 0x00, 0x20, 0x01};
    fv.vlan_identifier = 2;
    fv.max_frame_size = 185;
    fv.max_interval_frames = 1;
    (void)b.bridge.declare_talker_advertise(fv, b.now);
    EXPECT_TRUE(b.port.declare_domain(b.now).has_value());
    EXPECT_TRUE(b.port.declare_talker(talker(4), b.now).has_value());
    b.run(4);
    EXPECT_TRUE(b.port.attach_listener(fv.stream_id, b.now).has_value());
    b.run(4);
    EXPECT_NE(b.bridge.find_registered_talker_advertise(stream_id(4)), nullptr);
    EXPECT_TRUE(b.bridge.listener_permits_transmit(fv.stream_id));

    b.port.withdraw_all(b.now);
    EXPECT_FALSE(b.port_out.empty());  // sent now, not at the next join timer
    for (auto const& p : std::exchange(b.port_out, {})) {
        b.bridge.receive_pdu(p, b.now);
    }
    b.now += std::chrono::seconds{2};
    b.bridge.tick(b.now);
    EXPECT_EQ(b.bridge.find_registered_talker_advertise(stream_id(4)), nullptr);
    EXPECT_FALSE(b.bridge.listener_permits_transmit(fv.stream_id));
}

// Without the interface (or the privilege to open raw sockets) nothing joins the reactor.
// withdraw_all() detaches a Waiting listener too (unlike MsrpHandler::withdraw_all()): the next run,
// another profile's, declares nothing for a stream it no longer carries.
TEST(nanoavb_srp_port, withdraw_all_detaches_a_waiting_listener)
{
    Bridge b{};
    b.port.msrp().set_listener_waits_for_talker(true);
    EXPECT_TRUE(b.port.declare_domain(b.now).has_value());
    auto const attached = b.port.attach_listener(stream_id(5), b.now);
    EXPECT_TRUE(attached && *attached == ListenerReservationState::Waiting);
    b.run(4);
    b.port.withdraw_all(b.now);
    auto const* const entry = b.port.msrp().get_listener_stream(stream_id(5));
    EXPECT_TRUE(entry == nullptr || entry->state == ListenerReservationState::Idle);

    statusbar::srp::msrp::TalkerAdvertiseFirstValue fv{};
    fv.stream_id = stream_id(5);
    fv.destination_address = Eui48{0x91, 0xe0, 0xf0, 0x00, 0x20, 0x05};
    fv.vlan_identifier = 2;
    fv.max_frame_size = 185;
    fv.max_interval_frames = 1;
    (void)b.bridge.declare_talker_advertise(fv, b.now);
    EXPECT_TRUE(b.port.declare_domain(b.now).has_value());
    b.run(12);
    EXPECT_NE(b.port.find_registered_talker_advertise(fv.destination_address, 2), nullptr);
    EXPECT_FALSE(b.bridge.listener_permits_transmit(stream_id(5)));
    EXPECT_EQ(b.bridge.find_listener(stream_id(5)), nullptr);
}

TEST(nanoavb_srp_port, a_missing_interface_is_refused)
{
    SrpPort port{SrpPortConfig{.interface_name = "srp-port-test-none"}};
    statusbar::itc::StopToken stop{};
    statusbar::net::MessageReactor reactor{stop, [] { return int64_t{0}; }, 0};
    auto const status = port.add_to_reactor(reactor);
    EXPECT_EQ(reactor.active_count(), size_t{0});
    EXPECT_FALSE(status.has_value());
    EXPECT_TRUE(!status.has_value() && status.error() == make_error_code(NanoAvbError::InvalidConfiguration));
}

TEST_MAIN(statusbar_nanoavb, nanoavb_srp_port_test)
