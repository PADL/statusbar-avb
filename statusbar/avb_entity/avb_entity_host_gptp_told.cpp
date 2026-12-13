// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The host's gPTP source in a build with STATUSBAR_GPTP_SOURCE=told (avb's
/// cmake/avb_platform_choices.cmake): the stack the entity runs beside tells each interface's facts
/// (AvbEntityHost::tell_gptp), so there is nothing to attach or detach. The ptp4l members the host
/// declares are not defined in such a build.

#include "statusbar/avb_entity/avb_entity_host.hpp"

namespace statusbar::avb_entity {

void AvbEntityHost::attach_gptp_source(net::MessageReactor& /*reactor*/)
{}

void AvbEntityHost::attach_gptp_source_on(uint16_t const /*avb_interface*/, net::MessageReactor& /*reactor*/)
{}

void AvbEntityHost::detach_gptp_source() noexcept
{}

}  // namespace statusbar::avb_entity
