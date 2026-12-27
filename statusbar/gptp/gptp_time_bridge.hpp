#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

//
// GptpTimeBridge — bidirectional conversion between gPTP master time
// and CLOCK_MONOTONIC_RAW, the application's one timing reference.
//
// Usage:
//
//   // Setup: bind the two clocks and take one cross-timestamp.
//   GptpTimeBridge bridge{};
//   bridge.get_gptp_time_ns = [&soft_clock]() { return soft_clock.get_ptp_time_ns(realtime_ns()); };
//   bridge.get_app_time_ns  = []() { return realtime::read_monotonic_raw_ns(); };
//   bridge.update();
//
//   // On every Sync+FollowUp pairing, TOLD the pair: the RAW instant of
//   // the Sync's arrival and the master time it carried, each on its own
//   // clock type. The bridge reads no clock here (gptp_slave_session wires this).
//   bridge.update_from_anchor(sync_rx_raw, tx_master);
//
//   // Conversions are told an instant and read nothing. A gPTP instant in,
//   // a RAW instant out:
//   realtime::MonotonicRawClock::time_point play_at = bridge.from_gptp(presentation);
//   realtime::MonotonicRawClock::time_point play_at = bridge.from_gptp_rated(presentation);
//
//   // Or through the line the bridge publishes, from any thread, with the
//   // bound of the time it gives:
//   realtime::LineClock<realtime::GptpClock0> const gptp{bridge.gptp_line()};
//   realtime::BoundedTime<realtime::GptpClock0> const now = gptp.from_raw(raw_now);
//
// The bridge keeps a cached offset between the two clocks plus a rate
// measurement. The rated conversions extrapolate from the last anchor
// and hold sub-ns accuracy for typical drift rates and intervals up to
// a few seconds; the unrated offset drifts by (rate x interval) between
// anchors. update() reads both clocks itself and is the setup path;
// refresh_offset() likewise, for exit-time diagnostics.
//
// Time domains: the app side is CLOCK_MONOTONIC_RAW and nothing else (the
// timing reference, see realtime::MonotonicRawClock): the conversions take
// and return RAW instants. The master side is gPTP time, a GptpClock0
// instant.
//
// Rate representation — int64 picoseconds-per-second:
//
//   rate_offset_ppt is (rate_ratio − 1) × 10¹², stored as int64. This
//   avoids the precision wart of representing a value very close to 1.0
//   in IEEE 754 double — most of a double's 52 mantissa bits would be
//   wasted on the constant `1.` and the leading zeros. With ppt:
//     - exact integer storage: no fractional accumulation
//     - native atomicity (8-byte aligned int64 is hardware-atomic on
//       aarch64 / x86_64)
//     - self-documenting: 1 ppt = 1 picosecond per second = 10⁻¹²
//     - range ±9.2 million ppm (way more than oscillator stability)
//
// Quality and coasting: quality() says how well the bridge's line is known,
// as a realtime::ClockQuality. While Syncs arrive it is refreshed at every
// anchor: the bound is the furthest any recent anchor landed from the line
// that was predicting it. When Syncs stop nothing changes state: the rated
// conversions keep extrapolating with the offset and rate they have, and
// the quality's uncertainty grows from the last anchor at the drift bound,
// so whoever uses the time can see how long it stays good enough for them.
// A master step or restart_timeline() is a different matter: the epoch
// changes and the bound starts again, from a rate fitted on the new
// timeline.
//
// Two lines, two qualities. quality() is the rated line's (to_gptp_rated /
// from_gptp_rated). The offset-only line (to_gptp / from_gptp) does not
// follow the rate between anchors: it is off by the rate offset times the
// time since the last anchor, a few microseconds while Syncs arrive and
// without limit once they stop. offset_quality() is that line's: whoever
// converts with the offset alone judges that one.
//
// The lines as values. gptp_line() and gptp_offset_line() publish the same
// two lines as realtime::RawClockToClock values, each with its quality
// inside, anchored at the last anchor: a seqlock each, read whole by any
// thread. gptp_line()'s rate is the fitted rate to a realtime::RateOffset's
// step (2^-41, under half a part per trillion); a rate past what that holds
// (976 ppm) is held at its edge and the line claims no bound.
//
// Thread safety: one writer (the thread that calls update(),
// update_from_anchor() and refresh_offset()). The four fields of the rated
// line (offset, rate_offset, prev_app, prev_gptp) are published together
// through `rated_buffer_`, a triple buffer with ONE consumer: to_gptp_rated()
// and from_gptp_rated() may be called from one reader thread only. A reader
// that needs only the unrated offset (to_gptp() / from_gptp()) reads
// `offset_ns_` with a single atomic load and may be any thread; so may
// quality() and offset_quality(). Publishing the four together guards against a rated reader
// pairing an OLD offset with a NEW anchor across a phase jump, an error of
// the whole step,
// 100 ms+ for a real servo step.
//

#include "statusbar/itc/itc_atomic_triple_buffer.hpp"
#include "statusbar/itc/itc_seqlock_value.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_clock_line.hpp"
#include "statusbar/safe_arith/safe_arith.hpp"
#include "statusbar/sg14/inplace_function.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>

namespace statusbar::gptp {

struct GptpTimeBridge
{
    /// Function returning the current gPTP master time in nanoseconds.
    /// For the SoftClock path:
    ///   [&sc]() { return sc.get_ptp_time_ns(clock_realtime_ns()); }
    /// For the PHC path:
    ///   ops.get_local_time_ns  (the PHC IS the gPTP clock)
    statusbar::sg14::inplace_function<int64_t(), 64> get_gptp_time_ns;

    /// Function returning the application-side clock in ns. That clock is
    /// CLOCK_MONOTONIC_RAW and nothing else: the one reference every timer,
    /// stamp and deadline in the application uses, and the clock the
    /// bridge's typed conversions and its quality name.
    ///   []() { return realtime::read_monotonic_raw_ns(); }
    statusbar::sg14::inplace_function<int64_t(), 64> get_app_time_ns;

    /// How fast the line may go wrong while no Sync arrives, in parts per
    /// billion, unless the anchors themselves showed the rate moving more:
    /// the deployment's oscillator and temperature figure.
    uint32_t holdover_drift_ppb{realtime::DEFAULT_HOLDOVER_DRIFT_PPB};

    /// An error of the link to the master that no anchor shows, in
    /// nanoseconds, added to the bound at every anchor: what lies between
    /// the master's time and a receive stamp that the bridge cannot measure
    /// (PHY latency asymmetry, the granularity of the timestamps, a path
    /// delay taken as symmetric). The figure of this machine's hardware and
    /// its link; 0 claims there is none, and a negative value is taken as 0.
    int64_t fixed_error_ns{0};

    /// Where the domain's time comes from, as its grandmaster announces it.
    /// The owner sets it from the Announce; until then, a PTP grandmaster.
    realtime::TimeSource time_source{realtime::TimeSource::ptp};

    using RawTimePoint = realtime::MonotonicRawClock::time_point;
    using GptpTimePoint = realtime::GptpClock0::time_point;
    /// A line from CLOCK_MONOTONIC_RAW to gPTP master time, as the bridge
    /// publishes its two.
    using Line = realtime::RawClockToClock<realtime::GptpClock0, realtime::RateOffset>;

    /// Refresh the cached offset and rate. Call this from the event loop
    /// after each servo pass (every sync interval), or at least once
    /// per second. The first update() seeds the previous-sample
    /// storage; rate_offset_ppt() returns 0 until the second update()
    /// arrives.
    void update() noexcept
    {
        if ((!get_gptp_time_ns) || (!get_app_time_ns)) {
            return;
        }
        // Read both clocks as close together as possible. The order
        // (app first, gptp second) minimizes the systematic bias: any
        // delay between the two reads is attributed to the offset,
        // which is corrected on the next update().
        int64_t const app = get_app_time_ns();
        int64_t const gptp = get_gptp_time_ns();
        publish_anchor(app, gptp, rate_between_reads(app, gptp));
        publish_lines();
    }

    /// Refresh the cached anchor + rate from one Sync+FollowUp pairing,
    /// TOLD both sides of the pair: @p sync_rx_raw is the CLOCK_MONOTONIC_RAW
    /// instant of the Sync's arrival (read once by the receive path, as
    /// early as user space can, and carried with the Sync until its
    /// FollowUp pairs it); @p tx_master is the grandmaster TAI time
    /// the FollowUp carried for that Sync (correctionField and
    /// rate-corrected link delay applied, i.e. master TAI at arrival).
    /// The bridge reads no clock here. Reading the app clock at this
    /// call instead would pair the master time of the Sync with the app
    /// time of the FollowUp's processing, a bias of the whole
    /// Sync-to-FollowUp gap.
    ///
    /// Preferred over `update()` once sync runs: the master anchor is
    /// the wire pair, not `get_gptp_time_ns()` sampled afterwards.
    ///
    /// The rate the rated conversions extrapolate with is the master
    /// clock's rate against THIS app clock, and the anchors are the only
    /// measurement of that pair: it is fitted over the anchors of the
    /// last ANCHOR_WINDOW pairings (16 s of Syncs at 8/s), oldest to
    /// newest. The servo's rate ratio is master against the PHC it
    /// disciplines, a different pair; once the servo has locked that
    /// ratio is 1.0 while the undisciplined app clock still runs its
    /// crystal's ppm off master, and extrapolating with it sawtooths by
    /// ppm x Sync interval every anchor. The long baseline is what keeps
    /// the user-space jitter of the app stamp (tens of us) out of the
    /// rate: it is divided by seconds, not by one Sync interval. Until
    /// the baseline is MIN_RATE_BASELINE_NS long the last rate stands
    /// (0 from construction). A skew past the step threshold, or a
    /// master time that went backwards, is a master step: the window
    /// restarts at this anchor and the rate is held.
    void update_from_anchor(RawTimePoint const sync_rx_raw, GptpTimePoint const tx_master) noexcept
    {
        anchor_at(realtime::MonotonicRawClock::to_ns(sync_rx_raw), realtime::GptpClock0::to_ns(tx_master));
    }

    /// update_from_anchor() in the bare nanoseconds the line is kept in.
    void anchor_at(int64_t sync_rx_app_ns, int64_t tx_master_ns) noexcept
    {
        int64_t ppt = rate_offset_ppt_.load(std::memory_order_relaxed);
        Misses misses{};
        if (anchor_count_ > 0) {
            Anchor const& oldest = anchors_[(anchor_head_ + ANCHOR_WINDOW - anchor_count_) % ANCHOR_WINDOW];
            int64_t const app_delta = sync_rx_app_ns - oldest.app_ns;
            int64_t const skew_ns = (tx_master_ns - oldest.gptp_ns) - app_delta;
            bool const looks_like_step = (app_delta <= 0) || (skew_ns < -STEP_THRESHOLD_NS) || (skew_ns > STEP_THRESHOLD_NS);
            if (looks_like_step) {
                begin_new_timeline();
            } else {
                misses = misses_against_lines(sync_rx_app_ns, tx_master_ns);
                ppt = fitted_rate(skew_ns, app_delta, ppt);
            }
        }
        remember_anchor(
            {.app_ns = sync_rx_app_ns,
             .gptp_ns = tx_master_ns,
             .ppt = ppt,
             .miss_ns = misses.rated_ns,
             .offset_miss_ns = misses.offset_ns});
        publish_anchor(sync_rx_app_ns, tx_master_ns, ppt);
        publish_quality(sync_rx_app_ns);
    }

    /// The owner's word that the timeline has changed (a new grandmaster):
    /// the epoch changes, the anchor window restarts and no bound is
    /// claimed until the rate has been fitted to Syncs of the new timeline
    /// and they have been compared with the line. The conversions go on
    /// with the rate they had, as they do for a step the anchors show.
    void restart_timeline() noexcept
    {
        begin_new_timeline();
        publish_quality(prev_app_ns_.load(std::memory_order_relaxed));
    }

    /// How well the bridge's rated line is known (see the note at the top).
    /// Any thread. Unbounded until the rate has been fitted over its
    /// baseline on this timeline and an anchor has been compared with the
    /// line.
    [[nodiscard]] auto quality() const noexcept -> realtime::ClockQuality { return quality_.load(); }

    /// How well the offset-only line (to_gptp / from_gptp) is known. Any
    /// thread. Its bound is the furthest any recent anchor landed from the
    /// offset the anchor before it had left, and it grows after the last
    /// anchor at the rated line's drift bound plus the whole rate offset,
    /// because this line does not follow the rate. Bounded when quality() is.
    [[nodiscard]] auto offset_quality() const noexcept -> realtime::ClockQuality { return offset_quality_.load(); }

    /// Refresh only the cached offset, NOT the rate or anchor
    /// timestamps. Useful when you want a current offset reading
    /// without disturbing the rate measurement — e.g. at program
    /// exit time, where calling full update() would compute a noisy
    /// rate from an arbitrary (possibly very small) interval since
    /// the last sync-driven update.
    void refresh_offset() noexcept
    {
        if ((!get_gptp_time_ns) || (!get_app_time_ns)) {
            return;
        }
        int64_t const app = get_app_time_ns();
        int64_t const gptp = get_gptp_time_ns();
        // Publish the rated fields with the offset write so a concurrent
        // rated reader sees a consistent (NEW offset, OLD prev_a/g,
        // OLD ppt) snapshot rather than risking a torn pair. The
        // resulting snapshot is intentionally NOT internally
        // consistent (offset is anchored to "now" while prev_a/g are
        // anchored to the last full update), but that's by design:
        // refresh_offset exists specifically to give callers a current
        // offset while preserving the rate-fit anchor. Rated readers
        // get the previous fit's parameters until the next update().
        // refresh_offset intentionally updates only the offset while
        // preserving the existing rate fit's anchor (prev_a/g, ppt).
        // Load the current snapshot, modify the offset, republish.
        rated_buffer_.publish(RatedSnapshot{
            .offset_ns = gptp - app,
            .ppt = rate_offset_ppt_.load(std::memory_order_relaxed),
            .prev_gptp_ns = prev_gptp_ns_.load(std::memory_order_relaxed),
            .prev_app_ns = prev_app_ns_.load(std::memory_order_relaxed),
        });
        offset_ns_.store(gptp - app, std::memory_order_relaxed);
        offset_line_.store(line_through(app, gptp, realtime::RateOffset{}, offset_quality_.load()));
    }

    /// The rated line (to_gptp_rated / from_gptp_rated) as a value with its
    /// quality, quality(), inside; published by the writer at each anchor,
    /// update() and restart_timeline(), and read whole by any thread. It
    /// passes through the last anchor at the fitted rate, to a RateOffset's
    /// step. A rate past what a RateOffset holds is held at its edge, and the
    /// line then claims no bound. refresh_offset() leaves it as it stood.
    /// Identity, at epoch 0 and with no bound, until the first anchor or
    /// update().
    [[nodiscard]] auto gptp_line() const noexcept -> realtime::PublishedLine<Line> const& { return gptp_line_; }

    /// The offset-only line (to_gptp / from_gptp) as a value: through the
    /// same anchor at rate one, with offset_quality() inside. Published with
    /// gptp_line(); refresh_offset() also moves it, to the pair it reads.
    [[nodiscard]] auto gptp_offset_line() const noexcept -> realtime::PublishedLine<Line> const& { return offset_line_; }

    /// Convert a CLOCK_MONOTONIC_RAW instant to gPTP master time using
    /// only the cached offset (no rate compensation). Drift between
    /// updates is at most rate × interval-since-last-update.
    [[nodiscard]] auto to_gptp(RawTimePoint const raw) const noexcept -> GptpTimePoint
    {
        return GptpTimePoint{raw.time_since_epoch() + realtime::Nanoseconds{offset_ns_.load(std::memory_order_relaxed)}};
    }

    /// Convert a gPTP master instant to CLOCK_MONOTONIC_RAW using only the
    /// cached offset (no rate compensation).
    [[nodiscard]] auto from_gptp(GptpTimePoint const gptp) const noexcept -> RawTimePoint
    {
        return RawTimePoint{gptp.time_since_epoch() - realtime::Nanoseconds{offset_ns_.load(std::memory_order_relaxed)}};
    }

    /// Convert RAW→gptp using the cached rate offset to extrapolate
    /// from the most recent update's anchor point. Accurate to a few
    /// ns at any time within ~1 second of the last update for typical
    /// drift rates.
    ///
    /// Math:
    ///   app_delta_from_anchor = app_ns - prev_app_ns
    ///   correction_ns = app_delta * rate_offset_ppt / 10¹²
    ///   gptp = app_ns + offset + correction_ns
    ///
    /// The correction multiply uses double — overflow-safe for any
    /// realistic anchor age, and double precision is plenty because
    /// the correction value itself is small (µs–ms range, far from
    /// the value-near-1.0 wart that motivated int64 ppt STORAGE). Only
    /// the delta from the anchor goes through it, never the instant.
    [[nodiscard]] auto to_gptp_rated(RawTimePoint const raw) const noexcept -> GptpTimePoint
    {
        auto const snap = rated_buffer_.consume();
        int64_t const app_ns = realtime::MonotonicRawClock::to_ns(raw);
        double const correction_d = static_cast<double>(app_ns - snap.prev_app_ns) * (static_cast<double>(snap.ppt) * 1e-12);
        return realtime::GptpClock0::from_ns(app_ns + snap.offset_ns + static_cast<int64_t>(correction_d));
    }

    /// Convert gptp→RAW using the cached rate offset. Linear
    /// approximation of the inverse rate; error ≤ 1 ns for ±1000 ppm
    /// drift over ≤ 1 s.
    ///
    /// Math (linear-approx inverse):
    ///   gptp_delta_from_anchor = gptp_ns - prev_gptp_ns
    ///   correction_ns = gptp_delta * rate_offset_ppt / 10¹²
    ///   app = gptp_ns - offset - correction_ns
    [[nodiscard]] auto from_gptp_rated(GptpTimePoint const gptp) const noexcept -> RawTimePoint
    {
        auto const snap = rated_buffer_.consume();
        int64_t const gptp_ns = realtime::GptpClock0::to_ns(gptp);
        double const correction_d = static_cast<double>(gptp_ns - snap.prev_gptp_ns) * (static_cast<double>(snap.ppt) * 1e-12);
        return realtime::MonotonicRawClock::from_ns(gptp_ns - snap.offset_ns - static_cast<int64_t>(correction_d));
    }

    /// Get the current gPTP time (reads the gPTP source directly).
    [[nodiscard]] auto gptp_now() const noexcept -> GptpTimePoint
    {
        return realtime::GptpClock0::from_ns(get_gptp_time_ns ? get_gptp_time_ns() : 0);
    }

    /// Get the current CLOCK_MONOTONIC_RAW time through the bridge's hook.
    [[nodiscard]] auto raw_now() const noexcept -> RawTimePoint
    {
        return realtime::MonotonicRawClock::from_ns(get_app_time_ns ? get_app_time_ns() : 0);
    }

    /// Current cached offset (gptp - app) in ns.
    [[nodiscard]] auto offset() const noexcept -> int64_t { return offset_ns_.load(std::memory_order_relaxed); }

    /// Current rate offset in picoseconds per second.
    /// rate_offset_ppt = (rate_ratio − 1) × 10¹².
    /// Returns 0 (perfect 1.0 ratio) if fewer than two updates have
    /// been taken.
    [[nodiscard]] auto rate_offset_ppt() const noexcept -> int64_t { return rate_offset_ppt_.load(std::memory_order_relaxed); }

    /// Last anchor point's RAW timestamp, as a bare count: the Sync arrival
    /// told to update_from_anchor(), or the read update() made. Used by
    /// to_gptp_rated / from_gptp_rated and exposed for diagnostics.
    [[nodiscard]] auto last_anchor_app_ns() const noexcept -> int64_t { return prev_app_ns_.load(std::memory_order_relaxed); }

    /// Last anchor point's gPTP timestamp.
    [[nodiscard]] auto last_anchor_gptp_ns() const noexcept -> int64_t { return prev_gptp_ns_.load(std::memory_order_relaxed); }

    /// Anchors the rate is fitted over: 16 s of Syncs at the 8/s gPTP rate.
    static constexpr size_t ANCHOR_WINDOW = 128;
    /// The shortest baseline the rate is fitted over; below it the last
    /// rate stands. 20 us of app-stamp jitter over 1 s is 20 ppm of rate
    /// noise at the start, 1.25 ppm once the window is full.
    static constexpr int64_t MIN_RATE_BASELINE_NS = 1'000'000'000;
    /// A skew of this much against the window's oldest anchor is a master
    /// step, not drift (1000 ppm over the whole window is 16 ms).
    static constexpr int64_t STEP_THRESHOLD_NS = 100'000'000;

    /// Total publishes that overwrote a still-unconsumed prior publish
    /// in the rated buffer. Diagnostic — non-zero is expected on
    /// healthy systems because the sampler publishes faster than the
    /// RT-timer consumer reads.
    [[nodiscard]] auto rated_buffer_overruns() const noexcept -> uint64_t { return rated_buffer_.overruns(); }

    /// One consistent snapshot of the rated-conversion state.
    /// Published atomically by update / update_from_anchor /
    /// refresh_offset via rated_buffer_; consumed by the rated
    /// readers (to_gptp_rated / from_gptp_rated).
    struct RatedSnapshot
    {
        int64_t offset_ns;
        int64_t ppt;
        int64_t prev_gptp_ns;
        int64_t prev_app_ns;
    };

  private:
    /// One Sync+FollowUp pairing as told to update_from_anchor, with the
    /// rate that was in force once it was taken in and how far each line
    /// had been from it.
    struct Anchor
    {
        int64_t app_ns;
        int64_t gptp_ns;
        int64_t ppt;
        int64_t miss_ns;         ///< the rated line's
        int64_t offset_miss_ns;  ///< the offset-only line's
    };

    /// How far each line as it stands is from a new anchor.
    struct Misses
    {
        int64_t rated_ns{0};
        int64_t offset_ns{0};
    };

    /// Append an anchor to the window, dropping the oldest when full.
    void remember_anchor(Anchor const& anchor) noexcept
    {
        anchors_[anchor_head_] = anchor;
        anchor_head_ = (anchor_head_ + 1) % ANCHOR_WINDOW;
        if (anchor_count_ < ANCHOR_WINDOW) {
            ++anchor_count_;
        }
    }

    /// The rate for the window ending at this anchor: fitted once the
    /// baseline is long enough, else @p held. The first fit also gives its
    /// rate to the anchors taken in before there was one, so that they do
    /// not read as a rate that moved.
    [[nodiscard]] auto fitted_rate(int64_t const skew_ns, int64_t const app_delta, int64_t const held) noexcept -> int64_t
    {
        if (app_delta < MIN_RATE_BASELINE_NS) {
            return held;
        }
        auto const ppt = static_cast<int64_t>((static_cast<double>(skew_ns) * 1e12) / static_cast<double>(app_delta));
        if (!rate_fitted_) {
            rate_fitted_ = true;
            for (auto& anchor : anchors_) {
                anchor.ppt = ppt;
            }
        }
        return ppt;
    }

    /// How far each line as it stands is from a new anchor, before the
    /// anchor is taken in: the one direct measurement of a line's error.
    /// Writer thread; the same arithmetic the readers use.
    [[nodiscard]] auto misses_against_lines(int64_t const app_ns, int64_t const gptp_ns) const noexcept -> Misses
    {
        int64_t const app_delta = app_ns - prev_app_ns_.load(std::memory_order_relaxed);
        double const correction_d =
            static_cast<double>(app_delta) * (static_cast<double>(rate_offset_ppt_.load(std::memory_order_relaxed)) * 1e-12);
        int64_t const by_offset = app_ns + offset_ns_.load(std::memory_order_relaxed);
        int64_t const by_rate = by_offset + static_cast<int64_t>(correction_d);
        return {.rated_ns = distance(by_rate, gptp_ns), .offset_ns = distance(by_offset, gptp_ns)};
    }

    [[nodiscard]] static constexpr auto distance(int64_t const a, int64_t const b) noexcept -> int64_t
    {
        return a > b ? a - b : b - a;
    }

    /// A step, or the owner's word: what the anchors said of the old
    /// timeline says nothing of the new one, its rate included. The
    /// conversions go on with the rate they had; no bound is claimed
    /// until one has been fitted to the new timeline's own anchors.
    void begin_new_timeline() noexcept
    {
        anchor_count_ = 0;
        rate_fitted_ = false;
        ++epoch_;
    }

    /// The furthest any anchor of the window landed from a line.
    /// @param miss Which line: &Anchor::miss_ns or &Anchor::offset_miss_ns
    [[nodiscard]] auto worst_miss_ns(int64_t Anchor::* const miss) const noexcept -> int64_t
    {
        int64_t worst = 0;
        for (size_t i = 0; i < anchor_count_; ++i) {
            worst = std::max(worst, anchors_[(anchor_head_ + ANCHOR_WINDOW - 1 - i) % ANCHOR_WINDOW].*miss);
        }
        return worst;
    }

    /// How far the fitted rate moved across the window, in parts per
    /// billion rounded up: the rate now held may be that far from the next.
    [[nodiscard]] auto rate_spread_ppb() const noexcept -> uint32_t
    {
        int64_t lowest = rate_offset_ppt_.load(std::memory_order_relaxed);
        int64_t highest = lowest;
        for (size_t i = 0; i < anchor_count_; ++i) {
            int64_t const ppt = anchors_[(anchor_head_ + ANCHOR_WINDOW - 1 - i) % ANCHOR_WINDOW].ppt;
            lowest = std::min(lowest, ppt);
            highest = std::max(highest, ppt);
        }
        int64_t const spread_ppb = ((highest - lowest) + 999) / 1000;
        return spread_ppb > int64_t{UINT32_MAX} ? UINT32_MAX : static_cast<uint32_t>(spread_ppb);
    }

    /// Publish how well each line is known as of the anchor at
    /// @p anchor_app_ns. No bound is claimed before the rate has been
    /// fitted on this timeline, or before a second anchor of it has been
    /// compared with the lines.
    void publish_quality(int64_t const anchor_app_ns) noexcept
    {
        realtime::ClockQuality const unknown{.epoch = epoch_, .time_source = time_source};
        bool const known = rate_fitted_ && (anchor_count_ >= 2);
        realtime::ClockQuality const rated = known ? rated_quality(anchor_app_ns) : unknown;
        quality_.store(rated);
        offset_quality_.store(known ? offset_only(rated) : unknown);
        publish_lines();
    }

    /// The rate of update()'s two reads against the last anchor, in ppt; the
    /// rate held when there is no anchor yet or the reads show a step.
    [[nodiscard]] auto rate_between_reads(int64_t const app, int64_t const gptp) const noexcept -> int64_t
    {
        int64_t const held = rate_offset_ppt_.load(std::memory_order_relaxed);
        if (!have_previous_) {
            return held;
        }
        int64_t const app_delta = app - prev_app_ns_.load(std::memory_order_relaxed);
        int64_t const skew_ns = (gptp - prev_gptp_ns_.load(std::memory_order_relaxed)) - app_delta;
        // Detect a clock step on the gPTP side. Real natural drift is at most
        // a few ms over an update interval (1000 ppm x 1 s = 1 ms); a skew of
        // 100+ ms in a single update means the gPTP clock was stepped (e.g. by
        // the servo's phase_jump path). The rate is held so that it does not
        // spike: the oscillator's drift did not change. Mirrors
        // gptp_servo.cpp's suppress_for_negative_time_jump pattern. Otherwise
        // skew_ns is small by construction, and the ratio
        // (skew x 1e12 / app_delta) in double keeps all its significant
        // digits, far from 1.0.
        bool const looks_like_step = (app_delta <= 0) || (skew_ns < -STEP_THRESHOLD_NS) || (skew_ns > STEP_THRESHOLD_NS);
        return looks_like_step ? held
                               : static_cast<int64_t>((static_cast<double>(skew_ns) * 1e12) / static_cast<double>(app_delta));
    }

    /// A rate in ppt as a RateOffset, to the nearest step; whether it was
    /// held at the form's edge, and is then not the rate that was fitted.
    struct HeldRate
    {
        realtime::RateOffset rate{};
        bool held_at_edge{false};
    };

    /// A ppt is 10^-12 of rate, 2^-12 x 5^-12; a RateOffset step is 2^-41.
    static constexpr int64_t FIVE_TO_THE_12 = 244'140'625;
    /// Past what a RateOffset holds, and short of where ppt x 2^29 overflows.
    static constexpr int64_t EDGE_PPT = 1'000'000'000;

    [[nodiscard]] static auto rate_offset_of_ppt(int64_t const ppt) noexcept -> HeldRate
    {
        // ppt x 2^41 / 10^12 = ppt x 2^29 / 5^12 steps, rounded half away from zero.
        int64_t const shifted = std::clamp(ppt, -EDGE_PPT, EDGE_PPT) * (int64_t{1} << 29);
        int64_t const steps = (shifted + ((shifted < 0) ? -(FIVE_TO_THE_12 / 2) : (FIVE_TO_THE_12 / 2))) / FIVE_TO_THE_12;
        int64_t const held =
            std::clamp(steps, int64_t{realtime::RateOffset::MIN_SCALED}, int64_t{realtime::RateOffset::MAX_SCALED});
        std::optional<realtime::RateOffset> const rate = realtime::RateOffset::from_scaled(static_cast<int32_t>(held));
        return {.rate = rate.value_or(realtime::RateOffset{}), .held_at_edge = (held != steps) || (!rate.has_value())};
    }

    /// The line through (@p app_ns, @p gptp_ns) at @p rate with @p quality.
    [[nodiscard]] static auto line_through(
        int64_t const app_ns,
        int64_t const gptp_ns,
        realtime::RateOffset const rate,
        realtime::ClockQuality const& quality) noexcept -> Line
    {
        return {
            .raw_anchor = realtime::MonotonicRawClock::from_ns(app_ns),
            .other_anchor = realtime::GptpClock0::from_ns(gptp_ns),
            .rate = rate,
            .quality = quality};
    }

    /// Publish both lines through the last anchor, each with its quality as
    /// it now stands.
    void publish_lines() noexcept
    {
        int64_t const app = prev_app_ns_.load(std::memory_order_relaxed);
        int64_t const gptp = prev_gptp_ns_.load(std::memory_order_relaxed);
        HeldRate const rate = rate_offset_of_ppt(rate_offset_ppt_.load(std::memory_order_relaxed));
        gptp_line_.store(line_through(app, gptp, rate.rate, rated_line_quality(rate.held_at_edge)));
        offset_line_.store(line_through(app, gptp, realtime::RateOffset{}, offset_quality_.load()));
    }

    /// quality() for gptp_line(): as it stands, with no bound when the
    /// line's rate was @p held at a RateOffset's edge.
    [[nodiscard]] auto rated_line_quality(bool const held) const noexcept -> realtime::ClockQuality
    {
        realtime::ClockQuality quality = quality_.load();
        if (held) {
            quality.bound_at_sync = realtime::UNBOUNDED_ACCURACY;
        }
        return quality;
    }

    /// The configured fixed error, never negative.
    [[nodiscard]] auto fixed_error() const noexcept -> int64_t { return fixed_error_ns > 0 ? fixed_error_ns : 0; }

    /// The bound a worst miss of @p miss_ns and the fixed error make together; no bound when 64
    /// bits do not hold their sum.
    [[nodiscard]] auto bound_of(int64_t const miss_ns) const noexcept -> realtime::Nanoseconds
    {
        return can_add(miss_ns, fixed_error()) ? realtime::Nanoseconds{miss_ns + fixed_error()} : realtime::UNBOUNDED_ACCURACY;
    }

    /// The rated line's quality as of the anchor at @p anchor_app_ns.
    [[nodiscard]] auto rated_quality(int64_t const anchor_app_ns) const noexcept -> realtime::ClockQuality
    {
        return {
            .synced_at = realtime::MonotonicRawClock::from_ns(anchor_app_ns),
            .bound_at_sync = bound_of(worst_miss_ns(&Anchor::miss_ns)),
            .epoch = epoch_,
            .drift_bound_ppb = std::max(holdover_drift_ppb, rate_spread_ppb()),
            .time_source = time_source};
    }

    /// The offset-only line's quality, from the rated line's: its own
    /// misses, and a drift bound with the whole rate offset added, since
    /// this line runs at rate one whatever the master's rate is.
    [[nodiscard]] auto offset_only(realtime::ClockQuality const& rated) const noexcept -> realtime::ClockQuality
    {
        int64_t const ppt = rate_offset_ppt_.load(std::memory_order_relaxed);
        int64_t const drift_ppb = int64_t{rated.drift_bound_ppb} + (((ppt < 0 ? -ppt : ppt) + 999) / 1000);
        realtime::ClockQuality quality = rated;
        quality.bound_at_sync = bound_of(worst_miss_ns(&Anchor::offset_miss_ns));
        quality.drift_bound_ppb = drift_ppb > int64_t{UINT32_MAX} ? UINT32_MAX : static_cast<uint32_t>(drift_ppb);
        return quality;
    }

    /// Publish one (app, gptp) anchor and rate as the four-field rated
    /// snapshot, atomically via the triple buffer: a phase jump would
    /// otherwise make a torn read catastrophic (NEW offset bumped by the
    /// step while OLD prev_app remains puts a reader off by exactly the
    /// step). Then mirror the fields for the solo-atomic readers.
    void publish_anchor(int64_t const app, int64_t const gptp, int64_t const ppt) noexcept
    {
        rated_buffer_.publish(RatedSnapshot{
            .offset_ns = gptp - app,
            .ppt = ppt,
            .prev_gptp_ns = gptp,
            .prev_app_ns = app,
        });
        offset_ns_.store(gptp - app, std::memory_order_relaxed);
        rate_offset_ppt_.store(ppt, std::memory_order_relaxed);
        prev_gptp_ns_.store(gptp, std::memory_order_relaxed);
        prev_app_ns_.store(app, std::memory_order_relaxed);
        have_previous_ = true;
    }

    // Solo atomic mirrors of the rated snapshot's fields. Kept so
    // unrated readers (to_gptp / from_gptp on offset_ns_) and the
    // diagnostic accessors (offset, rate_offset_ppt, last_anchor_*)
    // remain multi-reader safe via single atomic loads. The
    // multi-field rated readers go through rated_buffer_ instead.
    std::atomic<int64_t> offset_ns_{0};
    std::atomic<int64_t> rate_offset_ppt_{0};
    std::atomic<int64_t> prev_gptp_ns_{0};
    std::atomic<int64_t> prev_app_ns_{0};
    // Triple-buffered rated snapshot. Single writer (update /
    // update_from_anchor / refresh_offset, all called from the
    // event-loop thread); single consumer (the RT timer thread).
    // Replaces the previous rated_seq_ seqlock.
    mutable statusbar::itc::AtomicTripleBuffer<RatedSnapshot> rated_buffer_{};
    // The anchor window update_from_anchor fits the rate over (writer thread only).
    std::array<Anchor, ANCHOR_WINDOW> anchors_{};
    size_t anchor_head_{0};
    size_t anchor_count_{0};
    bool have_previous_{false};
    // Quality (writer thread builds it, any thread reads it through the seqlock).
    bool rate_fitted_{false};
    uint64_t epoch_{0};
    statusbar::itc::SeqlockValue<realtime::ClockQuality> quality_{realtime::ClockQuality{}};
    statusbar::itc::SeqlockValue<realtime::ClockQuality> offset_quality_{realtime::ClockQuality{}};
    // The two lines as values (writer thread publishes, any thread reads).
    realtime::PublishedLine<Line> gptp_line_{Line{}};
    realtime::PublishedLine<Line> offset_line_{Line{}};
};

}  // namespace statusbar::gptp
