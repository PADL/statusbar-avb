#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_gptp_offset.hpp
/// @brief How far one AVB interface's gPTP time stands from interface 0's.
///
/// Milan v1.3 8.3.4: each AVB interface of a redundant entity is its own gPTP
/// end station, and the two networks need not follow one grandmaster. The
/// entity has one media clock, on interface 0's gPTP time; the streams of
/// interface 1 carry their timestamps on interface 1's, the media clock's
/// time moved by the offset between the two. The offset comes from readings
/// of the two PHCs at one instant (PtpTimeBridge::from_raw_ns() of each at
/// one CLOCK_MONOTONIC_RAW reading), which jitter by the readings' error: the
/// offset in force is the median of the last few, and a step (a grandmaster
/// change on one network) is followed at once. With no reading (a PHC whose
/// bridge is not healthy) the offset in force is held.
///
/// Nanosecond counts stay in int64: the readings are subtracted before
/// anything else is done with them.

#include "statusbar/sg14/inplace_vector.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>

namespace statusbar::avb_entity {

class GptpOffsetTracker
{
  public:
    /// The readings the median is taken over.
    static constexpr size_t WINDOW = 9;
    /// A reading this far from the offset in force is a step, followed at once: the readings before
    /// it are dropped.
    static constexpr int64_t STEP_NS = 1'000'000;

    /// One pair of readings at one instant: interface 0's gPTP time and the other interface's, in
    /// nanoseconds. Returns the offset in force after it.
    auto tell(int64_t const gptp0_ns, int64_t const gptp1_ns) noexcept -> int64_t
    {
        int64_t const reading = gptp1_ns - gptp0_ns;
        if (offset_ && (reading - *offset_ > STEP_NS || *offset_ - reading > STEP_NS)) {
            readings_.clear();
            ++steps_;
        }
        if (readings_.size() == WINDOW) {
            readings_.erase(readings_.begin());
        }
        readings_.push_back(reading);
        offset_ = median();
        return *offset_;
    }

    /// The offset in force, nanoseconds to add to interface 0's gPTP time for the other's; nullopt
    /// before the first reading.
    [[nodiscard]] auto offset_ns() const noexcept -> std::optional<int64_t> { return offset_; }

    /// The steps followed so far.
    [[nodiscard]] auto steps() const noexcept -> uint64_t { return steps_; }

  private:
    [[nodiscard]] auto median() const noexcept -> int64_t
    {
        std::array<int64_t, WINDOW> sorted{};
        auto* const end = std::copy(readings_.begin(), readings_.end(), sorted.begin());
        std::sort(sorted.begin(), end);
        return sorted.at(readings_.size() / 2);
    }

    sg14::inplace_vector<int64_t, WINDOW> readings_{};
    std::optional<int64_t> offset_{};
    uint64_t steps_{0};
};

}  // namespace statusbar::avb_entity
