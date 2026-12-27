#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/srp/srp_mrp.hpp"
#include "statusbar/srp/srp_mrp_format.hpp"
#include "statusbar/srp/srp_mrp_pdu_reader.hpp"
#include "statusbar/srp/srp_mvrp.hpp"

#include <cstdint>
#include <format>
#include <span>
#include <string_view>

namespace statusbar::srp::mvrp {

/// What MVRP tells the MRPDU formatter (srp_mrp_format.hpp).
struct MvrpText
{
    static constexpr std::string_view name{"MVRP"};

    [[nodiscard]] static auto type_name(uint8_t const attribute_type) noexcept -> std::string_view
    {
        return attribute_type_name(static_cast<AttributeType>(attribute_type));
    }

    /// MVRP has no FourPackedEvents (IEEE 802.1Q 11.2.3.1.10).
    [[nodiscard]] static auto four_packed_name(uint8_t const /*four_packed_event*/) noexcept -> std::string_view { return {}; }

    template <typename OutputIt>
    static auto format_first_value(OutputIt out, mrp::PduVector const& vector) -> OutputIt
    {
        VlanIdentifierFirstValue vlan;
        // NOLINTNEXTLINE(statusbar-unchecked-calls) read_pdu() hands over no first value shorter than its type's length
        (void)load_unchecked(vector.first_value, &vlan);
        return std::format_to(out, "      VlanIdentifier: vid={}\n", vlan.get_vid());
    }
};

/// Format an MVRP payload to an output iterator
template <typename OutputIt>
auto format_mvrp(OutputIt out, std::span<uint8_t const> payload) -> OutputIt
{
    return mrp::format_mrpdu<MvrpText>(out, payload, PDU_FORMAT);
}

}  // namespace statusbar::srp::mvrp
