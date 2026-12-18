#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// For tests that look at what an MSRP participant put on the wire. Each
/// PDU is read with the reader the participants use (mrp::read_pdu with
/// msrp::PDU_FORMAT), so a test sees the PDU as a receiver would: what
/// follows an invalid field is not there.

#include "statusbar/srp/srp_mrp.hpp"
#include "statusbar/srp/srp_mrp_pdu_reader.hpp"
#include "statusbar/srp/srp_msrp.hpp"

#include <cstddef>
#include <cstdint>
#include <span>
#include <vector>

namespace statusbar::srp::msrp::test_support {

/// One Message as a PDU carried it: its type and the header of each of its
/// whole vectors.
struct CarriedMessage
{
    uint8_t attribute_type{0};
    std::vector<mrp::PduVectorHeader> vectors{};
};

/// Every Message of the MSRPDU @p pdu, in wire order.
[[nodiscard]] inline auto messages_carried(std::span<uint8_t const> const pdu) -> std::vector<CarriedMessage>
{
    struct Visitor : mrp::PduVisitor
    {
        std::vector<CarriedMessage> messages{};
        void message(mrp::PduMessage const& message) { messages.push_back({.attribute_type = message.attribute_type}); }
        void vector(mrp::PduVector const& vector) { messages.back().vectors.push_back(vector.header); }
    };
    Visitor visitor{};
    (void)mrp::read_pdu(pdu, PDU_FORMAT, visitor);
    return visitor.messages;
}

/// Whether the MSRPDU @p pdu reads whole, to its EndMark.
[[nodiscard]] inline auto reads_whole(std::span<uint8_t const> const pdu) -> bool
{
    mrp::PduVisitor visitor{};
    return mrp::read_pdu(pdu, PDU_FORMAT, visitor) == mrp::PduRead::Ended;
}

/// One value as a PDU carried it: the value (the vector's FirstValue
/// incremented to its index) and its events.
template <class FirstValue>
struct CarriedValue
{
    FirstValue value{};
    mrp::AttributeEvent event{};
    uint8_t four_packed_event{0};
};

/// Every value of type @p type the MSRPDU @p pdu carries, in wire order.
template <class FirstValue>
[[nodiscard]] auto values_carried(std::span<uint8_t const> const pdu, AttributeType const type)
    -> std::vector<CarriedValue<FirstValue>>
{
    struct Visitor : mrp::PduVisitor
    {
        AttributeType type{};
        std::vector<CarriedValue<FirstValue>> values{};
        void value(mrp::PduVector const& vector, mrp::PduValue const& value)
        {
            if (vector.header.attribute_type == static_cast<uint8_t>(type)) {
                values.push_back(
                    {.value = nth_value<FirstValue>(vector.first_value, value.index),
                     .event = value.event,
                     .four_packed_event = value.four_packed_event});
            }
        }
    };
    Visitor visitor{};
    visitor.type = type;
    (void)mrp::read_pdu(pdu, PDU_FORMAT, visitor);
    return visitor.values;
}

/// One Listener value as a PDU carried it: the unique_id of its StreamID,
/// its three-packed AttributeEvent and its four-packed Declaration Type.
struct CarriedListener
{
    uint16_t unique_id{0};
    mrp::AttributeEvent event{};
    ListenerDeclaration declaration{ListenerDeclaration::Ignore};
};

/// Every Listener value the MSRPDU @p pdu carries, in wire order.
[[nodiscard]] inline auto listener_carried(std::span<uint8_t const> const pdu) -> std::vector<CarriedListener>
{
    std::vector<CarriedListener> out{};
    for (auto const& carried : values_carried<ListenerFirstValue>(pdu, AttributeType::Listener)) {
        out.push_back(
            {.unique_id = carried.value.stream_id.get_unique_id(),
             .event = carried.event,
             .declaration = static_cast<ListenerDeclaration>(carried.four_packed_event)});
    }
    return out;
}

/// Every Listener value a run of MSRPDUs carries, in the order they went out.
[[nodiscard]] inline auto listener_carried(std::vector<std::vector<uint8_t>> const& pdus) -> std::vector<CarriedListener>
{
    std::vector<CarriedListener> out{};
    for (auto const& pdu : pdus) {
        auto const carried = listener_carried(std::span<uint8_t const>(pdu));
        out.insert(out.end(), carried.begin(), carried.end());
    }
    return out;
}

}  // namespace statusbar::srp::msrp::test_support
