#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// PTP Time Bridge module
/// Provides PtpTimeBridge class for mapping between the PTP hardware clock and
/// CLOCK_MONOTONIC_RAW, the timing reference. A background sampling thread
/// fits the PHC against RAW by linear regression and publishes the line it
/// fits (phc_line()), and keeps the RAW<->CLOCK_MONOTONIC line the sleeps go
/// through beside it (monotonic_line()).

#include "statusbar/itc/itc_message_pipe.hpp"
#include "statusbar/itc/itc_seqlock_value.hpp"
#include "statusbar/net/net_notify.hpp"
#include "statusbar/ptpclient/ptpclient_base.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/realtime/realtime_clock_line.hpp"
#include "statusbar/realtime/realtime_monotonic_line.hpp"
#include "statusbar/realtime/realtime_monotonic_raw_line.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/stats/stats.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <ctime>
#include <expected>
#include <memory>
#include <optional>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

namespace statusbar::ptpclient {

using statusbar::failure;
using statusbar::Status;
using statusbar::StatusValue;
using statusbar::success;

// Type alias for time sample window using the generic realtime ring buffer
using TimingSampleWindow = realtime::TimingSampleWindow<TimeSample>;

/// The upper bounds, in nanoseconds, of the classes the sampler sorts each
/// PHC-read bracket into; a bracket over the last bound is in one class more.
/// The default limit for a usable sample, 30 us, is one of the bounds, so the
/// classes above it are the rejected reads by how far over they were.
inline constexpr std::array<int64_t, 7> BRACKET_CLASS_UPPER_NS{5'000, 10'000, 20'000, 30'000, 60'000, 120'000, 500'000};
inline constexpr size_t BRACKET_CLASSES = BRACKET_CLASS_UPPER_NS.size() + 1;

/// The class of a bracket of @p bracket_ns: the first whose bound it does not exceed, or the last.
[[nodiscard]] constexpr auto bracket_class(int64_t const bracket_ns) noexcept -> size_t
{
    size_t index = 0;
    while ((index < BRACKET_CLASS_UPPER_NS.size()) && (bracket_ns > BRACKET_CLASS_UPPER_NS[index])) {
        ++index;
    }
    return index;
}

/// The last stretch of a spin to a wake in which it gives the CPU up no more:
/// a sched_yield() may not come back for a while.
inline constexpr realtime::Nanoseconds SPIN_NO_YIELD{10'000};

/// Whether the spin to a wake gives the CPU up (sched_yield()) at this turn:
/// more than @p interval since it last did, or since the spin began, and more
/// than SPIN_NO_YIELD left to the deadline. An @p interval of zero or less
/// never yields (BridgeSamplingParams::spin_yield_interval_ns).
[[nodiscard]] constexpr auto spin_yields_now(
    realtime::Nanoseconds const since_last_yield,
    realtime::Nanoseconds const to_deadline,
    realtime::Nanoseconds const interval) noexcept -> bool
{
    return (interval > realtime::Nanoseconds::zero()) && (since_last_yield > interval) && (to_deadline > SPIN_NO_YIELD);
}

/// Diagnostic snapshot of the time-bridge sampler. Lets a consumer see WHY the
/// bridge is (un)healthy: PHC-read bracket distribution (contention), how many
/// samples were rejected for an over-long bracket, how many step/discontinuity
/// resets occurred (and the residual that triggered the last one), plus the
/// current fit quality. All fields are atomic loads — cheap to poll each second.
struct BridgeTelemetry
{
    bool healthy{false};
    uint64_t epoch{0};
    int sample_count{0};
    int64_t rms_residual_ns{0};
    int64_t worst_bracket_ns{0};
    // PHC-read bracket distribution over all collected samples (contention signal)
    int64_t bracket_min_ns{0};
    int64_t bracket_max_ns{0};
    int64_t bracket_mean_ns{0};
    uint64_t bracket_count{0};
    uint64_t reject_count{0};          ///< readings given up: the PHC bracket was over max_bracket_ns
    uint64_t step_count{0};            ///< step/discontinuity epoch-resets (→ unhealthy)
    int64_t last_step_residual_ns{0};  ///< max_residual that triggered the last step
    uint64_t dropped_steps{0};         ///< step reports a full queue had no room for (step_report_ns)
    uint64_t regression_overruns{0};
    /// PHC reads whose bracket was over the limit, each try counted, and of them by what made the read long,
    /// where the platform says (Reading::preemptions): the sampler thread was taken off the CPU during the
    /// reading, or it was not and the PHC read itself took that long. The two causes add up to long_read_count
    /// less the reads that carried no count.
    uint64_t long_read_count{0};
    uint64_t long_read_preempted{0};
    uint64_t long_read_slow{0};
    /// Readings the sampler thread took a second time at once because the first try was over the limit
    /// (reading_read_again_once()). reject_count are those whose second try was over it as well.
    uint64_t read_again_count{0};
    int64_t bracket_limit_ns{0};  ///< max_bracket_ns in force
    /// Every bracket by its class (bracket_class()): how long the PHC reads take, used or not.
    std::array<uint64_t, BRACKET_CLASSES> bracket_classes{};
};

/// The sampler's PHC read times as a report for a tool to print at its end: the count, mean and longest, the
/// classes, and the rejected reads by cause. Nothing without a read.
[[nodiscard]] auto format_bracket_report(BridgeTelemetry const& telemetry) -> std::string;

//
// PtpTimeBridgeBase - Non-template base class for atomic operations
//

/// Base class that holds atomic members with out-of-line implementations
/// to prevent inlining issues across module boundaries (LLVM Issue #172241)
class PtpTimeBridgeBase
{
  public:
    PtpTimeBridgeBase() noexcept;

    /// Result of a seqlock-protected paired load of (rate, offset_ns).
    /// The two values were observed from the same writer publication,
    /// so the regression line `gptp = rate * raw + offset_ns` (raw being
    /// CLOCK_MONOTONIC_RAW) is internally consistent. A non-seqlocked
    /// load of one without the other is racy with the sampler thread's
    /// update_mapping: a 1 ppm slope wobble between samples combined
    /// with a stale intercept (or vice versa) yields a translation error
    /// of rate_delta * raw_now, which on a system that's been up for
    /// tens of hours is on the order of 100 ms per ppm.
    struct RateOffset
    {
        double rate;
        int64_t offset_ns;
    };

    /// Diagnostic kept from when the line was published through a
    /// single-consumer buffer, which counted publishes that overwrote an
    /// unread one. A seqlock has no such thing: this is always 0.
    [[nodiscard]] auto regression_buffer_overruns() const noexcept -> uint64_t;

  protected:
    // Running state
    [[nodiscard]] auto is_running_atomic() const noexcept -> bool;
    auto exchange_running(bool value) noexcept -> bool;
    auto set_running(bool value) noexcept -> void;

    // Reset requested
    [[nodiscard]] auto is_reset_requested_atomic() const noexcept -> bool;
    auto exchange_reset_requested(bool value) noexcept -> bool;
    auto set_reset_requested(bool value) noexcept -> void;

    /// Publish the (rate, offset_ns) pair as one value, through the
    /// regression_buffer_ seqlock. Single writer: the sampler thread.
    auto regression_buffer_publish(double rate, int64_t offset_ns) noexcept -> void;

    /// The latest (rate, offset_ns) pair, read whole. Any thread, any
    /// number of readers; nothing is consumed.
    [[nodiscard]] auto regression_buffer_consume() const noexcept -> RateOffset;

    // Epoch
    [[nodiscard]] auto load_epoch() const noexcept -> uint64_t;
    auto increment_epoch() noexcept -> void;

    // Healthy
    [[nodiscard]] auto is_healthy_atomic() const noexcept -> bool;
    auto set_healthy(bool value) noexcept -> void;

    // Ever healthy
    [[nodiscard]] auto was_ever_healthy() const noexcept -> bool;
    auto set_ever_healthy(bool value) noexcept -> void;

    // RMS residual
    [[nodiscard]] auto load_rms_residual_ns() const noexcept -> int64_t;
    auto store_rms_residual_ns(int64_t value) noexcept -> void;

    // Worst bracket
    [[nodiscard]] auto load_worst_bracket_ns() const noexcept -> int64_t;
    auto store_worst_bracket_ns(int64_t value) noexcept -> void;

    // Sample count
    [[nodiscard]] auto load_sample_count() const noexcept -> int;
    auto store_sample_count(int value) noexcept -> void;

  private:
    // Thread control
    std::atomic<bool> running_;
    std::atomic<bool> reset_requested_;

    // The regression line `ptp = rate * raw + offset_ns`, raw being
    // CLOCK_MONOTONIC_RAW. Initialized with {rate=1.0, offset_ns=0} so
    // the first load() before any regression fit returns sensible defaults.
    // Single writer (the sampler thread) via store(); many readers via load() --
    // now_ns()/get_mapping()/to_raw_ns()/from_raw_ns() are public const and may be called from
    // any thread (RT timer, ClockAdapter, status/telemetry). A seqlock (not the
    // strictly-SPSC AtomicTripleBuffer, whose consume() is single-consumer) is the
    // right primitive: every reader observes a consistent (rate, offset) snapshot.
    statusbar::itc::SeqlockValue<RateOffset> regression_buffer_{RateOffset{.rate = 1.0, .offset_ns = 0}};
    std::atomic<uint64_t> epoch_;
    std::atomic<bool> healthy_;
    std::atomic<bool> ever_healthy_;
    std::atomic<int64_t> rms_residual_ns_;
    std::atomic<int64_t> worst_bracket_ns_;
    std::atomic<int> sample_count_;
};

//
// RAII Sampling Guard
//

class PtpTimeBridge;  // Forward declaration

/// RAII guard that stops sampling on destruction
class SamplingGuard
{
  public:
    SamplingGuard() noexcept = default;
    /// @param bridge Pointer to the PtpTimeBridge to guard
    explicit SamplingGuard(PtpTimeBridge* bridge) noexcept
        : bridge_{bridge}
    {}

    ~SamplingGuard() noexcept;

    // Move only
    SamplingGuard(SamplingGuard&& other) noexcept
        : bridge_{other.bridge_}
    {
        other.bridge_ = nullptr;
    }

    auto operator=(SamplingGuard&& other) noexcept -> SamplingGuard&
    {
        if (this != &other) {
            stop();
            bridge_ = other.bridge_;
            other.bridge_ = nullptr;
        }
        return *this;
    }

    SamplingGuard(SamplingGuard const&) = delete;
    auto operator=(SamplingGuard const&) -> SamplingGuard& = delete;

    /// Check if guard is active
    [[nodiscard]] auto active() const noexcept -> bool { return bridge_ != nullptr; }

    /// Release ownership without stopping
    auto release() noexcept -> PtpTimeBridge*
    {
        auto* b = bridge_;
        bridge_ = nullptr;
        return b;
    }

    /// Stop sampling explicitly
    void stop() noexcept;

  private:
    PtpTimeBridge* bridge_{nullptr};
};

//
// PTP Time Bridge
//

/// Bridge between the PTP hardware clock and the local timing reference,
/// CLOCK_MONOTONIC_RAW. Maintains a continuously-updated linear mapping
/// PHC = rate * RAW + offset using background sampling, published whole
/// with its quality (phc_line()), plus the RAW<->CLOCK_MONOTONIC line
/// (monotonic_line()) a sleeper needs to reach a RAW deadline through the
/// kernel's CLOCK_MONOTONIC sleep.
///
/// Usage:
///   PtpTimeBridge bridge;
///   auto guard = bridge.start_sampling(ptp_client, params);
///   // ... use bridge for conversions ...
///   // guard destructor calls stop_sampling()
class PtpTimeBridge : public PtpTimeBridgeBase
{
  public:
    /// The PHC as a line from CLOCK_MONOTONIC_RAW, its quality inside.
    using Line = realtime::RawClockToClock<realtime::GptpClock0, realtime::RateOffset>;

    /// Function type for reading PTP time (abstracted from hardware)
    using PtpTimeReader = statusbar::sg14::inplace_function<StatusValue<int64_t>(), 64>;

    PtpTimeBridge() noexcept = default;
    ~PtpTimeBridge() noexcept;

    // No copy
    PtpTimeBridge(PtpTimeBridge const&) = delete;
    auto operator=(PtpTimeBridge const&) -> PtpTimeBridge& = delete;

    // No move (has thread)
    PtpTimeBridge(PtpTimeBridge&&) = delete;
    auto operator=(PtpTimeBridge&&) -> PtpTimeBridge& = delete;

    // Sampling Control

    /// Start background sampling with a PtpClientBase
    /// @param client PTP client to read time from (must remain valid while sampling)
    /// @param params Sampling configuration
    /// @return RAII guard that stops sampling on destruction, or error
    [[nodiscard]] auto start_sampling(PtpClientBase& client, BridgeSamplingParams const& params = {}) -> StatusValue<SamplingGuard>;

    /// Start background sampling with custom PTP time reader (for testing)
    /// @param ptp_reader Function to read PTP time
    /// @param params Sampling configuration
    /// @return RAII guard that stops sampling on destruction, or error
    [[nodiscard]] auto start_sampling(PtpTimeReader ptp_reader, BridgeSamplingParams const& params = {})
        -> StatusValue<SamplingGuard>;

    /// Stop background sampling
    void stop_sampling() noexcept;

    //
    // The sampler, told its readings
    //
    // Everything the sampler thread does with a reading is observe(). The
    // thread takes each reading from the real clocks and hands it over; a
    // caller that owns its readings (a test on made-up time, a simulation)
    // hands over its own, and the bridge then reads no clock at all.
    //

    /// One sampler reading: the PHC read bracketed by CLOCK_MONOTONIC_RAW,
    /// then a RAW-bracketed CLOCK_MONOTONIC read for the RAW<->MONOTONIC line.
    struct Reading
    {
        int64_t raw_before_phc;
        StatusValue<int64_t> phc;
        int64_t raw_after_phc;
        int64_t mono;
        int64_t raw_after_mono;
        /// How many times the reading thread was taken off the CPU against its will between the start of the
        /// reading and its end (involuntary context switches), or nullopt where the platform keeps no such
        /// count. It only sorts a rejected read by cause; the fit never sees it.
        std::optional<uint64_t> preemptions{};
    };

    /// A step of the PHC the sampler saw (BridgeSamplingParams::step_report_ns): its size, new minus old, and the
    /// PHC's time at the first sample on the stepped timescale (the step lies between it and the sample before).
    struct PhcStep
    {
        int64_t step_ns{0};
        int64_t at_ns{0};
    };
    /// A sample this many sample intervals or more after the step watch's base is not compared with it (the fitted rate
    /// may be stale over the gap): it becomes the base.
    static constexpr int64_t MAX_STEP_GAP_SAMPLES = 4;
    /// Steps held for the consumer; a full queue drops the newest (counted in BridgeTelemetry::dropped_steps).
    static constexpr size_t STEP_QUEUE = 16;

    /// Readable while a step is queued, and once when phc_line() has a bound again after a withdrawal, with no step
    /// queued (with step reports on, from the first sampling); -1 otherwise. Poll it; never read it: for_each_step()
    /// clears it.
    [[nodiscard]] auto step_fd() const noexcept -> int { return step_wake_.read_fd(); }
    /// Each step queued since the last call, in order, to @p fn; step_fd() is cleared first. One consumer thread.
    template <typename Fn>
    void for_each_step(Fn const& fn)
    {
        clear_step_wake();
        while (auto const step = steps_.try_consume()) {
            fn(*step);
        }
    }

    /// What the sampler carries from one reading to the next: the primary
    /// PHC<->RAW window and, over the same span, the trackers that keep
    /// monotonic_line() for the sleeps and raw_line() beside it.
    struct SamplerState
    {
        /// A state that keeps @p line only: monotonic_line() stands still.
        SamplerState(realtime::MonotonicRawLine& line, size_t window_size) noexcept
            : phc_window{window_size}
            , raw_tracker{line, window_size}
        {}

        /// A state that keeps both lines from each reading.
        SamplerState(
            realtime::MonotonicRawLine& line,
            realtime::PublishedLine<realtime::MonotonicLine>& monotonic_line,
            size_t window_size) noexcept
            : phc_window{window_size}
            , raw_tracker{line, window_size}
            , monotonic_tracker{std::in_place, monotonic_line, realtime::MonotonicLineConfig{}, window_size}
        {}

        TimingSampleWindow phc_window;
        realtime::MonotonicRawTracker raw_tracker;
        std::optional<realtime::MonotonicLineTracker> monotonic_tracker{};
        int64_t worst_bracket{0};
        /// The epoch the window's samples belong to: the bridge's when the
        /// window was started or last cleared. A fit is published as a fit
        /// of this epoch.
        uint64_t epoch{0};
        /// The step reports' watch (BridgeSamplingParams::step_report_ns): the PHC less RAW at the last sample on
        /// the PHC's timescale, and a jump seen once, reported when the next sample confirms it.
        struct StepWatch
        {
            bool primed{false};
            int64_t base_offset_ns{0};
            int64_t base_raw_ns{0};
            std::optional<PhcStep> candidate{};

            double base_rate{1.0};  ///< the fitted PHC/RAW rate then: a jumped sample in the fit does not move it

            /// The sample of the PHC's @p phc_ns at RAW's @p raw_ns, when the fitted rate was @p rate, the one to
            /// compare the next with.
            void rebase(int64_t const raw_ns, int64_t const phc_ns, double const rate) noexcept
            {
                primed = true;
                base_offset_ns = phc_ns - raw_ns;
                base_raw_ns = raw_ns;
                base_rate = rate > 0.0 ? rate : 1.0;
            }
            /// The PHC's move against RAW from the base to RAW's @p raw_ns at the base's rate, ns.
            [[nodiscard]] auto drift_over(int64_t const raw_ns) const noexcept -> int64_t
            {
                return std::llround((base_rate - 1.0) * static_cast<double>(raw_ns - base_raw_ns));
            }
        };
        StepWatch steps{};
    };

    /// Set the bridge up to be told its readings instead of taking them on
    /// its own thread. Not while sampling is running. The bridge counts as
    /// running from here until stop_sampling(): the caller is its sampler.
    [[nodiscard]] auto begin_told_sampling(BridgeSamplingParams const& params = {}) -> SamplerState;

    /// Told form of one sampler pass: feed the RAW<->MONOTONIC pair of
    /// @p reading to the trackers, then accept its PHC half into the primary
    /// window and refit when enough samples are in. A reset asked for since
    /// the last pass is taken first: phc_line() goes out with the new epoch and
    /// no bound. One thread at a time: the one that publishes the lines.
    /// @return true if the PHC was read, false if that half was skipped
    auto observe(SamplerState& state, Reading const& reading) -> bool;

    /// Whether @p reading's PHC read took longer than a sample may (max_bracket_ns): something came between the
    /// two clock reads around it. A failed PHC read is not this.
    [[nodiscard]] auto phc_read_too_long(Reading const& reading) const noexcept -> bool
    {
        return reading.phc.has_value() && (std::abs(reading.raw_after_phc - reading.raw_before_phc) > params_.max_bracket_ns);
    }

    /// One reading for observe(), the usual way with an interfered read: @p take is asked for a reading, and
    /// when its PHC read took too long it is asked once more at once and that second reading is the one
    /// returned, good or not. What interferes (a thread that takes the CPU for some tens of microseconds) has
    /// passed by then, so the second try is nearly always clean; observe() rejects it if it is not. Only then
    /// is the reading given up until the next period. The first try still counts in the telemetry of the
    /// read times. The sampler thread passes its own reader of the clocks; a test passes made-up readings.
    template <typename Take>
    [[nodiscard]] auto reading_read_again_once(Take&& take) -> Reading
    {
        Reading first = take();
        if (!phc_read_too_long(first)) {
            return first;
        }
        note_read_again(first);
        return take();
    }

    /// Check if sampling is running
    [[nodiscard]] auto is_running() const noexcept -> bool { return is_running_atomic(); }

    // Time Mapping State (lock-free reads)

    /// Get current time mapping state
    [[nodiscard]] auto get_mapping() const noexcept -> TimeMapping;

    /// Check if mapping is healthy
    [[nodiscard]] auto is_healthy() const noexcept -> bool { return is_healthy_atomic(); }

    /// Get current epoch (incremented on discontinuities)
    [[nodiscard]] auto epoch() const noexcept -> uint64_t { return load_epoch(); }

    /// How well the PHC is known through this bridge's line, for any thread.
    ///
    /// This is the quality of one link only: the PHC as read here against
    /// CLOCK_MONOTONIC_RAW. Whether the PHC itself follows its grandmaster
    /// is the PTP daemon's business and is not in this figure.
    ///
    /// The bound at each fit is the furthest any sample of the window lies
    /// from the line as published (the line the conversions use) plus half
    /// the longest read bracket. When the PHC cannot be read the line
    /// stands and the uncertainty grows from the last fit. No bound is
    /// claimed before the first healthy fit, nor after a step until the fit
    /// is healthy again (a step is a new epoch), nor while the fitted rate
    /// is outside max_rate_ppm: the published line is then held at the
    /// edge of that window and runs away from the PHC.
    [[nodiscard]] auto quality() const noexcept -> realtime::ClockQuality
    {
        // Each fit is published with the epoch its samples belong to, and a
        // bound is claimed only for a fit of the epoch read here: whatever
        // order a reset and a reader come in, an epoch is never told the
        // bound of another.
        uint64_t const timeline = load_epoch();
        realtime::ClockQuality quality = fit_quality_.load();
        bool const vouched = was_ever_healthy() && (quality.epoch == timeline);
        quality.epoch = timeline;
        quality.bound_at_sync = vouched ? quality.bound_at_sync : realtime::UNBOUNDED_ACCURACY;
        return quality;
    }

    // ClockSource-compatible interface (for use with ClockAdapter)
    //
    // The reference clock is CLOCK_MONOTONIC_RAW: the sampler fits the PHC
    // against RAW, so to_raw_ns()/from_raw_ns() are the primary line and a
    // realtime::Timer on this source sleeps early on CLOCK_MONOTONIC and
    // spins on RAW to each deadline. All three are exact (__int128), so a
    // large offset costs no precision. These are the bare boundary a
    // realtime::ClockAdapter<GptpClock0, PtpTimeBridge> types: use the
    // adapter for now(), to_raw() and from_raw() on typed time points, and
    // for the same conversions with their worst-case accuracy.

    /// Current PTP time in nanoseconds: reads CLOCK_MONOTONIC_RAW once and
    /// converts it through the primary mapping.
    [[nodiscard]] auto now_ns() const noexcept -> int64_t;

    /// PTP nanoseconds -> CLOCK_MONOTONIC_RAW nanoseconds (primary mapping).
    [[nodiscard]] auto to_raw_ns(int64_t ptp_ns) const noexcept -> int64_t;

    /// CLOCK_MONOTONIC_RAW nanoseconds -> PTP nanoseconds (primary mapping).
    [[nodiscard]] auto from_raw_ns(int64_t raw_ns) const noexcept -> int64_t;

    /// An instant on the PHC's clock as CLOCK_MONOTONIC: the primary line to
    /// RAW, then raw_line(). CLOCK_MONOTONIC is the clock the kernel sleeps
    /// on and is for nothing else, so this is for a sleeper.
    [[nodiscard]] auto to_monotonic(realtime::GptpClock0::time_point ptp) const noexcept -> realtime::MonotonicClock::time_point;

    /// A CLOCK_MONOTONIC instant on the PHC's clock: raw_line(), then the primary line.
    [[nodiscard]] auto from_monotonic(realtime::MonotonicClock::time_point mono) const noexcept -> realtime::GptpClock0::time_point;

    /// The RAW<->CLOCK_MONOTONIC line in its retiring form, fitted from the
    /// same readings as monotonic_line() (seqlocked, read from any thread;
    /// identity until the first sample). to_monotonic() and from_monotonic()
    /// go through it; the sleeps go by monotonic_line().
    [[nodiscard]] auto raw_line() const noexcept -> realtime::MonotonicRawLine const& { return raw_line_; }

    /// The PHC line, published by the sampler after each fit and read whole
    /// from any thread. It is anchored at the newest sample and carries the
    /// fitted rate, to a RateOffset's step. The old conversions (now_ns(),
    /// from_raw_ns()) round that rate to a part per million through the
    /// middle of the window, so they can be off the line by half a ppm of
    /// the distance from there. Its quality is measured as quality()'s is,
    /// against this line, without the old rounding in its drift: no bound
    /// before the first healthy fit, after a step until the fit is healthy
    /// again, while the fitted rate is held at the edge of max_rate_ppm, or
    /// for a rate a RateOffset cannot hold. A step, and a reset_epoch()
    /// taken by the sampler, publish it at once with the new epoch and no
    /// bound. Identity, at epoch 0 and with no bound, until the first fit.
    [[nodiscard]] auto phc_line() const noexcept -> realtime::PublishedLine<Line> const& { return phc_line_; }

    /// The RAW<->CLOCK_MONOTONIC line the sampler keeps beside the PHC's,
    /// read whole from any thread; identity with no bound until a fit. The
    /// bridge's sleeps go by it.
    [[nodiscard]] auto monotonic_line() const noexcept -> realtime::PublishedLine<realtime::MonotonicLine> const&
    {
        return monotonic_line_;
    }

    /// Plan for one bracketed sleep: the PTP deadline expressed in both clock
    /// domains. raw_deadline (CLOCK_MONOTONIC_RAW) is authoritative — we spin to
    /// it. mono_deadline (CLOCK_MONOTONIC, through monotonic_line()) is the
    /// coarse early-wake target for clock_nanosleep. mono_per_raw_slope is
    /// that line's rate and sizes the early-wake guard.
    struct SleepPlan
    {
        realtime::MonotonicRawClock::time_point raw_deadline{};
        realtime::MonotonicClock::time_point mono_deadline{};
        double mono_per_raw_slope{1.0};
        TimeMapping before{};
        /// The longest the wake spins before its deadline. prepare_sleep()
        /// gives the sampling parameters' wake_refine_spin_ns; a caller's
        /// longest_spin (sleep_until_ptp()) may shorten it.
        realtime::Nanoseconds spin_window{};
    };

    /// Told form of a wake's spin window: @p configured, no longer than
    /// @p longest_spin and never negative.
    [[nodiscard]] static constexpr auto spin_window_within(
        realtime::Nanoseconds const configured, realtime::Nanoseconds const longest_spin) noexcept -> realtime::Nanoseconds
    {
        return std::max(std::min(configured, longest_spin), realtime::Nanoseconds{0});
    }

    /// Prepare for sleep: validate state and convert the PTP deadline into the
    /// RAW and (coarse) MONOTONIC domains.
    /// @param ptp_deadline The instant to wake at, on the PHC's clock
    /// @return SleepPlan, or error if not running / unhealthy
    [[nodiscard]] auto prepare_sleep(realtime::GptpClock0::time_point ptp_deadline) noexcept -> StatusValue<SleepPlan>;

    /// Told form of the coarse sleep's target: the CLOCK_MONOTONIC instant
    /// to sleep to for @p plan, told that RAW now reads @p raw_now. It
    /// is the plan's monotonic deadline less a guard: the plan's spin window
    /// for the wakeup latency, plus the divergence CLOCK_MONOTONIC could
    /// accrue against RAW over the sleep at the line's rate. A target that
    /// is not ahead of CLOCK_MONOTONIC means no sleep, only the spin.
    [[nodiscard]] auto early_wake_monotonic(SleepPlan const& plan, realtime::MonotonicRawClock::time_point raw_now) const noexcept
        -> realtime::MonotonicClock::time_point;

    /// Told form of the spin headroom: what was left of the plan's spin
    /// window when the coarse sleep to
    /// @p mono_wake returned, told that RAW then read @p raw_after_sleep.
    /// The whole window when the kernel woke the thread on time, less as it
    /// woke it later, negative once the sleep overran the window: the wake
    /// latency is the window less the headroom. The slew term of the early
    /// wake is planned earliness and none of the kernel's lateness, so it
    /// is not counted.
    [[nodiscard]] auto spin_headroom(
        SleepPlan const& plan,
        realtime::MonotonicClock::time_point mono_wake,
        realtime::MonotonicRawClock::time_point raw_after_sleep) const noexcept -> realtime::Nanoseconds;

    /// Finalize after sleep: validate epoch and convert the RAW wake time back to
    /// PTP via the primary (PHC<->RAW) mapping.
    /// @return current PTP time, or error if epoch changed or mapping unhealthy
    [[nodiscard]] auto finalize_wake(realtime::MonotonicRawClock::time_point wake_raw, TimeMapping const& before) noexcept
        -> StatusValue<realtime::GptpClock0::time_point>;

    /// The wake instant on both clocks: one CLOCK_MONOTONIC_RAW read at the
    /// end of the spin, and the PTP time it converts to through the primary
    /// mapping. A tick owner passes both down (TimerWakeInfo), so nothing
    /// below it reads a clock of its own.
    struct WakeTimes
    {
        realtime::GptpClock0::time_point ptp{};
        realtime::MonotonicRawClock::time_point raw{};
    };

    /// Sleep until a PTP deadline: coarse clock_nanosleep on CLOCK_MONOTONIC
    /// through monotonic_line(), then a spin on CLOCK_MONOTONIC_RAW to the deadline.
    /// @param ptp_deadline The instant to wake at, on the PHC's clock
    /// @param keep_going Optional: the caller's own running flag. Read before
    ///        the sleep and in the final spin to the deadline: once it is
    ///        false the call returns bridge_not_running, as it already does
    ///        when this bridge stops, so a timer being stopped returns to its
    ///        loop at once instead of sleeping out its period.
    /// @param spin_headroom Optional: gets spin_headroom() for this wake when
    ///        the call slept and succeeded. Left alone otherwise, so a
    ///        caller keeping statistics can tell a wake that never slept.
    /// @return The wake instant on both clocks (the caller measures its wake
    ///         accuracy from ptp), or an error
    [[nodiscard]] auto sleep_until_ptp(
        realtime::GptpClock0::time_point ptp_deadline,
        std::atomic<bool> const* keep_going = nullptr,
        realtime::Nanoseconds* spin_headroom = nullptr) noexcept -> StatusValue<WakeTimes>;

    /// As above, with the wake's spin no longer than @p longest_spin. A
    /// periodic caller passes a share of its period: a spin window as long
    /// as the period would leave it no sleep at all.
    [[nodiscard]] auto sleep_until_ptp(
        realtime::GptpClock0::time_point ptp_deadline,
        std::atomic<bool> const* keep_going,
        realtime::Nanoseconds* spin_headroom,
        realtime::Nanoseconds longest_spin) noexcept -> StatusValue<WakeTimes>;

    // Manual Epoch Control

    /// Force a new epoch: marks the bridge unhealthy at once, and asks the
    /// sampler to clear its samples and publish phc_line() for the new epoch,
    /// which it does at its next pass.
    void reset_epoch() noexcept;

    /// Diagnostic snapshot of sampler health (bracket distribution, rejects,
    /// step resets, fit quality). Out-of-line (reads atomics across modules).
    [[nodiscard]] auto telemetry() const noexcept -> BridgeTelemetry;

  private:
    [[nodiscard]] auto start_sampling_impl(PtpTimeReader ptp_reader, BridgeSamplingParams const& params)
        -> StatusValue<SamplingGuard>;

    /// Take one reading from the PHC reader and the system clocks.
    [[nodiscard]] auto take_reading() -> Reading;

    /// prepare_sleep(), its spin window no longer than @p longest_spin.
    [[nodiscard]] auto plan_sleep(realtime::GptpClock0::time_point ptp_deadline, realtime::Nanoseconds longest_spin) noexcept
        -> StatusValue<SleepPlan>;
    /// The steps of sleep_until_ptp() after the plan.
    [[nodiscard]] static auto told_to_stop(std::atomic<bool> const* keep_going) noexcept -> bool;
    /// The coarse sleep on CLOCK_MONOTONIC, to the plan's early wake. No sleep
    /// at all when that instant is not ahead.
    /// @return the spin headroom the sleep left, nothing when it did not sleep
    [[nodiscard]] auto sleep_early(SleepPlan const& plan) const noexcept -> StatusValue<std::optional<realtime::Nanoseconds>>;
    /// Spin on CLOCK_MONOTONIC_RAW to @p raw_deadline, with a pause hint
    /// each turn. It gives the CPU up (sched_yield) at most once in the
    /// sampling parameters' spin_yield_interval_ns, never with 0, and not
    /// at all in the last SPIN_NO_YIELD (spin_yields_now()).
    /// @return false when the bridge or the caller stopped first
    [[nodiscard]] auto spin_to(
        realtime::MonotonicRawClock::time_point raw_deadline, std::atomic<bool> const* keep_going) const noexcept -> bool;
    /// One RAW read at the end of the spin, and the PTP time it converts to.
    [[nodiscard]] auto wake_times(TimeMapping const& before) noexcept -> StatusValue<WakeTimes>;
    /// The spin and the wake after it; a wake that succeeded tells the
    /// caller the headroom its sleep left.
    [[nodiscard]] auto finish_sleep(
        SleepPlan const& plan,
        std::atomic<bool> const* keep_going,
        std::optional<realtime::Nanoseconds> headroom,
        realtime::Nanoseconds* spin_headroom) noexcept -> StatusValue<WakeTimes>;

    /// The PHC half of a reading: record its bracket, reject an over-long
    /// one, else push (RAW midpoint, PHC) into the primary window.
    /// @return true when a sample was pushed
    auto accept_phc_sample(TimingSampleWindow& phc_window, Reading const& reading, int64_t& worst_bracket) -> bool;
    [[nodiscard]] auto bracket_classes_now() const noexcept -> std::array<uint64_t, BRACKET_CLASSES>;
    /// Telemetry of one reading's bracket: the distribution and its class.
    void note_bracket(int64_t bracket) noexcept;
    /// Telemetry of a PHC read over the limit: counted, and sorted by cause when the reading says.
    void note_long_read(Reading const& reading) noexcept;
    /// Telemetry of a first try that is read again: its bracket, and the long read it was.
    void note_read_again(Reading const& first) noexcept;

    /// Samples the primary window needs before its fit is published.
    [[nodiscard]] auto min_samples_for_fit() const noexcept -> size_t;

    /// The step watch of @p state told the PHC's @p phc_ns read at RAW's @p raw_ns: a jump of step_report_ns or more,
    /// against RAW at the fitted rate, confirmed by the next sample, is queued and wakes step_fd() (sampler thread).
    void watch_step(SamplerState::StepWatch& watch, int64_t raw_ns, int64_t phc_ns, int64_t bracket_ns) noexcept;
    /// @p step queued and step_fd() woken, and a new epoch begun so the published line moves by it at once; phc_line()
    /// is published in the new epoch with no bound before the wake (sampler thread).
    void report_step(PhcStep const& step) noexcept;
    /// step_fd() made readable when step reports are on (sampler thread).
    void wake_step_consumer() noexcept;
    /// Whether @p watch compares a sample at RAW's @p raw_ns with its base: one within MAX_STEP_GAP_SAMPLES of it; past
    /// the gap the sample becomes the base (a sample with a bracket over a quarter of step_report_ns is never used).
    [[nodiscard]] auto step_comparable(SamplerState::StepWatch const& watch, int64_t raw_ns) const noexcept -> bool;
    /// A sampling's @p params in force, no reset requested, step_fd() opened when its step reports are on (its error).
    [[nodiscard]] auto adopt_params(BridgeSamplingParams const& params) noexcept -> Status;
    /// One reading's PHC sample: accepted into the window, watched for a step, the line refitted when enough are in.
    void follow_phc_sample(SamplerState& state, Reading const& reading);
    /// step_fd() opened when step reports are on and it is not yet; the pipe's error when it cannot be.
    [[nodiscard]] auto open_step_wake() noexcept -> Status;
    /// step_fd()'s count read back to zero.
    void clear_step_wake() noexcept;

    /// An empty sampler state of the bridge's present epoch.
    [[nodiscard]] auto new_sampler_state() -> SamplerState;

    void sampler_loop();       ///< Thread entry: exception barrier around sampler_loop_impl()
    void sampler_loop_impl();  ///< Actual sampler work loop

    /// Refit and publish the primary PHC<->RAW mapping from the sampler's window.
    void update_mapping(SamplerState const& state);

    /// Publish a fit: the line, how well it is known, its telemetry and
    /// the health it implies.
    void publish_fit(LinearFitResult const& fit, SamplerState const& state);

    /// Publish how well the line of @p fit is known, as of the newest
    /// sample of the sampler's window and for the epoch that window is of.
    void publish_fit_quality(LinearFitResult const& fit, SamplerState const& state);

    /// Store the figures of @p fit the telemetry reports: its RMS residual
    /// and the window's worst bracket.
    void store_fit_figures(LinearFitResult const& fit, SamplerState const& state) noexcept;

    /// Publish phc_line(): the line of @p fit anchored at the newest sample of
    /// the sampler's window, with quality() measured against it.
    void publish_phc_line(LinearFitResult const& fit, SamplerState const& state);

    /// quality() for @p line: its bound measured against the line over
    /// @p phc_window, none unless @p exact, and its drift without the old
    /// conversions' rounding.
    [[nodiscard]] auto phc_line_quality(Line const& line, TimingSampleWindow const& phc_window, bool exact) const noexcept
        -> realtime::ClockQuality;

    /// Publish phc_line() as it stands, at @p epoch and with no bound.
    void withdraw_phc_line(uint64_t epoch) noexcept;

    /// The bound at a fit of a line that misses the window's samples by at
    /// most @p miss_ns: that, half the widest read bracket, and the
    /// hardware's own error.
    [[nodiscard]] auto fit_bound(int64_t miss_ns, TimingSampleWindow const& phc_window) const noexcept -> realtime::Nanoseconds;

    /// Tell the RAW<->CLOCK_MONOTONIC trackers the pair of @p reading.
    static void track_monotonic(SamplerState& state, Reading const& reading) noexcept;

    /// How far the fitted rate has been seen to move, in parts per billion:
    /// against the rate one full window of fits ago, and over the window
    /// before that. Fits a window apart share no samples.
    [[nodiscard]] auto rate_movement_ppb(double slope) noexcept -> uint32_t;

    /// The published rate is rounded to a whole part per million, so the
    /// line may run half of one off the rate that was fitted. It is added
    /// to the drift bound whatever the deployment configures.
    static constexpr uint32_t PUBLISHED_RATE_ROUNDING_PPB = 500;

    /// phc_line() carries the fitted rate to the nearest step of a
    /// RateOffset, well inside a part per billion of it.
    static constexpr uint32_t LINE_RATE_ROUNDING_PPB = 1;

    /// The fitted rate one window of fits ago (sampler thread only).
    struct RateCheckpoint
    {
        double slope{1.0};
        int fits_since{0};
        uint32_t previous_movement_ppb{0};
        bool taken{false};
    };

    // Configuration
    BridgeSamplingParams params_{};
    PtpTimeReader ptp_reader_;

    // Thread (atomics are in base class)
    std::thread sampler_thread_;

    // RAW<->CLOCK_MONOTONIC line, retiring form: written by the sampler
    // thread's tracker, read by to_monotonic(), from_monotonic() and
    // raw_line().
    realtime::MonotonicRawLine raw_line_;

    // The PHC line and the RAW<->CLOCK_MONOTONIC line the sleeps go by:
    // stored by the sampler thread, loaded whole by any thread.
    realtime::PublishedLine<Line> phc_line_{Line{}};
    realtime::PublishedLine<realtime::MonotonicLine> monotonic_line_{realtime::MonotonicLine{}};

    // Quality of the primary line: written by the sampler thread at each
    // fit with the epoch the fit is of, read by quality() beside the live
    // epoch and the health flag.
    statusbar::itc::SeqlockValue<realtime::ClockQuality> fit_quality_{realtime::ClockQuality{}};
    RateCheckpoint rate_checkpoint_{};

    // Telemetry (written by the sampler thread, read by any consumer)
    stats::AtomicTimeStats bracket_stats_;          ///< PHC-read bracket distribution (all samples)
    std::atomic<uint64_t> reject_count_{0};         ///< readings given up for a bracket > max_bracket_ns
    std::atomic<uint64_t> long_read_count_{0};      ///< PHC reads over the limit, each try
    std::atomic<uint64_t> long_read_preempted_{0};  ///< of them: the thread was preempted during the reading
    std::atomic<uint64_t> long_read_slow_{0};       ///< of them: it was not
    std::atomic<uint64_t> read_again_count_{0};     ///< first tries over the limit, read again at once
    std::array<std::atomic<uint64_t>, BRACKET_CLASSES> bracket_classes_{};  ///< every bracket by bracket_class()
    std::atomic<uint64_t> step_count_{0};                                   ///< step/discontinuity epoch-resets
    std::atomic<int64_t> last_step_residual_ns_{0};                         ///< max_residual that triggered the last step
    itc::MessagePipe<PhcStep, STEP_QUEUE, itc::Policy::Fifo> steps_;        ///< sampler -> one consumer
    std::atomic<uint64_t> dropped_steps_{0};                                ///< steps a full queue had no room for
    net::NotificationPipe step_wake_{};                                     ///< step reports wake its read end, step_fd()
    bool line_withdrawn_{false};    ///< phc_line() withdrawn and not yet published with a bound (sampler thread)
    bool first_bound_wake_{false};  ///< wake_at_first_bound and this sampling's line not yet published with a bound
};

}  // namespace statusbar::ptpclient
