// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// libFuzzer entry for MSRP driven through its public API: the input is a
/// list of operations on two participants on one simulated LAN
/// (srp_mrp_api_drive.hpp), and a PDU either sends that the other cannot
/// read whole, or one too long for its frame, aborts the run. Looks for
/// OOB/UB via ASan/UBSan as well. Time is synthetic, so a single input
/// replays the same way every time.

#include "statusbar/srp/srp_mrp_api_drive.hpp"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <span>

extern "C" int LLVMFuzzerTestOneInput(uint8_t const* data, size_t size)
{
    auto const result = statusbar::srp::api_drive::drive_msrp(std::span<uint8_t const>(data, size));
    if (!result.ok()) {
        std::fprintf(stderr, "msrp api drive: after operation %zu: %s\n", result.failed_step, result.failure);
        std::abort();
    }
    return 0;
}
