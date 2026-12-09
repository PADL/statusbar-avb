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
    }
}

// A host's gPTP state from ptp4l: the clock it follows with its PATH_TRACE_LIST, or its own clock as its own
// grandmaster; a list that does not start at that grandmaster (an older one) gives the grandmaster alone.
TEST(ptp4l_grandmaster, the_supplied_state_is_the_grandmaster_with_its_path_trace)
{
    auto state = ptp4l(PtpManagementStatus::locked, kSwitch, PortState::slave);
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
    EXPECT_EQ(gptp.path_trace.size(), size_t{1});
    EXPECT_TRUE(gptp.path_trace.front() == kSwitch);

    auto const master = gptp_state_for_ptp4l(ptp4l(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::master), 0);
    EXPECT_TRUE(master.grandmaster == gptp::ClockIdentity{kOwnClock});
    EXPECT_TRUE(master.own_grandmaster);
    auto const listening = gptp_state_for_ptp4l(ptp4l(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::listening), 0);
    EXPECT_FALSE(listening.grandmaster.is_set());
    EXPECT_TRUE(listening.path_trace.empty());
}

// While a new grandmaster's PATH_TRACE_LIST is awaited the last path stands, so the path changes once per grandmaster,
// when the new one's comes; with none held, none. Once the wait is over (a refusal) the grandmaster alone.
TEST(ptp4l_grandmaster, a_new_grandmasters_path_holds_the_last_one_until_it_comes)
{
    auto state = ptp4l(PtpManagementStatus::locked, kSwitch, PortState::slave);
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
    EXPECT_EQ(gptp_state_for_ptp4l(state, 0).path_trace.size(), size_t{1});
}

// A report says what ptp4l has chosen once it answers and, naming its own clock, has said its ports' states; an
// unreachable ptp4l or a PARENT_DATA_SET before any PORT_DATA_SET says nothing yet.
TEST(ptp4l_grandmaster, a_report_is_settled_once_ptp4l_has_said_its_choice)
{
    EXPECT_FALSE(ptp4l_report_settled(PtpManagementState{}));
    EXPECT_FALSE(ptp4l_report_settled(ptp4l(PtpManagementStatus::unreachable, kSwitch, PortState::slave)));
    auto parent_first = ptp4l(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::master);
    parent_first.port_states = {};
    EXPECT_FALSE(ptp4l_report_settled(parent_first));
    EXPECT_TRUE(ptp4l_report_settled(ptp4l(PtpManagementStatus::no_grandmaster, kOwnClock, PortState::listening)));
    auto following = ptp4l(PtpManagementStatus::locked, kSwitch, PortState::slave);
    following.port_states = {};
    EXPECT_TRUE(ptp4l_report_settled(following));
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
