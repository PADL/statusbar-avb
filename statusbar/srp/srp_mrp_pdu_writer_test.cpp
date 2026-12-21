// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/srp/srp_mrp_pdu_writer.hpp"

#include "statusbar/buffer/buffer.hpp"
#include "statusbar/srp/srp_mrp_pdu_reader.hpp"
#include "statusbar/srp/srp_msrp.hpp"
#include "statusbar/srp/srp_mvrp.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/test/test.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <span>
#include <system_error>
#include <utility>
#include <vector>

using namespace statusbar::srp;
using mrp::AttributeEvent;
using mrp::PduMessageWrite;
using mrp::PduMessageWriter;
using mrp::PduRead;
using mrp::PduWriter;
using statusbar::failure;
using statusbar::is_failure;
using statusbar::is_success;
using statusbar::Status;
using statusbar::success;

namespace {

constexpr uint8_t TALKER = static_cast<uint8_t>(msrp::AttributeType::TalkerAdvertise);
constexpr uint8_t LISTENER = static_cast<uint8_t>(msrp::AttributeType::Listener);
constexpr uint8_t MSRP_DOMAIN = static_cast<uint8_t>(msrp::AttributeType::Domain);
constexpr uint8_t VLAN = static_cast<uint8_t>(mvrp::AttributeType::VlanIdentifier);

constexpr std::array<uint8_t, 4> CLASS_5{0x05, 0x02, 0x00, 0x02};
constexpr std::array<uint8_t, 8> STREAM_7{1, 2, 3, 4, 5, 6, 0x00, 0x07};
constexpr std::array<uint8_t, 2> VID_2{0x00, 0x02};
constexpr std::array<uint8_t, 2> VID_5{0x00, 0x05};

constexpr size_t FRAME = 1500;

/// The event of the value at each index, from a list.
auto from(std::vector<AttributeEvent> events)
{
    return [events](size_t const i) { return events[i]; };
}

/// The PDU @p body writes for @p format into a buffer of @p capacity octets.
template <class Body>
auto written(size_t const capacity, mrp::PduFormat const& format, Body&& body) -> std::vector<uint8_t>
{
    std::vector<uint8_t> storage(capacity);
    statusbar::MutableBuffer out{std::span<uint8_t>(storage)};
    auto const pdu = mrp::write_pdu(out, format, std::forward<Body>(body));
    return {pdu.begin(), pdu.end()};
}

/// The octets of @p parts, one after another.
auto joined(std::vector<std::vector<uint8_t>> const& parts) -> std::vector<uint8_t>
{
    std::vector<uint8_t> all{};
    for (auto const& part : parts) {
        all.insert(all.end(), part.begin(), part.end());
    }
    return all;
}

/// One VLAN vector of one value, a JoinIn.
auto one_vlan(PduMessageWriter& m, std::array<uint8_t, 2> const& vid) -> Status
{
    return m.vector(false, 1, vid, [](size_t) { return AttributeEvent::JoinIn; });
}

/// What a read handed on: each vector's header and each value, in order.
struct Recorder : mrp::PduVisitor
{
    std::vector<mrp::PduVectorHeader> vectors{};
    std::vector<mrp::PduValue> values{};
    void vector(mrp::PduVector const& vector) { vectors.push_back(vector.header); }
    void value(mrp::PduVector const& /*vector*/, mrp::PduValue const& value) { values.push_back(value); }
};

constexpr std::array<AttributeEvent, 6> SIX_EVENTS{
    AttributeEvent::New,
    AttributeEvent::JoinIn,
    AttributeEvent::In,
    AttributeEvent::JoinMt,
    AttributeEvent::Mt,
    AttributeEvent::Lv};

/// A Listener vector of @p count values whose events and FourPackedTypes
/// run through every one of them.
auto listener_vector_of(size_t const count) -> std::vector<uint8_t>
{
    return written(FRAME, msrp::PDU_FORMAT, [count](PduWriter& w) {
        (void)w.message(LISTENER, [count](PduMessageWriter& m) {
            return m.vector(
                false,
                count,
                STREAM_7,
                [](size_t const i) { return SIX_EVENTS[i % 6]; },
                [](size_t const i) { return static_cast<uint8_t>(i % 4); });
        });
    });
}

}  // namespace

// The octets below are written out by hand from IEEE 802.1Q-2022 10.8.1.2 and
// 35.2.2.3, not made with the writer or checked with the reader.
TEST(mrp_pdu_writer, an_msrpdu_is_written_octet_for_octet)
{
    auto const pdu = written(FRAME, msrp::PDU_FORMAT, [](PduWriter& w) {
        EXPECT_TRUE(w.message(MSRP_DOMAIN, [](PduMessageWriter& m) {
            return m.vector(false, 2, CLASS_5, from({AttributeEvent::New, AttributeEvent::JoinIn}));
        }) == PduMessageWrite::Written);
        EXPECT_TRUE(w.message(LISTENER, [](PduMessageWriter& m) {
            return m.vector(false, 1, STREAM_7, [](size_t) { return AttributeEvent::JoinIn; }, [](size_t) { return uint8_t{2}; });
        }) == PduMessageWrite::Written);
    });
    auto const expected = joined({
        {0x00},                          // ProtocolVersion
        {MSRP_DOMAIN, 4, 0x00, 0x09},    // AttributeType, AttributeLength, AttributeListLength
        {0x00, 0x02},                    // VectorHeader: two values
        {0x05, 0x02, 0x00, 0x02},        // FirstValue
        {(0 * 36) + (1 * 6) + 0},        // New, JoinIn, and a place with no value: 0
        {0x00, 0x00},                    // EndMark of the list
        {LISTENER, 8, 0x00, 0x0e},       // AttributeType, AttributeLength, AttributeListLength
        {0x00, 0x01},                    // VectorHeader: one value
        {1, 2, 3, 4, 5, 6, 0x00, 0x07},  // FirstValue
        {(1 * 36) + (0 * 6) + 0},        // JoinIn, and two places with no value: 0
        {2 << 6},                        // Ready, and three places with no value
        {0x00, 0x00},                    // EndMark of the list
        {0x00, 0x00},                    // EndMark of the PDU
    });
    EXPECT_TRUE(pdu == expected);
}

TEST(mrp_pdu_writer, an_mvrpdu_has_no_attribute_list_length)
{
    auto const pdu = written(FRAME, mvrp::PDU_FORMAT, [](PduWriter& w) {
        (void)w.message(VLAN, [](PduMessageWriter& m) {
            EXPECT_TRUE(is_success(one_vlan(m, VID_2)));
            return m.vector(true, 2, VID_5, from({AttributeEvent::New, AttributeEvent::Lv}));
        });
    });
    auto const expected = joined({
        {0x00},                    // ProtocolVersion
        {VLAN, 2},                 // AttributeType, AttributeLength
        {0x00, 0x01, 0x00, 0x02},  // one value, VID 2
        {(1 * 36) + (0 * 6) + 0},  // JoinIn
        {0x20, 0x02, 0x00, 0x05},  // LeaveAll, two values, from VID 5
        {(0 * 36) + (5 * 6) + 0},  // New, Lv
        {0x00, 0x00},              // EndMark of the list
        {0x00, 0x00},              // EndMark of the PDU
    });
    EXPECT_TRUE(pdu == expected);
}

TEST(mrp_pdu_writer, the_attribute_list_length_counts_every_vector_and_the_end_mark)
{
    auto const pdu = written(FRAME, msrp::PDU_FORMAT, [](PduWriter& w) {
        (void)w.message(MSRP_DOMAIN, [](PduMessageWriter& m) {
            auto const join = [](size_t) { return AttributeEvent::JoinIn; };
            EXPECT_TRUE(is_success(m.vector(false, 1, CLASS_5, join)));
            EXPECT_TRUE(is_success(m.vector(false, 4, CLASS_5, join)));
            return m.vector(true, 3, CLASS_5, join);
        });
    });
    // Three vectors of 2 + 4 octets and 1, 2 and 1 octets of events, and the EndMark.
    EXPECT_EQ(mrp::read_doublet_at(pdu, 3), (3U * 6U) + 4U + 2U);
    EXPECT_EQ(pdu.size(), 1U + 4U + (3U * 6U) + 4U + 2U + 2U);
}

TEST(mrp_pdu_writer, a_leave_all_of_no_values_carries_a_first_value_of_zeros)
{
    auto const pdu = written(
        FRAME, msrp::PDU_FORMAT, [](PduWriter& w) { (void)w.message(TALKER, [](PduMessageWriter& m) { return m.leave_all(); }); });
    std::vector<uint8_t> expected{0x00, TALKER, 25, 0x00, 2 + 25 + 2, 0x20, 0x00};
    expected.insert(expected.end(), 25 + 2 + 2, 0x00);  // the FirstValue and the two EndMarks
    EXPECT_TRUE(pdu == expected);
}

// Every count from one value to three octets of each packing, read back by
// the reader: the places past the last value are not values.
TEST(mrp_pdu_writer, each_value_written_is_the_value_read)
{
    for (size_t count = 1; count <= 13; ++count) {
        auto const pdu = listener_vector_of(count);
        Recorder r{};
        EXPECT_TRUE(mrp::read_pdu(std::span<uint8_t const>(pdu), msrp::PDU_FORMAT, r) == PduRead::Ended);
        EXPECT_EQ(r.vectors.size(), 1U);
        EXPECT_EQ(r.values.size(), count);
        for (size_t i = 0; i < r.values.size(); ++i) {
            EXPECT_TRUE(r.values[i].event == SIX_EVENTS[i % 6]);
            EXPECT_EQ(r.values[i].four_packed_event, i % 4);
        }
    }
}

TEST(mrp_pdu_writer, a_message_with_no_vector_is_not_written)
{
    auto const pdu = written(FRAME, mvrp::PDU_FORMAT, [](PduWriter& w) {
        EXPECT_TRUE(w.message(VLAN, [](PduMessageWriter&) { return success(); }) == PduMessageWrite::Empty);
        EXPECT_EQ(w.message_count(), 0U);
    });
    EXPECT_TRUE(pdu.empty());  // and a PDU with no Message is no PDU
}

TEST(mrp_pdu_writer, a_message_with_no_vector_leaves_the_messages_before_it)
{
    auto const pdu = written(FRAME, mvrp::PDU_FORMAT, [](PduWriter& w) {
        (void)w.message(VLAN, [](PduMessageWriter& m) { return one_vlan(m, VID_2); });
        EXPECT_TRUE(w.message(VLAN, [](PduMessageWriter&) { return success(); }) == PduMessageWrite::Empty);
    });
    EXPECT_TRUE(pdu == (std::vector<uint8_t>{0x00, VLAN, 2, 0x00, 0x01, 0x00, 0x02, 36, 0x00, 0x00, 0x00, 0x00}));
}

// One VLAN vector of one value makes a PDU of 12 octets: the version, the
// Message's two, the vector's five and the two EndMarks.
TEST(mrp_pdu_writer, a_vector_goes_in_when_the_end_marks_after_it_fit_too)
{
    auto const one = [](PduWriter& w) { (void)w.message(VLAN, [](PduMessageWriter& m) { return one_vlan(m, VID_2); }); };
    EXPECT_EQ(written(12, mvrp::PDU_FORMAT, one).size(), 12U);
    EXPECT_TRUE(written(11, mvrp::PDU_FORMAT, one).empty());  // the vector alone would fit
}

TEST(mrp_pdu_writer, an_msrp_vector_goes_in_when_the_end_marks_after_it_fit_too)
{
    auto const one = [](PduWriter& w) {
        (void)w.message(MSRP_DOMAIN, [](PduMessageWriter& m) {
            return m.vector(false, 1, CLASS_5, [](size_t) { return AttributeEvent::New; });
        });
    };
    EXPECT_EQ(written(16, msrp::PDU_FORMAT, one).size(), 16U);  // 1 + 4 + 7 + 2 + 2
    EXPECT_TRUE(written(15, msrp::PDU_FORMAT, one).empty());
}

TEST(mrp_pdu_writer, a_message_whose_vector_does_not_fit_is_dropped_whole)
{
    PduMessageWrite second{};
    auto const two = [&second](PduWriter& w) {
        (void)w.message(VLAN, [](PduMessageWriter& m) { return one_vlan(m, VID_2); });
        second = w.message(VLAN, [](PduMessageWriter& m) { return one_vlan(m, VID_5); });
    };
    // The second Message takes nine more octets: its two, its vector's five, its EndMark.
    EXPECT_EQ(written(21, mvrp::PDU_FORMAT, two).size(), 21U);
    EXPECT_TRUE(second == PduMessageWrite::Written);
    auto const pdu = written(20, mvrp::PDU_FORMAT, two);
    EXPECT_TRUE(second == PduMessageWrite::Dropped);
    EXPECT_TRUE(pdu == (std::vector<uint8_t>{0x00, VLAN, 2, 0x00, 0x01, 0x00, 0x02, 36, 0x00, 0x00, 0x00, 0x00}));
}

// A body may stop at the vector that did not fit and keep the ones before
// it (IEEE 802.1Q 10.8.3.1 b): what it wrote is whole.
TEST(mrp_pdu_writer, a_body_that_stops_at_the_vector_that_does_not_fit_keeps_the_rest)
{
    size_t wrote = 0;
    auto const pdu = written(17, mvrp::PDU_FORMAT, [&wrote](PduWriter& w) {
        (void)w.message(VLAN, [&wrote](PduMessageWriter& m) {
            while (is_success(one_vlan(m, VID_2))) {
            }
            wrote = m.vector_count();
            return success();
        });
    });
    EXPECT_EQ(wrote, 2U);
    EXPECT_EQ(pdu.size(), 17U);
    Recorder r{};
    EXPECT_TRUE(mrp::read_pdu(std::span<uint8_t const>(pdu), mvrp::PDU_FORMAT, r) == PduRead::Ended);
    EXPECT_EQ(r.values.size(), 2U);
}

TEST(mrp_pdu_writer, a_body_that_fails_takes_its_vectors_with_it)
{
    auto const pdu = written(FRAME, mvrp::PDU_FORMAT, [](PduWriter& w) {
        auto const wrote = w.message(VLAN, [](PduMessageWriter& m) -> Status {
            EXPECT_TRUE(is_success(one_vlan(m, VID_2)));
            return failure(std::errc::operation_canceled);
        });
        EXPECT_TRUE(wrote == PduMessageWrite::Dropped);
    });
    EXPECT_TRUE(pdu.empty());
}

TEST(mrp_pdu_writer, a_vector_the_standard_does_not_allow_is_refused)
{
    auto const pdu = written(FRAME, mvrp::PDU_FORMAT, [](PduWriter& w) {
        (void)w.message(VLAN, [](PduMessageWriter& m) {
            auto const join = [](size_t) { return AttributeEvent::JoinIn; };
            EXPECT_TRUE(is_failure(m.vector(false, 1, CLASS_5, join)));  // not a VID's two octets
            EXPECT_TRUE(is_failure(m.vector(false, 0, VID_2, join)));    // no values and no LeaveAll
            EXPECT_TRUE(is_failure(m.vector(true, 8192, VID_2, join)));  // past NumberOfValues
            EXPECT_EQ(m.vector_count(), 0U);
            return success();
        });
    });
    EXPECT_TRUE(pdu.empty());
}

TEST(mrp_pdu_writer, a_type_the_application_does_not_define_takes_no_vector)
{
    auto const pdu = written(FRAME, mvrp::PDU_FORMAT, [](PduWriter& w) {
        auto const wrote = w.message(9, [](PduMessageWriter& m) { return one_vlan(m, VID_2); });
        EXPECT_TRUE(wrote == PduMessageWrite::Dropped);
    });
    EXPECT_TRUE(pdu.empty());
}

// A Message with nothing to say is Empty even where it would not have fitted:
// only a vector that did not go in makes a Message Dropped.
TEST(mrp_pdu_writer, a_message_with_no_vector_is_empty_when_there_is_no_room_either)
{
    auto const pdu = written(3, mvrp::PDU_FORMAT, [](PduWriter& w) {
        EXPECT_TRUE(w.message(VLAN, [](PduMessageWriter&) { return success(); }) == PduMessageWrite::Empty);
        EXPECT_TRUE(w.message(VLAN, [](PduMessageWriter& m) { return one_vlan(m, VID_2); }) == PduMessageWrite::Dropped);
    });
    EXPECT_TRUE(pdu.empty());
}

TEST(mrp_pdu_writer, a_buffer_too_short_for_a_pdu_is_left_empty)
{
    bool ran = false;
    auto const pdu = written(2, mvrp::PDU_FORMAT, [&ran](PduWriter&) { ran = true; });
    EXPECT_TRUE(pdu.empty());
    EXPECT_FALSE(ran);
}

TEST(mrp_pdu_writer, a_first_value_is_written_as_its_wire_octets)
{
    msrp::DomainFirstValue fv{};
    fv.sr_class_id = 5;
    fv.sr_class_priority = 2;
    fv.sr_class_vid = 2;
    EXPECT_TRUE(mrp::first_value_octets(fv) == CLASS_5);
}

TEST_MAIN(statusbar_srp, srp_mrp_pdu_writer_test)
