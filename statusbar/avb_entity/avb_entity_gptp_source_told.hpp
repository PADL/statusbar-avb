#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Where an AVB interface's gPTP facts come from in a build with STATUSBAR_GPTP_SOURCE=told (avb's
/// cmake/avb_platform_choices.cmake): the gPTP stack the entity runs beside tells the host each one
/// (AvbEntityHost::tell_gptp), so the host keeps nothing of its own for a source and reads no socket.
/// Zephyr's gPTP stack is such a source. avb_entity_host_gptp_told.cpp is the host's code for it.
///
/// Included through avb_entity_gptp_source_chosen.hpp, which the build writes; a build that chose
/// another source never reads this file.

namespace statusbar::avb_entity {

/// One AVB interface's source: nothing to keep.
struct GptpSourceClient
{};

}  // namespace statusbar::avb_entity
