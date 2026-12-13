// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_gptp_facts.hpp"

namespace statusbar::avb_entity {

auto interface_runtime_with(nanoavb::AvbInterfaceRuntime const& nic, std::optional<GptpInstance> const& instance) noexcept
    -> nanoavb::AvbInterfaceRuntime
{
    if (!instance.has_value()) {
        return nic;
    }
    auto const intervals = instance->intervals.value_or(GPTP_DEFAULT_INTERVALS);
    return nanoavb::AvbInterfaceRuntime{
        .identity_valid = true,
        .mac_address = nic.mac_address,
        .clock_identity = instance->clock_identity,
        .port_number = instance->port_number,
        .gptp_valid = true,
        .priority1 = instance->priority1,
        .clock_class = instance->clock_class,
        .offset_scaled_log_variance = instance->offset_scaled_log_variance,
        .clock_accuracy = instance->clock_accuracy,
        .priority2 = instance->priority2,
        .domain_number = instance->domain_number,
        .log_sync_interval = intervals.log_sync_interval,
        .log_announce_interval = intervals.log_announce_interval,
        .log_pdelay_interval = intervals.log_min_pdelay_req_interval};
}

auto link_change_is_notified(GptpLink const& told, GptpLink const& now) noexcept -> bool
{
    if (told.as_capable != now.as_capable || told.propagation_delay_ns.has_value() != now.propagation_delay_ns.has_value()) {
        return true;
    }
    int64_t const moved = int64_t{now.propagation_delay_ns.value_or(0)} - int64_t{told.propagation_delay_ns.value_or(0)};
    return moved >= int64_t{LINK_DELAY_NOTIFY_NS} || moved <= -int64_t{LINK_DELAY_NOTIFY_NS};
}

}  // namespace statusbar::avb_entity
