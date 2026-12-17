#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Test support: crafted MSRPDUs for the tests of MSRP peers (srp, the AVB entity, the AES67
/// SRP port), written with the MRPDU writer.

#include "statusbar/buffer/buffer.hpp"
#include "statusbar/srp/srp_mrp_pdu_writer.hpp"
#include "statusbar/srp/srp_msrp.hpp"

#include <cstdint>
#include <vector>

namespace statusbar::srp::msrp {

/// The Listener LeaveAll re-declaring nothing that a bridge port sends at its LeaveAll once its
/// Listener has left without an Lv: one Message whose one vector carries LeaveAll and no values,
/// its ignored FirstValue present (IEEE 802.1Q-2022 Clause 10.8.2.8 f).
[[nodiscard]] inline auto listener_leave_all_pdu() -> std::vector<uint8_t>
{
    MutableBufferWithStorage<64> out{};
    auto const pdu = mrp::write_pdu(out, PDU_FORMAT, [](mrp::PduWriter& messages) {
        (void)messages.message(static_cast<uint8_t>(AttributeType::Listener), [](mrp::PduMessageWriter& message) {
            return message.leave_all();
        });  // 64 octets hold it: the test of its octets sees it written
    });
    return {pdu.begin(), pdu.end()};
}

}  // namespace statusbar::srp::msrp
