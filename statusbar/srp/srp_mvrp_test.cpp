// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/buffer/buffer.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/srp/srp_mrp_pdu_reader.hpp"
#include "statusbar/srp/srp_mvrp_format.hpp"
#include "statusbar/srp/srp_mvrp_participant.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iterator>
#include <optional>
#include <span>
#include <string>
#include <vector>

using namespace statusbar;
using namespace statusbar::srp::mvrp;
using namespace statusbar::ieee;
using statusbar::srp::mrp::Operation;
using TimePoint = statusbar::sm::TimePoint;

// Bring protocol functions into scope for ADL
using statusbar::protocol::load_unchecked;
using statusbar::protocol::store_unchecked;

//
// Tests: MVRP Constants
//

TEST(mvrp_constants, protocol_version_is_zero)
{
    EXPECT_EQ(PROTOCOL_VERSION, 0);
}

TEST(mvrp_constants, ethertype)
{
    EXPECT_EQ(ETHERTYPE, 0x88F5);
}

TEST(mvrp_constants, application_address)
{
    EXPECT_EQ(APPLICATION_ADDRESS, 0x0180C2000021ULL);
}

//
// Tests: AttributeType enum
//

TEST(mvrp_attribute_type, enum_values)
{
    EXPECT_EQ(static_cast<uint8_t>(AttributeType::VlanIdentifier), 1);
}

TEST(mvrp_attribute_type, name_runtime)
{
    // Use volatile to prevent compile-time evaluation of constexpr function
    uint8_t volatile vlan_id_v = 1, unknown_v = 99;
    EXPECT_EQ(attribute_type_name(static_cast<AttributeType>(vlan_id_v)), "VlanIdentifier");
    EXPECT_EQ(attribute_type_name(static_cast<AttributeType>(unknown_v)), "Unknown");
}

//
// Tests: AttributeLength enum
//

TEST(mvrp_attribute_length, enum_values)
{
    EXPECT_EQ(static_cast<uint8_t>(AttributeLength::VlanIdentifier), 2);
}

//
// Tests: VlanIdentifierFirstValue
//

TEST(mvrp_vlan_identifier, sizeof_is_2)
{
    EXPECT_EQ(sizeof(VlanIdentifierFirstValue), 2);
    EXPECT_EQ(VlanIdentifierFirstValue::LENGTH, 2);
}

TEST(mvrp_vlan_identifier, default_construction)
{
    VlanIdentifierFirstValue vlan{};
    EXPECT_EQ(vlan.get_vid(), 0);
}

TEST(mvrp_vlan_identifier, set_and_get_vid)
{
    VlanIdentifierFirstValue vlan{};
    vlan.set_vid(100);
    EXPECT_EQ(vlan.get_vid(), 100);
}

TEST(mvrp_vlan_identifier, set_vid_masks_to_12_bits)
{
    VlanIdentifierFirstValue vlan{};
    vlan.set_vid(0xFFFF);  // Only lower 12 bits should be set
    EXPECT_EQ(vlan.get_vid(), 0x0FFF);
}

TEST(mvrp_vlan_identifier, get_vid_masks_to_12_bits)
{
    VlanIdentifierFirstValue vlan{};
    vlan.vlan_identifier = 0xFFFF;      // Set all 16 bits directly
    EXPECT_EQ(vlan.get_vid(), 0x0FFF);  // Should only return 12 bits
}

TEST(mvrp_vlan_identifier, max_valid_vid)
{
    VlanIdentifierFirstValue vlan{};
    vlan.set_vid(4094);  // Max valid VLAN ID (0xFFE)
    EXPECT_EQ(vlan.get_vid(), 4094);
}

TEST(mvrp_vlan_identifier, designated_init)
{
    VlanIdentifierFirstValue vlan{.vlan_identifier = 2048};
    EXPECT_EQ(vlan.get_vid(), 2048);
}

TEST(mvrp_vlan_identifier, comparison)
{
    VlanIdentifierFirstValue vlan1{.vlan_identifier = 100};
    VlanIdentifierFirstValue vlan2{.vlan_identifier = 100};
    VlanIdentifierFirstValue vlan3{.vlan_identifier = 200};

    EXPECT_TRUE(vlan1 == vlan2);
    EXPECT_TRUE(vlan1 != vlan3);
    EXPECT_TRUE(vlan1 < vlan3);
}

TEST(mvrp_vlan_identifier, serialization_round_trip)
{
    VlanIdentifierFirstValue original{};
    original.set_vid(2048);

    std::array<uint8_t, 4> buffer{};
    auto const written = store_unchecked(std::span<uint8_t>{buffer}, original);
    EXPECT_EQ(written, 2);

    VlanIdentifierFirstValue restored{};
    auto const read = load_unchecked(std::span<uint8_t const>{buffer}, &restored);
    EXPECT_EQ(read, 2);

    EXPECT_EQ(restored.get_vid(), 2048);
}

TEST(mvrp_vlan_identifier, wire_format)
{
    VlanIdentifierFirstValue vlan{};
    vlan.set_vid(0x0102);  // 258 in decimal

    std::array<uint8_t, 2> buffer{};
    (void)store_unchecked(std::span<uint8_t>{buffer}, vlan);

    // Expected: 0x0102 in network byte order (big endian)
    EXPECT_EQ(buffer[0], 0x01);  // High byte
    EXPECT_EQ(buffer[1], 0x02);  // Low byte
}

//
// MVRP Participant Test Helpers
//

namespace {

struct MvrpTestClock
{
    TimePoint now{TimePoint{} + std::chrono::seconds(1)};
    auto advance(std::chrono::milliseconds d) -> TimePoint
    {
        now += d;
        return now;
    }
};

struct MvrpFabric
{
    std::vector<std::vector<uint8_t>> a_to_b{};
    std::vector<std::vector<uint8_t>> b_to_a{};

    [[nodiscard]] auto make_a_sender() -> std::function<bool(std::span<uint8_t const>)>
    {
        return [this](std::span<uint8_t const> pdu) {
            a_to_b.emplace_back(pdu.begin(), pdu.end());
            return true;
        };
    }
    [[nodiscard]] auto make_b_sender() -> std::function<bool(std::span<uint8_t const>)>
    {
        return [this](std::span<uint8_t const> pdu) {
            b_to_a.emplace_back(pdu.begin(), pdu.end());
            return true;
        };
    }
    void deliver_a_to_b(MvrpParticipant& b, TimePoint t)
    {
        size_t const malformed = b.malformed_pdu_count();
        for (auto const& p : a_to_b) {
            b.receive_pdu(p, t);
        }
        EXPECT_EQ(b.malformed_pdu_count(), malformed);  // every PDU sent is read whole
        a_to_b.clear();
    }
    void deliver_b_to_a(MvrpParticipant& a, TimePoint t)
    {
        size_t const malformed = a.malformed_pdu_count();
        for (auto const& p : b_to_a) {
            a.receive_pdu(p, t);
        }
        EXPECT_EQ(a.malformed_pdu_count(), malformed);  // every PDU sent is read whole
        b_to_a.clear();
    }
};

auto test_mvrp_config() -> MvrpConfig
{
    return MvrpConfig{.max_vlans = 8, .max_observers = 4};
}

}  // namespace

//
// A transmit opportunity that owes nothing sends nothing (IEEE 802.1Q
// 10.7.6.3, 10.7.6.5): two participants on one LAN do not answer each other
//

namespace {

/// What two participants on one LAN sent each other in a stretch of time,
/// and how often B was told that A's VLAN had left.
struct LanTraffic
{
    int from_a{0};
    int from_b{0};
    int leaves_at_b{0};
};

/// A declares VID 2 and B declares it too or only listens. Twenty seconds to
/// settle, then @p seconds are counted. Time is told, 10 ms a step.
auto run_two_on_a_lan(bool const b_declares, int const seconds) -> LanTraffic
{
    MvrpTestClock c;
    MvrpFabric fabric;
    MvrpParticipant a{test_mvrp_config(), 0x1111};
    MvrpParticipant b{test_mvrp_config(), 0x2222};
    LanTraffic seen;
    bool counting = false;
    a.set_send_pdu([&](std::span<uint8_t const> pdu) {
        seen.from_a += counting ? 1 : 0;
        return fabric.make_a_sender()(pdu);
    });
    b.set_send_pdu([&](std::span<uint8_t const> pdu) {
        seen.from_b += counting ? 1 : 0;
        return fabric.make_b_sender()(pdu);
    });
    Observer watch{};
    watch.on_vlan_leave = [&](uint16_t) { ++seen.leaves_at_b; };
    (void)b.subscribe(watch);
    a.start(c.now);
    b.start(c.now);
    (void)a.declare_vlan(2, c.now);
    if (b_declares) {
        (void)b.declare_vlan(2, c.now);
    }
    for (int ms = 0; ms < (seconds + 20) * 1000; ms += 10) {
        counting = ms >= 20'000;
        auto const t = c.advance(std::chrono::milliseconds{10});
        a.tick(t);
        fabric.deliver_a_to_b(b, t);
        b.tick(t);
        fabric.deliver_b_to_a(a, t);
    }
    return seen;
}

}  // namespace

TEST(mvrp_quiet_opportunity, a_listener_does_not_answer_what_it_hears)
{
    // A's periodic Join is about one a second. B declares nothing: it has
    // nothing to say but its LeaveAll. It used to answer every PDU of A's
    // with an optional In, and A that with an optional Join: three PDUs a
    // second from each, for ever.
    auto const seen = run_two_on_a_lan(/*b_declares=*/false, 60);
    EXPECT_TRUE(seen.from_a >= 50 && seen.from_a <= 75);
    EXPECT_TRUE(seen.from_b <= 8);
    // And A's VLAN never left B's registrar, through every LeaveAll of both.
    EXPECT_EQ(seen.leaves_at_b, 0);
}

TEST(mvrp_quiet_opportunity, two_that_declare_the_same_do_not_answer_each_other)
{
    auto const seen = run_two_on_a_lan(/*b_declares=*/true, 60);
    // Between them about one periodic Join a second, whoever's timer runs first.
    EXPECT_TRUE(seen.from_a + seen.from_b >= 50 && seen.from_a + seen.from_b <= 90);
    EXPECT_EQ(seen.leaves_at_b, 0);
}

TEST(mvrp_quiet_opportunity, an_opportunity_nobody_asked_for_sends_nothing)
{
    MvrpTestClock c;
    MvrpFabric fabric;
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    p.set_send_pdu(fabric.make_a_sender());
    p.start(c.now);
    (void)p.declare_vlan(2, c.now);
    // The two News of the declaration go out, a JoinTime apart.
    for (int i = 0; i < 80; ++i) {
        p.tick(c.advance(std::chrono::milliseconds{10}));
    }
    EXPECT_TRUE(!fabric.a_to_b.empty());
    fabric.a_to_b.clear();

    // Quiet now. An opportunity sends nothing, however often it comes.
    for (int i = 0; i < 5; ++i) {
        p.transmit_pending(c.now);
    }
    EXPECT_TRUE(fabric.a_to_b.empty());
}

TEST(mvrp_quiet_opportunity, optional_values_ride_a_pdu_that_goes_out_anyway)
{
    MvrpTestClock c;
    MvrpFabric fabric;
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    p.set_send_pdu(fabric.make_a_sender());
    p.start(c.now);
    (void)p.declare_vlan(2, c.now);
    for (int i = 0; i < 80; ++i) {
        p.tick(c.advance(std::chrono::milliseconds{10}));
    }
    size_t const one_vlan = fabric.a_to_b.front().size();
    fabric.a_to_b.clear();

    // VID 3 is new and owes its New. VID 2 is quiet, and its optional Join
    // goes in the same PDU: one more vector than a PDU of one VLAN has.
    (void)p.declare_vlan(3, c.now);
    for (int i = 0; i < 30 && fabric.a_to_b.empty(); ++i) {
        p.tick(c.advance(std::chrono::milliseconds{10}));
    }
    EXPECT_TRUE(!fabric.a_to_b.empty());
    EXPECT_TRUE(!fabric.a_to_b.empty() && fabric.a_to_b.front().size() > one_vlan);
}

//
// Tests: MvrpParticipant
//

TEST(mvrp_participant, construct_default)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    EXPECT_EQ(p.vlan_count(), 0u);
}

// Security regression: a crafted MVRP PDU whose VlanIdentifier attribute_length
// is smaller than VlanIdentifierFirstValue::LENGTH (here 0) and whose buffer ends
// right after the vector header must NOT make decode_vector_attribute read the
// FirstValue past the end of the packet. Without the fixed-length guard in
// decode_vector_attribute this overreads 2 bytes (ASAN abort in CI; silent OOB in
// release). Layout: [version][type=VlanIdentifier][attr_length=0][vector_header].
TEST(mvrp_participant, receive_pdu_rejects_undersized_attr_length)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    std::array<uint8_t, 5> pdu{
        PROTOCOL_VERSION,
        static_cast<uint8_t>(AttributeType::VlanIdentifier),
        0x00,  // attribute_length = 0  (< VlanIdentifierFirstValue::LENGTH == 2)
        0x00,
        0x01,  // VectorAttributeHeader: number_of_values = 1, not END_MARK
    };
    p.receive_pdu(std::span<uint8_t const>(pdu), c.now);
    // The malformed attribute must be ignored, not registered, and must not crash.
    EXPECT_EQ(p.vlan_count(), 0u);
}

// Milan v1.3 4.2.7.1.2: "an MRP implementation shall discard the information following an
// invalid field within the same Vector Attribute list, and any subsequent Messages received in
// the same MRPDU." What stands before the invalid field is taken.
namespace {

constexpr uint8_t VLAN = static_cast<uint8_t>(AttributeType::VlanIdentifier);
constexpr uint8_t JOIN_IN = 36;         // three-packed: JoinIn, New, New; the first of one value
constexpr uint8_t NO_SUCH_EVENT = 216;  // three-packed values end at 215: its first event is none of the six

/// A VlanIdentifier Vector Attribute of one value: no LeaveAll (or one), the VID, one event octet.
auto one_vlan(uint16_t const vid, uint8_t const events, bool const leave_all = false) -> std::vector<uint8_t>
{
    return {
        static_cast<uint8_t>(leave_all ? 0x20 : 0x00), 0x01, static_cast<uint8_t>(vid >> 8U), static_cast<uint8_t>(vid), events};
}

/// An MVRPDU of VlanIdentifier Messages, each a list of Vector Attributes, with every EndMark in place.
auto mvrpdu(std::vector<std::vector<std::vector<uint8_t>>> const& messages) -> std::vector<uint8_t>
{
    std::vector<uint8_t> pdu{PROTOCOL_VERSION};
    for (auto const& vectors : messages) {
        pdu.insert(pdu.end(), {VLAN, 0x02});
        for (auto const& vector : vectors) {
            pdu.insert(pdu.end(), vector.begin(), vector.end());
        }
        pdu.insert(pdu.end(), {0x00, 0x00});
    }
    pdu.insert(pdu.end(), {0x00, 0x00});
    return pdu;
}

}  // namespace

TEST(mvrp_malformed, a_whole_pdu_registers_every_vlan_of_every_message)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.receive_pdu(mvrpdu({{one_vlan(2, JOIN_IN), one_vlan(5, JOIN_IN)}, {one_vlan(9, JOIN_IN)}}), c.now);
    EXPECT_TRUE(p.is_vlan_registered(2) && p.is_vlan_registered(5) && p.is_vlan_registered(9));
}

TEST(mvrp_malformed, an_event_that_is_none_of_the_six_ends_the_pdu_there)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    // The first vector is taken; the second has the invalid event; the third, and the next
    // Message, follow it.
    p.receive_pdu(
        mvrpdu({{one_vlan(2, JOIN_IN), one_vlan(5, NO_SUCH_EVENT), one_vlan(6, JOIN_IN)}, {one_vlan(9, JOIN_IN)}}), c.now);
    EXPECT_TRUE(p.is_vlan_registered(2));
    EXPECT_FALSE(p.is_vlan_registered(5));
    EXPECT_FALSE(p.is_vlan_registered(6));
    EXPECT_FALSE(p.is_vlan_registered(9));
}

TEST(mvrp_malformed, the_events_before_an_invalid_one_in_its_vector_are_taken)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    // Four values from VID 2: JoinIn JoinIn JoinIn in the first octet (1*36 + 1*6 + 1 = 43), then
    // an octet whose first event is invalid.
    std::vector<uint8_t> const four{0x00, 0x04, 0x00, 0x02, 43, NO_SUCH_EVENT};
    p.receive_pdu(mvrpdu({{four, one_vlan(8, JOIN_IN)}}), c.now);
    EXPECT_TRUE(p.is_vlan_registered(2) && p.is_vlan_registered(3) && p.is_vlan_registered(4));
    EXPECT_FALSE(p.is_vlan_registered(5));
    EXPECT_FALSE(p.is_vlan_registered(8));
}

TEST(mvrp_malformed, a_vector_cut_short_is_not_acted_on_at_all_its_leave_all_included)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.receive_pdu(mvrpdu({{one_vlan(2, JOIN_IN)}}), c.now);
    EXPECT_TRUE(p.is_vlan_registered(2));

    // A LeaveAll vector whose event octet is missing: the PDU ends after its FirstValue.
    std::vector<uint8_t> const cut{PROTOCOL_VERSION, VLAN, 0x02, 0x20, 0x01, 0x00, 0x05};
    p.receive_pdu(cut, c.now);
    // A LeaveAll taken would have every registration wait out its leave timer and go.
    c.advance(std::chrono::seconds{10});
    p.tick(c.now);
    EXPECT_TRUE(p.is_vlan_registered(2));
    EXPECT_FALSE(p.is_vlan_registered(5));

    // The same vector whole is a LeaveAll: the registration goes when nothing joins again.
    p.receive_pdu(mvrpdu({{one_vlan(5, JOIN_IN, /*leave_all=*/true)}}), c.now);
    c.advance(std::chrono::seconds{10});
    p.tick(c.now);
    EXPECT_FALSE(p.is_vlan_registered(2));
}

TEST(mvrp_malformed, a_message_of_another_type_that_is_no_bare_endmark_ends_the_pdu_there)
{
    // This decoder knows VlanIdentifier only: a Message of another type has to be its header and
    // an EndMark. With the EndMark it is passed over and the next Message is taken.
    auto const next = mvrpdu({{one_vlan(9, JOIN_IN)}});
    MvrpTestClock c{};
    std::vector<uint8_t> bare{PROTOCOL_VERSION, 0x07, 0x02, 0x00, 0x00};
    bare.insert(bare.end(), next.begin() + 1, next.end());
    MvrpParticipant passed{test_mvrp_config(), 0x1234};
    passed.receive_pdu(bare, c.now);
    EXPECT_TRUE(passed.is_vlan_registered(9));

    // With any other word there the PDU ends: the Message after it is not taken.
    std::vector<uint8_t> other{PROTOCOL_VERSION, 0x07, 0x02, 0xAA, 0xBB};
    other.insert(other.end(), next.begin() + 1, next.end());
    MvrpParticipant stopped{test_mvrp_config(), 0x1234};
    stopped.receive_pdu(other, c.now);
    EXPECT_FALSE(stopped.is_vlan_registered(9));
}

TEST(mvrp_participant, start_arms_timers)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    EXPECT_NE(p.next_deadline(), TimePoint::max());
}

TEST(mvrp_participant, stop_clears_timers)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    p.stop();
    EXPECT_EQ(p.next_deadline(), TimePoint::max());
}

TEST(mvrp_participant, declare_vlan_basic)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    EXPECT_TRUE(is_success(p.declare_vlan(100, c.now)));
    EXPECT_EQ(p.vlan_count(), 1u);
    EXPECT_TRUE(p.has_vlan(100));
}

TEST(mvrp_participant, declare_vlan_invalid_zero)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    EXPECT_TRUE(is_failure(p.declare_vlan(0, c.now)));
}

TEST(mvrp_participant, declare_vlan_invalid_4095)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    EXPECT_TRUE(is_failure(p.declare_vlan(4095, c.now)));
}

TEST(mvrp_participant, declare_vlan_capacity)
{
    MvrpConfig cfg{.max_vlans = 2, .max_observers = 2};
    MvrpParticipant p{cfg, 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    EXPECT_TRUE(is_success(p.declare_vlan(100, c.now)));
    EXPECT_TRUE(is_success(p.declare_vlan(200, c.now)));
    EXPECT_TRUE(is_failure(p.declare_vlan(300, c.now)));
}

TEST(mvrp_participant, withdraw_vlan_basic)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    (void)p.declare_vlan(100, c.now);
    p.withdraw_vlan(100, c.now);
}

TEST(mvrp_participant, withdraw_unknown_ok)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    p.withdraw_vlan(999, c.now);  // nothing to withdraw, and nothing made of it
    EXPECT_FALSE(p.has_vlan(999));
}

TEST(mvrp_participant, subscribe_nonzero)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    Observer obs{};
    EXPECT_NE(p.subscribe(obs), 0u);
}

TEST(mvrp_participant, unsubscribe_safe)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    p.unsubscribe(999);
    p.unsubscribe(0);
}

TEST(mvrp_participant, has_vlan_false)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    EXPECT_FALSE(p.has_vlan(100));
}

TEST(mvrp_participant, is_vlan_registered_false)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    EXPECT_FALSE(p.is_vlan_registered(100));
}

TEST(mvrp_participant, declare_emits_pdu)
{
    MvrpParticipant a{test_mvrp_config(), 0xaa11};
    MvrpParticipant b{test_mvrp_config(), 0xbb22};
    MvrpFabric fab{};
    a.set_send_pdu(fab.make_a_sender());
    b.set_send_pdu(fab.make_b_sender());
    MvrpTestClock c{};
    a.start(c.now);
    b.start(c.now);
    std::optional<uint16_t> b_vid{};
    Observer obs{};
    obs.on_vlan_registered = [&](uint16_t vid, Operation) { b_vid = vid; };
    b.subscribe(obs);
    (void)a.declare_vlan(100, c.now);
    auto t1 = c.advance(std::chrono::milliseconds(250));
    a.tick(t1);
    EXPECT_TRUE(!fab.a_to_b.empty());
    fab.deliver_a_to_b(b, t1);
    EXPECT_TRUE(b_vid.has_value());
    if (b_vid.has_value()) {
        EXPECT_EQ(*b_vid, 100);
    }
}

// A withdrawn VLAN is told to the observers once, when the leavetimer its Lv
// started expires (IEEE 802.1Q-2022 Table 10-4), not when the Lv arrives.
TEST(mvrp_participant, withdraw_notifies_leave)
{
    MvrpParticipant a{test_mvrp_config(), 0xcc33};
    MvrpParticipant b{test_mvrp_config(), 0xdd44};
    MvrpFabric fab{};
    a.set_send_pdu(fab.make_a_sender());
    b.set_send_pdu(fab.make_b_sender());
    MvrpTestClock c{};
    a.start(c.now);
    b.start(c.now);
    std::vector<uint16_t> left{};
    Observer obs{};
    obs.on_vlan_leave = [&](uint16_t vid) { left.push_back(vid); };
    b.subscribe(obs);
    (void)a.declare_vlan(200, c.now);
    auto t1 = c.advance(std::chrono::milliseconds(250));
    a.tick(t1);
    fab.deliver_a_to_b(b, t1);
    a.withdraw_vlan(200, c.now);
    auto t2 = c.advance(std::chrono::milliseconds(250));
    a.tick(t2);
    fab.deliver_a_to_b(b, t2);
    EXPECT_TRUE(left.empty());  // the Lv only started B's leavetimer
    for (int ms = 0; ms < 5000; ms += 10) {
        auto const t = c.advance(std::chrono::milliseconds(10));
        a.tick(t);
        fab.deliver_a_to_b(b, t);
        b.tick(t);
    }
    EXPECT_EQ(left.size(), 1U);
    EXPECT_TRUE(left.size() == 1 && left.front() == 200);
    EXPECT_FALSE(b.is_vlan_registered(200));
}

// An MVRPDU with an invalid field is counted (IEEE 802.1Q-2022 10.8): one
// whose VectorAttribute runs past its end, and one too short for an EndMark.
// One read whole is not, whatever its ProtocolVersion (10.8.3.5 b).
TEST(mvrp_participant, a_pdu_with_an_invalid_field_is_counted_as_malformed)
{
    MvrpParticipant p{test_mvrp_config(), 0x4545};
    MvrpTestClock c{};
    p.start(c.now);
    // One VID message (VID 300, JoinIn), then the PDU's EndMark.
    std::vector<uint8_t> const whole{0x00, 0x01, 0x02, 0x00, 0x01, 0x01, 0x2c, 36, 0x00, 0x00, 0x00, 0x00};
    p.receive_pdu(whole, c.now);
    EXPECT_EQ(p.malformed_pdu_count(), 0U);
    EXPECT_TRUE(p.is_vlan_registered(300));

    std::vector<uint8_t> const cut(whole.begin(), whole.begin() + 6);
    p.receive_pdu(cut, c.now);
    EXPECT_EQ(p.malformed_pdu_count(), 1U);
    p.receive_pdu(std::vector<uint8_t>{0x00, 0x00}, c.now);
    EXPECT_EQ(p.malformed_pdu_count(), 2U);

    auto other = whole;
    other[0] = 0x01;
    p.receive_pdu(other, c.now);
    EXPECT_EQ(p.malformed_pdu_count(), 2U);
}

// IEEE 802.1Q-2022 11.2.3.1.7: a VID is 0 through 4094. A vector of ten
// values from VID 4090 counts up to 4099, and the 12 bits kept of that are
// VID 3: it registers nothing, and the PDU is counted. The vector before it
// in the same list is taken (Milan v1.3 4.2.7.1.2).
TEST(mvrp_participant, a_vector_whose_vids_pass_4094_registers_nothing)
{
    MvrpParticipant p{test_mvrp_config(), 0x4546};
    MvrpTestClock c{};
    p.start(c.now);
    std::vector<uint8_t> const pdu{0x00, 0x01, 0x02,            // version; VID Message
                                   0x00, 0x01, 0x01, 0x2c, 36,  // one value: VID 300, JoinIn
                                   0x00, 0x0a, 0x0f, 0xfa,      // ten values from VID 4090
                                   43,   43,   43,   36,        // JoinIn for each
                                   0x00, 0x00, 0x00, 0x00};
    p.receive_pdu(pdu, c.now);
    EXPECT_EQ(p.malformed_pdu_count(), 1U);
    EXPECT_TRUE(p.is_vlan_registered(300));
    EXPECT_EQ(p.vlan_count(), 1U);
    for (uint16_t vid = 1; vid <= 5; ++vid) {
        EXPECT_FALSE(p.is_vlan_registered(vid));
    }
    EXPECT_FALSE(p.is_vlan_registered(4090));
}

// IEEE 802.1Q-2022 11.2.3.1.7: "All MVRP Participants shall translate the
// value 0 in a received message to the PVID of the receiving Port."
namespace {

/// An MVRPDU of one vector: @p values values from @p first_vid, JoinIn each.
auto join_in_from(uint16_t const first_vid, uint8_t const values) -> std::vector<uint8_t>
{
    std::vector<uint8_t> pdu{
        0x00, 0x01, 0x02, 0x00, values, static_cast<uint8_t>(first_vid >> 8U), static_cast<uint8_t>(first_vid)};
    pdu.insert(pdu.end(), static_cast<size_t>((values + 2) / 3), 43);  // JoinIn in every place
    pdu.insert(pdu.end(), {0x00, 0x00, 0x00, 0x00});
    return pdu;
}

/// The VIDs a participant tells its observer are registered, in order.
struct Registered
{
    explicit Registered(MvrpParticipant& p)
    {
        (void)p.subscribe(Observer{.on_vlan_registered = [this](uint16_t const vid, Operation) { vids.push_back(vid); }});
    }
    std::vector<uint16_t> vids{};
};

}  // namespace

TEST(mvrp_participant, a_received_vid_0_names_the_pvid_of_the_port)
{
    auto config = test_mvrp_config();
    config.pvid = 2;
    MvrpParticipant p{config, 0x4547};
    Registered registered{p};
    MvrpTestClock c{};
    p.start(c.now);
    p.receive_pdu(join_in_from(0, 1), c.now);
    EXPECT_TRUE(p.is_vlan_registered(2));
    EXPECT_FALSE(p.is_vlan_registered(0));
    EXPECT_EQ(p.vlan_count(), 1U);
    EXPECT_TRUE(registered.vids == (std::vector<uint16_t>{2}));
    EXPECT_EQ(p.malformed_pdu_count(), 0U);
}

// A port told no PVID has nothing to translate to: the value is passed by.
// It is no invalid field, and the values after it in the vector are taken.
TEST(mvrp_participant, a_received_vid_0_on_a_port_with_no_pvid_registers_nothing)
{
    MvrpParticipant p{test_mvrp_config(), 0x4548};
    Registered registered{p};
    MvrpTestClock c{};
    p.start(c.now);
    p.receive_pdu(join_in_from(0, 1), c.now);
    EXPECT_EQ(p.vlan_count(), 0U);
    EXPECT_FALSE(p.is_vlan_registered(0));
    EXPECT_TRUE(registered.vids.empty());
    EXPECT_EQ(p.malformed_pdu_count(), 0U);

    p.receive_pdu(join_in_from(0, 3), c.now);
    EXPECT_FALSE(p.is_vlan_registered(0));
    EXPECT_TRUE(p.is_vlan_registered(1));
    EXPECT_TRUE(p.is_vlan_registered(2));
    EXPECT_EQ(p.vlan_count(), 2U);
    EXPECT_EQ(p.malformed_pdu_count(), 0U);
}

// A PVID outside 1 through 4094 is no PVID.
TEST(mvrp_participant, a_pvid_out_of_range_is_no_pvid)
{
    for (uint16_t const pvid : {uint16_t{0}, uint16_t{4095}, uint16_t{0x1002}}) {
        auto config = test_mvrp_config();
        config.pvid = pvid;
        MvrpParticipant p{config, 0x4549};
        MvrpTestClock c{};
        p.start(c.now);
        p.receive_pdu(join_in_from(0, 1), c.now);
        EXPECT_EQ(p.vlan_count(), 0U);
    }
}

namespace {

/// A declares VLAN 300 to B, then withdraws it and B receives the Lv; B counts
/// the leaves it is told of.
struct MvrpLeaveRig
{
    MvrpLeaveRig()
    {
        a.set_send_pdu(fab.make_a_sender());
        b.set_send_pdu(fab.make_b_sender());
        (void)b.subscribe(Observer{.on_vlan_leave = [this](uint16_t) { ++leaves; }});
    }
    void exchange()
    {
        auto const t = c.advance(std::chrono::milliseconds(250));
        a.tick(t);
        fab.deliver_a_to_b(b, t);
    }
    void declare_then_withdraw()
    {
        a.start(c.now);
        b.start(c.now);
        (void)a.declare_vlan(300, c.now);
        exchange();
        EXPECT_TRUE(b.is_vlan_registered(300));
        a.withdraw_vlan(300, c.now);
        exchange();
    }

    MvrpParticipant a{test_mvrp_config(), 0xcc35};
    MvrpParticipant b{test_mvrp_config(), 0xdd46};
    MvrpFabric fab{};
    MvrpTestClock c{};
    int leaves{0};
};

}  // namespace

// IEEE 802.1Q-2022 Table 10-7 by default: the Lv moves B's Registrar IN to LV
// and its 1 s leavetimer (Clause 10.7.4.2) ends the registration, LV to MT.
// The leave is told once, at the end (Table 10-4: rLv! sends no Lv).
TEST(mvrp_participant, a_received_leave_runs_the_default_one_second_leavetimer)
{
    MvrpLeaveRig rig{};
    EXPECT_TRUE(rig.b.mrp_timers() == srp::mrp::TimerConfig{});
    rig.declare_then_withdraw();
    EXPECT_FALSE(rig.b.is_vlan_registered(300));
    EXPECT_EQ(rig.leaves, 0);  // the Lv: IN to LV, nothing told yet
    rig.b.tick(rig.c.advance(std::chrono::milliseconds(500)));
    EXPECT_EQ(rig.leaves, 0);  // inside the LeaveTime
    rig.b.tick(rig.c.advance(std::chrono::milliseconds(600)));
    EXPECT_EQ(rig.leaves, 1);  // the leavetimer: LV to MT
}

// Milan v1.3 4.2.7.1.1 Table 4.3 sets LeaveTime to 5 s for every MRP
// application; MVRP has no instant leave, so the Lv waits the whole 5 s.
TEST(mvrp_participant, a_five_second_leave_time_holds_the_registration_in_lv_for_five_seconds)
{
    MvrpLeaveRig rig{};
    srp::mrp::TimerConfig milan{};
    milan.leave_time = std::chrono::milliseconds(5000);
    EXPECT_TRUE(rig.b.set_mrp_timers(milan));
    EXPECT_TRUE(rig.b.mrp_timers() == milan);
    rig.declare_then_withdraw();
    EXPECT_EQ(rig.leaves, 0);  // the Lv: IN to LV, nothing told yet
    rig.b.tick(rig.c.advance(std::chrono::milliseconds(4000)));
    EXPECT_EQ(rig.leaves, 0);  // inside the 5 s LeaveTime
    rig.b.tick(rig.c.advance(std::chrono::milliseconds(1100)));
    EXPECT_EQ(rig.leaves, 1);  // the leavetimer: LV to MT
}

// A LeaveAll and a leave expiry in one tick: the LeaveAll moves every In
// Registrar to Lv with a fresh LeaveTime, and only the Registrar whose own
// timer was due goes to Mt. With one timer per port the just-left ones
// went straight to Mt in the same tick.
TEST(mvrp_participant, a_leaveall_in_the_same_tick_does_not_expire_the_registrars_it_just_moved)
{
    MvrpParticipant a{test_mvrp_config(), 0xcc33};
    MvrpParticipant b{test_mvrp_config(), 0xdd44};
    MvrpFabric fab{};
    a.set_send_pdu(fab.make_a_sender());
    b.set_send_pdu(fab.make_b_sender());
    MvrpTestClock c{};
    a.start(c.now);
    b.start(c.now);
    std::vector<uint16_t> timer_left{};
    Observer obs{};
    obs.on_vlan_leave = [&](uint16_t vid) { timer_left.push_back(vid); };
    (void)a.declare_vlan(200, c.now);
    (void)a.declare_vlan(300, c.now);
    auto const t1 = c.advance(std::chrono::milliseconds(250));
    a.tick(t1);
    fab.deliver_a_to_b(b, t1);
    EXPECT_TRUE(b.has_vlan(200));
    EXPECT_TRUE(b.has_vlan(300));

    a.withdraw_vlan(300, c.now);
    auto const t2 = c.advance(std::chrono::milliseconds(250));
    a.tick(t2);
    fab.deliver_a_to_b(b, t2);  // b's Registrar for 300 enters Lv at t2 (and notifies the peer's Lv)
    b.subscribe(obs);           // from here only the timers can notify

    // One tick far enough out that 300's leavetimer AND b's own LeaveAll
    // timer (5 to 15 s) have both expired. The LeaveAll moves 200 to Lv
    // with a timer ending LeaveTime from now; only 300 is due, and its
    // record goes with it (reclaim).
    auto const t3 = c.advance(std::chrono::seconds(20));
    b.tick(t3);
    EXPECT_EQ(timer_left.size(), 1U);
    EXPECT_TRUE(!timer_left.empty() && timer_left.front() == 300);
    EXPECT_FALSE(b.has_vlan(300));
    EXPECT_TRUE(b.has_vlan(200));
    EXPECT_TRUE(b.next_deadline() <= t3 + std::chrono::milliseconds(1000));

    // Nobody re-declares 200 within LeaveTime: now it goes too.
    b.tick(c.advance(std::chrono::milliseconds(1000)));
    EXPECT_EQ(timer_left.size(), 2U);
    EXPECT_TRUE(timer_left.size() == 2 && timer_left.back() == 200);
    EXPECT_FALSE(b.has_vlan(200));
}

namespace {

/// The header of every whole VectorAttribute of an MVRP PDU, in wire order,
/// as a receiver reads it (mrp::read_pdu with mvrp::PDU_FORMAT).
auto vectors_carried(std::vector<uint8_t> const& pdu) -> std::vector<statusbar::srp::mrp::PduVectorHeader>
{
    struct Visitor : statusbar::srp::mrp::PduVisitor
    {
        std::vector<statusbar::srp::mrp::PduVectorHeader> vectors{};
        void vector(statusbar::srp::mrp::PduVector const& vector) { vectors.push_back(vector.header); }
    };
    Visitor visitor{};
    (void)statusbar::srp::mrp::read_pdu(std::span<uint8_t const>(pdu), statusbar::srp::mvrp::PDU_FORMAT, visitor);
    return visitor.vectors;
}

/// The LeaveAllEvent of the first VectorAttribute of an MVRP PDU (IEEE
/// 802.1Q 10.8.2.6).
auto first_vector_has_leave_all(std::vector<uint8_t> const& pdu) -> bool
{
    auto const vectors = vectors_carried(pdu);
    return !vectors.empty() && vectors.front().leave_all;
}

}  // namespace

// The LeaveAll timer's PDU carries the LeaveAllEvent (IEEE 802.1Q 10.7.5.4),
// and the peer's Applicants re-declare on it. Before, the flag was never set
// on the wire: peers saw only our re-declarations and the registrations of
// our VLANs on their side flapped every LeaveAll period.
TEST(mvrp_participant, the_leaveall_timer_puts_the_leaveall_event_on_the_wire)
{
    MvrpParticipant a{test_mvrp_config(), 0xcc33};
    MvrpParticipant b{test_mvrp_config(), 0xdd44};
    MvrpFabric fab{};
    a.set_send_pdu(fab.make_a_sender());
    b.set_send_pdu(fab.make_b_sender());
    MvrpTestClock c{};
    a.start(c.now);
    b.start(c.now);
    (void)a.declare_vlan(200, c.now);
    auto const t1 = c.advance(std::chrono::milliseconds(250));
    a.tick(t1);
    fab.deliver_a_to_b(b, t1);
    EXPECT_TRUE(b.has_vlan(200));
    fab.b_to_a.clear();

    // b declares nothing itself: its LeaveAll (timer 5 to 15 s) goes out
    // on its own, as a vector of no values with the LeaveAllEvent set.
    auto const t2 = c.advance(std::chrono::seconds(20));
    b.tick(t2);
    bool leave_all_seen = false;
    for (auto const& pdu : fab.b_to_a) {
        if (first_vector_has_leave_all(pdu)) {
            leave_all_seen = true;
        }
    }
    EXPECT_TRUE(leave_all_seen);

    // a receives it: its Applicant for 200 re-declares on its join timer.
    fab.deliver_b_to_a(a, t2);
    auto const t3 = c.advance(std::chrono::milliseconds(300));
    a.tick(t3);
    EXPECT_FALSE(fab.a_to_b.empty());
    fab.deliver_a_to_b(b, t3);
    EXPECT_TRUE(b.has_vlan(200));
}

// A LeaveAll with declarations of our own rides the first vector, and the
// flag is set once per PDU.
TEST(mvrp_participant, a_leaveall_with_declarations_sets_the_flag_on_the_first_vector_only)
{
    MvrpParticipant a{test_mvrp_config(), 0xcc33};
    MvrpFabric fab{};
    a.set_send_pdu(fab.make_a_sender());
    MvrpTestClock c{};
    a.start(c.now);
    (void)a.declare_vlan(200, c.now);
    (void)a.declare_vlan(300, c.now);
    a.tick(c.advance(std::chrono::milliseconds(250)));
    fab.a_to_b.clear();

    a.tick(c.advance(std::chrono::seconds(20)));
    size_t flagged_pdus = 0;
    for (auto const& pdu : fab.a_to_b) {
        if (first_vector_has_leave_all(pdu)) {
            ++flagged_pdus;
            // Two VLANs, two vectors of one value each: only the first flagged.
            auto const vectors = vectors_carried(pdu);
            EXPECT_EQ(vectors.size(), 2U);
            EXPECT_TRUE(vectors.size() == 2 && !vectors[1].leave_all && vectors[1].number_of_values == 1);
        }
    }
    EXPECT_EQ(flagged_pdus, size_t{1});
}

TEST(mvrp_participant, receive_too_short)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    std::array<uint8_t, 2> buf{0x00, 0x00};
    p.receive_pdu(buf, c.now);
    EXPECT_EQ(p.vlan_count(), 0u);
}

// IEEE 802.1Q-2022 10.8.3.5 b: an MVRPDU of a higher ProtocolVersion is read
// as one of ours.
TEST(mvrp_participant, a_higher_protocol_version_is_read_as_ours)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    // Version 1; one VID message (VID 300, JoinIn); the PDU's EndMark.
    std::array<uint8_t, 12> buf{0x01, 0x01, 0x02, 0x00, 0x01, 0x01, 0x2c, 36, 0x00, 0x00, 0x00, 0x00};
    p.receive_pdu(buf, c.now);
    EXPECT_TRUE(p.is_vlan_registered(300));
    EXPECT_EQ(p.malformed_pdu_count(), 0U);
}

TEST(mvrp_participant, tick_noop_before_deadline)
{
    MvrpParticipant p{test_mvrp_config(), 0x1234};
    MvrpTestClock c{};
    p.start(c.now);
    p.tick(c.now);
    EXPECT_EQ(p.vlan_count(), 0u);
}

//
// Pretty-print helpers (srp_mvrp_format.hpp, srp_mrp_format.hpp).
// Capture a real PDU emitted by a declaring participant, then feed it
// through the format helpers and verify non-empty output. The text itself
// is checked in srp_mrp_format_test.cpp.
//

TEST(mvrp_print, format_mvrp_of_declare_pdu)
{
    MvrpParticipant a{test_mvrp_config(), 0xaa11};
    MvrpFabric fab{};
    a.set_send_pdu(fab.make_a_sender());
    MvrpTestClock c{};
    a.start(c.now);
    (void)a.declare_vlan(100, c.now);
    auto t1 = c.advance(std::chrono::milliseconds(250));
    a.tick(t1);
    EXPECT_TRUE(!fab.a_to_b.empty());

    std::string out;
    (void)statusbar::srp::mvrp::format_mvrp(std::back_inserter(out), std::span<uint8_t const>(fab.a_to_b.front()));
    EXPECT_TRUE(!out.empty());
    // Expect something that identifies this as an MVRP PDU and names the VID.
    EXPECT_TRUE(out.find("MVRP") != std::string::npos);
    EXPECT_TRUE(out.find("VlanIdentifier") != std::string::npos || out.find("vid=") != std::string::npos);
}

TEST(mvrp_print, format_mvrp_empty_payload)
{
    std::string out;
    std::array<uint8_t, 0> empty{};
    (void)statusbar::srp::mvrp::format_mvrp(std::back_inserter(out), std::span<uint8_t const>(empty));
    // Empty PDU can produce either an empty string or a "(empty)" marker
    // depending on the formatter; just assert no crash and that the
    // function returned a writable iterator.
    (void)out;
}

//
// Malformed-PDU decoder safety. Each "return" path in MvrpParticipant::
// receive_pdu and decode_vector_attribute should be reachable without
// crashing or polluting state.
//

namespace {

void expect_mvrp_pdu_ignored(MvrpParticipant& p, std::span<uint8_t const> pdu, MvrpTestClock& c)
{
    auto const before = p.vlan_count();
    p.receive_pdu(pdu, c.now);
    EXPECT_EQ(before, p.vlan_count());
}

}  // namespace

TEST(mvrp_participant_decode, empty_pdu)
{
    MvrpParticipant p{test_mvrp_config(), 0xa101};
    MvrpTestClock c{};
    p.start(c.now);
    expect_mvrp_pdu_ignored(p, std::span<uint8_t const>{}, c);
}

TEST(mvrp_participant_decode, attr_header_truncated)
{
    // Version + AttributeType only (no AttributeLength)
    MvrpParticipant p{test_mvrp_config(), 0xa102};
    MvrpTestClock c{};
    p.start(c.now);
    std::array<uint8_t, 2> pdu{0x00, 0x01};
    expect_mvrp_pdu_ignored(p, pdu, c);
}

TEST(mvrp_participant_decode, vector_num_values_overruns_payload)
{
    // VectorHeader claims 100 values; payload only has room for one.
    MvrpParticipant p{test_mvrp_config(), 0xa103};
    MvrpTestClock c{};
    p.start(c.now);
    std::array<uint8_t, 11> pdu{
        0x00,  // version
        0x01,
        0x02,  // VlanIdentifier, attr_length=2
        0x00,
        0x64,  // VectorHeader: LA=0, N=100
        0x00,
        0x64,  // FirstValue (vid=100)
        0x24,  // ThreePackedEvents (1 byte; should be ceil(100/3)=34)
        0x00,
        0x00,  // EndMark
        0x00,
    };
    expect_mvrp_pdu_ignored(p, pdu, c);
}

TEST(mvrp_participant_decode, missing_endmark_truncated)
{
    // Vector header + 2 bytes, then truncated. Decoder must not run past end.
    MvrpParticipant p{test_mvrp_config(), 0xa104};
    MvrpTestClock c{};
    p.start(c.now);
    std::array<uint8_t, 5> pdu{0x00, 0x01, 0x02, 0x00, 0x01};
    expect_mvrp_pdu_ignored(p, pdu, c);
}

TEST(mvrp_participant_decode, unknown_attr_type_skipped)
{
    // AttributeType = 9 (unknown). Decoder should skip past the EndMark
    // and not register anything.
    MvrpParticipant p{test_mvrp_config(), 0xa105};
    MvrpTestClock c{};
    p.start(c.now);
    std::array<uint8_t, 7> pdu{
        0x00,  // version
        0x09,
        0x02,  // unknown attr_type=9, attr_length=2
        0x00,
        0x00,  // attr-list EndMark
        0x00,
        0x00,  // final EndMark
    };
    expect_mvrp_pdu_ignored(p, pdu, c);
}

TEST(mvrp_participant_decode, threepacked_event_out_of_range_swallowed)
{
    // ThreePackedEvents = 250 -> first event = 6 (out of AttributeEvent range).
    // No registration should result.
    MvrpParticipant p{test_mvrp_config(), 0xa106};
    MvrpTestClock c{};
    p.start(c.now);
    std::array<uint8_t, 10> pdu{
        0x00,  // version
        0x01,
        0x02,  // VlanIdentifier, attr_length=2
        0x00,
        0x01,  // VectorHeader: 1 value
        0x00,
        0x64,  // FirstValue (vid=100)
        0xfa,  // ThreePackedEvents = 250 (invalid)
        0x00,
        0x00,  // EndMark
    };
    expect_mvrp_pdu_ignored(p, pdu, c);
}

//
// Main test runner
//

// IEEE 802.1Q 10.3, 10.7.5.2, 10.7.5.3: after a Link Up the VLAN the peer
// declared before is forgotten with its Leave, ours goes out again at once
// with a LeaveAll, and the peer's answer registers the VLAN again.
TEST(mvrp_participant, a_link_restart_forgets_the_vlans_and_declares_again_with_a_leaveall)
{
    MvrpParticipant a{test_mvrp_config(), 0xcc33};
    MvrpParticipant b{test_mvrp_config(), 0xdd44};
    MvrpFabric fab{};
    a.set_send_pdu(fab.make_a_sender());
    b.set_send_pdu(fab.make_b_sender());
    MvrpTestClock c{};
    a.start(c.now);
    b.start(c.now);
    (void)a.declare_vlan(200, c.now);
    (void)b.declare_vlan(2, c.now);
    auto const t1 = c.advance(std::chrono::milliseconds(250));
    a.tick(t1);
    b.tick(t1);
    fab.deliver_a_to_b(b, t1);
    fab.deliver_b_to_a(a, t1);
    EXPECT_TRUE(b.is_vlan_registered(200));
    std::optional<uint16_t> leave_vid{};
    Observer obs{};
    obs.on_vlan_leave = [&](uint16_t vid) { leave_vid = vid; };
    b.subscribe(obs);
    fab.b_to_a.clear();

    auto const t2 = c.advance(std::chrono::milliseconds(1));
    b.restart_port(t2);
    EXPECT_TRUE(leave_vid.has_value() && *leave_vid == 200);
    EXPECT_FALSE(b.is_vlan_registered(200));
    EXPECT_TRUE(std::ranges::any_of(fab.b_to_a, [](auto const& pdu) { return first_vector_has_leave_all(pdu); }));
    fab.deliver_b_to_a(a, t2);  // a's Registrar for 2 back to Lv, its Applicant re-declares 200
    auto const t3 = c.advance(std::chrono::milliseconds(300));
    a.tick(t3);
    fab.deliver_a_to_b(b, t3);
    EXPECT_TRUE(b.is_vlan_registered(200));
}

TEST_MAIN(statusbar_srp, srp_mvrp_test)
