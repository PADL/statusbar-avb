#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/ieee/ieee.hpp"

#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace statusbar::udptun {

/// The MAC address of @p interface_name, which names this end of a tunnel.
/// Nothing when the name is empty or the interface cannot be read; the
/// reason is logged.
[[nodiscard]] auto read_mac_from_interface(std::string const& interface_name) -> std::optional<ieee::Eui48>;

/// A primary/redundant identity pair for a udptun TX session. Both
/// identities are 8-byte sender IDs in EUI-64 form (OWLM uses the
/// EUI-64 mid bytes to distinguish primary from redundant; AAF / Annex J
/// use distinct stream_ids per ST 2022-7 convention but the wire shape
/// is identical). When `redundant_enabled == false`, `redundant_id` is
/// unused and `temporal_shift_ns` is zero.
struct TxIdentityPair
{
    ieee::Eui64 primary_id{};
    ieee::Eui64 redundant_id{};
    bool redundant_enabled{false};
    int64_t temporal_shift_ns{0};
};

/// Print a one-line "<label> primary EUI-64: …" stderr banner, plus a
/// second "<label> redundant EUI-64: … (temporal_shift=Nms)" line when
/// `redundant_enabled` is set. Useful for live operator confirmation
/// at startup. `label` is a short tool name like "OWLM" or "AAF".
void print_eui64_banner(std::string_view label, TxIdentityPair const& tx, int64_t temporal_shift_ms);

}  // namespace statusbar::udptun
