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

using namespace statusbar;
using statusbar::avb_entity::followed_grandmaster;
using statusbar::avb_entity::ptp4l_has_grandmaster;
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

TEST_MAIN(statusbar_avb_entity, avb_entity_ptp4l_grandmaster_test)
