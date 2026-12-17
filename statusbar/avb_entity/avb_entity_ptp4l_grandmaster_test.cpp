// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
//
// The grandmaster an entity reports for what ptp4l's management client has learnt: the one
// ptp4l follows, its own while it is the grandmaster, none while it only listens or is silent.

#include "statusbar/avb_entity/avb_entity_ptp4l_grandmaster.hpp"

#include "statusbar/gptp/gptp_base.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/ptpclient/ptpclient_management.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <optional>

using namespace statusbar;
using statusbar::avb_entity::followed_grandmaster;
using statusbar::avb_entity::gptp_state_for_ptp4l;
using statusbar::avb_entity::ptp4l_has_grandmaster;
using statusbar::avb_entity::ptp4l_names_grandmaster;
using statusbar::avb_entity::ptp4l_report_settled;
using statusbar::ptpclient::CurrentDataSet;
using statusbar::ptpclient::ParentDataSet;
using statusbar::ptpclient::PortState;
using statusbar::ptpclient::PtpManagementState;
using statusbar::ptpclient::PtpManagementStatus;

namespace {

ieee::Eui64 const kSwitch{0x00, 0x1C, 0xAB, 0xFF, 0xFE, 0x00, 0x76, 0x04};
ieee::Eui64 const kOwnClock{0x2C, 0xCF, 0x67, 0xFF, 0xFE, 0x00, 0x00, 0x0D};

/// ptp4l in @p status, its PARENT_DATA_SET naming @p gm, port 1 in @p port.
auto ptp4l(PtpManagementStatus const status, ieee::Eui64 const& gm, PortState const port) -> PtpManagementState
{
    PtpManagementState state{.status = status, .grandmaster = gm};
    state.parent = ParentDataSet{
        .grandmaster_priority1 = 246,
        .grandmaster_clock_class = 248,
        .grandmaster_clock_accuracy = 0xFE,
        .grandmaster_offset_scaled_log_variance = 0x4100,
        .grandmaster_priority2 = 248,
        .grandmaster_identity = gm};
    state.port_states[0] = port;
    return state;
}

/// ptp4l() with @p ports ports, its port @p number in @p port followed (PtpManagementConfig::port_interface), every
/// other port LISTENING, all of them told.
auto followed(
    PtpManagementStatus const status,
    ieee::Eui64 const& gm,
    PortState const port,
    uint16_t const number = 1,
    uint16_t const ports = 1) -> PtpManagementState
{
    auto state = ptp4l(status, gm, PortState::listening);
    state.default_data_set = ptpclient::DefaultDataSet{.number_ports = ports, .clock_identity = kOwnClock};
    for (uint16_t i = 0; i < ports; ++i) {
        state.port_states.at(i) = PortState::listening;
    }
    state.port_states.at(number - 1U) = port;
    state.port = gptp::SourcePortIdentity{gptp::ClockIdentity{kOwnClock}, number};
    state.port_state = port;
    return state;
}

}  // namespace

TEST(ptp4l_grandmaster, following_another_clock_names_it_with_its_priorities_and_steps)
{
    auto state = ptp4l(PtpManagementStatus::locked, kSwitch, PortState::slave);
    state.current = CurrentDataSet{.steps_removed = 1};
    EXPECT_TRUE(ptp4l_has_grandmaster(state));
    auto const gm = followed_grandmaster(state, 0);
    EXPECT_TRUE(gm.identity == gptp::ClockIdentity{kSwitch});
    EXPECT_EQ(gm.domain_number, uint8_t{0});
    EXPECT_EQ(gm.priority1, uint8_t{246});
    EXPECT_EQ(gm.priority2, uint8_t{248});
    EXPECT_EQ(gm.clock_quality.clock_class.get(), uint8_t{248});
    EXPECT_EQ(gm.clock_quality.clock_accuracy.get(), uint8_t{0xFE});
    EXPECT_EQ(gm.clock_quality.offset_scaled_log_variance.get(), uint16_t{0x4100});
    EXPECT_EQ(gm.steps_removed, uint16_t{1});
}

TEST(ptp4l_grandmaster, a_servo_that_steps_or_unlocks_keeps_the_grandmaster)
{
    // linuxptp moves a SLAVE port to UNCALIBRATED on a jump or an unlock: the grandmaster is the same.
    auto const state = ptp4l(PtpManagementStatus::locked, kSwitch, PortState::uncalibrated);
    EXPECT_TRUE(followed_grandmaster(state, 0).identity == gptp::ClockIdentity{kSwitch});
}

TEST(ptp4l_grandmaster, its_own_clock_is_the_grandmaster_only_while_a_port_is_master)
{
    auto const listening = ptp4l(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::listening);
    EXPECT_FALSE(ptp4l_has_grandmaster(listening));
    EXPECT_FALSE(followed_grandmaster(listening, 0).identity.is_set());

    auto const master = ptp4l(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::master);
    EXPECT_TRUE(ptp4l_has_grandmaster(master));
    EXPECT_TRUE(followed_grandmaster(master, 0).identity == gptp::ClockIdentity{kOwnClock});
    EXPECT_EQ(followed_grandmaster(master, 0).steps_removed, uint16_t{0});
}

TEST(ptp4l_grandmaster, any_port_of_several_in_master_makes_its_own_clock_the_grandmaster)
{
    auto state = ptp4l(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::faulty);
    EXPECT_FALSE(ptp4l_has_grandmaster(state));
    state.port_states[2] = PortState::master;
    EXPECT_TRUE(ptp4l_has_grandmaster(state));
}

TEST(ptp4l_grandmaster, an_unreachable_ptp4l_names_none)
{
    // forget() clears what was learnt; a stale parent kept by mistake must still name none.
    auto const state = ptp4l(PtpManagementStatus::unreachable, kSwitch, PortState::slave);
    EXPECT_FALSE(ptp4l_has_grandmaster(state));
    auto const gm = followed_grandmaster(state, 3);
    EXPECT_FALSE(gm.identity.is_set());
    EXPECT_EQ(gm.domain_number, uint8_t{3});
    EXPECT_FALSE(followed_grandmaster(PtpManagementState{}, 0).identity.is_set());
}

TEST(ptp4l_grandmaster, the_domain_is_the_one_given)
{
    auto const state = ptp4l(PtpManagementStatus::locked, kSwitch, PortState::slave);
    EXPECT_EQ(followed_grandmaster(state, 7).domain_number, uint8_t{7});
}

// One rule for both the kit's own ptp4l source and a host's supplied state: a clientOnly ptp4l (clockClass 255) or
// one with priority1 255 names no grandmaster even with a port in MASTER (IEEE 802.1AS-2020 Clauses 8.6.2.1, 8.6.2.2).
TEST(ptp4l_grandmaster, a_ptp4l_that_may_not_be_grandmaster_names_none_in_either_form)
{
    for (auto const field : {0, 1}) {
        auto state = ptp4l(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::master);
        (field == 0 ? state.parent->grandmaster_priority1 : state.parent->grandmaster_clock_class) = 255;
        EXPECT_FALSE(ptp4l_names_grandmaster(state));
        EXPECT_FALSE(followed_grandmaster(state, 0).identity.is_set());
        EXPECT_FALSE(gptp_state_for_ptp4l(state, 0).grandmaster.is_set());
        auto with_port = followed(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::master);
        (field == 0 ? with_port.parent->grandmaster_priority1 : with_port.parent->grandmaster_clock_class) = 255;
        EXPECT_FALSE(gptp_state_for_ptp4l(with_port, 0).grandmaster.is_set());
    }
}

// A host's gPTP state from ptp4l: the clock it follows with its PATH_TRACE_LIST, or its own clock as its own
// grandmaster; a list that does not start at that grandmaster (an older one) gives the grandmaster then ptp4l's clock.
TEST(ptp4l_grandmaster, the_supplied_state_is_the_grandmaster_with_its_path_trace)
{
    auto state = followed(PtpManagementStatus::locked, kSwitch, PortState::slave);
    state.path_trace = ptpclient::PathTraceList{};
    state.path_trace->path.push_back(kSwitch);
    state.path_trace->path.push_back(kOwnClock);
    auto gptp = gptp_state_for_ptp4l(state, 4);
    EXPECT_TRUE(gptp.grandmaster == gptp::ClockIdentity{kSwitch});
    EXPECT_FALSE(gptp.own_grandmaster);
    EXPECT_EQ(gptp.domain_number, uint8_t{4});
    EXPECT_EQ(gptp.path_trace.size(), size_t{2});
    state.path_trace->path.front() = kOwnClock;  // another grandmaster's
    gptp = gptp_state_for_ptp4l(state, 4);
    EXPECT_EQ(gptp.path_trace.size(), size_t{2});
    EXPECT_TRUE(gptp.path_trace.front() == kSwitch);
    EXPECT_TRUE(gptp.path_trace.back() == kOwnClock);

    EXPECT_TRUE(gptp.clock_identity == gptp::ClockIdentity{kOwnClock});  // ptp4l's DEFAULT_DATA_SET clockIdentity

    auto const master = gptp_state_for_ptp4l(followed(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::master), 0);
    EXPECT_TRUE(master.grandmaster == gptp::ClockIdentity{kOwnClock});
    EXPECT_TRUE(master.own_grandmaster);
    auto const listening = gptp_state_for_ptp4l(followed(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::listening), 0);
    EXPECT_FALSE(listening.grandmaster.is_set());
    EXPECT_TRUE(listening.path_trace.empty());
}

// While a new grandmaster's PATH_TRACE_LIST is awaited the last path stands, so the path changes once per grandmaster,
// when the new one's comes; with none held, none. Once the wait is over (a refusal) the grandmaster then ptp4l's clock.
TEST(ptp4l_grandmaster, a_new_grandmasters_path_holds_the_last_one_until_it_comes)
{
    auto state = followed(PtpManagementStatus::locked, kSwitch, PortState::slave);
    state.path_trace = ptpclient::PathTraceList{};
    state.path_trace->path.push_back(kOwnClock);  // the last grandmaster's path
    state.path_trace->path.push_back(kSwitch);
    state.path_trace_awaited = true;
    auto const held = gptp_state_for_ptp4l(state, 0);
    EXPECT_TRUE(held.grandmaster == gptp::ClockIdentity{kSwitch});
    EXPECT_EQ(held.path_trace.size(), size_t{2});
    EXPECT_TRUE(held.path_trace.front() == kOwnClock);
    state.path_trace.reset();
    EXPECT_TRUE(gptp_state_for_ptp4l(state, 0).path_trace.empty());
    state.path_trace_awaited = false;
    EXPECT_EQ(gptp_state_for_ptp4l(state, 0).path_trace.size(), size_t{2});
}

// A held list that is empty, the last grandmaster's parent sending no path trace, is that parent's empty list: while
// the new grandmaster's is awaited the path is that grandmaster then ptp4l's clock, never empty while one is named,
// and the same once its own empty list comes, so GET_AS_PATH changes once (IEEE 802.1AS-2020 10.3.11.2.1 (d)).
TEST(ptp4l_grandmaster, a_held_empty_list_is_the_new_grandmaster_then_ptp4ls_clock)
{
    auto state = followed(PtpManagementStatus::locked, kSwitch, PortState::master, 2, 2);
    state.path_trace = ptpclient::PathTraceList{};  // the last grandmaster's, empty
    state.path_trace_awaited = true;
    auto const held = gptp_state_for_ptp4l(state, 0);
    EXPECT_EQ(held.path_trace.size(), size_t{2});
    EXPECT_TRUE(held.path_trace.front() == kSwitch);
    EXPECT_TRUE(held.path_trace.back() == kOwnClock);
    state.path_trace_awaited = false;  // the new grandmaster's list, empty too
    EXPECT_TRUE(gptp_state_for_ptp4l(state, 0).path_trace == held.path_trace);
}

// A ptp4l whose parent sends no path trace (a PTPv1 or Dante grandmaster on another port) answers an empty
// PATH_TRACE_LIST and sends none (IEEE 802.1AS-2020 Clause 10.3.11.2.1 (d)). The path is the grandmaster then
// ptp4l's clock, the AVB_INTERFACE clock_identity, on the AVB port it serves as MASTER; its own grandmaster once.
TEST(ptp4l_grandmaster, a_parent_without_a_path_trace_gives_the_grandmaster_then_ptp4ls_clock)
{
    auto state = followed(PtpManagementStatus::locked, kSwitch, PortState::master, 2, 2);
    state.port_states[0] = PortState::slave;  // the grandmaster's port
    state.path_trace = ptpclient::PathTraceList{};
    auto const relayed = gptp_state_for_ptp4l(state, 0);
    EXPECT_TRUE(relayed.grandmaster == gptp::ClockIdentity{kSwitch});
    EXPECT_EQ(relayed.path_trace.size(), size_t{2});
    EXPECT_TRUE(relayed.path_trace.front() == kSwitch);
    EXPECT_TRUE(gptp::ClockIdentity{relayed.path_trace.back()} == relayed.clock_identity);
    EXPECT_TRUE(relayed.clock_identity == gptp::ClockIdentity{kOwnClock});

    state.path_trace.reset();  // refused: a ptp4l without PATH_TRACE_LIST
    state.path_trace_refused = true;
    EXPECT_TRUE(gptp_state_for_ptp4l(state, 0).path_trace == relayed.path_trace);

    auto own = followed(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::master);
    own.path_trace = ptpclient::PathTraceList{};
    auto const grandmaster = gptp_state_for_ptp4l(own, 0);
    EXPECT_EQ(grandmaster.path_trace.size(), size_t{1});
    EXPECT_TRUE(grandmaster.path_trace.front() == kOwnClock);
}

// AVB_INTERFACE's gPTP params are ptp4l's (IEEE 1722.1-2021 Clause 7.2.8): DEFAULT_DATA_SET's priorities and
// clockQuality, the latter as GRANDMASTER_SETTINGS_NP last answered, with the followed port's intervals, whether or
// not a grandmaster is named; none until the port's PORT_DATA_SET is known.
TEST(ptp4l_grandmaster, the_instance_params_are_ptp4ls_defaults_and_the_followed_ports_intervals)
{
    auto state = followed(PtpManagementStatus::locked, kSwitch, PortState::master, 2, 2);
    state.default_data_set->priority1 = 128;
    state.default_data_set->clock_class = 248;
    state.default_data_set->clock_accuracy = 0xFE;
    state.default_data_set->offset_scaled_log_variance = 0xFFFF;
    state.default_data_set->priority2 = 128;
    EXPECT_FALSE(gptp_state_for_ptp4l(state, 0).instance_params.has_value());
    state.port_intervals =
        ptpclient::PortIntervals{.log_sync_interval = -3, .log_announce_interval = 0, .log_min_pdelay_req_interval = 0};
    auto const params = gptp_state_for_ptp4l(state, 0).instance_params.value_or(nanoavb::PtpInstanceParams{});
    EXPECT_EQ(params.priority1, uint8_t{128});
    EXPECT_EQ(params.priority2, uint8_t{128});
    EXPECT_EQ(params.clock_class, uint8_t{248});
    EXPECT_EQ(params.offset_scaled_log_variance, uint16_t{0xFFFF});
    EXPECT_EQ(params.log_sync_interval, int8_t{-3});

    state.grandmaster_settings =
        ptpclient::GrandmasterSettingsNp{.clock_class = 6, .clock_accuracy = 0x21, .offset_scaled_log_variance = 0x4E5D};
    auto const set = gptp_state_for_ptp4l(state, 0).instance_params.value_or(nanoavb::PtpInstanceParams{});
    EXPECT_EQ(set.clock_class, uint8_t{6});
    EXPECT_EQ(set.clock_accuracy, uint8_t{0x21});
    EXPECT_EQ(set.offset_scaled_log_variance, uint16_t{0x4E5D});
    EXPECT_EQ(set.priority1, uint8_t{128});

    state.port_state = PortState::faulty;  // its link out of the domain, no grandmaster: the instance's params still
    EXPECT_FALSE(gptp_state_for_ptp4l(state, 0).grandmaster.is_set());
    EXPECT_TRUE(gptp_state_for_ptp4l(state, 0).instance_params == set);

    // Its own grandmaster: PARENT_DATA_SET is its defaultDS, notified when a SET changes it.
    auto own = followed(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::master);
    own.port_intervals = state.port_intervals;
    own.parent->grandmaster_clock_class = 13;
    auto const served = gptp_state_for_ptp4l(own, 0).instance_params.value_or(nanoavb::PtpInstanceParams{});
    EXPECT_EQ(served.clock_class, uint8_t{13});
    EXPECT_EQ(served.priority1, uint8_t{246});
    EXPECT_EQ(served.priority2, uint8_t{248});
}

// A report says what ptp4l has chosen once it answers and has said every port's state (DEFAULT_DATA_SET's
// numberPorts): after a fetch the PORT_DATA_SETs come one by one, and a first port alone says nothing yet, whether
// ptp4l follows another clock or its own; an unreachable ptp4l, or one whose port count is unknown, neither.
TEST(ptp4l_grandmaster, a_report_is_settled_once_every_port_has_a_state)
{
    EXPECT_FALSE(ptp4l_report_settled(PtpManagementState{}));
    EXPECT_FALSE(ptp4l_report_settled(followed(PtpManagementStatus::unreachable, kSwitch, PortState::slave)));
    for (auto const status : {PtpManagementStatus::no_grandmaster, PtpManagementStatus::locked}) {
        auto state = followed(status, status == PtpManagementStatus::locked ? kSwitch : kOwnClock, PortState::master, 2, 2);
        EXPECT_TRUE(ptp4l_report_settled(state));
        auto const second = state.port_states[1];
        state.port_states = {};
        EXPECT_FALSE(ptp4l_report_settled(state));  // a fetch: the parent before any port
        state.port_states[0] = PortState::faulty;
        EXPECT_FALSE(ptp4l_report_settled(state));  // the first port alone
        state.port_states[1] = second;
        EXPECT_TRUE(ptp4l_report_settled(state));
        state.default_data_set.reset();
        EXPECT_FALSE(ptp4l_report_settled(state));
    }
}

// The grandmaster is the clock's (parentDS, IEEE 1588-2019 Clause 8.2.3), on every port in its domain. One ptp4l
// boundary clock following a grandmaster on its AES67 port 1 (SLAVE), the AVB port 2 a client-only standby in
// LISTENING: the AVB interface names that grandmaster, locked, with a path ending at ptp4l's clock.
TEST(ptp4l_grandmaster, a_listening_avb_port_names_the_grandmaster_its_clock_follows)
{
    auto state = followed(PtpManagementStatus::locked, kSwitch, PortState::listening, 2, 2);
    state.port_states[0] = PortState::slave;
    EXPECT_TRUE(ptp4l_has_grandmaster(state));
    auto const gptp = gptp_state_for_ptp4l(state, 0);
    EXPECT_TRUE(gptp.grandmaster == gptp::ClockIdentity{kSwitch});
    EXPECT_FALSE(gptp.own_grandmaster);
    EXPECT_EQ(gptp.path_trace.size(), size_t{2});
    EXPECT_TRUE(gptp.path_trace.back() == kOwnClock);
    EXPECT_TRUE(followed_grandmaster(state, 0).identity == gptp::ClockIdentity{kSwitch});
}

// The AVB port in any state of the domain has the clock's grandmaster: PASSIVE, MASTER (relaying it), PRE_MASTER,
// UNCALIBRATED and SLAVE. FAULTY, DISABLED and INITIALIZING are out of the domain: none.
TEST(ptp4l_grandmaster, the_avb_port_has_the_clocks_grandmaster_while_in_its_domain)
{
    auto state = followed(PtpManagementStatus::locked, kSwitch, PortState::passive, 2, 2);
    state.port_states[0] = PortState::slave;
    for (auto const avb :
         {PortState::passive, PortState::master, PortState::pre_master, PortState::uncalibrated, PortState::slave}) {
        state.port_state = avb;
        state.port_states[1] = avb;
        EXPECT_TRUE(gptp_state_for_ptp4l(state, 0).grandmaster == gptp::ClockIdentity{kSwitch});
    }
    for (auto const avb : {PortState::faulty, PortState::disabled, PortState::initializing}) {
        state.port_state = avb;
        state.port_states[1] = avb;
        EXPECT_FALSE(ptp4l_has_grandmaster(state));
        EXPECT_FALSE(gptp_state_for_ptp4l(state, 0).grandmaster.is_set());
    }
}

// No grandmaster: ptp4l's clock follows none and no port is MASTER (all LISTENING), or ptp4l is unreachable. Its own
// clock as grandmaster (a port MASTER) is named on the AVB port, LISTENING or MASTER.
TEST(ptp4l_grandmaster, the_clock_without_a_grandmaster_names_none_and_its_own_names_itself)
{
    auto none = followed(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::listening, 2, 2);
    EXPECT_FALSE(ptp4l_has_grandmaster(none));
    EXPECT_FALSE(gptp_state_for_ptp4l(none, 0).grandmaster.is_set());
    auto unreachable = followed(PtpManagementStatus::unreachable, kSwitch, PortState::slave, 2, 2);
    EXPECT_FALSE(gptp_state_for_ptp4l(unreachable, 0).grandmaster.is_set());

    auto own = none;
    own.port_states[0] = PortState::master;  // the other port: this clock is the grandmaster
    auto const listening = gptp_state_for_ptp4l(own, 0);
    EXPECT_TRUE(listening.grandmaster == gptp::ClockIdentity{kOwnClock});
    EXPECT_TRUE(listening.own_grandmaster);
    own.port_state = PortState::master;
    own.port_states[1] = PortState::master;
    EXPECT_TRUE(gptp_state_for_ptp4l(own, 0).own_grandmaster);
}

// A client told to follow a port ptp4l has not named gives an AVB interface no state; one told to follow none goes by
// the clock alone.
TEST(ptp4l_grandmaster, an_unnamed_followed_port_names_none_and_no_followed_port_the_clocks)
{
    auto no_such_port = ptp4l(PtpManagementStatus::locked, kSwitch, PortState::slave);
    no_such_port.follows_port = true;
    EXPECT_FALSE(gptp_state_for_ptp4l(no_such_port, 0).grandmaster.is_set());

    auto unfollowed = ptp4l(PtpManagementStatus::locked, kSwitch, PortState::slave);  // no port_interface
    EXPECT_TRUE(ptp4l_has_grandmaster(unfollowed));
    auto const any_port = gptp_state_for_ptp4l(unfollowed, 0);
    EXPECT_TRUE(any_port.grandmaster == gptp::ClockIdentity{kSwitch});
    EXPECT_EQ(any_port.path_trace.size(), size_t{1});  // no DEFAULT_DATA_SET clock to end it with
}

// IEEE 1722.1-2021 7.4.40.2, GET_AVB_INFO: propagation_delay and AS_CAPABLE are the port's, as ptp4l tells them.
TEST(ptp4l_link, the_link_is_the_followed_ports_delay_and_as_capable)
{
    using statusbar::avb_entity::followed_link;
    using statusbar::ptpclient::AsCapable;
    PtpManagementState state{.status = PtpManagementStatus::locked};
    EXPECT_FALSE(followed_link(state).propagation_delay_ns.has_value());  // not told yet
    EXPECT_FALSE(followed_link(state).as_capable.has_value());            // a ptp4l before 4.3 never tells it

    state.peer_mean_path_delay_ns = 326;
    state.as_capable = AsCapable::capable;
    EXPECT_TRUE(followed_link(state).propagation_delay_ns == uint32_t{326});
    EXPECT_TRUE(followed_link(state).as_capable == true);
    state.as_capable = AsCapable::always_capable;
    EXPECT_TRUE(followed_link(state).as_capable == true);
    state.as_capable = AsCapable::not_capable;
    EXPECT_TRUE(followed_link(state).as_capable == false);

    // A delay the field cannot hold reads its nearest end.
    state.peer_mean_path_delay_ns = -40;
    EXPECT_TRUE(followed_link(state).propagation_delay_ns == uint32_t{0});
    state.peer_mean_path_delay_ns = int64_t{5'000'000'000};
    EXPECT_TRUE(followed_link(state).propagation_delay_ns == uint32_t{0xFFFF'FFFF});

    // A grandmaster-capable ptp4l with no other clock still measures its link.
    state.status = PtpManagementStatus::no_grandmaster;
    state.peer_mean_path_delay_ns = 326;
    EXPECT_TRUE(followed_link(state).propagation_delay_ns == uint32_t{326});

    // Unreachable: whatever it last told is no longer known.
    state.status = PtpManagementStatus::unreachable;
    EXPECT_FALSE(followed_link(state).propagation_delay_ns.has_value());
    EXPECT_FALSE(followed_link(state).as_capable.has_value());
}

// IEEE 1722.1-2021 7.2.8: the AVB_INTERFACE descriptor's clock_identity, priorities, clock quality and domain
// are the PTP instance's, and its port number and intervals the port's. ptp4l says them in its DEFAULT_DATA_SET
// and the followed port's PORT_DATA_SET, whatever its configuration file gave it.
TEST(ptp4l_instance, the_instance_is_ptp4ls_own_data_set_with_the_followed_ports_number_and_intervals)
{
    using statusbar::avb_entity::followed_instance;
    using statusbar::ptpclient::DefaultDataSet;
    using statusbar::ptpclient::PortIntervals;
    PtpManagementState state{.status = PtpManagementStatus::locked};
    EXPECT_FALSE(followed_instance(state).has_value());  // not told yet

    state.default_data_set = DefaultDataSet{
        .priority1 = 246,
        .clock_class = 248,
        .clock_accuracy = 0xFE,
        .offset_scaled_log_variance = 0xFFFF,
        .priority2 = 254,
        .clock_identity = kOwnClock,
        .domain_number = 3};
    auto const alone = followed_instance(state);
    EXPECT_TRUE(alone.has_value());
    if (!alone.has_value()) {
        return;
    }
    EXPECT_TRUE(alone->clock_identity == kOwnClock);
    EXPECT_EQ(alone->port_number, uint16_t{1});  // no port named yet
    EXPECT_EQ(alone->priority1, uint8_t{246});
    EXPECT_EQ(alone->clock_class, uint8_t{248});
    EXPECT_EQ(alone->clock_accuracy, uint8_t{0xFE});
    EXPECT_EQ(alone->offset_scaled_log_variance, uint16_t{0xFFFF});
    EXPECT_EQ(alone->priority2, uint8_t{254});
    EXPECT_EQ(alone->domain_number, uint8_t{3});
    EXPECT_FALSE(alone->intervals.has_value());

    state.port = gptp::SourcePortIdentity{gptp::ClockIdentity{kOwnClock}, 2};
    state.port_intervals = PortIntervals{.log_sync_interval = -2, .log_announce_interval = 1, .log_min_pdelay_req_interval = 3};
    auto const with_port = followed_instance(state);
    EXPECT_TRUE(with_port.has_value() && with_port->port_number == 2);
    auto const told_intervals =
        avb_entity::GptpPortIntervals{.log_sync_interval = -2, .log_announce_interval = 1, .log_min_pdelay_req_interval = 3};
    EXPECT_TRUE(with_port.has_value() && with_port->intervals == told_intervals);

    // Its own grandmaster, it is still what it says it is; unreachable, nothing is known of it.
    state.status = PtpManagementStatus::no_grandmaster;
    EXPECT_TRUE(followed_instance(state).has_value());
    state.status = PtpManagementStatus::unreachable;
    EXPECT_FALSE(followed_instance(state).has_value());
}

TEST(ptp4l_instance, the_interface_reads_with_the_instance_in_place_of_what_its_address_suggests)
{
    using statusbar::avb_entity::GPTP_DEFAULT_INTERVALS;
    using statusbar::avb_entity::interface_runtime_with;
    using statusbar::avb_entity::Ptp4lInstance;
    using statusbar::ptpclient::PortIntervals;
    ieee::Eui48 const mac{0x2C, 0xCF, 0x67, 0x00, 0x00, 0x0E};
    nanoavb::AvbInterfaceRuntime const nic{
        .identity_valid = true, .mac_address = mac, .clock_identity = mac.to_modified_eui64(), .port_number = 1};

    // No instance told: the NIC as it is.
    auto const untold = interface_runtime_with(nic, std::nullopt);
    EXPECT_TRUE(untold.identity_valid && !untold.gptp_valid);
    EXPECT_TRUE(untold.clock_identity == mac.to_modified_eui64());

    // One ptp4l over two NICs: its identity is from the other one's address.
    Ptp4lInstance instance{
        .clock_identity = kOwnClock,
        .port_number = 2,
        .priority1 = 246,
        .clock_class = 248,
        .clock_accuracy = 0xFE,
        .offset_scaled_log_variance = 0xFFFF,
        .priority2 = 254,
        .domain_number = 3};
    auto const told = interface_runtime_with(nic, instance);
    EXPECT_TRUE(told.identity_valid && told.gptp_valid);
    EXPECT_TRUE(told.mac_address == mac);  // the address stays the NIC's
    EXPECT_TRUE(told.clock_identity == kOwnClock);
    EXPECT_EQ(told.port_number, uint16_t{2});
    EXPECT_EQ(told.priority1, uint8_t{246});
    EXPECT_EQ(told.clock_class, uint8_t{248});
    EXPECT_EQ(told.offset_scaled_log_variance, uint16_t{0xFFFF});
    EXPECT_EQ(told.clock_accuracy, uint8_t{0xFE});
    EXPECT_EQ(told.priority2, uint8_t{254});
    EXPECT_EQ(told.domain_number, uint8_t{3});
    // A port ptp4l has not described reads with the gPTP default intervals.
    EXPECT_EQ(told.log_sync_interval, GPTP_DEFAULT_INTERVALS.log_sync_interval);
    EXPECT_EQ(told.log_announce_interval, GPTP_DEFAULT_INTERVALS.log_announce_interval);
    EXPECT_EQ(told.log_pdelay_interval, GPTP_DEFAULT_INTERVALS.log_min_pdelay_req_interval);
    EXPECT_EQ(GPTP_DEFAULT_INTERVALS.log_sync_interval, int8_t{-3});

    instance.intervals =
        avb_entity::GptpPortIntervals{.log_sync_interval = -2, .log_announce_interval = 1, .log_min_pdelay_req_interval = 3};
    auto const described = interface_runtime_with(nic, instance);
    EXPECT_EQ(described.log_sync_interval, int8_t{-2});
    EXPECT_EQ(described.log_announce_interval, int8_t{1});
    EXPECT_EQ(described.log_pdelay_interval, int8_t{3});

    // A NIC whose address could not be read: the instance is told all the same, with no address.
    auto const no_nic = interface_runtime_with(nanoavb::AvbInterfaceRuntime{}, instance);
    EXPECT_TRUE(no_nic.identity_valid && no_nic.clock_identity == kOwnClock);
    EXPECT_TRUE(no_nic.mac_address == ieee::Eui48{});
}

// Milan v1.3 Table 5.20, GET_AVB_INFO: sent when the gPTP propagation delay or asCapable changes. A
// measured delay wanders a nanosecond or two between readings; that is not told each time.
TEST(ptp4l_link, a_change_of_as_capable_or_a_moved_delay_is_notified)
{
    using statusbar::avb_entity::link_change_is_notified;
    using statusbar::avb_entity::LINK_DELAY_NOTIFY_NS;
    using statusbar::avb_entity::Ptp4lLink;
    Ptp4lLink const told{.propagation_delay_ns = 326, .as_capable = true};
    EXPECT_FALSE(link_change_is_notified(told, told));
    EXPECT_FALSE(link_change_is_notified(told, {.propagation_delay_ns = 324, .as_capable = true}));
    EXPECT_FALSE(link_change_is_notified(told, {.propagation_delay_ns = 326 + LINK_DELAY_NOTIFY_NS - 1, .as_capable = true}));
    EXPECT_TRUE(link_change_is_notified(told, {.propagation_delay_ns = 326 + LINK_DELAY_NOTIFY_NS, .as_capable = true}));
    EXPECT_FALSE(link_change_is_notified(told, {.propagation_delay_ns = 326 - LINK_DELAY_NOTIFY_NS + 1, .as_capable = true}));
    EXPECT_TRUE(link_change_is_notified(told, {.propagation_delay_ns = 326 - LINK_DELAY_NOTIFY_NS, .as_capable = true}));
    EXPECT_TRUE(link_change_is_notified(told, {.propagation_delay_ns = 326, .as_capable = false}));
    EXPECT_TRUE(link_change_is_notified(told, {.propagation_delay_ns = 326, .as_capable = std::nullopt}));
    EXPECT_TRUE(link_change_is_notified(told, {.propagation_delay_ns = std::nullopt, .as_capable = true}));
    // Known for the first time, even at a delay of nothing.
    EXPECT_TRUE(link_change_is_notified({}, {.propagation_delay_ns = 0, .as_capable = std::nullopt}));
    EXPECT_FALSE(link_change_is_notified({}, {}));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_ptp4l_grandmaster_test)
