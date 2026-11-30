// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#pragma once

// What a GET_COUNTERS poller (statusbar-aem-get-counters) needs to tell its
// own answers from the rest of the wire: a controller entity ID of its own,
// and the check that an answer is about the descriptor it asked for.

#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/ieee/ieee.hpp"

#include <cstdint>

namespace statusbar::atdecc {

/// The controller entity ID one run of the poller sends with: the tool's block
/// 70:B3:D5:ED:C0:02 and the low 16 bits of @p pid in the last two octets. A
/// response goes back to the controller_entity_id of its command, which is the
/// unique identifier of the controller that sent it (IEEE 1722.1-2021 9.2.2.8);
/// with one fixed ID, two runs on one station matched each other's responses.
[[nodiscard]] constexpr auto counters_controller_id(uint32_t const pid) noexcept -> ieee::Eui64
{
    return ieee::Eui64{
        0x70, 0xB3, 0xD5, 0xED, 0xC0, 0x02, static_cast<uint8_t>((pid >> 8U) & 0xFFU), static_cast<uint8_t>(pid & 0xFFU)};
}

/// Whether @p answer is about descriptor @p type at @p index: what GET_COUNTERS
/// asked for (IEEE 1722.1-2021 7.4.42.2). Anything else is not this poll's.
[[nodiscard]] constexpr auto counters_answer_is_for(
    aem::AemCountersPayload const& answer, uint16_t const type, uint16_t const index) noexcept -> bool
{
    return answer.descriptor_type.get() == type && answer.descriptor_index.get() == index;
}

}  // namespace statusbar::atdecc
