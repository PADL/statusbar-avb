// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The build without the PHC reference: nothing is offered.

#include "statusbar/udptun/udptun_ptp4l_reference.hpp"

namespace statusbar::udptun {

void offer_ptp4l_reference(TimeReferenceMenu& /*menu*/, Ptp4lReferenceSettings const& /*settings*/)
{}

}  // namespace statusbar::udptun
