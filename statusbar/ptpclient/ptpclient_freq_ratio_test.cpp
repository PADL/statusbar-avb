// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for ptpclient_freq_ratio: the OLS and Kalman ratio trackers.

#include "statusbar/ptpclient/ptpclient_freq_ratio.hpp"

#include "statusbar/test/test.hpp"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <limits>
#include <random>

using namespace statusbar::ptpclient;

namespace {

// Synthetic PHC-GPS offset for a constant ratio r at sample k (dt = 0.25 s):
//   offset(k) = base + round((r-1)*1e9 * t_k)
// base is a large GPS-like epoch difference, exercising the int64 /
// relativization path the way the real ~1.78e18 ns offset does.
constexpr double k_dt = 0.25;
constexpr std::int64_t k_base = 1'780'000'000'000'000'000LL;

std::int64_t synth_offset(double r, int k)
{
    double const t = k * k_dt;
    return k_base + static_cast<std::int64_t>(std::llround((r - 1.0) * 1e9 * t));
}

}  // namespace

TEST(ols_ratio_tracker, converges_to_known_ratio)
{
    OlsRatioTracker ols{60.0};
    for (int k = 0; k < 400; ++k) {
        ols.add(synth_offset(1.000045, k), k_dt);
    }
    auto e = ols.estimate();
    EXPECT_TRUE(e.valid);
    EXPECT_TRUE(std::fabs(e.ppm() - 45.0) < 0.1);
}

TEST(kalman_ratio_tracker, converges_to_known_ratio)
{
    KalmanRatioTracker kf{KalmanRatioTracker::Config{.meas_noise_ns = 50.0, .jerk_psd = 1e-3}};
    for (int k = 0; k < 400; ++k) {
        kf.add(synth_offset(1.000045, k), k_dt);
    }
    auto e = kf.estimate();
    EXPECT_TRUE(e.valid);
    EXPECT_TRUE(std::fabs(e.ppm() - 45.0) < 0.1);
}

TEST(kalman_ratio_tracker, acquires_quickly)
{
    // After ~10 s (40 samples) the Kalman should already be within ~1 ppm,
    // where the OLS window has barely any leverage yet.
    KalmanRatioTracker kf{KalmanRatioTracker::Config{.meas_noise_ns = 50.0, .jerk_psd = 1e-3}};
    for (int k = 0; k < 40; ++k) {
        kf.add(synth_offset(1.000045, k), k_dt);
    }
    auto e = kf.estimate();
    EXPECT_TRUE(e.valid);
    EXPECT_TRUE(std::fabs(e.ppm() - 45.0) < 1.0);
}

TEST(kalman_ratio_tracker, gates_outlier_spike)
{
    KalmanRatioTracker kf{KalmanRatioTracker::Config{.meas_noise_ns = 50.0, .jerk_psd = 1e-3, .gate_sigmas = 5.0}};
    for (int k = 0; k < 200; ++k) {
        kf.add(synth_offset(1.000045, k), k_dt);
    }
    double const before = kf.estimate().ppm();
    // Inject a 1 ms phase spike: it must be gated, not absorbed.
    double const innov = kf.add(synth_offset(1.000045, 200) + 1'000'000, k_dt);
    EXPECT_TRUE(std::isnan(innov));
    double const after = kf.estimate().ppm();
    EXPECT_TRUE(std::fabs(after - before) < 0.02);
}

TEST(kalman_ratio_tracker, robust_noisy_startup)
{
    // Regression: feed a NOISY startup (read jitter) with the real ~1.78e18 ns
    // offset from sample 0, using an R that previously diverged. The seeded
    // frequency + conservative P + Joseph-form update must converge and never
    // run away (the old f=0 + huge-P start hit +105/-99 ppm, drift -20937 ppm/hr).
    std::mt19937 rng{12345};
    std::normal_distribution<double> noise{0.0, 400.0};  // 400 ns read jitter
    KalmanRatioTracker kf{KalmanRatioTracker::Config{.meas_noise_ns = 400.0, .jerk_psd = 1e-2}};
    for (int k = 0; k < 300; ++k) {
        std::int64_t const off = synth_offset(1.000045, k) + std::llround(noise(rng));
        kf.add(off, k_dt);
        auto const e = kf.estimate();
        if (e.valid && (k >= 20)) {
            EXPECT_TRUE(std::fabs(e.ppm() - 45.0) < 30.0);        // never diverges
            EXPECT_TRUE(std::fabs(e.drift_ppm_per_hr) < 5000.0);  // drift stays bounded
        }
    }
    auto const e = kf.estimate();
    EXPECT_TRUE(e.valid);
    EXPECT_TRUE(std::fabs(e.ppm() - 45.0) < 1.5);  // converges despite the noise
}

TEST(kalman_ratio_tracker, seed_step_does_not_bake_bogus_rate)
{
    // Guards against a large transient offset railing the rate to +83345 ppm: the
    // entity took its first offset sample, then ptp4l stepped the PHC ~21 ms
    // before the second, so the 2-sample seed computed f0 = 21ms/0.25s ≈ +84000
    // ppm and then "slowly slewed" back over months. The seed must REJECT a
    // step-sized f0 and re-base, not bake the bogus rate.
    constexpr std::int64_t kStep = 21'000'000;  // 21 ms PHC step between sample 0 and 1
    KalmanRatioTracker kf{KalmanRatioTracker::Config{.meas_noise_ns = 400.0, .jerk_psd = 1e-2}};
    kf.add(synth_offset(1.000045, 0), k_dt);          // sample 0 -> base
    kf.add(synth_offset(1.000045, 1) + kStep, k_dt);  // sample 1 -> +21 ms STEP
    for (int k = 2; k < 300; ++k) {
        kf.add(synth_offset(1.000045, k) + kStep, k_dt);
        auto const e = kf.estimate();
        if (e.valid) {
            EXPECT_TRUE(std::fabs(e.ppm()) < 1000.0);  // never the +83345 ppm runaway
        }
    }
    auto const e = kf.estimate();
    EXPECT_TRUE(e.valid);
    EXPECT_TRUE(std::fabs(e.ppm() - 45.0) < 1.5);  // recovers the true rate
}

TEST(kalman_ratio_tracker, runtime_step_reacquires_true_rate)
{
    // Guards a lock-then-step scenario: the filter locks the true rate, then
    // chrony stepped CLOCK_REALTIME to GPS (~+1.78e9 s) so PHC-REALTIME jumped a
    // huge negative amount. A "snap phase, keep frequency" jump FROZE a corrupted
    // rate (-28913 ppm) forever (it stopped calling update()). The filter must
    // RE-ACQUIRE the true rate from the post-step regime, not freeze.
    constexpr double kR = 1.000045;  // +45 ppm
    KalmanRatioTracker kf{KalmanRatioTracker::Config{.meas_noise_ns = 50.0, .jerk_psd = 1e-3}};
    for (int k = 0; k < 200; ++k) {
        kf.add(synth_offset(kR, k), k_dt);
    }
    EXPECT_TRUE(std::fabs(kf.estimate().ppm() - 45.0) < 1.0);

    constexpr std::int64_t kStep = -1'500'000'000;  // chrony step: -1.5 s, permanent
    double const innov = kf.add(synth_offset(kR, 200) + kStep, k_dt);
    EXPECT_TRUE(std::isnan(innov));  // recognized as a step (re-based, re-acquiring)
    for (int k = 201; k < 400; ++k) {
        kf.add(synth_offset(kR, k) + kStep, k_dt);
    }
    auto const e = kf.estimate();
    EXPECT_TRUE(e.valid);
    EXPECT_TRUE(std::fabs(e.ppm() - 45.0) < 1.0);            // re-acquired the true rate (not frozen)
    EXPECT_TRUE(std::fabs(e.freq_uncertainty_ppb) < 1.0e6);  // converged (uncertainty did not explode)
    // Filtered phase tracks the NEW (stepped) offset level, not the old one.
    std::int64_t const expected = synth_offset(kR, 399) + kStep;
    EXPECT_TRUE(std::llabs(e.filtered_offset_ns - expected) < 200'000);
}

// A run of samples outside the gate is the clocks telling the filter it is
// wrong. These cases are the two ways that happened on the bench, and the one
// that must keep being rejected.

TEST(kalman_ratio_tracker, a_seed_from_a_pair_with_a_read_error_corrects_itself_within_seconds)
{
    // The fault as captured between two sites: the second sample ever read was
    // 2.2 us off, so the frequency seeded from the first pair was 8.8 ppm wrong
    // and five sigma away. Every exact sample after it was gated; the filter
    // coasted on the wrong frequency for two minutes, until the error passed a
    // millisecond and the step detector re-acquired.
    constexpr double kR = 1.000043;
    KalmanRatioTracker kf{};  // the defaults the tunnel's translator runs on
    double worst_ns = 0.0;
    for (int k = 0; k < (4 * 60); ++k) {
        kf.add(synth_offset(kR, k) + (k == 1 ? 2200 : 0), k_dt);
        double const error_ns = static_cast<double>(kf.estimate().filtered_offset_ns - synth_offset(kR, k));
        worst_ns = std::max(worst_ns, std::fabs(error_ns));
        if (k >= (4 * 10)) {
            EXPECT_TRUE(std::fabs(error_ns) < 500.0);  // on the clocks again ten seconds in
        }
    }
    EXPECT_TRUE(worst_ns < 25'000.0);  // two seconds of coasting at 8.8 ppm, not two minutes
    EXPECT_EQ(kf.self_corrections(), std::uint64_t{1});
    EXPECT_TRUE(kf.estimate().valid);  // it never re-based: the frequency was corrected, not thrown away
    EXPECT_TRUE(std::fabs(kf.estimate().ppm() - 43.0) < 0.05);
}

TEST(kalman_ratio_tracker, a_slew_too_small_for_a_step_is_followed)
{
    // A time daemon removing a 33 us offset: it runs its clock 3.3 ppm off for
    // ten seconds. That is far outside the gate and far below a step. The
    // filter used to reject the next 519 samples and sit 33 us behind for two
    // minutes, until its own uncertainty had grown over the miss.
    constexpr double kR = 1.000045;
    constexpr int kSlewStart = 4 * 60;
    constexpr int kSlewEnd = kSlewStart + (4 * 10);
    auto const offset_at = [](int k) {
        int const slewed = std::clamp(k - kSlewStart, 0, kSlewEnd - kSlewStart);
        return synth_offset(kR, k) + (std::int64_t{slewed} * 825);  // 3.3 ppm for a quarter second, 33 us in all
    };
    KalmanRatioTracker kf{};
    for (int k = 0; k < (kSlewEnd + (4 * 20)); ++k) {
        kf.add(offset_at(k), k_dt);
    }
    int const last = kSlewEnd + (4 * 20) - 1;
    EXPECT_TRUE(std::llabs(kf.estimate().filtered_offset_ns - offset_at(last)) < 500);  // on the new level, not 33 us behind
    EXPECT_TRUE(std::fabs(kf.estimate().ppm() - 45.0) < 0.1);                           // and back on the true rate
    EXPECT_TRUE(kf.self_corrections() >= 1U);
}

TEST(kalman_ratio_tracker, a_short_run_of_bad_reads_is_still_rejected)
{
    constexpr double kR = 1.000045;
    KalmanRatioTracker kf{};
    for (int k = 0; k < 200; ++k) {
        kf.add(synth_offset(kR, k), k_dt);
    }
    // Eight bad reads in a row, each 50 us off: as many as the filter tolerates.
    for (int k = 200; k < 208; ++k) {
        EXPECT_TRUE(std::isnan(kf.add(synth_offset(kR, k) + 50'000, k_dt)));
    }
    EXPECT_FALSE(std::isnan(kf.add(synth_offset(kR, 208), k_dt)));  // a good read ends the run
    EXPECT_EQ(kf.self_corrections(), std::uint64_t{0});
    EXPECT_TRUE(std::llabs(kf.estimate().filtered_offset_ns - synth_offset(kR, 208)) < 200);
    EXPECT_TRUE(std::fabs(kf.estimate().ppm() - 45.0) < 0.02);
}

TEST(kalman_ratio_tracker, the_ninth_sample_outside_the_gate_is_taken)
{
    constexpr double kR = 1.000045;
    KalmanRatioTracker kf{};
    for (int k = 0; k < 200; ++k) {
        kf.add(synth_offset(kR, k), k_dt);
    }
    // The offset moves 50 us and stays there: not a bad read, a new level.
    for (int k = 200; k < 208; ++k) {
        EXPECT_TRUE(std::isnan(kf.add(synth_offset(kR, k) + 50'000, k_dt)));
    }
    EXPECT_FALSE(std::isnan(kf.add(synth_offset(kR, 208) + 50'000, k_dt)));
    EXPECT_EQ(kf.self_corrections(), std::uint64_t{1});
    EXPECT_TRUE(std::llabs(kf.estimate().filtered_offset_ns - (synth_offset(kR, 208) + 50'000)) < 500);
}

//
// Config::step_run: how many far samples in a row, at one new offset, make a step.
//

namespace {

constexpr double k_rate = 1.000045;  // +45 ppm
/// 5 ms: four times a step's size at four samples a second (1 ms + 1000 ppm of 0.25 s).
constexpr std::int64_t k_far = 5'000'000;

/// A filter locked on k_rate over samples 0 to 199.
KalmanRatioTracker locked(unsigned step_run)
{
    KalmanRatioTracker kf{KalmanRatioTracker::Config{.meas_noise_ns = 50.0, .jerk_psd = 1e-3, .step_run = step_run}};
    for (int k = 0; k < 200; ++k) {
        kf.add(synth_offset(k_rate, k), k_dt);
    }
    return kf;
}

/// How far the filter's offset is from the true line at sample @p k, moved by @p moved.
std::int64_t off_the_line(KalmanRatioTracker const& kf, int k, std::int64_t moved = 0)
{
    return std::llabs(kf.estimate().filtered_offset_ns - (synth_offset(k_rate, k) + moved));
}

}  // namespace

// The setting's default is what the filter always did: the first far sample re-acquires.
TEST(kalman_step_run, by_default_one_far_sample_is_a_step)
{
    EXPECT_EQ(KalmanRatioTracker::Config{}.step_run, 1U);
    auto kf = locked(1);
    EXPECT_EQ(kf.steps(), std::uint64_t{0});
    EXPECT_TRUE(std::isnan(kf.add(synth_offset(k_rate, 200) + k_far, k_dt)));
    EXPECT_EQ(kf.steps(), std::uint64_t{1});
    EXPECT_EQ(kf.far_samples(), std::uint64_t{0});
    EXPECT_FALSE(kf.unsettled());
    EXPECT_FALSE(kf.estimate().valid);  // re-acquiring
}

// A run of none is a run of one.
TEST(kalman_step_run, a_run_of_zero_is_a_run_of_one)
{
    auto kf = locked(0);
    EXPECT_TRUE(std::isnan(kf.add(synth_offset(k_rate, 200) + k_far, k_dt)));
    EXPECT_EQ(kf.steps(), std::uint64_t{1});
    EXPECT_FALSE(kf.unsettled());
}

// With a run of three, one far sample did not happen: the estimate stays on the
// true line, the rate is what it was, and the samples after it are taken.
TEST(kalman_step_run, one_far_sample_changes_nothing)
{
    auto kf = locked(3);
    double const rate_before = kf.estimate().ppm();
    EXPECT_TRUE(std::isnan(kf.add(synth_offset(k_rate, 200) + k_far, k_dt)));
    EXPECT_TRUE(kf.estimate().valid);
    EXPECT_FALSE(kf.unsettled());
    EXPECT_EQ(kf.far_samples(), std::uint64_t{1});
    EXPECT_EQ(kf.steps(), std::uint64_t{0});
    EXPECT_TRUE(off_the_line(kf, 200) < 100);  // nanoseconds, where the far sample was 5 ms off
    EXPECT_TRUE(std::fabs(kf.estimate().ppm() - rate_before) < 0.001);
    EXPECT_EQ(kf.estimate().offset_ns, synth_offset(k_rate, 200) + k_far);  // the raw reading is reported as read
    for (int k = 201; k < 300; ++k) {
        EXPECT_FALSE(std::isnan(kf.add(synth_offset(k_rate, k), k_dt)));
    }
    EXPECT_TRUE(off_the_line(kf, 299) < 100);
    EXPECT_EQ(kf.self_corrections(), std::uint64_t{0});
}

// Two far samples and then a near one are no step either.
TEST(kalman_step_run, two_far_samples_are_no_step)
{
    auto kf = locked(3);
    EXPECT_TRUE(std::isnan(kf.add(synth_offset(k_rate, 200) + k_far, k_dt)));
    EXPECT_TRUE(std::isnan(kf.add(synth_offset(k_rate, 201) + k_far, k_dt)));
    EXPECT_TRUE(kf.estimate().valid);
    EXPECT_FALSE(std::isnan(kf.add(synth_offset(k_rate, 202), k_dt)));
    EXPECT_EQ(kf.steps(), std::uint64_t{0});
    EXPECT_EQ(kf.far_samples(), std::uint64_t{2});
    EXPECT_TRUE(off_the_line(kf, 202) < 100);
    // The run starts again: two more far samples are still no step.
    EXPECT_TRUE(std::isnan(kf.add(synth_offset(k_rate, 203) + k_far, k_dt)));
    EXPECT_TRUE(std::isnan(kf.add(synth_offset(k_rate, 204) + k_far, k_dt)));
    EXPECT_EQ(kf.steps(), std::uint64_t{0});
    EXPECT_TRUE(kf.estimate().valid);
}

// Three far samples at one new offset are a step: the filter re-acquires at the
// third, and tracks the new offset at the true rate.
TEST(kalman_step_run, three_far_samples_at_one_offset_are_a_step)
{
    auto kf = locked(3);
    EXPECT_TRUE(std::isnan(kf.add(synth_offset(k_rate, 200) + k_far, k_dt)));
    EXPECT_TRUE(std::isnan(kf.add(synth_offset(k_rate, 201) + k_far, k_dt)));
    EXPECT_EQ(kf.steps(), std::uint64_t{0});
    EXPECT_TRUE(kf.estimate().valid);
    EXPECT_TRUE(std::isnan(kf.add(synth_offset(k_rate, 202) + k_far, k_dt)));
    EXPECT_EQ(kf.steps(), std::uint64_t{1});
    EXPECT_FALSE(kf.estimate().valid);
    EXPECT_FALSE(kf.unsettled());
    for (int k = 203; k < 400; ++k) {
        kf.add(synth_offset(k_rate, k) + k_far, k_dt);
    }
    EXPECT_TRUE(kf.estimate().valid);
    EXPECT_TRUE(std::fabs(kf.estimate().ppm() - 45.0) < 1.0);
    EXPECT_TRUE(off_the_line(kf, 399, k_far) < 10'000);
    EXPECT_EQ(kf.steps(), std::uint64_t{1});
    EXPECT_EQ(kf.far_samples(), std::uint64_t{2});
}

// A clock on the move, 20 ms further off at each sample: after three samples
// the estimate is not valid, and no step is made while it moves. Once three
// samples agree the filter re-acquires there.
TEST(kalman_step_run, a_clock_on_the_move_is_not_valid_until_it_settles)
{
    auto kf = locked(3);
    auto const moved = [](int k) { return std::int64_t{20'000'000} * std::min(k - 199, 15); };  // settles at 300 ms from sample 214
    kf.add(synth_offset(k_rate, 200) + moved(200), k_dt);
    kf.add(synth_offset(k_rate, 201) + moved(201), k_dt);
    EXPECT_TRUE(kf.estimate().valid);
    EXPECT_FALSE(kf.unsettled());
    for (int k = 202; k <= 215; ++k) {
        kf.add(synth_offset(k_rate, k) + moved(k), k_dt);
        EXPECT_TRUE(kf.unsettled());
        EXPECT_FALSE(kf.estimate().valid);
        EXPECT_EQ(kf.steps(), std::uint64_t{0});
    }
    // Samples 214, 215 and 216 are at one offset.
    kf.add(synth_offset(k_rate, 216) + moved(216), k_dt);
    EXPECT_EQ(kf.steps(), std::uint64_t{1});
    EXPECT_FALSE(kf.unsettled());
    for (int k = 217; k < 420; ++k) {
        kf.add(synth_offset(k_rate, k) + moved(k), k_dt);
    }
    EXPECT_TRUE(kf.estimate().valid);
    EXPECT_TRUE(std::fabs(kf.estimate().ppm() - 45.0) < 1.0);
    EXPECT_TRUE(off_the_line(kf, 419, 300'000'000) < 10'000);
    EXPECT_EQ(kf.steps(), std::uint64_t{1});
}

// A clock that moved away and came back is tracked again from the first sample
// that is where the filter expects it, with no step.
TEST(kalman_step_run, a_clock_that_comes_back_is_tracked_again_with_no_step)
{
    auto kf = locked(3);
    for (int k = 200; k < 206; ++k) {
        kf.add(synth_offset(k_rate, k) + (std::int64_t{20'000'000} * (k - 199)), k_dt);
    }
    EXPECT_TRUE(kf.unsettled());
    EXPECT_FALSE(kf.estimate().valid);
    EXPECT_FALSE(std::isnan(kf.add(synth_offset(k_rate, 206), k_dt)));
    EXPECT_FALSE(kf.unsettled());
    EXPECT_TRUE(kf.estimate().valid);
    EXPECT_EQ(kf.steps(), std::uint64_t{0});
    EXPECT_TRUE(off_the_line(kf, 206) < 100);
    EXPECT_TRUE(std::fabs(kf.estimate().ppm() - 45.0) < 1.0);
}

// Far samples that do not agree with each other never make a step, however many
// there are: from the third on the filter stays unsettled.
TEST(kalman_step_run, far_samples_that_disagree_never_make_a_step)
{
    auto kf = locked(3);
    for (int k = 200; k < 800; ++k) {
        kf.add(synth_offset(k_rate, k) + (((k % 2) == 0) ? k_far : -k_far), k_dt);
        EXPECT_EQ(kf.unsettled(), k >= 202);
    }
    EXPECT_EQ(kf.steps(), std::uint64_t{0});
    EXPECT_EQ(kf.far_samples(), std::uint64_t{600});
}

// reset() forgets a run of far samples.
TEST(kalman_step_run, reset_forgets_the_run)
{
    auto kf = locked(3);
    for (int k = 200; k < 204; ++k) {
        kf.add(synth_offset(k_rate, k) + (((k % 2) == 0) ? k_far : -k_far), k_dt);
    }
    EXPECT_TRUE(kf.unsettled());
    kf.reset();
    EXPECT_FALSE(kf.unsettled());
}

// An offset too far from the filter's base for their difference to fit in 64
// bits is no reading of two clocks: it is not taken and not reported, and the
// filter goes on.
TEST(kalman_step_run, an_offset_that_cannot_be_subtracted_is_not_taken)
{
    auto kf = locked(3);
    EXPECT_TRUE(std::isnan(kf.add(std::numeric_limits<std::int64_t>::min(), k_dt)));
    EXPECT_TRUE(kf.estimate().valid);
    EXPECT_EQ(kf.estimate().offset_ns, synth_offset(k_rate, 199));
    EXPECT_EQ(kf.far_samples(), std::uint64_t{0});
    EXPECT_EQ(kf.steps(), std::uint64_t{0});
    EXPECT_TRUE(off_the_line(kf, 200) < 100);  // it coasted over the sample's time
    EXPECT_FALSE(std::isnan(kf.add(synth_offset(k_rate, 201), k_dt)));
    EXPECT_TRUE(off_the_line(kf, 201) < 100);
}

//
// add() with the sample's own error: a sample is far only beyond a step's size and that error.
//

// A sample 5 ms from the prediction whose own error is 6 ms may be where the
// filter expects it: it is not far, whatever the run is, and makes no step.
TEST(kalman_sample_error, a_sample_inside_its_own_error_is_not_far)
{
    auto kf = locked(3);
    kf.add(synth_offset(k_rate, 200) + k_far, k_dt, 6'000'000.0);
    EXPECT_EQ(kf.far_samples(), std::uint64_t{0});
    EXPECT_EQ(kf.steps(), std::uint64_t{0});
    EXPECT_TRUE(kf.estimate().valid);

    auto at_once = locked(1);
    at_once.add(synth_offset(k_rate, 200) + k_far, k_dt, 6'000'000.0);
    EXPECT_EQ(at_once.steps(), std::uint64_t{0});
    EXPECT_TRUE(at_once.estimate().valid);
}

// The error is added to a step's size, 1.25 ms here, and to nothing else: a
// sample 5 ms off with 3.7 ms of error is still far, and with 3.8 ms it is not.
TEST(kalman_sample_error, the_error_is_added_to_a_steps_size)
{
    auto kf = locked(3);
    kf.add(synth_offset(k_rate, 200) + k_far, k_dt, 3'700'000.0);
    EXPECT_EQ(kf.far_samples(), std::uint64_t{1});
    kf.add(synth_offset(k_rate, 201) + k_far, k_dt, 3'800'000.0);
    EXPECT_EQ(kf.far_samples(), std::uint64_t{1});
}

// An error that is negative, or is no number, counts as none.
TEST(kalman_sample_error, an_error_that_is_negative_or_no_number_counts_as_none)
{
    auto kf = locked(3);
    kf.add(synth_offset(k_rate, 200) + k_far, k_dt, -1e15);
    EXPECT_EQ(kf.far_samples(), std::uint64_t{1});
    kf.add(synth_offset(k_rate, 201) + k_far, k_dt, std::nan(""));
    EXPECT_EQ(kf.far_samples(), std::uint64_t{2});
    kf.add(synth_offset(k_rate, 202) + k_far, k_dt, -std::numeric_limits<double>::infinity());
    EXPECT_EQ(kf.steps(), std::uint64_t{1});
}

// Far samples agree with each other within a step's size and the error of the
// later one. Three that sit 3 ms apart do not agree as they are, and the filter
// is left unsettled. With 2 ms of error each they do, and they make a step.
TEST(kalman_sample_error, far_samples_agree_within_their_own_error)
{
    constexpr std::int64_t FAR = 50'000'000;
    constexpr std::int64_t APART = 3'000'000;
    auto exact = locked(3);
    auto wide = locked(3);
    for (int k = 200; k < 203; ++k) {
        std::int64_t const offset = synth_offset(k_rate, k) + FAR + (APART * (k - 200));
        exact.add(offset, k_dt);
        wide.add(offset, k_dt, 2'000'000.0);
    }
    EXPECT_EQ(exact.steps(), std::uint64_t{0});
    EXPECT_TRUE(exact.unsettled());
    EXPECT_EQ(wide.steps(), std::uint64_t{1});
    EXPECT_FALSE(wide.unsettled());
}

// The form without an error is the form with none.
TEST(kalman_sample_error, no_error_given_is_an_error_of_none)
{
    auto plain = locked(3);
    auto told = locked(3);
    for (int k = 200; k < 260; ++k) {
        std::int64_t const offset = synth_offset(k_rate, k) + (((k % 7) == 0) ? k_far : 0);
        double const a = plain.add(offset, k_dt);
        double const b = told.add(offset, k_dt, 0.0);
        EXPECT_TRUE((std::isnan(a) && std::isnan(b)) || (a == b));
    }
    EXPECT_EQ(plain.far_samples(), told.far_samples());
    EXPECT_EQ(plain.estimate().filtered_offset_ns, told.estimate().filtered_offset_ns);
}

TEST(ratio_estimate, helpers)
{
    RatioEstimate e;
    e.r = 1.000045;
    EXPECT_TRUE(std::fabs(e.ppm() - 45.0) < 1e-6);
    // 96 kHz nominal 10416.667 ns/sample; +45 ppm -> ~10417.14
    EXPECT_TRUE(std::fabs(e.phc_ns_per_sample(96000.0) - 10417.135) < 0.1);
}

// The tool sleeps 1e9 / rate nanoseconds between samples, as a long below a second.
TEST(ptpclient_freq_ratio, a_sample_rate_is_more_than_1_hz_and_no_more_than_1_ghz)
{
    EXPECT_TRUE(is_sample_rate_hz(4.0));
    EXPECT_TRUE(is_sample_rate_hz(1.5));
    EXPECT_TRUE(is_sample_rate_hz(1e9));
    EXPECT_FALSE(is_sample_rate_hz(1.0));  // a sleep of a whole second is not one below a second
    EXPECT_FALSE(is_sample_rate_hz(0.0));
    EXPECT_FALSE(is_sample_rate_hz(-4.0));
    EXPECT_FALSE(is_sample_rate_hz(1e-10));  // 1e19 ns: past what a long holds
    EXPECT_FALSE(is_sample_rate_hz(2e9));    // no whole nanosecond between samples
    EXPECT_FALSE(is_sample_rate_hz(std::numeric_limits<double>::quiet_NaN()));
    EXPECT_FALSE(is_sample_rate_hz(std::numeric_limits<double>::infinity()));
}

//
// Main test runner
//

TEST_MAIN(statusbar_ptpclient, ptpclient_freq_ratio_test)
