// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The Address Access analysis reads a capture file: its addresses, lengths and record times are
// whatever the file holds, and none of them may wrap a sum or a difference.

#include "statusbar/atdecc/atdecc_aecp_aa_analysis.hpp"

#include "statusbar/test/test.hpp"

#include <cstdint>
#include <string>

using namespace statusbar::atdecc;
using statusbar::ieee::Eui64;

namespace {

constexpr uint64_t CONTROLLER = 0x0011223344556677ULL;

/// An Address Access response with sequence id @p seq from CONTROLLER's conversation.
auto response(uint16_t const seq) -> AecpAaDu
{
    AecpAaDu pdu{};
    pdu.common.controller_entity_id = Eui64{}.from_uint64(CONTROLLER);
    pdu.common.sequence_id = seq;
    return pdu;
}

/// @p state with one command of sequence id @p seq pending, sent at @p send_time_us.
void add_pending(AnalysisState& state, uint16_t const seq, uint64_t const send_time_us)
{
    PendingCommand cmd{};
    cmd.send_time_us = send_time_us;
    cmd.sequence_id = seq;
    cmd.controller = Eui64{}.from_uint64(CONTROLLER);
    state.pending[PendingKey{.controller = cmd.controller, .sequence_id = seq}] = cmd;
}

}  // namespace

// A TLV whose address plus length passes the end of the 64-bit address space is noted and not
// tracked: the next TLV is not measured against a wrapped end.
TEST(aecp_aa_analysis, a_tlv_that_runs_past_the_address_space_is_not_tracked)
{
    AddressTracker trk;
    update_address_tracker(trk, 0xFFFFFFFFFFFFFFF0ULL, 0x20, 1, 100, 0, "WRITE");
    EXPECT_FALSE(trk.has_first);
    EXPECT_EQ(trk.total_bytes, 0U);
    EXPECT_EQ(trk.issues.size(), 1U);

    update_address_tracker(trk, 0xFFFFFFFFFFFFFFF8ULL, 4, 2, 200, 0, "WRITE");
    EXPECT_TRUE(trk.has_first);
    EXPECT_EQ(trk.expected_next, 0xFFFFFFFFFFFFFFFCULL);
    EXPECT_EQ(trk.gap_count, 0U);
    EXPECT_EQ(trk.overlap_count, 0U);
    EXPECT_EQ(trk.issues.size(), 1U);

    // One that ends at the last address is tracked; one that ends past it is not, and what was
    // tracked stays.
    update_address_tracker(trk, 0xFFFFFFFFFFFFFFFCULL, 3, 3, 300, 0, "WRITE");
    EXPECT_EQ(trk.expected_next, 0xFFFFFFFFFFFFFFFFULL);
    update_address_tracker(trk, 0xFFFFFFFFFFFFFFFFULL, 1, 4, 400, 0, "WRITE");
    EXPECT_EQ(trk.expected_next, 0xFFFFFFFFFFFFFFFFULL);
    EXPECT_EQ(trk.total_bytes, 7U);
    EXPECT_EQ(trk.issues.size(), 2U);
    EXPECT_EQ(trk.gap_count, 0U);
}

// A record stamped before the one it is measured from gives a negative time, not a wrapped one.
TEST(aecp_aa_analysis, a_time_before_the_one_it_is_measured_from_is_negative)
{
    EXPECT_EQ(capture_seconds_between(0, 1'500'000), 1.5);
    EXPECT_EQ(capture_seconds_between(100, 100), 0.0);
    EXPECT_EQ(capture_seconds_between(1'500'000, 0), -1.5);
    EXPECT_TRUE(capture_seconds_between(1, UINT64_MAX) > 1.8e13);
    EXPECT_TRUE(capture_seconds_between(UINT64_MAX, 1) < -1.8e13);

    UploadSession session;
    session.log_timeline(50, 100, "early");
    session.log_issue(50, 100, "early");
    EXPECT_TRUE(session.timeline.at(0) == "-0.000050s  early");
    EXPECT_TRUE(session.issues.at(0) == "-0.000s  early");
}

// A response stamped before its command is not that command's response: it is not counted, no
// response time is made from it, and the command goes on waiting.
TEST(aecp_aa_analysis, a_response_stamped_before_its_command_is_dropped)
{
    AnalysisState state;
    ConversationStats conv;
    add_pending(state, 7, 100);

    process_aa_response(conv, state, response(7), 50);
    EXPECT_EQ(conv.responses_received, 0U);
    EXPECT_TRUE(conv.rtt_us.empty());
    EXPECT_EQ(state.pending.size(), 1U);

    process_aa_response(conv, state, response(7), 150);
    EXPECT_EQ(conv.responses_received, 1U);
    EXPECT_TRUE((conv.rtt_us.size() == 1U) && (conv.rtt_us.front() == 50.0));
    EXPECT_TRUE(state.pending.empty());
}

TEST_MAIN(statusbar_atdecc, atdecc_aecp_aa_analysis_test)
