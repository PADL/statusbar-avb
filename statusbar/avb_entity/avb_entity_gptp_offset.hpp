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
/// offset in force is the median of the last few. A reading far from it may
/// be a step (a grandmaster change on one network) or merely wrong, so one
/// on its own is treated as if it had never come: only CONFIRMING of them in
/// a row, each near the one before, are a step, which is then followed. With
/// no reading (a PHC whose bridge is not healthy) the offset in force is
/// held. A step of interface 0's time whose size its owner knows is told
/// (tell_reference_step) and moves the offset with it, counting no step.
///
/// The readings are kept as int64 nanosecond counts: the two instants of a
/// pair are subtracted before anything else is done with them.

#include "statusbar/avb_entity/avb_entity_timeline_move.hpp"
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
    /// A reading further than this from the offset in force does not go on from it, and two far
    /// readings further apart than this do not go on from each other.
    static constexpr int64_t STEP_NS = 1'000'000;
    /// The far readings in a row that make a step. The offset in force is then their median, and
    /// the readings before them are dropped.
    static constexpr size_t CONFIRMING = 3;

    /// One pair of readings at one instant: interface 0's gPTP time and the other interface's, in
    /// nanoseconds. Returns the offset in force after it, which a far reading short of a step
    /// leaves as it was.
    auto tell(int64_t const gptp0_ns, int64_t const gptp1_ns) noexcept -> int64_t
    {
        tell_reading(gptp1_ns - gptp0_ns);
        return *offset_;
    }

    /// One pair of readings at one instant, as the gPTP instants they are: the media clock's
    /// interface, and the other. A pair whose difference cannot be held is left out. Returns the
    /// offset in force after it, nothing while there is none.
    auto tell(realtime::GptpClock0::time_point const media, realtime::GptpClock0::time_point const other) noexcept
        -> std::optional<realtime::Nanoseconds>
    {
        auto const reading = realtime::checked_subtract(
            realtime::Nanoseconds{realtime::GptpClock0::to_ns(other)}, realtime::Nanoseconds{realtime::GptpClock0::to_ns(media)});
        if (reading) {
            tell_reading(reading->count());
        }
        return offset();
    }

    /// The offset in force, to add to the media clock's gPTP time for the other interface's;
    /// nothing before the first reading.
    [[nodiscard]] auto offset() const noexcept -> std::optional<realtime::Nanoseconds>
    {
        return offset_ ? std::optional{realtime::Nanoseconds{*offset_}} : std::nullopt;
    }

    /// Interface 0's gPTP time stepped by @p step (new minus old), a size its owner knows (its time
    /// bridge reported it), told before any reading made after it: the offset in force and the window
    /// move by -step, no step is counted, and far readings held are dropped. Returns the offset in
    /// force; nothing changes before the first reading or for a step the readings cannot move by.
    [[nodiscard]] auto tell_reference_step(realtime::Nanoseconds const step) noexcept -> std::optional<realtime::Nanoseconds>
    {
        if (offset_ && movable_by(*offset_, step.count())) {
            offset_ = *offset_ - step.count();
            move_window_by(step.count());
            far_.clear();  // which side of the step each was read on is not known
        }
        return offset();
    }

    /// offset() in bare nanoseconds.
    [[nodiscard]] auto offset_ns() const noexcept -> std::optional<int64_t> { return offset_; }

    /// The steps followed so far.
    [[nodiscard]] auto steps() const noexcept -> uint64_t { return steps_; }

  private:
    /// Whether @p b does not go on from @p a. Any two values.
    [[nodiscard]] static constexpr auto is_far(int64_t const a, int64_t const b) noexcept -> bool
    {
        return TimelineMove::distance(a, b) > static_cast<uint64_t>(STEP_NS);
    }

    /// One reading, the other interface's time less the media clock's.
    void tell_reading(int64_t const reading) noexcept
    {
        if (offset_ && is_far(*offset_, reading)) {
            tell_far(reading);
            return;
        }
        far_.clear();
        take(reading);
    }

    /// Whether @p offset_ns, the offset in force, and every reading held less @p step_ns can be held.
    [[nodiscard]] auto movable_by(int64_t const offset_ns, int64_t const step_ns) const noexcept -> bool
    {
        auto const movable = [step_ns](int64_t const value) {
            return realtime::checked_subtract(realtime::Nanoseconds{value}, realtime::Nanoseconds{step_ns}).has_value();
        };
        return movable(offset_ns) && std::ranges::all_of(readings_, movable);
    }

    /// Every reading held moved by -@p step_ns, which movable_by().
    void move_window_by(int64_t const step_ns) noexcept
    {
        for (auto& reading : readings_) {
            reading -= step_ns;
        }
    }

    /// A reading far from the offset in force: kept beside the far ones before it while it goes
    /// on from them, and with CONFIRMING of them the step is followed.
    void tell_far(int64_t const reading) noexcept
    {
        if ((!far_.empty()) && is_far(far_.back(), reading)) {
            far_.clear();
        }
        far_.push_back(reading);
        if (far_.size() == CONFIRMING) {
            follow_step();
        }
    }

    /// The far readings are the readings now.
    void follow_step() noexcept
    {
        readings_.clear();
        for (auto const reading : far_) {
            readings_.push_back(reading);
        }
        far_.clear();
        offset_ = median();
        ++steps_;
    }

    /// @p reading into the window, the oldest out of a full one.
    void take(int64_t const reading) noexcept
    {
        if (readings_.size() == WINDOW) {
            readings_.erase(readings_.begin());
        }
        readings_.push_back(reading);
        offset_ = median();
    }

    [[nodiscard]] auto median() const noexcept -> int64_t
    {
        std::array<int64_t, WINDOW> sorted{};
        auto* const end = std::copy(readings_.begin(), readings_.end(), sorted.begin());
        std::sort(sorted.begin(), end);
        return sorted.at(readings_.size() / 2);
    }

    sg14::inplace_vector<int64_t, WINDOW> readings_{};
    sg14::inplace_vector<int64_t, CONFIRMING> far_{};  ///< the far readings in a row so far
    std::optional<int64_t> offset_{};
    uint64_t steps_{0};
};

/// Whether an AVB interface's inputs may be rendered by their redundant pairs, by the offset in force
/// (ListenerStreams::set_interface_usable). The offset is trusted once it has been measured, cycle after
/// cycle, on one unchanged basis for HOLD_NS: with no step followed and no grandmaster come into force
/// on either network. Until then a leg read by it could look newer than its pair and silence the leg
/// that is right. A grandmaster that comes into force is known before the clock that follows it has
/// moved, so the hold starts there and starts again at the step.
///
/// Interface 0 losing its grandmaster starts no hold. Its clock runs on from where it was, so the
/// offset measured against it stands, and that is when the other interface's leg of a pair may be the
/// only one left. The grandmaster interface 0 follows next, the same one or another, starts the hold,
/// unless the gate's Rules turn that off.
///
/// Told the time: tell() takes a monotonic count the loop read. An owner told by events rather than
/// each cycle tells it at each event and once more at usable_at_ns().
class GptpOffsetGate
{
  public:
    static constexpr int64_t HOLD_NS = 1'000'000'000;

    /// What restarts the hold beside a step and the interface's own grandmaster.
    struct Rules
    {
        /// A grandmaster coming into force on interface 0 restarts it (the default). An owner may turn it off when
        /// interface 0's time moves only by steps it tells the tracker (GptpOffsetTracker::tell_reference_step) or
        /// by slews the tracker's window follows.
        bool hold_on_interface_0_grandmaster{true};
    };

    GptpOffsetGate() noexcept = default;
    explicit GptpOffsetGate(Rules const rules) noexcept
        : rules_{rules}
    {}

    /// What the offset in force rests on.
    struct Basis
    {
        uint64_t steps{0};          ///< the steps the tracker has followed (GptpOffsetTracker::steps)
        uint64_t grandmaster_0{0};  ///< interface 0's grandmaster
        uint64_t grandmaster{0};    ///< the interface's own
        friend auto operator==(Basis const&, Basis const&) noexcept -> bool = default;
    };

    /// One cycle at @p now_ns. @p measured: the offset was measured this cycle (both clocks healthy) and
    /// the interface has a grandmaster. Returns whether the interface is usable.
    auto tell(int64_t const now_ns, bool const measured, Basis const& basis) noexcept -> bool
    {
        if (!measured) {
            since_.reset();
            return false;
        }
        if ((!since_) || changed(basis)) {
            since_ = now_ns;
        }
        basis_ = basis;
        return (now_ns - *since_) >= HOLD_NS;
    }

    /// When the interface becomes usable if the basis last told stands: its start plus HOLD_NS; nullopt
    /// before the first measured cycle and after an unmeasured one. Only tell() decides: tell it then.
    [[nodiscard]] auto usable_at_ns() const noexcept -> std::optional<int64_t>
    {
        return since_.transform([](int64_t const since) { return since + HOLD_NS; });
    }

  private:
    /// Whether @p basis is another than the one in force: a step followed, another grandmaster or none
    /// on the interface itself, or a grandmaster come into force on interface 0 (Rules).
    [[nodiscard]] auto changed(Basis const& basis) const noexcept -> bool
    {
        bool const interface_0_follows_another =
            rules_.hold_on_interface_0_grandmaster && (basis.grandmaster_0 != basis_.grandmaster_0) && (basis.grandmaster_0 != 0);
        return (basis.steps != basis_.steps) || (basis.grandmaster != basis_.grandmaster) || interface_0_follows_another;
    }

    Rules rules_{};
    std::optional<int64_t> since_{};  ///< when the basis in force was first measured
    Basis basis_{};
};

}  // namespace statusbar::avb_entity
