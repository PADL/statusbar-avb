// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The build without the gPTP slave reference: nothing is offered.

#include "statusbar/udptun/udptun_gptp_slave_reference.hpp"

namespace statusbar::udptun {

void offer_gptp_slave_reference(TimeReferenceMenu& /*menu*/, GptpSlaveReferenceSettings const& /*settings*/)
{}

}  // namespace statusbar::udptun
