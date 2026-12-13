#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Where an AVB interface's gPTP facts come from in a build with STATUSBAR_GPTP_SOURCE=ptp4l, the
/// default (avb's cmake/avb_platform_choices.cmake): ptp4l's management socket, through a client on
/// the reactor (avb_entity_ptp4l_grandmaster.hpp). The host keeps one GptpSourceClient for each
/// interface; avb_entity_host_gptp.cpp is the host's code for it.
///
/// Included through avb_entity_gptp_source_chosen.hpp, which the build writes; a build that chose
/// another source never reads this file.

#include "statusbar/avb_entity/avb_entity_ptp4l_grandmaster.hpp"
#include "statusbar/ptpclient/ptpclient_management.hpp"

#include <optional>
#include <system_error>

namespace statusbar::avb_entity {

/// One AVB interface's ptp4l client.
struct GptpSourceClient
{
    std::optional<ptpclient::PtpManagementConfig> config{};
    Ptp4lGrandmasterPort* port{nullptr};                                                 ///< owned by the reactor once attached
    ptpclient::PtpManagementStatus status{ptpclient::PtpManagementStatus::unreachable};  ///< the last logged
    std::error_code error{};                                                             ///< the last logged
};

}  // namespace statusbar::avb_entity
