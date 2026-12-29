#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/ieee/ieee_ethernet_format.hpp"
#include "statusbar/srp/srp_mrp.hpp"
#include "statusbar/srp/srp_mrp_format.hpp"
#include "statusbar/srp/srp_mrp_pdu_reader.hpp"
#include "statusbar/srp/srp_msrp.hpp"
#include "statusbar/tsn/tsn_stream_id.hpp"

#include <algorithm>
#include <cstdint>
#include <format>
#include <iterator>
#include <span>
#include <string>
#include <string_view>

namespace statusbar::srp::msrp::detail {

/// Format a tsn::StreamId to an output iterator (local helper to avoid avtp dependency)
template <typename OutputIt>
auto format_stream_id(OutputIt out, tsn::StreamId const& sid) -> OutputIt
{
    out = ieee::format_to(out, sid.get_system_address());
    out = std::format_to(out, ":{:04x}", sid.get_unique_id());
    return out;
}

/// A stream's ID as text: its system address and its unique ID.
[[nodiscard]] inline auto stream_id_text(tsn::StreamId const& sid) -> std::string
{
    std::string text;
    (void)format_stream_id(std::back_inserter(text), sid);
    return text;
}

/// An Eui48 or an Eui64 as text, its octets in hexadecimal.
template <typename Address>
[[nodiscard]] auto address_text(Address const& address) -> std::string
{
    std::string text;
    (void)ieee::format_to(std::back_inserter(text), address);
    return text;
}

}  // namespace statusbar::srp::msrp::detail

namespace statusbar::srp::msrp {

/// The line of a Talker Advertise's FirstValue
template <typename OutputIt>
auto format_talker_advertise(OutputIt out, TalkerAdvertiseFirstValue const& talker) -> OutputIt
{
    return std::format_to(
        out,
        "      TalkerAdvertise: stream_id={} dest={} vid={} max_frame={} max_interval={} priority={} rank={} "
        "latency={}\n",
        detail::stream_id_text(talker.stream_id),
        detail::address_text(talker.destination_address),
        talker.vlan_identifier.get(),
        talker.max_frame_size.get(),
        talker.max_interval_frames.get(),
        talker.get_priority(),
        talker.get_rank(),
        talker.accumulated_latency.get());
}

/// The line of a Talker Failed's FirstValue
template <typename OutputIt>
auto format_talker_failed(OutputIt out, TalkerFailedFirstValue const& talker) -> OutputIt
{
    return std::format_to(
        out,
        "      TalkerFailed: stream_id={} dest={} vid={} failure_bridge={} failure_code={} ({})\n",
        detail::stream_id_text(talker.advertise.stream_id),
        detail::address_text(talker.advertise.destination_address),
        talker.advertise.vlan_identifier.get(),
        detail::address_text(talker.failure_bridge_id),
        failure_code_name(talker.get_failure_code()),
        static_cast<int>(talker.failure_code.get()));
}

/// Format an MSRP FirstValue based on attribute type
template <typename OutputIt>
auto format_first_value(OutputIt out, AttributeType attr_type, std::span<uint8_t const> data, uint8_t attr_length) -> OutputIt
{
    using namespace mrp;

    switch (attr_type) {
        case AttributeType::Domain: {
            if (attr_length >= DomainFirstValue::LENGTH) {
                DomainFirstValue domain;
                // NOLINTNEXTLINE(statusbar-unchecked-calls) data is the first value, attr_length octets, tested just above
                (void)load_unchecked(data, &domain);
                out = std::format_to(
                    out,
                    "      Domain: sr_class={} priority={} vid={}\n",
                    static_cast<int>(domain.sr_class_id.get()),
                    static_cast<int>(domain.sr_class_priority.get()),
                    domain.sr_class_vid.get());
            }
            break;
        }
        case AttributeType::Listener: {
            if (attr_length >= ListenerFirstValue::LENGTH) {
                ListenerFirstValue listener;
                // NOLINTNEXTLINE(statusbar-unchecked-calls) data is the first value, attr_length octets, tested just above
                (void)load_unchecked(data, &listener);
                std::string stream_str;
                detail::format_stream_id(std::back_inserter(stream_str), listener.stream_id);
                out = std::format_to(out, "      Listener: stream_id={}\n", stream_str);
            }
            break;
        }
        case AttributeType::TalkerAdvertise: {
            if (attr_length >= TalkerAdvertiseFirstValue::LENGTH) {
                TalkerAdvertiseFirstValue talker;
                // NOLINTNEXTLINE(statusbar-unchecked-calls) data is the first value, attr_length octets, tested just above
                (void)load_unchecked(data, &talker);
                out = format_talker_advertise(out, talker);
            }
            break;
        }
        case AttributeType::TalkerFailed: {
            if (attr_length >= TalkerFailedFirstValue::LENGTH) {
                TalkerFailedFirstValue talker;
                // NOLINTNEXTLINE(statusbar-unchecked-calls) data is the first value, attr_length octets, tested just above
                (void)load_unchecked(data, &talker);
                out = format_talker_failed(out, talker);
            }
            break;
        }
        default:
            out = std::format_to(out, "      Unknown attribute type\n");
            break;
    }
    return out;
}

/// What MSRP tells the MRPDU formatter (srp_mrp_format.hpp).
struct MsrpText
{
    static constexpr std::string_view name{"MSRP"};

    [[nodiscard]] static auto type_name(uint8_t const attribute_type) noexcept -> std::string_view
    {
        return attribute_type_name(static_cast<AttributeType>(attribute_type));
    }

    [[nodiscard]] static auto four_packed_name(uint8_t const four_packed_event) noexcept -> std::string_view
    {
        return listener_declaration_name(static_cast<ListenerDeclaration>(four_packed_event));
    }

    template <typename OutputIt>
    static auto format_first_value(OutputIt out, mrp::PduVector const& vector) -> OutputIt
    {
        return msrp::format_first_value(
            out, static_cast<AttributeType>(vector.header.attribute_type), vector.first_value, vector.header.attribute_length);
    }
};

/// Format an MSRP payload to an output iterator
template <typename OutputIt>
auto format_msrp(OutputIt out, std::span<uint8_t const> payload) -> OutputIt
{
    return mrp::format_mrpdu<MsrpText>(out, payload, PDU_FORMAT);
}

}  // namespace statusbar::srp::msrp
