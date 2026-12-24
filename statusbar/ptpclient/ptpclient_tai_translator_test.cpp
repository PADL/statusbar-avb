// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for GpsTaiTranslator: recovering an absolute GPS-TAI timeline
// from a local master clock (free-running-GM epoch, ppm off GPS) plus
// NTP-disciplined CLOCK_REALTIME samples.

#include "statusbar/ptpclient/ptpclient_tai_translator.hpp"

#include "statusbar/test/test.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <random>

using namespace statusbar::ptpclient;

namespace {

constexpr std::int64_t k_tai_offset = 37'000'000'000LL;

// Simulated deployment shaped like the real one: UTC (chrony) is truth;
// the master clock free-runs from an arbitrary boot-ish epoch at a
// constant ppm offset from GPS:
//   master(utc) = master_epoch + (utc - utc0) * r
// node-a-like numbers: epoch ~37.9 days, +45 ppm.
struct SimClocks
{
    std::int64_t utc0 = 1'780'000'000'000'000'000LL;      // ~2026 in UTC ns
    std::int64_t master_epoch = 3'274'000'000'000'000LL;  // ~37.9 days
    double r = 1.000045;                                  // master_rate / GPS_rate

    [[nodiscard]] std::int64_t utc_at(double t_s) const { return utc0 + static_cast<std::int64_t>(std::llround(t_s * 1e9)); }
    [[nodiscard]] std::int64_t master_at(double t_s) const
    {
        return master_epoch + static_cast<std::int64_t>(std::llround(t_s * 1e9 * r));
    }
};

}  // namespace

TEST(gps_tai_translator, identity_before_first_sample)
{
    GpsTaiTranslator tr;
    EXPECT_FALSE(tr.has_sample());
    EXPECT_EQ(tr.tai_ns(123'456'789), std::int64_t{123'456'789});
}

TEST(gps_tai_translator, single_sample_raw_offset)
{
    // One sample: translation = raw offset removal + leap offset. NTP-quality
    // but absolutely sane from the very first pair.
    SimClocks sim;
    GpsTaiTranslator tr;
    tr.add_sample(sim.master_at(0.0), sim.utc_at(0.0));
    EXPECT_TRUE(tr.has_sample());
    std::int64_t const tai = tr.tai_ns(sim.master_at(0.0));
    EXPECT_EQ(tai, sim.utc_at(0.0) + k_tai_offset);
}

TEST(gps_tai_translator, realtime_master_collapses_to_plus_offset)
{
    // When the master IS CLOCK_REALTIME (time-source=realtime deployments),
    // offset == 0 and TAI = master + 37 s exactly.
    GpsTaiTranslator tr;
    std::int64_t const now = 1'780'000'000'000'000'000LL;
    for (int k = 0; k < 8; ++k) {
        std::int64_t const t = now + (k * 250'000'000LL);
        tr.add_sample(t, t);
    }
    std::int64_t const probe = now + 2'000'000'000LL;
    EXPECT_EQ(tr.tai_ns(probe), probe + k_tai_offset);
}

TEST(gps_tai_translator, converges_on_drifting_master)
{
    // Clean samples at 4 Hz: after convergence the translated time must match
    // UTC+37 s to sub-microsecond even though the master runs +45 ppm with a
    // 37.9-day epoch error.
    SimClocks sim;
    GpsTaiTranslator tr{GpsTaiTranslator::Config{
        .kalman = {.meas_noise_ns = 50.0, .jerk_psd = 1e-3},
    }};
    double t = 0.0;
    for (int k = 0; k < 400; ++k, t += 0.25) {
        tr.add_sample(sim.master_at(t), sim.utc_at(t));
    }
    // Probe between samples (propagation path), 100 ms past the last update.
    double const tp = t - 0.25 + 0.1;
    std::int64_t const tai = tr.tai_ns(sim.master_at(tp));
    std::int64_t const expect = sim.utc_at(tp) + k_tai_offset;
    EXPECT_TRUE(std::llabs(tai - expect) < 1'000);  // < 1 us
}

TEST(gps_tai_translator, filtered_phase_rejects_sample_jitter)
{
    // Noisy NTP-like samples (400 ns sigma): the translation error must end up
    // well below the per-sample jitter — proof we use the FILTERED phase, not
    // the raw last offset.
    SimClocks sim;
    std::mt19937 rng{4242};
    std::normal_distribution<double> noise{0.0, 400.0};
    GpsTaiTranslator tr{GpsTaiTranslator::Config{
        .kalman = {.meas_noise_ns = 400.0, .jerk_psd = 1e-3},
    }};
    double t = 0.0;
    for (int k = 0; k < 600; ++k, t += 0.25) {
        std::int64_t const utc_meas = sim.utc_at(t) + std::llround(noise(rng));
        tr.add_sample(sim.master_at(t), utc_meas);
    }
    // Average translation error across many probe points; the mean must be
    // small and each individual probe well under 3 sigma of the raw jitter.
    double err_sum = 0.0;
    for (int k = 0; k < 16; ++k) {
        double const tp = t - 0.25 + (0.015 * k);
        std::int64_t const tai = tr.tai_ns(sim.master_at(tp));
        std::int64_t const expect = sim.utc_at(tp) + k_tai_offset;
        double const err = static_cast<double>(tai - expect);
        EXPECT_TRUE(std::fabs(err) < 1'200.0);  // 3 sigma of raw jitter
        err_sum += err;
    }
    EXPECT_TRUE(std::fabs(err_sum / 16.0) < 400.0);  // mean well inside 1 sigma
}

TEST(gps_tai_translator, snapshot_reproduces_stateful_tai_ns)
{
    // The cross-thread publication (itc snapshot) relies on the pure
    // tai_ns(snapshot, master) matching the stateful member tai_ns(master)
    // EXACTLY, at arbitrary probe points and every sample-count tier.
    SimClocks sim;
    GpsTaiTranslator tr{GpsTaiTranslator::Config{.kalman = {.meas_noise_ns = 50.0, .jerk_psd = 1e-3}}};

    // Before the first sample: identity, and snapshot agrees.
    {
        auto const snap = tr.snapshot();
        std::int64_t const m = sim.master_at(0.0);
        EXPECT_EQ(tai_ns(snap, m), m);             // identity
        EXPECT_EQ(tai_ns(snap, m), tr.tai_ns(m));  // snapshot == member
    }

    // 1-sample (raw offset) then filtered (>=2): snapshot must reproduce the
    // member at several propagation offsets past the last update.
    double t = 0.0;
    for (int k = 0; k < 300; ++k, t += 0.25) {
        tr.add_sample(sim.master_at(t), sim.utc_at(t));
        auto const snap = tr.snapshot();
        for (double const dp : {0.0, 0.05, 0.1, 0.2}) {
            std::int64_t const m = sim.master_at(t + dp);
            EXPECT_EQ(tai_ns(snap, m), tr.tai_ns(m));
        }
    }
}

TEST(gps_tai_translator, reset_returns_to_identity)
{
    SimClocks sim;
    GpsTaiTranslator tr;
    tr.add_sample(sim.master_at(0.0), sim.utc_at(0.0));
    EXPECT_TRUE(tr.has_sample());
    tr.reset();
    EXPECT_FALSE(tr.has_sample());
    EXPECT_EQ(tr.tai_ns(42), std::int64_t{42});
}

// Guards the udptun_session TAI-translation invariant (two-node hardware case)
// run (2026-06-10): the wire timestamp must be stamped through ONE consistent
// master-time source for both TX and RX, or the per-direction error fails to
// cancel and the measured fwd+rev "RTT" goes impossibly negative.
//
// In the session, RX and the 4 Hz training sampler both read the master via
// `master_clock_.wire_ns(mraw)` (the ptp4l mraw->PHC mapping), but the RT-mode
// TX path stamped the presentation time from `bridge->now_ns()`. Those two
// "master now" readings differ by a large, PHC-epoch-dependent constant D
// (~±200 ms, observed to flip sign across a reboot). Because the sender's
// stamp carries -D and the receiver's does not, D does NOT cancel in fwd+rev.
//
// This models two clock-aligned nodes (different PHC epochs) and shows:
//   - stamping TX via the bridge-now source (the broken path) yields fwd+rev < 0;
//   - stamping TX via the SAME master_clock(mraw) source RX uses (the correct path)
//     recovers the true round-trip transit.
TEST(gps_tai_translator, tx_must_share_rx_master_source)
{
    constexpr std::int64_t k_tai = 37'000'000'000LL;
    // True time == utc == mraw (1:1). Each node's PHC master = mraw + epoch.
    // bridge_now() diverges from master(mraw) by a constant D — the source of the error.
    constexpr std::int64_t epoch_a = 3'000'000'000'000'000LL;  // ~34.7 days
    constexpr std::int64_t epoch_e = 3'274'000'000'000'000LL;  // ~37.9 days (node-a-like)
    constexpr std::int64_t d_a = 180'000'000LL;                // 180 ms bridge/translator gap
    constexpr std::int64_t d_e = 205'000'000LL;
    constexpr std::int64_t t_ea = 12'000'000LL;  // e->a transit (12 ms)
    constexpr std::int64_t t_ae = 11'000'000LL;  // a->e transit (11 ms) — real path is ~symmetric

    auto build = [](std::int64_t epoch) {
        GpsTaiTranslator tr;  // trained on (master(mraw), utc), master = mraw + epoch
        std::int64_t t = 1'700'000'000'000'000'000LL;
        for (int k = 0; k < 80; ++k, t += 250'000'000LL) {
            tr.add_sample(t + epoch, t);
        }
        return tr;
    };
    auto a = build(epoch_a);
    auto e = build(epoch_e);
    auto master_a = [&](std::int64_t mraw) { return mraw + epoch_a; };
    auto master_e = [&](std::int64_t mraw) { return mraw + epoch_e; };

    std::int64_t const send = 1'700'000'010'000'000'000LL;  // a true instant during the run

    // RX always stamps via the node's master(mraw) — the consistent path.
    // e->a: E sends at `send`, A receives at send + t_ea.
    std::int64_t const rx_fwd = a.tai_ns(master_a(send + t_ea));
    // a->e: A sends at `send`, E receives at send + t_ae.
    std::int64_t const rx_rev = e.tai_ns(master_e(send + t_ae));

    // --- BROKEN PATH: TX stamps via bridge_now == master(mraw) + D ---
    std::int64_t const tx_fwd_bug = e.tai_ns(master_e(send) + d_e);
    std::int64_t const tx_rev_bug = a.tai_ns(master_a(send) + d_a);
    std::int64_t const fwd_bug = rx_fwd - tx_fwd_bug;
    std::int64_t const rev_bug = rx_rev - tx_rev_bug;
    // The hallmark of the broken path: an impossible negative round-trip.
    EXPECT_TRUE((fwd_bug + rev_bug) < 0);

    // --- CORRECT PATH: TX stamps via the SAME master(mraw) source RX uses ---
    std::int64_t const tx_fwd_fix = e.tai_ns(master_e(send));
    std::int64_t const tx_rev_fix = a.tai_ns(master_a(send));
    std::int64_t const fwd_fix = rx_fwd - tx_fwd_fix;
    std::int64_t const rev_fix = rx_rev - tx_rev_fix;
    // Each direction recovers its true transit; the sum is the real RTT.
    EXPECT_TRUE(std::llabs(fwd_fix - t_ea) < 2'000);  // < 2 us
    EXPECT_TRUE(std::llabs(rev_fix - t_ae) < 2'000);
    EXPECT_TRUE(std::llabs((fwd_fix + rev_fix) - (t_ea + t_ae)) < 4'000);
}

// Regression (m4): the base offset (~1.77e18) must be kept in int64. Routing it
// through double quantizes every emitted TAI stamp by ~128-256 ns; with valid=false
// the result is exactly master - filtered_offset + tai_minus_utc, low bits and all.
TEST(gps_tai_translator, huge_base_offset_kept_in_int64)
{
    GpsTaiSnapshot snap{};
    snap.have_sample = true;
    snap.valid = false;
    snap.filtered_offset_ns = 1'777'000'000'000'000'123LL;  // low bits a double cannot represent
    snap.tai_minus_utc_ns = 37'000'000'000LL;
    std::int64_t const master = 5'000'000'000LL;
    std::int64_t const expected = master - snap.filtered_offset_ns + snap.tai_minus_utc_ns;
    EXPECT_EQ(tai_ns(snap, master), expected);
}

//
// TAI with its worst-case error: the typed form
//

namespace {

using statusbar::realtime::GptpClock0;
using statusbar::realtime::Nanoseconds;
using statusbar::realtime::TaiClock;
using statusbar::realtime::UNBOUNDED_ACCURACY;
using statusbar::realtime::UtcClock;

/// A reading good to 1.5 ms from a clock that may drift 15 ppm, on timeline 7.
constexpr GpsTaiPairQuality GOOD{.accuracy = std::chrono::microseconds{1500}, .drift_bound_ppb = 15'000, .epoch = 7};

/// A translator fed @p pairs typed pairs a quarter second apart, each of quality @p quality.
auto fed_typed(SimClocks const& sim, int const pairs, GpsTaiPairQuality const& quality) -> GpsTaiTranslator
{
    GpsTaiTranslator tr;
    for (int i = 0; i < pairs; ++i) {
        double const t = static_cast<double>(i) * 0.25;
        EXPECT_TRUE(tr.add_sample(GptpClock0::from_ns(sim.master_at(t)), UtcClock::from_ns(sim.utc_at(t)), quality).has_value());
    }
    return tr;
}

constexpr std::int64_t TAI_MINUS_UTC = 37'000'000'000;

/// What an error may grow by over @p apart_ns at @p drift_ppb and three of @p tr's own deviations
/// on its rate, rounded up to a whole part in 10^9.
auto grown(GpsTaiTranslator const& tr, std::int64_t const apart_ns, std::uint32_t const drift_ppb) -> std::int64_t
{
    auto const rate = static_cast<std::uint32_t>(std::ceil(drift_ppb + (3.0 * tr.estimate().freq_uncertainty_ppb)));
    return statusbar::realtime::accumulated_drift(Nanoseconds{apart_ns}, rate).count();
}

/// How far the TAI @p tr gives at @p t is from what the pair read at @p t says: the filter's
/// offset against the pair's own.
auto off_the_pair(GpsTaiTranslator const& tr, SimClocks const& sim, double const t, std::int64_t const utc_step = 0) -> std::int64_t
{
    return std::llabs(tr.tai_ns(sim.master_at(t)) - (sim.utc_at(t) + utc_step + TAI_MINUS_UTC));
}

}  // namespace

TEST(gps_tai_bounded, nothing_before_the_first_pair)
{
    GpsTaiTranslator tr;
    EXPECT_FALSE(tr.tai(GptpClock0::from_ns(123'456'789)).has_value());
    EXPECT_FALSE(tai(tr.snapshot(), GptpClock0::from_ns(123'456'789)).has_value());
}

// The time is tai_ns()'s, to the nanosecond, at the pair, after it and before it.
TEST(gps_tai_bounded, the_time_is_the_one_the_counted_form_gives)
{
    SimClocks sim;
    auto const tr = fed_typed(sim, 80, GOOD);
    for (double const t : {19.75, 19.9, 20.5, 25.0, 18.0, 3.0}) {
        std::int64_t const master = sim.master_at(t);
        auto const bounded = tr.tai(GptpClock0::from_ns(master));
        EXPECT_TRUE(bounded.has_value());
        EXPECT_EQ(TaiClock::to_ns(bounded->time), tr.tai_ns(master));
    }
}

// Pairs fed as time points train the filter exactly as the same pairs fed as counts.
TEST(gps_tai_bounded, typed_pairs_train_the_filter_as_counted_pairs_do)
{
    SimClocks sim;
    auto const typed = fed_typed(sim, 80, GOOD);
    GpsTaiTranslator counted;
    for (int i = 0; i < 80; ++i) {
        double const t = static_cast<double>(i) * 0.25;
        counted.add_sample(sim.master_at(t), sim.utc_at(t));
    }
    for (double const t : {19.75, 21.0, 60.0, 5.0}) {
        EXPECT_EQ(typed.tai_ns(sim.master_at(t)), counted.tai_ns(sim.master_at(t)));
    }
}

// At the last pair TAI is known as well as that pair's reading was, and as near as the filter's
// offset is to the pair's own, on that reading's timeline.
TEST(gps_tai_bounded, at_the_last_pair_the_error_is_the_pairs_and_the_filters)
{
    SimClocks sim;
    auto const tr = fed_typed(sim, 80, GOOD);
    auto const at_pair = tr.tai(GptpClock0::from_ns(sim.master_at(19.75)));
    EXPECT_EQ(at_pair->accuracy.count(), 1'500'000 + off_the_pair(tr, sim, 19.75));
    EXPECT_TRUE((off_the_pair(tr, sim, 19.75)) < (std::int64_t{1'000}));  // a filter that follows is on its pairs
    EXPECT_EQ(at_pair->epoch, std::uint64_t{7});
    EXPECT_TRUE(at_pair->within(std::chrono::milliseconds{2}));
}

// The system clock is set 400 us on between two pairs. The filter does not follow at once, so the
// TAI it gives is nearly 400 us from what the new pair read: that is claimed as error, and the
// pair's reading stays inside the bound.
TEST(gps_tai_bounded, a_filter_behind_its_pairs_claims_the_distance_as_error)
{
    SimClocks sim;
    auto tr = fed_typed(sim, 80, GOOD);
    constexpr std::int64_t STEP = 400'000;
    EXPECT_TRUE(
        tr.add_sample(GptpClock0::from_ns(sim.master_at(20.0)), UtcClock::from_ns(sim.utc_at(20.0) + STEP), GOOD).has_value());
    std::int64_t const behind = off_the_pair(tr, sim, 20.0, STEP);
    EXPECT_TRUE((behind) > (std::int64_t{100'000}));
    auto const at_pair = tr.tai(GptpClock0::from_ns(sim.master_at(20.0)));
    EXPECT_EQ(at_pair->accuracy.count(), 1'500'000 + behind);
    // With the pairs staying on the new time the filter comes to them, and the claim comes down.
    for (int i = 81; i < 400; ++i) {
        double const t = static_cast<double>(i) * 0.25;
        EXPECT_TRUE(
            tr.add_sample(GptpClock0::from_ns(sim.master_at(t)), UtcClock::from_ns(sim.utc_at(t) + STEP), GOOD).has_value());
    }
    EXPECT_TRUE((tr.tai(GptpClock0::from_ns(sim.master_at(99.75)))->accuracy.count()) < (1'500'000 + (behind / 4)));
}

// Away from the last pair the error grows at the pair's drift bound, after it and before it alike.
TEST(gps_tai_bounded, the_error_grows_at_the_drift_bound_either_side_of_the_pair)
{
    SimClocks sim;
    auto const tr = fed_typed(sim, 80, GOOD);
    std::int64_t const pair = sim.master_at(19.75);
    constexpr std::int64_t TEN_S = 10'000'000'000;
    std::int64_t const at_pair = tr.tai(GptpClock0::from_ns(pair))->accuracy.count();
    auto const after = tr.tai(GptpClock0::from_ns(pair + TEN_S));
    auto const before = tr.tai(GptpClock0::from_ns(pair - TEN_S));
    // 15 ppm over 10 s is 150 us, and the filter's doubt of its own rate a little more.
    EXPECT_EQ(after->accuracy.count(), at_pair + grown(tr, TEN_S, 15'000));
    EXPECT_EQ(before->accuracy.count(), at_pair + grown(tr, TEN_S, 15'000));
    EXPECT_TRUE((grown(tr, TEN_S, 15'000) >= 150'000) && (grown(tr, TEN_S, 15'000) < 160'000));
    // A day without a pair: 1.296 s and more. No limit a tunnel sets passes that.
    auto const day = tr.tai(GptpClock0::from_ns(pair + (86'400 * (TEN_S / 10))));
    EXPECT_EQ(day->accuracy.count(), at_pair + grown(tr, 86'400 * (TEN_S / 10), 15'000));
    EXPECT_TRUE(grown(tr, 86'400 * (TEN_S / 10), 15'000) >= 1'296'000'000);
    EXPECT_FALSE(day->within(std::chrono::milliseconds{25}));
}

// With one pair the filter has no rate: the mapping holds the offset still while the clocks move
// apart, so the time is given and nothing is claimed of it. The second pair gives it a rate, known
// poorly, and the error then grows faster away from the pair than once many pairs have come.
TEST(gps_tai_bounded, nothing_is_claimed_until_the_filter_has_a_rate)
{
    SimClocks sim;
    auto const one = fed_typed(sim, 1, GOOD);
    auto const first = one.tai(GptpClock0::from_ns(sim.master_at(0.0)));
    EXPECT_TRUE(first.has_value() && !first->is_bounded());
    EXPECT_FALSE(one.tai(GptpClock0::from_ns(sim.master_at(0.1)))->is_bounded());

    auto const two = fed_typed(sim, 2, GOOD);
    auto const many = fed_typed(sim, 200, GOOD);
    EXPECT_TRUE(two.tai(GptpClock0::from_ns(sim.master_at(0.25)))->is_bounded());
    EXPECT_TRUE(two.estimate().freq_uncertainty_ppb > many.estimate().freq_uncertainty_ppb);
    EXPECT_TRUE(grown(two, 1'000'000'000, 15'000) > grown(many, 1'000'000'000, 15'000));
    // A deviation no number holds leaves the rate at its most, and the claim with it.
    GpsTaiSnapshot snap = many.snapshot();
    snap.freq_uncertainty_ppb = 1e300;
    EXPECT_TRUE(tai_growth_ppb(snap) == std::numeric_limits<std::uint32_t>::max());
    snap.freq_uncertainty_ppb = -1.0e9;
    EXPECT_TRUE(tai_growth_ppb(snap) == std::numeric_limits<std::uint32_t>::max());
    snap.freq_uncertainty_ppb = 0.25;
    EXPECT_EQ(tai_growth_ppb(snap), std::uint32_t{15'001});
    snap.freq_uncertainty_ppb = 0.0;
    EXPECT_EQ(tai_growth_ppb(snap), std::uint32_t{15'000});
}

// A pair whose two times are too far apart to subtract, or whose system clock time is too far from
// the last pair's, is refused: the translator is as it was.
TEST(gps_tai_bounded, a_pair_that_cannot_be_held_is_refused_and_changes_nothing)
{
    SimClocks sim;
    GpsTaiTranslator empty;
    auto const far = empty.add_sample(GptpClock0::from_ns(INT64_MAX), UtcClock::from_ns(-2), GOOD);
    EXPECT_TRUE(!far.has_value() && (far.error() == std::errc::result_out_of_range));
    EXPECT_FALSE(empty.has_sample());

    auto tr = fed_typed(sim, 80, GOOD);
    auto const before = tr.snapshot();
    auto const at = GptpClock0::from_ns(sim.master_at(21.0));
    std::int64_t const was = tr.tai_ns(sim.master_at(21.0));
    EXPECT_FALSE(tr.add_sample(GptpClock0::from_ns(INT64_MIN + 5), UtcClock::from_ns(INT64_MIN + 1), GOOD).has_value());
    EXPECT_FALSE(tr.add_sample(GptpClock0::from_ns(INT64_MIN), UtcClock::from_ns(INT64_MAX), GOOD).has_value());
    EXPECT_EQ(tr.tai_ns(sim.master_at(21.0)), was);
    EXPECT_TRUE((tr.snapshot().last_master_ns == before.last_master_ns) && (tr.snapshot().pair == before.pair));
    EXPECT_TRUE(tr.tai(at) == tai(before, at));
}

// A pair known nearly as badly as a count can say, fed to a filter that is behind it: the sum
// cannot be held, and nothing is claimed.
TEST(gps_tai_bounded, an_error_that_cannot_be_summed_is_no_claim)
{
    SimClocks sim;
    auto tr = fed_typed(sim, 80, GOOD);
    GpsTaiPairQuality const vast{.accuracy = UNBOUNDED_ACCURACY - Nanoseconds{1}, .drift_bound_ppb = 0, .epoch = 7};
    EXPECT_TRUE(vast.is_bounded());
    EXPECT_TRUE(
        tr.add_sample(GptpClock0::from_ns(sim.master_at(20.0)), UtcClock::from_ns(sim.utc_at(20.0) + 400'000), vast).has_value());
    EXPECT_TRUE(off_the_pair(tr, sim, 20.0, 400'000) > 100'000);
    EXPECT_FALSE(tr.snapshot().pair.is_bounded());
    EXPECT_FALSE(tr.tai(GptpClock0::from_ns(sim.master_at(20.0)))->is_bounded());
}

// The error is the last pair's, not the best pair's: the system clock got worse.
TEST(gps_tai_bounded, a_later_pair_known_less_well_widens_the_error)
{
    SimClocks sim;
    auto tr = fed_typed(sim, 80, GOOD);
    GpsTaiPairQuality const worse{.accuracy = std::chrono::milliseconds{20}, .drift_bound_ppb = 15'000, .epoch = 7};
    EXPECT_TRUE(tr.add_sample(GptpClock0::from_ns(sim.master_at(20.0)), UtcClock::from_ns(sim.utc_at(20.0)), worse).has_value());
    EXPECT_EQ(tr.tai(GptpClock0::from_ns(sim.master_at(20.0)))->accuracy.count(), 20'000'000 + off_the_pair(tr, sim, 20.0));
}

// A pair fed as counts says nothing of its quality: the time is given, no accuracy claimed.
TEST(gps_tai_bounded, a_pair_fed_as_counts_claims_no_accuracy)
{
    SimClocks sim;
    auto tr = fed_typed(sim, 80, GOOD);
    tr.add_sample(sim.master_at(20.0), sim.utc_at(20.0));
    auto const bounded = tr.tai(GptpClock0::from_ns(sim.master_at(20.0)));
    EXPECT_TRUE(bounded.has_value());
    EXPECT_FALSE(bounded->is_bounded());
    EXPECT_EQ(TaiClock::to_ns(bounded->time), tr.tai_ns(sim.master_at(20.0)));
}

// A pair whose reader claimed nothing, and a time too far from the pair to subtract, are unbounded.
TEST(gps_tai_bounded, an_unbounded_pair_or_an_unholdable_span_is_unbounded)
{
    SimClocks sim;
    auto const unknown = fed_typed(sim, 8, GpsTaiPairQuality{});
    EXPECT_TRUE(unknown.tai(GptpClock0::from_ns(sim.master_at(1.75)))->accuracy == UNBOUNDED_ACCURACY);

    GpsTaiSnapshot snap = fed_typed(sim, 8, GOOD).snapshot();
    EXPECT_TRUE(tai_accuracy(snap, snap.last_master_ns) == snap.pair.accuracy);
    EXPECT_TRUE(snap.pair.is_bounded() && (snap.pair.accuracy >= Nanoseconds{1'500'000}));
    snap.last_master_ns = INT64_MAX;
    EXPECT_TRUE(tai_accuracy(snap, INT64_MIN) == UNBOUNDED_ACCURACY);  // the span does not fit
    snap.last_master_ns = INT64_MIN;
    EXPECT_TRUE(tai_accuracy(snap, 0) == UNBOUNDED_ACCURACY);  // nor does its size
    // An accuracy below zero is no accuracy: nothing is claimed from it.
    GpsTaiPairQuality const negative{.accuracy = Nanoseconds{-1}, .drift_bound_ppb = 15'000, .epoch = 0};
    EXPECT_FALSE(negative.is_bounded());
    snap = fed_typed(sim, 8, negative).snapshot();
    EXPECT_TRUE(tai_accuracy(snap, snap.last_master_ns + 1'000'000'000) == UNBOUNDED_ACCURACY);
    snap.pair.accuracy = Nanoseconds{-1};  // a snapshot made by hand
    EXPECT_TRUE(tai_accuracy(snap, snap.last_master_ns + 1'000'000'000) == UNBOUNDED_ACCURACY);
}

// The snapshot another thread evaluates gives what the translator gives, and a reset forgets the pair.
TEST(gps_tai_bounded, the_snapshot_gives_the_same_and_a_reset_forgets_the_pair)
{
    SimClocks sim;
    auto tr = fed_typed(sim, 80, GOOD);
    auto const at = GptpClock0::from_ns(sim.master_at(21.0));
    EXPECT_TRUE(tai(tr.snapshot(), at) == tr.tai(at));
    EXPECT_TRUE((tr.snapshot().pair.drift_bound_ppb == GOOD.drift_bound_ppb) && (tr.snapshot().pair.epoch == GOOD.epoch));
    tr.reset();
    EXPECT_FALSE(tr.tai(at).has_value());
    EXPECT_FALSE(tr.snapshot().pair.is_bounded());
}

// The quality of a reading is the clock's uncertainty at the instant it was read, its drift
// bound and its timeline.
TEST(gps_tai_bounded, a_pairs_quality_is_the_clocks_at_the_instant_read)
{
    using statusbar::realtime::ClockQuality;
    using statusbar::realtime::MonotonicRawClock;
    ClockQuality const clock{
        .synced_at = MonotonicRawClock::from_ns(10'000'000'000),
        .bound_at_sync = Nanoseconds{800'000},
        .epoch = 3,
        .drift_bound_ppb = 15'000,
        .time_source = statusbar::realtime::TimeSource::ntp};
    auto const quality = GpsTaiPairQuality::of(clock, MonotonicRawClock::from_ns(12'000'000'000));
    EXPECT_EQ(quality.accuracy.count(), std::int64_t{800'000 + 30'000});
    EXPECT_EQ(quality.drift_bound_ppb, clock.drift_bound_ppb);
    EXPECT_EQ(quality.epoch, std::uint64_t{3});
    EXPECT_FALSE(GpsTaiPairQuality::of(ClockQuality{}, MonotonicRawClock::from_ns(0)).is_bounded());
}

TEST_MAIN(statusbar_ptpclient, ptpclient_tai_translator_test)
