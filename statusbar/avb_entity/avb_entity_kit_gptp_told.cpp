// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The kit's gPTP source in a build with STATUSBAR_GPTP_SOURCE=told (avb's
/// cmake/avb_platform_choices.cmake): the stack the entity runs beside tells the host its gPTP facts
/// (AvbEntityHost::tell_gptp), so there is no ptp4l to ask, and the Announces name the grandmaster
/// until the stack has told one.

#include "statusbar/avb_entity/avb_entity_kit.hpp"

namespace statusbar::avb_entity {

void AvbEntityKit::follow_configured_grandmaster()
{
    if (config_.gptp_grandmaster_source == "ptp4l") {
        host_.ctl_log().warning("gptp.grandmaster_source: this build has no ptp4l client; the gPTP stack tells the grandmaster");
    }
}

}  // namespace statusbar::avb_entity
