#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// An MRPDU as text, for a person to read. It is read by the one reader of
/// MRPDUs (srp_mrp_pdu_reader.hpp), so the text shows what a participant
/// reads: a Message of a type the application does not define is named and
/// passed over, and the text stops at an invalid field and says so.
///
/// An application describes itself with a class of statics:
/// - name: what to call it, "MSRP";
/// - type_name(attribute_type): the name of an AttributeType;
/// - four_packed_name(four_packed_event): the name of a FourPackedEvent;
/// - format_first_value(out, vector): the line of a vector's FirstValue.

#include "statusbar/srp/srp_mrp.hpp"
#include "statusbar/srp/srp_mrp_pdu_reader.hpp"

#include <cstdint>
#include <format>
#include <span>
#include <string_view>
#include <utility>

namespace statusbar::srp::mrp {

/// One line of the values of @p vector in order, each as @p name_of names it.
template <typename OutputIt, class NameOf>
auto format_mrp_values(OutputIt out, std::string_view const label, PduVector const& vector, NameOf&& name_of) -> OutputIt
{
    out = std::format_to(out, "      {}: ", label);
    for (uint16_t i = 0; i < vector.header.number_of_values; ++i) {
        out = std::format_to(out, "{}{}", i == 0 ? "" : ", ", name_of(value_at(vector, i)));
    }
    return std::format_to(out, "\n");
}

/// The events of @p vector, and the FourPackedEvents of a vector that has
/// them, a line each. A vector of no values has neither.
template <class Application, typename OutputIt>
auto format_mrp_events(OutputIt out, PduVector const& vector) -> OutputIt
{
    if (vector.header.number_of_values == 0) {
        return out;
    }
    out = format_mrp_values(out, "Events", vector, [](PduValue const& value) { return attribute_event_name(value.event); });
    if (vector.four_packed.empty()) {
        return out;
    }
    return format_mrp_values(
        out, "Declarations", vector, [](PduValue const& value) { return Application::four_packed_name(value.four_packed_event); });
}

/// The reader's visitor that writes what it is handed as text.
template <class Application, typename OutputIt>
struct PduTextVisitor : PduVisitor
{
    OutputIt out;

    void message(PduMessage const& message)
    {
        out = std::format_to(
            out,
            "  Message: type={} ({}) length={}\n",
            Application::type_name(message.attribute_type),
            static_cast<int>(message.attribute_type),
            message.attribute_length);
    }

    void vector_header(PduVectorHeader const& header)
    {
        out = std::format_to(out, "    Vector: leave_all={} num_values={}\n", header.leave_all, header.number_of_values);
    }

    void vector(PduVector const& vector)
    {
        out = Application::format_first_value(out, vector);
        out = format_mrp_events<Application>(out, vector);
    }
};

/// How the read of a PDU ended, where that is worth a line.
template <class Application, typename OutputIt>
auto format_mrp_end(OutputIt out, PduRead const read) -> OutputIt
{
    if (read == PduRead::Ended) {
        return std::format_to(out, "  [EndMark]\n");
    }
    if (is_malformed(read)) {
        return std::format_to(out, "  {} malformed: an invalid field, nothing after it is read\n", Application::name);
    }
    return out;
}

/// The MRPDU @p payload of @p Application, read as @p format has it, as text.
template <class Application, typename OutputIt>
auto format_mrpdu(OutputIt out, std::span<uint8_t const> const payload, PduFormat const& format) -> OutputIt
{
    if (payload.empty()) {
        return std::format_to(out, "  {} payload empty\n", Application::name);
    }
    out = std::format_to(out, "  {} version={}\n", Application::name, payload[0]);
    PduTextVisitor<Application, OutputIt> visitor{{}, std::move(out)};
    PduRead const read = read_pdu(payload, format, visitor);
    return format_mrp_end<Application>(std::move(visitor.out), read);
}

}  // namespace statusbar::srp::mrp
