// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/srp/srp_mrp_format.hpp"

#include "statusbar/srp/srp_msrp_format.hpp"
#include "statusbar/srp/srp_mvrp_format.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <iterator>
#include <span>
#include <string>
#include <vector>

using namespace statusbar;
using namespace statusbar::srp;

namespace {

auto msrp_text(std::vector<uint8_t> const& pdu) -> std::string
{
    std::string out;
    (void)msrp::format_msrp(std::back_inserter(out), std::span<uint8_t const>(pdu));
    return out;
}

auto mvrp_text(std::vector<uint8_t> const& pdu) -> std::string
{
    std::string out;
    (void)mvrp::format_mvrp(std::back_inserter(out), std::span<uint8_t const>(pdu));
    return out;
}

/// An MSRPDU: a Domain vector of two values, New and JoinIn; a Listener
/// vector of one value, JoinIn and Ready.
auto domain_and_listener() -> std::vector<uint8_t>
{
    return {
        0x00,                                                        // ProtocolVersion
        4,    4,    0x00, 0x09,                                      // Domain, AttributeLength, AttributeListLength
        0x00, 0x02, 0x06, 0x03,   0x00,   0x02, (0 * 36) + (1 * 6),  // two values from class A, priority 3, VID 2
        0x00, 0x00,                                                  // the list's EndMark
        3,    8,    0x00, 0x0e,                                      // Listener
        0x00, 0x01, 0x02, 0x00,   0x5e,   0x10, 0x00,
        0x01, 0x00, 0x42, 1 * 36, 2 << 6, 0x00, 0x00,  // the list's EndMark
        0x00, 0x00                                     // the PDU's EndMark
    };
}

/// The text of a FirstValue of @p type whose octets, and AttributeLength, are @p octets.
auto first_value_text(msrp::AttributeType const type, std::span<uint8_t const> const octets) -> std::string
{
    std::string out;
    (void)msrp::format_first_value(std::back_inserter(out), type, octets, static_cast<uint8_t>(octets.size()));
    return out;
}

/// A stream of class A on VLAN 2: the least of its traffic and a latency of 125 us.
auto advertise() -> msrp::TalkerAdvertiseFirstValue
{
    msrp::TalkerAdvertiseFirstValue talker{};
    talker.stream_id = tsn::StreamId{ieee::Eui48{0x02, 0x00, 0x5e, 0x10, 0x00, 0x01}, 0x0042};
    talker.destination_address = ieee::Eui48{0x91, 0xe0, 0xf0, 0x00, 0xfe, 0x07};
    talker.vlan_identifier = 2;
    talker.max_frame_size = 224;
    talker.max_interval_frames = 1;
    talker.set_priority(3);
    talker.set_rank(1);
    talker.accumulated_latency = 125000;
    return talker;
}

constexpr uint8_t JOININ_X3 = (1 * 36) + (1 * 6) + 1;

}  // namespace

TEST(mrp_format, an_msrpdu_is_written_message_by_message)
{
    std::string const expected = "  MSRP version=0\n"
                                 "  Message: type=Domain (4) length=4\n"
                                 "    Vector: leave_all=false num_values=2\n"
                                 "      Domain: sr_class=6 priority=3 vid=2\n"
                                 "      Events: New, JoinIn\n"
                                 "  Message: type=Listener (3) length=8\n"
                                 "    Vector: leave_all=false num_values=1\n"
                                 "      Listener: stream_id=02:00:5e:10:00:01:0042\n"
                                 "      Events: JoinIn\n"
                                 "      Declarations: Ready\n"
                                 "  [EndMark]\n";
    EXPECT_EQ(msrp_text(domain_and_listener()), expected);
}

// The values of a vector are set apart the same way all along the line: the
// fourth is the first of the second octet.
TEST(mrp_format, the_events_of_several_octets_are_all_set_apart)
{
    std::string const expected = "  MVRP version=0\n"
                                 "  Message: type=VlanIdentifier (1) length=2\n"
                                 "    Vector: leave_all=true num_values=5\n"
                                 "      VlanIdentifier: vid=100\n"
                                 "      Events: JoinIn, JoinIn, JoinIn, JoinIn, JoinIn\n"
                                 "  [EndMark]\n";
    EXPECT_EQ(mvrp_text({0x00, 1, 2, 0x20, 0x05, 0x00, 0x64, JOININ_X3, (1 * 36) + (1 * 6), 0x00, 0x00, 0x00, 0x00}), expected);
}

// A LeaveAll of no values has its FirstValue and no events.
TEST(mrp_format, a_vector_of_no_values_has_no_event_line)
{
    std::string const expected = "  MVRP version=0\n"
                                 "  Message: type=VlanIdentifier (1) length=2\n"
                                 "    Vector: leave_all=true num_values=0\n"
                                 "      VlanIdentifier: vid=0\n"
                                 "  [EndMark]\n";
    EXPECT_EQ(mvrp_text({0x00, 1, 2, 0x20, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00}), expected);
}

// The text is what a participant reads (srp_mrp_pdu_reader.hpp): it stops at
// an invalid field and says so. Here the Listener's list length runs past
// the PDU.
TEST(mrp_format, the_text_stops_at_an_invalid_field_and_says_so)
{
    auto pdu = domain_and_listener();
    pdu.resize(pdu.size() - 6);
    std::string const expected = "  MSRP version=0\n"
                                 "  Message: type=Domain (4) length=4\n"
                                 "    Vector: leave_all=false num_values=2\n"
                                 "      Domain: sr_class=6 priority=3 vid=2\n"
                                 "      Events: New, JoinIn\n"
                                 "  MSRP malformed: an invalid field, nothing after it is read\n";
    EXPECT_EQ(msrp_text(pdu), expected);
}

// A vector whose header is whole and whose fields are not shows its header.
TEST(mrp_format, a_vector_cut_short_shows_its_header)
{
    std::string const expected = "  MVRP version=0\n"
                                 "  Message: type=VlanIdentifier (1) length=2\n"
                                 "    Vector: leave_all=false num_values=3\n"
                                 "  MVRP malformed: an invalid field, nothing after it is read\n";
    EXPECT_EQ(mvrp_text({0x00, 1, 2, 0x00, 0x03, 0x00}), expected);
}

// An MSRP Message of a type version 0 does not define is named and passed
// over; the PDU's ProtocolVersion is shown as sent.
TEST(mrp_format, an_msrp_message_of_a_type_not_defined_is_named_and_passed_over)
{
    std::string const expected = "  MSRP version=1\n"
                                 "  Message: type=Unknown (5) length=40\n"
                                 "  [EndMark]\n";
    EXPECT_EQ(msrp_text({0x01, 5, 40, 0x00, 0x03, 0xaa, 0xbb, 0xcc, 0x00, 0x00}), expected);
}

// The end of the PDU stands for the EndMark it lacks (IEEE 802.1Q-2022
// 10.8.1.2 f): nothing is malformed, and no EndMark is shown.
TEST(mrp_format, a_pdu_without_its_end_mark_shows_none)
{
    std::string const expected = "  MVRP version=0\n"
                                 "  Message: type=VlanIdentifier (1) length=2\n"
                                 "    Vector: leave_all=false num_values=1\n"
                                 "      VlanIdentifier: vid=100\n"
                                 "      Events: Lv\n";
    EXPECT_EQ(mvrp_text({0x00, 1, 2, 0x00, 0x01, 0x00, 0x64, 5 * 36}), expected);
    EXPECT_EQ(msrp_text({}), std::string{"  MSRP payload empty\n"});
    EXPECT_EQ(mvrp_text({}), std::string{"  MVRP payload empty\n"});
}

// A Talker Advertise's fields each differ, so none can stand in another's
// place.
TEST(mrp_format, a_talker_advertise_shows_its_stream_and_its_traffic)
{
    std::string const expected = "      TalkerAdvertise: stream_id=02:00:5e:10:00:01:0042 dest=91:e0:f0:00:fe:07 vid=2 "
                                 "max_frame=224 max_interval=1 priority=3 rank=1 latency=125000\n";
    EXPECT_EQ(first_value_text(msrp::AttributeType::TalkerAdvertise, make_const_span(advertise())), expected);
}

TEST(mrp_format, a_talker_failed_shows_the_bridge_and_the_reason)
{
    msrp::TalkerFailedFirstValue failed{};
    failed.advertise = advertise();
    failed.failure_bridge_id = ieee::Eui64{0x80, 0x00, 0x02, 0x00, 0x5e, 0x20, 0x00, 0x09};
    failed.set_failure_code(msrp::FailureCode::InsufficientBandwidth);
    std::string const expected = "      TalkerFailed: stream_id=02:00:5e:10:00:01:0042 dest=91:e0:f0:00:fe:07 vid=2 "
                                 "failure_bridge=80:00:02:00:5e:20:00:09 failure_code=" +
        std::string{msrp::failure_code_name(msrp::FailureCode::InsufficientBandwidth)} + " (1)\n";
    EXPECT_EQ(first_value_text(msrp::AttributeType::TalkerFailed, make_const_span(failed)), expected);
}

// An AttributeLength one short of the record: the record is not read.
TEST(mrp_format, a_talker_record_cut_short_shows_nothing)
{
    msrp::TalkerFailedFirstValue const failed{};
    auto const octets = make_const_span(failed);
    EXPECT_EQ(first_value_text(msrp::AttributeType::TalkerAdvertise, octets.first(24)), std::string{});
    EXPECT_EQ(first_value_text(msrp::AttributeType::TalkerFailed, octets.first(33)), std::string{});
}

TEST_MAIN(statusbar_srp, srp_mrp_format_test)
