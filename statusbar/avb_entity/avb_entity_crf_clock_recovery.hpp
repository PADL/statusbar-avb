#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_crf_clock_recovery.hpp
/// @brief CrfClockRecovery — remote media-clock rate/phase from received CRF
/// timestamps (Entity Construction Kit phase 3).
///
/// A CRF talker's timestamps are its media clock's event times in the shared
/// gPTP domain: two of them are a whole number of the clock's events apart,
/// and how many is known from the clock's nominal rate, since a clock is
/// parts per million off it and never half an event in the tens of
/// milliseconds between two timestamps. So the recovery counts the events as
/// the timestamps come, and the gPTP time the timestamps span against the
/// nominal time of the events counted drifts at exactly the remote clock's
/// rate error. A KalmanRatioTracker fed with that pair recovers r = gPTP
/// nanoseconds per nominal nanosecond of the remote clock, precisely the
/// per-tick rate MediaClockGenerator::advance takes to slave the local media
/// clock (the same mechanism the GPS tracker uses in AvbEntityAudioIO).
///
/// The local receive time of a PDU says nothing of the rate: a talker sends
/// its PDUs at the pace of its own clock, so a timestamp and the time it is
/// received at move together whatever that pace is. It says how old a
/// timestamp is, and the gap between the two is the talker's presentation
/// lead (filtered_offset_ns).
///
/// The rate alone makes the local media clock run as fast as the remote one
/// and leaves its events wherever they began. Milan v1.3 has a Media Clock
/// Reference serve other devices "to synchronize frequency and phase of
/// their internal Media Clock to this source" (7.6.1), so the events have to
/// coincide as well. Each CRF timestamp is the gPTP time of one event of the
/// remote clock, exact however late the PDU was read: the estimate carries
/// the last one, and CrfPhaseFollower trims the rate until the local clock's
/// timestamps fall on the remote clock's events (follows the phase).
///
/// Threading: on_crf_timestamp() runs on the reactor/RX thread (wire it as a
/// ListenerStreams StreamClockFn via make_clock_consumer()); estimate() is wait-free
/// and safe from the SCHED_FIFO media thread (AtomicTripleBuffer publish/
/// consume, single-writer single-reader).
///
/// One PHC per NIC belongs to gPTP: the recovered clock lives as a software
/// rate on top of it, never as a second hardware discipline.
///
/// An audio stream's timestamps recover its talker's media clock the same way:
/// an AM824 timestamp is the gPTP time of one sample, and the data block count
/// says which, so on_counted_timestamp() takes the samples between two
/// timestamps as counted rather than judging them from the time between.

#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_timeline_move.hpp"
#include "statusbar/itc/itc_atomic_triple_buffer.hpp"
#include "statusbar/ptpclient/ptpclient_freq_ratio.hpp"
#include "statusbar/ptpclient/ptpclient_media_clock.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_scaled_rate.hpp"

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <optional>

namespace statusbar::avb_entity {

/// The recovered remote clock, as visible to the media thread.
struct CrfClockEstimate
{
    double r{1.0};                  ///< gPTP nanoseconds per nominal nanosecond of the remote media clock
    int64_t filtered_offset_ns{0};  ///< smoothed (crf_ts − rx_gptp): the talker's presentation lead
    double freq_uncertainty_ppb{0.0};
    bool locked{false};  ///< enough samples and the filter reports valid
    uint64_t samples{0};
    /// The last CRF timestamp received: the gPTP time of one event of the remote media clock.
    uint64_t anchor_timestamp_ns{0};
    /// The local gPTP time it was received at: how old the anchor is.
    int64_t anchor_rx_gptp_ns{0};

    /// r, in the form MediaClockGenerator::advance() takes, to the nearest step (0.058 ppb); unset while
    /// the estimate is not locked, or for a rate that form cannot hold (some 11 % off nominal).
    [[nodiscard]] auto rate() const noexcept -> std::optional<realtime::WideRateOffset>
    {
        return locked ? realtime::rate_from_ratio<34>(r) : std::nullopt;
    }
    /// The gPTP time of the remote clock's event the last timestamp was of; meaningless with no samples.
    [[nodiscard]] auto anchor() const noexcept -> realtime::GptpClock0::time_point
    {
        return realtime::GptpClock0::from_ns(static_cast<int64_t>(anchor_timestamp_ns));
    }
    /// The gPTP time the anchor was received at.
    [[nodiscard]] auto anchor_received() const noexcept -> realtime::GptpClock0::time_point
    {
        return realtime::GptpClock0::from_ns(anchor_rx_gptp_ns);
    }
    /// How far ahead of their receipt the timestamps are, smoothed: the talker's presentation lead.
    [[nodiscard]] auto lead() const noexcept -> realtime::Nanoseconds { return realtime::Nanoseconds{filtered_offset_ns}; }
};

/// How far an event of the local media clock at @p media_timestamp_ns stands from the nearest
/// event of the remote clock, whose events are @p period_ns apart with one at
/// @p crf_timestamp_ns: positive when the local event is the later one. Within half a period
/// either way. The two timestamps are milliseconds apart, so their difference is exact in a double.
[[nodiscard]] inline auto crf_phase_error_ns(
    uint64_t const media_timestamp_ns, uint64_t const crf_timestamp_ns, double const period_ns) noexcept -> double
{
    auto const apart_ns = static_cast<double>(static_cast<int64_t>(media_timestamp_ns - crf_timestamp_ns));
    double const periods = apart_ns / period_ns;
    return (periods - std::round(periods)) * period_ns;
}

/// Holds a media clock on the phase of the CRF stream it follows: a proportional and integral
/// trim of the recovered rate, driven by crf_phase_error_ns() of the clock's next timestamp.
/// The integral takes up whatever the recovered rate is off by, so the events settle on the
/// remote clock's and not beside them.
///
/// The trim is bounded (MAX_TRIM), so a clock that begins half a period away closes at a slew a
/// listener following the entity's own streams takes as an ordinary rate change, about a second
/// for half a period at 48 kHz. It does nothing while the estimate is not locked or its last
/// timestamp is older than MAX_ANCHOR_AGE_NS (the CRF stream stopped): the clock then runs on
/// the rate alone, as it did before.
///
/// Media thread only: it reads the generator the media tick advances.
class CrfPhaseFollower
{
  public:
    /// Proportional gain, per nanosecond of error: with INTEGRAL_GAIN a loop of 2 rad/s,
    /// critically damped.
    static constexpr double PROPORTIONAL_GAIN = 4e-9;
    /// Integral gain, per nanosecond of error and second.
    static constexpr double INTEGRAL_GAIN = 4e-9;
    /// The most the rate is trimmed by, as a fraction of it.
    static constexpr double MAX_TRIM = 10e-6;
    /// The most the integral holds: the error of the recovered rate it can take up.
    static constexpr double MAX_INTEGRAL = 5e-6;
    /// A last CRF timestamp older than this is not compared with.
    static constexpr int64_t MAX_ANCHOR_AGE_NS = 100'000'000;
    /// The longest step between two ticks the integral is advanced by.
    static constexpr double MAX_TICK_S = 0.01;

    using Rate = ptpclient::MediaClockGenerator::Rate;
    using TimePoint = realtime::GptpClock0::time_point;

    /// The rate to advance @p media_clock at in the tick at local gPTP time @p tick: @p unlocked itself
    /// while @p est is not locked, else the recovered rate, trimmed toward the remote clock's phase while
    /// the estimate's last timestamp is fresh, to the nearest step. A rate that Rate cannot hold (some
    /// 11 % off nominal, which no recovery locks to) is not followed: @p unlocked then too.
    [[nodiscard]] auto rate(
        CrfClockEstimate const& est,
        Rate const unlocked,
        ptpclient::MediaClockGenerator const& media_clock,
        TimePoint const tick) noexcept -> Rate
    {
        constexpr double STEP = 1.0 / static_cast<double>(int64_t{1} << 34);
        double const unlocked_ratio = 1.0 + (static_cast<double>(unlocked.scaled()) * STEP);  // exact
        double const ratio = rate(est, unlocked_ratio, media_clock, realtime::GptpClock0::to_ns(tick));
        return realtime::rate_from_ratio<34>(ratio).value_or(unlocked);
    }

    /// rate() above with ratios for rates and the time in nanoseconds: @p unlocked_rate while @p est is not locked, else the recovered rate, trimmed toward the
    /// remote clock's phase while the estimate's last timestamp is fresh.
    [[nodiscard]] auto rate(
        CrfClockEstimate const& est,
        double const unlocked_rate,
        ptpclient::MediaClockGenerator const& media_clock,
        int64_t const media_gptp_ns) noexcept -> double
    {
        double const tick_s = take_tick_seconds(media_gptp_ns);
        phase_error_ns_ = est.locked ? compare(est, media_clock, media_gptp_ns) : std::nullopt;
        if (!phase_error_ns_.has_value()) {
            integral_ = 0.0;
            return est.locked ? est.r : unlocked_rate;
        }
        return est.r * (1.0 - trim(*phase_error_ns_, tick_s));
    }

    /// crf_phase_error_ns() at the last rate(); unset while that one compared nothing.
    [[nodiscard]] auto phase_error_ns() const noexcept -> std::optional<double> { return phase_error_ns_; }

  private:
    /// The phase error of @p media_clock's next timestamp against @p est's last CRF timestamp;
    /// nullopt for a clock not yet anchored or a timestamp too old.
    [[nodiscard]] static auto compare(
        CrfClockEstimate const& est, ptpclient::MediaClockGenerator const& media_clock, int64_t const media_gptp_ns) noexcept
        -> std::optional<double>
    {
        if (!media_clock.anchored() || media_gptp_ns - est.anchor_rx_gptp_ns > MAX_ANCHOR_AGE_NS) {
            return std::nullopt;
        }
        // The remote clock's period on the local timeline: the generator's nominal one at the recovered rate.
        double const period_ns = (media_clock.ns_per_sample() / media_clock.ratio()) * est.r;
        int64_t const next_ns = realtime::GptpClock0::to_ns(media_clock.presentation_for(media_clock.samples_emitted()));
        return crf_phase_error_ns(static_cast<uint64_t>(next_ns), est.anchor_timestamp_ns, period_ns);
    }

    /// The seconds since the last tick, none for the first and no more than MAX_TICK_S.
    [[nodiscard]] auto take_tick_seconds(int64_t const media_gptp_ns) noexcept -> double
    {
        int64_t const since_ns = last_tick_ns_.has_value() ? media_gptp_ns - *last_tick_ns_ : 0;
        last_tick_ns_ = media_gptp_ns;
        return std::clamp(static_cast<double>(since_ns) * 1e-9, 0.0, MAX_TICK_S);
    }

    /// The trim for @p error_ns, a later local clock run slower. The integral stands still while
    /// the proportional part alone is at the bound, so a first error of half a period does not
    /// wind it up.
    [[nodiscard]] auto trim(double const error_ns, double const tick_s) noexcept -> double
    {
        double const proportional = PROPORTIONAL_GAIN * error_ns;
        if (std::abs(proportional) < MAX_TRIM) {
            integral_ = std::clamp(integral_ + (INTEGRAL_GAIN * error_ns * tick_s), -MAX_INTEGRAL, MAX_INTEGRAL);
        }
        return std::clamp(proportional + integral_, -MAX_TRIM, MAX_TRIM);
    }

    double integral_{0.0};
    std::optional<int64_t> last_tick_ns_{};
    std::optional<double> phase_error_ns_{};
};

class CrfClockRecovery
{
  public:
    struct Config
    {
        /// Per-sample measurement jitter (sqrt R): what a talker's CRF timestamps
        /// stray from its clock's true events by.
        double meas_noise_ns{500.0};
        double jerk_psd{1e-3};
        /// Estimates are not `locked` until this many CRF timestamps arrived
        /// (a fresh filter's rate rings for the first few samples).
        uint32_t min_samples{16};
        /// The nominal rate of the remote media clock's events, the local media
        /// clock's own: the stream's timestamps are counted in events of it.
        /// set_event_rate() changes it.
        uint32_t event_rate_hz{48'000};
    };

    /// Two timestamps further apart than this, either way, leave the count of events between them
    /// open. When as much time went by between receiving them, the stream stopped and came back,
    /// and the estimate starts afresh. Any other such timestamp is taken for a stray and ignored,
    /// the estimate as it was; three in a row that go on from each other (TimelineMove) are the
    /// stream in another place, after a step of the talker's gPTP time, and the estimate starts
    /// afresh there.
    static constexpr int64_t MAX_STEP_NS = TimelineMove::MAX_STEP_NS;

    /// The shortest step on_counted_timestamp() feeds the filter: an AM824 stream has a timestamp
    /// every SYT_INTERVAL samples (167 us at 96 kHz), and the filter is fed at the pace of a Milan
    /// CRF stream instead. The samples between are still counted, so nothing is lost; a timestamp
    /// that strays by a microsecond is a thousandth as large against 2 ms as against 167 us.
    static constexpr int64_t MIN_COUNTED_STEP_NS = 2'000'000;

    using Estimate = CrfClockEstimate;
    using TimePoint = realtime::GptpClock0::time_point;

    CrfClockRecovery()
        : CrfClockRecovery(Config{})
    {}

    explicit CrfClockRecovery(Config const& config)
        : config_{config}
        , kalman_{ptpclient::KalmanRatioTracker::Config{.meas_noise_ns = config.meas_noise_ns, .jerk_psd = config.jerk_psd}}
        , event_rate_hz_{config.event_rate_hz}
        , rate_in_use_hz_{config.event_rate_hz}
    {}

    /// The nominal rate of the remote clock's events from here on, as after a change of the
    /// entity's sampling rate: the estimate starts afresh on the next timestamp. Any thread.
    void set_event_rate(uint32_t const hz) noexcept { event_rate_hz_.store(hz, std::memory_order_relaxed); }

    /// One received CRF timestamp, the gPTP time @p event of an event of the remote clock, and the
    /// gPTP time @p received its AVTPDU came at. RX thread. A timestamp of the event the last one was of (or of an earlier one) is
    /// counted and adds nothing to the rate. A stray one (MAX_STEP_NS) is as
    /// if it had not come.
    void on_crf_timestamp(TimePoint const event, TimePoint const received)
    {
        on_crf_timestamp(static_cast<uint64_t>(realtime::GptpClock0::to_ns(event)), realtime::GptpClock0::to_ns(received));
    }

    /// on_crf_timestamp() above, both times in nanoseconds.
    void on_crf_timestamp(uint64_t const crf_timestamp_ns, int64_t const rx_gptp_ns)
    {
        if (!has_place(crf_timestamp_ns, std::nullopt, rx_gptp_ns)) {
            return;
        }
        ++samples_;
        count_events(crf_timestamp_ns);
        smooth_lead(static_cast<int64_t>(crf_timestamp_ns) - rx_gptp_ns);
        publish(crf_timestamp_ns, rx_gptp_ns);
    }

    /// One timestamp of a stream that counts its own events: the gPTP time @p event of event
    /// @p event_index, a free-running count that wraps at 2^32 (an AM824 stream's samples, by its
    /// data block count), received at @p received. The events since the last timestamp are the
    /// difference of the two counts, so no jitter in the timestamps can miscount them. A count
    /// that disagrees with the time between the two is taken as a timestamp too far away is: one
    /// is a stray, three in a row that agree with each other are the talker's count begun again,
    /// and the estimate starts afresh. A timestamp of the event the last one was of, or of an
    /// earlier time, is counted and adds nothing to the rate. RX thread.
    void on_counted_timestamp(TimePoint const event, uint32_t const event_index, TimePoint const received)
    {
        on_counted_timestamp(
            static_cast<uint64_t>(realtime::GptpClock0::to_ns(event)), event_index, realtime::GptpClock0::to_ns(received));
    }

    /// on_counted_timestamp() above, both times in nanoseconds.
    void on_counted_timestamp(uint64_t const timestamp_ns, uint32_t const event_index, int64_t const rx_gptp_ns)
    {
        if (!has_place(timestamp_ns, event_index, rx_gptp_ns)) {
            return;
        }
        ++samples_;
        take_counted(timestamp_ns, event_index);
        smooth_lead(static_cast<int64_t>(timestamp_ns) - rx_gptp_ns);
        publish(timestamp_ns, rx_gptp_ns);
    }

    /// This recovery as the ListenerStreams clock timestamp consumer of a CRF input, starting afresh on
    /// its first timestamp, on each toggle of mr (IEEE 1722-2016 Clause 10.4.3) and on a new source
    /// generation:
    ///   listener.set_clock_timestamps(crf_input_index, recovery.make_clock_consumer());
    /// The recovery must outlive the listener.
    [[nodiscard]] auto make_clock_consumer() noexcept -> StreamClockFn
    {
        return [this, last_source = uint32_t{0}, last_mr = false](StreamClockTimestamp const& told) mutable {
            follow_source(told.source, told.mr, last_source, last_mr);
            on_crf_timestamp(told.event, told.received);
        };
    }

    /// make_clock_consumer() for an AM824 input, whose timestamps come with their samples' count.
    [[nodiscard]] auto make_counted_clock_consumer() noexcept -> StreamClockFn
    {
        return [this, last_source = uint32_t{0}, last_mr = false](StreamClockTimestamp const& told) mutable {
            follow_source(told.source, told.mr, last_source, last_mr);
            on_counted_timestamp(told.event, told.index, told.received);
        };
    }

    /// This recovery as a ListenerStreams media timestamp consumer of an AM824 input, starting
    /// afresh on its first timestamp, on each toggle of mr and on a new source generation, as
    /// make_consumer() does for a CRF input:
    ///   listener.set_media_timestamps(am824_input_index, recovery.make_counted_consumer());
    /// The recovery must outlive the listener.
    [[nodiscard]] auto make_counted_consumer() noexcept -> StreamMediaTimestampFn
    {
        return [this, last_source = uint32_t{0}, last_mr = false](
                   uint64_t ts_ns, uint32_t sample_index, int64_t rx_gptp_ns, bool mr, uint32_t source) mutable {
            follow_source(source, mr, last_source, last_mr);
            on_counted_timestamp(ts_ns, sample_index, rx_gptp_ns);
        };
    }

    /// Latest recovered estimate. Wait-free; media thread (single reader).
    [[nodiscard]] auto estimate() noexcept -> Estimate { return published_.consume(); }

    /// This recovery as a ListenerStreams CRF consumer, starting afresh on its first timestamp, on
    /// each toggle of mr (IEEE 1722-2016 Clause 10.4.3) and on a new source generation:
    ///   listener.set_crf(crf_input_index, recovery.make_consumer());
    /// The recovery must outlive the listener.
    [[nodiscard]] auto make_consumer() noexcept -> StreamCrfFn
    {
        return [this, last_source = uint32_t{0}, last_mr = false](
                   uint64_t ts_ns, uint16_t /*index*/, int64_t rx_gptp_ns, bool mr, uint32_t source) mutable {
            follow_source(source, mr, last_source, last_mr);
            on_crf_timestamp(ts_ns, rx_gptp_ns);
        };
    }

    /// The stream's timestamps are uncertain for now (its AVTPDUs carry tu, or it is the free-wheel
    /// time after: Milan v1.3 4.4.2.3): the media clock free-wheels. The estimate published stays as
    /// it is, locked at the rate recovered so far, and CrfPhaseFollower stops trimming once its last
    /// timestamp is 100 ms old, so the clock runs on at that rate. Nothing is fed until the next
    /// timestamp, which is taken as the place to go on from: the time between is left out of the
    /// rate, and the filter is not started afresh however long it lasted. RX thread; any number of
    /// times.
    void hold() noexcept
    {
        last_timestamp_ns_.reset();
        forget_far();
    }

    /// hold() as a ListenerStreams hold consumer: listener.set_timestamp_hold(index, recovery.make_hold()).
    /// The recovery must outlive the listener.
    [[nodiscard]] auto make_hold() noexcept -> StreamHoldFn
    {
        return [this] { hold(); };
    }

    /// Start the estimate afresh, as after a media clock restart or a new talker: the filter and
    /// the sample count are reset and the unlocked estimate is published. RX thread, as on_crf_timestamp().
    void restart() noexcept
    {
        kalman_.reset();
        forget_place();
        samples_ = 0;
        rate_in_use_hz_ = event_rate_hz_.load(std::memory_order_relaxed);
        published_.publish(Estimate{});
    }

  private:
    /// A consumer's timestamp of source generation @p source and mr bit @p mr is next: the estimate starts
    /// afresh when either is not the consumer's last (so on its first timestamp: a source is never 0).
    void follow_source(uint32_t const source, bool const mr, uint32_t& last_source, bool& last_mr) noexcept
    {
        if ((source != last_source) || (mr != last_mr)) {
            restart();
        }
        last_source = source;
        last_mr = mr;
    }

    /// The timestamps since the estimate began: the gPTP time they span beyond the nominal time
    /// of the events counted, what is left of a nanosecond of that nominal time, and the lead.
    struct Span
    {
        int64_t offset_ns{0};
        uint64_t nominal_remainder{0};
        std::optional<int64_t> lead_ns{};
    };

    /// Forget where the stream was: its last timestamp, its count there and the span since the start.
    void forget_place() noexcept
    {
        last_timestamp_ns_.reset();
        last_event_index_.reset();
        span_ = Span{};
        forget_far();
    }

    /// The far timestamps told so far are no row any more.
    void forget_far() noexcept
    {
        move_.clear();
        far_.reset();
    }

    /// A timestamp as the stream gave it, with its count where the stream has one.
    struct Told
    {
        uint64_t timestamp_ns{0};
        std::optional<uint32_t> event_index{};
        int64_t rx_gptp_ns{0};
    };

    /// Whether a timestamp is to be taken: it goes on from the last one, or it ends a gap or completes
    /// a move and the estimate has started afresh for it. One that is not leaves everything as it was.
    [[nodiscard]] auto has_place(
        uint64_t const timestamp_ns, std::optional<uint32_t> const event_index, int64_t const rx_gptp_ns) noexcept -> bool
    {
        if (!TimelineMove::is_time(static_cast<int64_t>(timestamp_ns))) {
            return false;
        }
        if (rate_in_use_hz_ != event_rate_hz_.load(std::memory_order_relaxed)) {
            restart();
        }
        Told const told{.timestamp_ns = timestamp_ns, .event_index = event_index, .rx_gptp_ns = rx_gptp_ns};
        bool const taken = goes_on_from(last_timestamp_ns_, last_event_index_, told) || ends_gap(told) || completes_move(told);
        if (taken) {
            forget_far();
            last_rx_gptp_ns_ = rx_gptp_ns;
        }
        return taken;
    }

    /// Whether @p told is the first after a gap in the stream (TimelineMove::is_gap), and the
    /// estimate started afresh if so.
    [[nodiscard]] auto ends_gap(Told const& told) noexcept -> bool
    {
        auto const last = static_cast<int64_t>(last_timestamp_ns_.value_or(told.timestamp_ns));
        auto const at = static_cast<int64_t>(told.timestamp_ns);
        bool const gap = TimelineMove::is_far(last, at) && TimelineMove::is_gap(last, at, last_rx_gptp_ns_, told.rx_gptp_ns);
        if (gap) {
            restart();
        }
        return gap;
    }

    /// Whether the far timestamp @p told completes a move, and the estimate started afresh if so.
    /// The timestamps of one AVTPDU come with one receive time and count once: they are one
    /// packet's word.
    [[nodiscard]] auto completes_move(Told const& told) noexcept -> bool
    {
        if (far_.has_value() && (far_->rx_gptp_ns == told.rx_gptp_ns)) {
            return false;
        }
        if (far_.has_value() && !goes_on_from(far_->timestamp_ns, far_->event_index, told)) {
            move_.clear();
        }
        far_ = told;
        bool const moved = move_.confirms(static_cast<int64_t>(told.timestamp_ns));
        if (moved) {
            restart();
        }
        return moved;
    }

    /// Whether the events from a timestamp @p from_ns, of count @p from_index, to @p told can be
    /// counted: the two are near in time and their counts agree with it. So from none at all.
    [[nodiscard]] auto goes_on_from(
        std::optional<uint64_t> const from_ns, std::optional<uint32_t> const from_index, Told const& told) const noexcept -> bool
    {
        if (!from_ns.has_value()) {
            return true;
        }
        auto const from = static_cast<int64_t>(*from_ns);
        auto const at = static_cast<int64_t>(told.timestamp_ns);
        if (TimelineMove::is_far(from, at)) {
            return false;
        }
        bool const counted = from_index.has_value() && told.event_index.has_value();
        return !counted || count_agrees(at - from, *told.event_index - *from_index);
    }

    /// Whether @p events, a difference of two counts, is about what @p step_ns holds at the nominal
    /// rate: within a thousandth, and never fewer than two events (a clock is parts per million
    /// off). So with no rate to compare at.
    [[nodiscard]] auto count_agrees(int64_t const step_ns, uint32_t const events) const noexcept -> bool
    {
        double const expected = static_cast<double>(step_ns) * static_cast<double>(rate_in_use_hz_) * 1e-9;
        auto const counted = static_cast<double>(static_cast<int32_t>(events));
        return (rate_in_use_hz_ == 0) || (std::abs(counted - expected) <= std::max(2.0, std::abs(expected) * 1e-3));
    }

    /// The counted events from the last timestamp fed to @p timestamp_ns into the filter once they
    /// span MIN_COUNTED_STEP_NS, and the timestamp kept as the last fed.
    void take_counted(uint64_t const timestamp_ns, uint32_t const event_index)
    {
        if (!last_timestamp_ns_.has_value() || !last_event_index_.has_value() || rate_in_use_hz_ == 0) {
            last_timestamp_ns_ = timestamp_ns;
            last_event_index_ = event_index;
            (void)kalman_.add(0, 0.0);  // a fresh filter's origin; nothing to one that carries on after a hold()
            return;
        }
        auto const step_ns = static_cast<int64_t>(timestamp_ns - *last_timestamp_ns_);
        auto const events = static_cast<int32_t>(event_index - *last_event_index_);
        if (events > 0 && step_ns >= MIN_COUNTED_STEP_NS) {
            feed_step(timestamp_ns, step_ns, static_cast<uint64_t>(events));
            last_event_index_ = event_index;
        }
    }

    /// The remote clock's events from the last timestamp to @p timestamp_ns, counted at the rate
    /// recovered so far, and the filter fed what the step shows of the rate.
    void count_events(uint64_t const timestamp_ns)
    {
        if (!last_timestamp_ns_.has_value() || rate_in_use_hz_ == 0) {  // the first; or no rate to count at
            last_timestamp_ns_ = timestamp_ns;
            (void)kalman_.add(0, 0.0);  // a fresh filter's origin; nothing to one that carries on after a hold()
            return;
        }
        auto const step_ns = static_cast<int64_t>(timestamp_ns - *last_timestamp_ns_);
        double const period_ns = (1e9 / static_cast<double>(rate_in_use_hz_)) * kalman_.estimate().r;
        auto const events = std::llround(static_cast<double>(step_ns) / period_ns);
        if (events > 0) {
            feed_step(timestamp_ns, step_ns, static_cast<uint64_t>(events));
        }
    }

    /// A step of @p events events that took @p step_ns of gPTP time.
    void feed_step(uint64_t const timestamp_ns, int64_t const step_ns, uint64_t const events)
    {
        // The nominal time of the events in whole nanoseconds, the remainder carried, so that the
        // count stays exact however long the stream runs.
        uint64_t const scaled = (events * 1'000'000'000ULL) + span_.nominal_remainder;
        auto const nominal_ns = static_cast<int64_t>(scaled / rate_in_use_hz_);
        span_.nominal_remainder = scaled % rate_in_use_hz_;
        span_.offset_ns += step_ns - nominal_ns;
        last_timestamp_ns_ = timestamp_ns;
        (void)kalman_.add(span_.offset_ns, static_cast<double>(nominal_ns) * 1e-9);
    }

    /// (crf_ts − rx_gptp) of one timestamp into the smoothed lead.
    void smooth_lead(int64_t const lead_ns) noexcept
    {
        static constexpr int64_t SMOOTHING = 16;
        span_.lead_ns = span_.lead_ns.has_value() ? *span_.lead_ns + ((lead_ns - *span_.lead_ns) / SMOOTHING) : lead_ns;
    }

    void publish(uint64_t const crf_timestamp_ns, int64_t const rx_gptp_ns)
    {
        auto const est = kalman_.estimate();
        published_.publish(Estimate{
            .r = est.r,
            .filtered_offset_ns = span_.lead_ns.value_or(0),
            .freq_uncertainty_ppb = est.freq_uncertainty_ppb,
            .locked = est.valid && samples_ >= config_.min_samples,
            .samples = samples_,
            .anchor_timestamp_ns = crf_timestamp_ns,
            .anchor_rx_gptp_ns = rx_gptp_ns});
    }

    Config config_;
    ptpclient::KalmanRatioTracker kalman_;
    std::atomic<uint32_t> event_rate_hz_;
    uint32_t rate_in_use_hz_;
    std::optional<uint64_t> last_timestamp_ns_{};
    std::optional<uint32_t> last_event_index_{};  ///< the count of the last timestamp, on_counted_timestamp() only
    TimelineMove move_{};
    int64_t last_rx_gptp_ns_{0};  ///< when the last timestamp taken was received
    std::optional<Told> far_{};   ///< the last timestamp that did not go on from last_timestamp_ns_, while there is a row
    Span span_{};
    uint64_t samples_{0};
    itc::AtomicTripleBuffer<Estimate> published_{};
};

}  // namespace statusbar::avb_entity
