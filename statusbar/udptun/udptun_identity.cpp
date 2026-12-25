// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/udptun/udptun_identity.hpp"

#include "statusbar/ieee/ieee_ethernet_format.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/net/net_posix_util.hpp"

#include <ctime>
#include <iterator>
#include <string>

namespace statusbar::udptun {

auto read_mac_from_interface(std::string const& interface_name) -> std::optional<ieee::Eui48>
{
    if (interface_name.empty()) {
        logging::console().error("read_mac_from_interface: empty interface name");
        return std::nullopt;
    }
    auto mac_or = net::read_interface_mac(interface_name);
    if (!mac_or) {
        logging::console().error("read_mac_from_interface: failed to read MAC for '{}'", logging::embed<16>(interface_name));
        return std::nullopt;
    }
    return mac_or;
}

void print_eui64_banner(std::string_view label, TxIdentityPair const& tx, int64_t temporal_shift_ms)
{
    auto const name = logging::embed<24>(label);
    auto const primary = tx.primary_id.span();
    logging::console().status(
        "{} primary EUI-64: {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}",
        name,
        primary[0],
        primary[1],
        primary[2],
        primary[3],
        primary[4],
        primary[5],
        primary[6],
        primary[7]);
    if (tx.redundant_enabled) {
        auto const redundant = tx.redundant_id.span();
        logging::console().status(
            "{} redundant EUI-64: {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}  (temporal_shift={}ms)",
            name,
            redundant[0],
            redundant[1],
            redundant[2],
            redundant[3],
            redundant[4],
            redundant[5],
            redundant[6],
            redundant[7],
            temporal_shift_ms);
    }
}

}  // namespace statusbar::udptun
