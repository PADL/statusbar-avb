// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The kit's gPTP source in a build with STATUSBAR_GPTP_SOURCE=ptp4l, the default (avb's
/// cmake/avb_platform_choices.cmake): gptp.grandmaster_source = "ptp4l" asks each interface's ptp4l.

#include "statusbar/avb_entity/avb_entity_kit.hpp"
#include "statusbar/ptpclient/ptpclient_management.hpp"

#include <string>

namespace statusbar::avb_entity {

void AvbEntityKit::follow_configured_grandmaster()
{
    if (config_.gptp_grandmaster_source == "ptp4l") {
        // Each ptp4l is asked for its port on the interface too: its link delay and asCapable are what
        // GET_AVB_INFO reports (AvbEntityHost::on_ptp4l_state).
        host_.follow_ptp4l_grandmaster(ptpclient::PtpManagementConfig{
            .uds_address = config_.gptp_ptp4l_uds, .domain = config_.gptp_ptp4l_domain, .port_interface = config_.interface_name});
        follow_interface_1_ptp4l();
        return;
    }
    if (config_.gptp_grandmaster_source != "announces") {
        host_.ctl_log().warning("gptp.grandmaster_source: not ptp4l or announces; the Announces name the grandmaster");
    }
}

void AvbEntityKit::follow_interface_1_ptp4l()
{
    // Interface 1 is its own gPTP end station (Milan v1.3 8.3.4): its own ptp4l names its grandmaster.
    if (config_.further_interfaces.empty() || config_.gptp_ptp4l_uds_1.empty()) {
        return;
    }
    host_.follow_ptp4l_grandmaster(
        ptpclient::PtpManagementConfig{
            .uds_address = interface_1_ptp4l_uds(),
            .domain = config_.gptp_ptp4l_domain,
            .port_interface = config_.further_interfaces.front().name},
        1);
}

auto AvbEntityKit::interface_1_ptp4l_uds() const -> std::string
{
    return config_.gptp_ptp4l_uds_1 == "auto" ? "/var/run/ptp4l-" + config_.further_interfaces.front().name
                                              : config_.gptp_ptp4l_uds_1;
}

}  // namespace statusbar::avb_entity
