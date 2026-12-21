// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/srp/srp_mrp_pdu_reader.hpp"

#include "statusbar/srp/srp_msrp.hpp"
#include "statusbar/srp/srp_mvrp.hpp"
#include "statusbar/test/test.hpp"

#include <cstdint>
#include <span>
#include <vector>

using namespace statusbar::srp;
using mrp::AttributeEvent;
using mrp::PduRead;

namespace {

/// What a read handed on, in order.
struct Seen
{
    std::vector<uint8_t> messages{};  // each Message's AttributeType
    std::vector<mrp::PduVectorHeader> headers{};
    std::vector<mrp::PduVector> vectors{};
    std::vector<mrp::PduValue> values{};
};

struct Recorder : mrp::PduVisitor
{
    Seen seen{};
    void message(mrp::PduMessage const& message) { seen.messages.push_back(message.attribute_type); }
    void vector_header(mrp::PduVectorHeader const& header) { seen.headers.push_back(header); }
    void vector(mrp::PduVector const& vector) { seen.vectors.push_back(vector); }
    void value(mrp::PduVector const& /*vector*/, mrp::PduValue const& value) { seen.values.push_back(value); }
};

auto read(std::vector<uint8_t> const& pdu, mrp::PduFormat const& format, Recorder& recorder) -> PduRead
{
    return mrp::read_pdu(std::span<uint8_t const>(pdu), format, recorder);
}

constexpr uint8_t MSRP_DOMAIN = static_cast<uint8_t>(msrp::AttributeType::Domain);
constexpr uint8_t LISTENER = static_cast<uint8_t>(msrp::AttributeType::Listener);
constexpr uint8_t VLAN = static_cast<uint8_t>(mvrp::AttributeType::VlanIdentifier);
constexpr uint8_t NEW_JOININ_MT = (0 * 36) + (1 * 6) + 4;  // New, JoinIn, Mt
constexpr uint8_t NO_SUCH_EVENT = 216;                     // its first event unpacks as 6

/// An MSRP Domain Message of one vector: two values, New and JoinIn.
auto domain_message() -> std::vector<uint8_t>
{
    return {MSRP_DOMAIN, 4, 0x00, 0x09, 0x00, 0x02, 0x05, 0x02, 0x00, 0x02, NEW_JOININ_MT, 0x00, 0x00};
}

/// An MSRP Listener Message of one vector: one value, JoinIn, Ready.
auto listener_message() -> std::vector<uint8_t>
{
    return {LISTENER, 8, 0x00, 0x0e, 0x00, 0x01, 1, 2, 3, 4, 5, 6, 0x00, 0x07, 1 * 36, 2 << 6, 0x00, 0x00};
}

/// A PDU of @p messages, ProtocolVersion first and EndMark last.
auto pdu_of(std::vector<std::vector<uint8_t>> const& messages) -> std::vector<uint8_t>
{
    std::vector<uint8_t> pdu{0x00};
    for (auto const& message : messages) {
        pdu.insert(pdu.end(), message.begin(), message.end());
    }
    pdu.insert(pdu.end(), {0x00, 0x00});
    return pdu;
}

}  // namespace

TEST(mrp_pdu_reader, an_msrpdu_is_handed_on_message_by_message_and_value_by_value)
{
    Recorder r{};
    auto const pdu = pdu_of({domain_message(), listener_message()});  // the vectors seen are spans of it
    EXPECT_EQ(read(pdu, msrp::PDU_FORMAT, r), PduRead::Ended);
    EXPECT_TRUE(r.seen.messages == (std::vector<uint8_t>{MSRP_DOMAIN, LISTENER}));
    EXPECT_EQ(r.seen.vectors.size(), 2U);
    EXPECT_EQ(r.seen.values.size(), 3U);
    if (r.seen.vectors.size() == 2 && r.seen.values.size() == 3) {
        EXPECT_EQ(r.seen.vectors[0].header.number_of_values, 2U);
        EXPECT_EQ(r.seen.vectors[0].first_value.size(), 4U);
        EXPECT_TRUE(r.seen.vectors[0].four_packed.empty());
        EXPECT_EQ(r.seen.values[0].event, AttributeEvent::New);
        EXPECT_EQ(r.seen.values[1].event, AttributeEvent::JoinIn);
        EXPECT_EQ(r.seen.values[1].index, 1U);
        EXPECT_EQ(r.seen.vectors[1].four_packed.size(), 1U);
        EXPECT_EQ(r.seen.values[2].four_packed_event, 2U);  // Ready
        EXPECT_EQ(msrp::nth_value<msrp::ListenerFirstValue>(r.seen.vectors[1].first_value, 0).stream_id.get_unique_id(), 7U);
    }
}

// IEEE 802.1Q-2022 10.8.2.8 f: a vector of no values still has its FirstValue.
TEST(mrp_pdu_reader, an_empty_leaveall_vector_has_its_first_value)
{
    Recorder r{};
    std::vector<uint8_t> const message{MSRP_DOMAIN, 4, 0x00, 0x08, 0x20, 0x00, 0x06, 0x03, 0x00, 0x02, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({message}), msrp::PDU_FORMAT, r), PduRead::Ended);
    EXPECT_EQ(r.seen.vectors.size(), 1U);
    EXPECT_TRUE(!r.seen.vectors.empty() && r.seen.vectors[0].header.leave_all && r.seen.vectors[0].header.number_of_values == 0);
    EXPECT_TRUE(r.seen.values.empty());
}

// Without the FirstValue the list ends early: the LeaveAll in the header was
// handed on, the vector is malformed.
TEST(mrp_pdu_reader, an_empty_leaveall_vector_without_its_first_value_is_malformed)
{
    Recorder r{};
    std::vector<uint8_t> const message{MSRP_DOMAIN, 4, 0x00, 0x04, 0x20, 0x00, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({message}), msrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_EQ(r.seen.headers.size(), 1U);
    EXPECT_TRUE(!r.seen.headers.empty() && r.seen.headers[0].leave_all);
    EXPECT_TRUE(r.seen.vectors.empty());
}

TEST(mrp_pdu_reader, an_msrp_type_not_defined_is_passed_over_whole)
{
    Recorder r{};
    std::vector<uint8_t> const unknown{7, 4, 0x00, 0x04, 0x12, 0x34, 0x56, 0x78};
    EXPECT_EQ(read(pdu_of({unknown, domain_message()}), msrp::PDU_FORMAT, r), PduRead::Ended);
    EXPECT_TRUE(r.seen.messages == (std::vector<uint8_t>{7, MSRP_DOMAIN}));
    EXPECT_EQ(r.seen.values.size(), 2U);
}

TEST(mrp_pdu_reader, an_msrp_attribute_length_short_of_the_first_value_is_malformed)
{
    Recorder r{};
    std::vector<uint8_t> const short_length{MSRP_DOMAIN, 3, 0x00, 0x02, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({short_length, domain_message()}), msrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_TRUE(r.seen.values.empty());
}

// Milan v1.3 4.2.7.1.2: the values before an invalid event are handed on;
// nothing after it is, nor any later Message.
TEST(mrp_pdu_reader, what_follows_an_invalid_event_is_not_handed_on)
{
    Recorder r{};
    auto bad = domain_message();
    bad[10] = NO_SUCH_EVENT;
    EXPECT_EQ(read(pdu_of({domain_message(), bad, listener_message()}), msrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_TRUE(r.seen.messages == (std::vector<uint8_t>{MSRP_DOMAIN, MSRP_DOMAIN}));
    EXPECT_EQ(r.seen.vectors.size(), 2U);
    EXPECT_EQ(r.seen.values.size(), 2U);
}

TEST(mrp_pdu_reader, a_list_length_past_the_pdu_is_malformed)
{
    Recorder r{};
    auto pdu = pdu_of({domain_message()});
    pdu[4] = 0x40;
    EXPECT_EQ(read(pdu, msrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_TRUE(r.seen.messages.empty());
}

TEST(mrp_pdu_reader, a_vector_past_its_list_is_malformed_after_its_header)
{
    Recorder r{};
    auto message = domain_message();
    message[5] = 50;  // NumberOfValues 50 in a list of one event octet
    EXPECT_EQ(read(pdu_of({message}), msrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_EQ(r.seen.headers.size(), 1U);
    EXPECT_TRUE(r.seen.vectors.empty());
}

// IEEE 802.1Q-2022 10.8.3.5 b: a PDU of a higher ProtocolVersion is read as
// one of ours. A station of that standard sends MSRP with version 1
// (35.2.2.3): its Domain is read, and its Talker Enhanced Message, type 5,
// which version 0 does not define, is passed over by its AttributeListLength
// (10.8.3.5 c 1).
TEST(mrp_pdu_reader, a_pdu_of_a_higher_protocol_version_is_read_as_ours)
{
    Recorder r{};
    std::vector<uint8_t> const talker_enhanced{5, 40, 0x00, 0x05, 0x00, 0x01, 0xaa, 0xbb, 0xcc};
    auto pdu = pdu_of({talker_enhanced, domain_message(), listener_message()});
    pdu[0] = 0x01;
    EXPECT_EQ(read(pdu, msrp::PDU_FORMAT, r), PduRead::Ended);
    EXPECT_TRUE(r.seen.messages == (std::vector<uint8_t>{5, MSRP_DOMAIN, LISTENER}));
    EXPECT_EQ(r.seen.values.size(), 3U);
    Recorder s{};
    pdu[0] = 0xff;
    EXPECT_EQ(read(pdu, msrp::PDU_FORMAT, s), PduRead::Ended);
    EXPECT_EQ(s.seen.values.size(), 3U);
}

TEST(mrp_pdu_reader, nothing_is_empty_and_too_short_is_malformed)
{
    Recorder r{};
    EXPECT_EQ(read({}, msrp::PDU_FORMAT, r), PduRead::Empty);
    EXPECT_EQ(read({0x01}, msrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_EQ(read({0x00, 0x00}, msrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_EQ(read({0x00, 0x00, 0x00}, mvrp::PDU_FORMAT, r), PduRead::Ended);
    EXPECT_TRUE(mrp::is_malformed(PduRead::Malformed));
    EXPECT_FALSE(mrp::is_malformed(PduRead::RanOut));
}

// IEEE 802.1Q-2022 10.8.1.2 f: "If the end of an MRPDU is encountered before
// an EndMark is reached, then processing of the PDU is terminated as if an
// EndMark had been reached."
TEST(mrp_pdu_reader, a_pdu_without_its_end_mark_runs_out)
{
    Recorder r{};
    auto pdu = pdu_of({domain_message()});
    pdu.resize(pdu.size() - 2);
    EXPECT_EQ(read(pdu, msrp::PDU_FORMAT, r), PduRead::RanOut);
    EXPECT_EQ(r.seen.values.size(), 2U);
}

// The same for an MSRP list: one that ends where the PDU does needs no
// EndMark of its own. One that ends short of the PDU's end does.
TEST(mrp_pdu_reader, an_msrp_list_needs_its_end_mark_unless_it_ends_where_the_pdu_does)
{
    Recorder r{};
    std::vector<uint8_t> const no_end_mark{MSRP_DOMAIN, 4, 0x00, 0x07, 0x00, 0x02, 0x05, 0x02, 0x00, 0x02, NEW_JOININ_MT};
    auto at_the_end = pdu_of({no_end_mark});
    at_the_end.resize(at_the_end.size() - 2);
    EXPECT_EQ(read(at_the_end, msrp::PDU_FORMAT, r), PduRead::RanOut);
    EXPECT_EQ(r.seen.values.size(), 2U);
    Recorder s{};
    EXPECT_EQ(read(pdu_of({no_end_mark}), msrp::PDU_FORMAT, s), PduRead::Malformed);
    EXPECT_EQ(s.seen.values.size(), 2U);
    Recorder u{};
    EXPECT_EQ(read(pdu_of({no_end_mark, listener_message()}), msrp::PDU_FORMAT, u), PduRead::Malformed);
    EXPECT_TRUE(u.seen.messages == (std::vector<uint8_t>{MSRP_DOMAIN}));
}

// One octet left over is neither an EndMark nor the start of a Message or a
// vector: the PDU is cut inside a field (IEEE 802.1Q-2022 10.8.3.4 b). What
// was whole before it has been handed on.
TEST(mrp_pdu_reader, one_octet_left_over_is_malformed)
{
    Recorder r{};
    auto half_an_end_mark = pdu_of({domain_message()});
    half_an_end_mark.pop_back();
    EXPECT_EQ(read(half_an_end_mark, msrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_EQ(r.seen.values.size(), 2U);
    Recorder s{};
    std::vector<uint8_t> const half_a_vector_header{0x00, VLAN, 2, 0x00, 0x01, 0x00, 0x64, 1 * 36, 0x00};
    EXPECT_EQ(read(half_a_vector_header, mvrp::PDU_FORMAT, s), PduRead::Malformed);
    EXPECT_EQ(s.seen.values.size(), 1U);
    // An MSRP list that ends where the PDU does, a whole vector and one octet in it.
    Recorder u{};
    std::vector<uint8_t> const pdu{0x00, MSRP_DOMAIN, 4, 0x00, 0x08, 0x00, 0x02, 0x05, 0x02, 0x00, 0x02, NEW_JOININ_MT, 0x00};
    EXPECT_EQ(read(pdu, msrp::PDU_FORMAT, u), PduRead::Malformed);
    EXPECT_EQ(u.seen.values.size(), 2U);
}

//
// MVRP: no AttributeListLength.
//

TEST(mrp_pdu_reader, an_mvrpdu_list_runs_to_its_end_mark)
{
    Recorder r{};
    std::vector<uint8_t> const message{VLAN, 2, 0x20, 0x02, 0x00, 0x64, NEW_JOININ_MT, 0x00, 0x01, 0x00, 0xc8, 4 * 36, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({message, message}), mvrp::PDU_FORMAT, r), PduRead::Ended);
    EXPECT_TRUE(r.seen.messages == (std::vector<uint8_t>{VLAN, VLAN}));
    EXPECT_EQ(r.seen.vectors.size(), 4U);
    EXPECT_EQ(r.seen.values.size(), 6U);
    EXPECT_TRUE(r.seen.vectors.size() == 4 && r.seen.vectors[0].header.leave_all && !r.seen.vectors[1].header.leave_all);
}

TEST(mrp_pdu_reader, an_mvrp_type_not_defined_passes_only_with_an_empty_list)
{
    Recorder r{};
    std::vector<uint8_t> const empty{2, 2, 0x00, 0x00};
    std::vector<uint8_t> const vlan{VLAN, 2, 0x00, 0x01, 0x00, 0x64, 1 * 36, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({empty, vlan}), mvrp::PDU_FORMAT, r), PduRead::Ended);
    EXPECT_EQ(r.seen.values.size(), 1U);
    Recorder s{};
    std::vector<uint8_t> const full{2, 2, 0x00, 0x01, 0x00, 0x64, 1 * 36, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({full, vlan}), mvrp::PDU_FORMAT, s), PduRead::Malformed);
    EXPECT_TRUE(s.seen.values.empty());
}

// IEEE 802.1Q-2022 10.8.3.4 a: the PDU ends after a whole VectorAttribute,
// which "is processed normally, and processing of the PDU terminates".
TEST(mrp_pdu_reader, an_mvrp_list_cut_by_the_end_of_the_pdu_runs_out)
{
    Recorder r{};
    std::vector<uint8_t> const pdu{0x00, VLAN, 2, 0x00, 0x01, 0x00, 0x64, 1 * 36};
    EXPECT_EQ(read(pdu, mvrp::PDU_FORMAT, r), PduRead::RanOut);
    EXPECT_EQ(r.seen.values.size(), 1U);
}

TEST(mrp_pdu_reader, an_mvrp_vector_with_a_short_attribute_length_is_malformed)
{
    Recorder r{};
    std::vector<uint8_t> const message{VLAN, 1, 0x00, 0x01, 0x64, 1 * 36, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({message}), mvrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_TRUE(r.seen.headers.empty());
    Recorder s{};
    std::vector<uint8_t> const empty_list{VLAN, 1, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({empty_list}), mvrp::PDU_FORMAT, s), PduRead::Ended);
}

// IEEE 802.1Q-2022 11.2.3.1.7: an MVRP value names a VID from 0 through 4094.
// A vector whose values count up past it holds an invalid NumberOfValues, and
// nothing of it is handed on: not the values still in range either.
TEST(mrp_pdu_reader, an_mvrp_vector_whose_values_pass_the_last_vid_is_malformed)
{
    Recorder r{};
    std::vector<uint8_t> const to_the_last{VLAN, 2, 0x00, 0x05, 0x0f, 0xfa, 1 * 43, 1 * 42, 0x00, 0x00};  // 4090 to 4094
    EXPECT_EQ(read(pdu_of({to_the_last}), mvrp::PDU_FORMAT, r), PduRead::Ended);
    EXPECT_EQ(r.seen.values.size(), 5U);
    Recorder s{};
    std::vector<uint8_t> const past_it{VLAN, 2, 0x00, 0x06, 0x0f, 0xfa, 1 * 43, 1 * 43, 0x00, 0x00};  // 4090 to 4095
    EXPECT_EQ(read(pdu_of({past_it}), mvrp::PDU_FORMAT, s), PduRead::Malformed);
    EXPECT_EQ(s.seen.headers.size(), 1U);
    EXPECT_TRUE(s.seen.vectors.empty());
    EXPECT_TRUE(s.seen.values.empty());
}

// The FirstValue is two octets and all of them count: 0x1002 is not VID 2.
// Of a vector of no values, a LeaveAll's, the FirstValue is not looked at.
TEST(mrp_pdu_reader, an_mvrp_first_value_past_the_last_vid_is_malformed_unless_the_vector_has_no_values)
{
    Recorder r{};
    std::vector<uint8_t> const vid_4095{VLAN, 2, 0x00, 0x01, 0x0f, 0xff, 1 * 36, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({vid_4095}), mvrp::PDU_FORMAT, r), PduRead::Malformed);
    std::vector<uint8_t> const high_bits{VLAN, 2, 0x00, 0x01, 0x10, 0x02, 1 * 36, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({high_bits}), mvrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_TRUE(r.seen.values.empty());
    std::vector<uint8_t> const leave_all{VLAN, 2, 0x20, 0x00, 0xff, 0xff, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({leave_all}), mvrp::PDU_FORMAT, r), PduRead::Ended);
    EXPECT_TRUE(r.seen.vectors.size() == 1 && r.seen.vectors[0].header.leave_all);
}

// The vectors before the one turned down are taken (Milan v1.3 4.2.7.1.2).
TEST(mrp_pdu_reader, the_vectors_before_one_the_application_turns_down_are_handed_on)
{
    Recorder r{};
    std::vector<uint8_t> const message{VLAN, 2, 0x00, 0x01, 0x00, 0x64, 1 * 36, 0x00, 0x01, 0x0f, 0xff, 1 * 36, 0x00, 0x00};
    EXPECT_EQ(read(pdu_of({message, message}), mvrp::PDU_FORMAT, r), PduRead::Malformed);
    EXPECT_EQ(r.seen.messages.size(), 1U);
    EXPECT_EQ(r.seen.values.size(), 1U);
}

TEST_MAIN(statusbar_srp, srp_mrp_pdu_reader_test)
