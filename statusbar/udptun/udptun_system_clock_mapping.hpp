#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The system clock as CLOCK_MONOTONIC_RAW gives it: a mapping from RAW to
/// the system clock, learned from pairs of the two. RAW never steps and is
/// never slewed, so a time made from it is steady, and the mapping says
/// where the system clock sits against it.
///
/// - A pair near where the mapping expects it refines the mapping.
/// - One pair far from it changes nothing, and is counted.
/// - A run of far pairs at one new offset is a step of the system clock:
///   the mapping moves there and its epoch goes up by one, so a time from
///   it names a new timeline.
/// - A run of far pairs that keep moving is a clock on the move: the
///   mapping is not settled, and claims nothing, until the pairs settle.
///
/// A pair is far when it misses by more than a step's size and its own
/// read error together (ptpclient::KalmanRatioTracker). The mapping reads
/// no clock: its owner reads the pairs and tells them.

#include "statusbar/ptpclient/ptpclient_freq_ratio.hpp"
#include "statusbar/ptpclient/ptpclient_tai_translator.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/realtime/realtime_clock_sample.hpp"
#include "statusbar/udptun/udptun_system_clock.hpp"
#include "statusbar/udptun/udptun_wire_clock.hpp"

#include <cstdint>
#include <optional>

namespace statusbar::udptun {

class SystemClockMapping
{
  public:
    /// One pair: what the system clock read, and the RAW instant that
    /// belongs to, known to half the bracket of the read.
    using Pair = realtime::RawSample<realtime::UtcClock::time_point>;

    /// Far pairs in a row, at one new offset, that make a step.
    static constexpr unsigned STEP_RUN{3};

    /// Pairs in a row the filter must take after its first before the
    /// mapping is ready: three pairs in all.
    static constexpr uint8_t READY_RUN{2};

    struct Config
    {
        /// What is added to the system clock's time to make the wire's:
        /// nothing for UTC, TAI minus UTC where the ends stamp with TAI.
        realtime::Nanoseconds wire_offset{0};

        /// The filter's tuning: the slow one (MAPPING_MEAS_NOISE_NS), and
        /// a step only after STEP_RUN far pairs.
        ptpclient::KalmanRatioTracker::Config filter{
            .meas_noise_ns = MAPPING_MEAS_NOISE_NS, .jerk_psd = MAPPING_JERK_PSD, .step_run = STEP_RUN};
    };

    SystemClockMapping()
        : SystemClockMapping(Config{})
    {}

    explicit SystemClockMapping(Config const& config)
        : wire_offset_{config.wire_offset}
        , filter_{config.filter}
    {}

    /// One pair. A pair that cannot be used is refused, counted, and
    /// changes nothing: one whose read claims no bracket, one whose RAW
    /// instant is not after the last pair's, or one whose two times are too
    /// far apart to subtract.
    /// @param pair The pair as it was read
    /// @param quality How well the system clock is known, as its keeper says
    void tell(Pair const& pair, realtime::ClockQuality const& quality) noexcept;

    /// The wire time at @p raw: the system clock's there as the mapping has
    /// it, moved by the wire offset, with its worst-case error. That error
    /// is the last near pair's (the keeper's word, the read's bracket and
    /// how far the pair was from the mapping), grown with the distance from
    /// it. Nothing is claimed while the mapping is not settled. Before the
    /// first pair, and for an instant that cannot be reached from the last
    /// one, the time is zero and nothing is claimed.
    /// @param raw The CLOCK_MONOTONIC_RAW instant the time is wanted at
    [[nodiscard]] auto wire(realtime::MonotonicRawClock::time_point raw) const noexcept -> BoundedWireTime;

    /// Whether the mapping holds: it has a rate, and its pairs are not on
    /// the move. False before the second pair and for one pair after a step.
    [[nodiscard]] auto settled() const noexcept -> bool { return learned_.valid; }

    /// Whether the mapping has taken READY_RUN pairs in a row after its
    /// first, or after its last far pair or step.
    [[nodiscard]] auto ready() const noexcept -> bool { return near_in_a_row_ >= READY_RUN; }

    /// The timeline the wire time is on: the system clock's own, as its
    /// keeper counts it, and one more for each step the mapping made.
    [[nodiscard]] auto epoch() const noexcept -> uint64_t;

    /// Steps of the system clock the mapping followed.
    [[nodiscard]] auto steps() const noexcept -> uint64_t { return filter_.steps(); }

    /// Far pairs that changed nothing.
    [[nodiscard]] auto far_pairs() const noexcept -> uint64_t { return filter_.far_samples(); }

    /// Pairs that could not be used.
    [[nodiscard]] auto refused_pairs() const noexcept -> uint64_t { return refused_; }

    /// Times the filter found a run of pairs outside its gate, each too
    /// near for a step, and widened itself to follow them.
    [[nodiscard]] auto self_corrections() const noexcept -> uint64_t { return filter_.self_corrections(); }

    /// How far the last near pair was from where the mapping put it.
    [[nodiscard]] auto residual() const noexcept -> realtime::Nanoseconds { return residual_; }

  private:
    /// More than this is no change of an offset between two pairs.
    static constexpr double MOST_MOVED_NS{4.0e18};

    [[nodiscard]] auto gap_before(Pair const& pair) const noexcept -> std::optional<double>;
    void learn(Pair const& pair, realtime::ClockQuality const& quality, realtime::Nanoseconds offset, double gap_s) noexcept;
    [[nodiscard]] auto claim_of(Pair const& pair, realtime::ClockQuality const& quality, realtime::Nanoseconds offset) noexcept
        -> ptpclient::GpsTaiPairQuality;
    [[nodiscard]] auto carried_claim(realtime::MonotonicRawClock::time_point raw) const noexcept -> ptpclient::GpsTaiPairQuality;
    void adopt(realtime::MonotonicRawClock::time_point raw, ptpclient::GpsTaiPairQuality const& claim, bool near) noexcept;
    [[nodiscard]] auto offset_after(realtime::Nanoseconds away) const noexcept -> std::optional<realtime::Nanoseconds>;
    [[nodiscard]] auto wire_time_at(realtime::MonotonicRawClock::time_point raw) const noexcept -> std::optional<WireTime>;

    realtime::Nanoseconds wire_offset_;
    ptpclient::KalmanRatioTracker filter_;

    /// What the filter holds as of the last pair: its offset is RAW less
    /// the system clock, its "master" instant is that pair's RAW instant,
    /// and its pair quality is the claim the wire time's error grows from.
    ptpclient::GpsTaiSnapshot learned_{};

    realtime::MonotonicRawClock::time_point last_raw_{};
    realtime::Nanoseconds residual_{0};
    uint64_t refused_{0};
    uint8_t near_in_a_row_{0};
};

}  // namespace statusbar::udptun
