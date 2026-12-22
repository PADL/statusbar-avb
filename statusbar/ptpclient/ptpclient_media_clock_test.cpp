// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// Unit tests for MediaClockGenerator: deterministic, GPS-rate-pinned, jitter-free
// AVTP presentation timestamps from a free-running sample counter.

#include "statusbar/ptpclient/ptpclient_media_clock.hpp"

#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/realtime/realtime_scaled_rate.hpp"
#include "statusbar/seeded_random/seeded_random.hpp"
#include "statusbar/test/test.hpp"
#include "statusbar/test/test_seed.hpp"

#include <chrono>
#include <cmath>
#include <cstdint>
#include <random>
#include <utility>
#include <vector>

using namespace statusbar::ptpclient;

namespace {
constexpr double k_nominal_96k = 1e9 / 96000.0;                 // 10416.6667 ns/sample
constexpr std::uint64_t k_base = 1'780'000'000'000'000'000ULL;  // GPS-like gPTP epoch
constexpr std::uint64_t k_wake_ns = 125'000;                    // 12 samples @ 96 kHz (gPTP)

using Rate = MediaClockGenerator::Rate;
using statusbar::realtime::GptpClock0;

/// The ratio @p rate stands for, worked out apart from the generator.
[[nodiscard]] double ratio_of(Rate const rate)
{
    return 1.0 + std::ldexp(static_cast<double>(rate.scaled()), -34);
}

[[nodiscard]] GptpClock0::time_point gptp_at(std::uint64_t const ns)
{
    return GptpClock0::from_ns(static_cast<std::int64_t>(ns));
}

/// A rate within 1000 ppm either way, to the ppb.
[[nodiscard]] Rate drawn_rate(statusbar::SeededRandom& rng)
{
    double const ppb = static_cast<double>(rng.below(2'000'001)) - 1'000'000.0;
    return *statusbar::realtime::rate_from_ratio<34>(1.0 + (ppb * 1e-9));
}

/// A gPTP step of 1 s to a minute, either way.
[[nodiscard]] std::int64_t drawn_step_ns(statusbar::SeededRandom& rng)
{
    std::int64_t const size = std::int64_t{1'000'000'000} * (1 + rng.below(60));
    return (rng.below(2) == 0) ? size : -size;
}

/// A day of wakes 50 ms apart, each up to 5 us early or late, with a new
/// rate each second and a gPTP step every eight hours, so the phase grows
/// for hours between them. The wakes are well inside STEP_THRESHOLD_NS, so
/// only the drawn steps are steps.
class DrawnDay
{
  public:
    static constexpr std::int64_t TICKS = 1'728'000;
    static constexpr std::uint64_t STEPS = 3;
    // 50 ms is 4800 samples at 96 kHz and 4805 with the rate 1000 ppm below
    // one: a tick emits at most one more than nominal, so nominal is that.
    static constexpr std::uint32_t NOMINAL = 4'805;

    explicit DrawnDay(std::uint64_t const seed)
        : rng_{seed}
    {}

    /// Tick @p k's wake, its rate and step drawn first.
    [[nodiscard]] std::uint64_t wake_ns(std::int64_t const k)
    {
        rate_ = ((k % 20) == 0) ? drawn_rate(rng_) : rate_;
        stepped_ns_ += ((k % 576'000) == 575'999) ? drawn_step_ns(rng_) : 0;
        std::int64_t const late_ns = static_cast<std::int64_t>(rng_.below(10'001)) - 5'000;
        return k_base + static_cast<std::uint64_t>((k * 50'000'000) + stepped_ns_ + late_ns);
    }

    [[nodiscard]] Rate rate() const noexcept { return rate_; }

  private:
    statusbar::SeededRandom rng_;
    Rate rate_{};
    std::int64_t stepped_ns_ = 0;
};

/// A generator driven by the old forms and one by the typed forms.
struct GeneratorPair
{
    MediaClockGenerator old_forms;
    MediaClockGenerator typed;
};

/// Whether the two present the packet's first sample and the next packet's
/// at the same time, and find the same index near the latter.
[[nodiscard]] bool presents_alike(GeneratorPair const& g, MediaClockGenerator::Emit const e)
{
    std::uint64_t const next = e.first_index + e.samples;
    std::uint64_t const next_ns = g.old_forms.timestamp_for(next);
    bool const same_first = g.typed.presentation_for(e.first_index) == gptp_at(g.old_forms.timestamp_for(e.first_index));
    bool const same_next = g.typed.presentation_for(next) == gptp_at(next_ns);
    bool const same_index = g.typed.index_for(gptp_at(next_ns + 3'000)) == g.old_forms.index_for(next_ns + 3'000);
    return same_first && same_next && same_index;
}

/// One tick of both: whether they emit the same, present alike and give the
/// same time for the next packet.
[[nodiscard]] bool tick_alike(GeneratorPair& g, std::uint64_t const wake_ns, Rate const rate)
{
    auto const a = g.old_forms.advance(wake_ns, ratio_of(rate), DrawnDay::NOMINAL);
    auto const b = g.typed.advance(gptp_at(wake_ns), rate, DrawnDay::NOMINAL);
    bool const same_emit = (a.samples == b.samples) && (a.first_index == b.first_index);
    bool const same_due = g.typed.due(DrawnDay::NOMINAL) == gptp_at(g.old_forms.due_ns(DrawnDay::NOMINAL));
    return same_emit && same_due && presents_alike(g, b);
}
}  // namespace

// The typed forms convert and call the old ones: told the ratio a Rate
// stands for, the old forms give the same, to the sample and the
// nanosecond, through a day of jittery wakes, rate changes and steps.
TEST(media_clock_generator, the_typed_forms_give_what_the_old_ones_do_for_a_day)
{
    DrawnDay day{statusbar::test::seed()};
    GeneratorPair g{};
    int wrong = 0;
    for (std::int64_t k = 0; k < DrawnDay::TICKS; ++k) {
        std::uint64_t const wake = day.wake_ns(k);
        wrong += static_cast<int>(!tick_alike(g, wake, day.rate()));
    }
    EXPECT_EQ(wrong, 0);
    EXPECT_EQ(g.typed.step_count(), DrawnDay::STEPS);
}

// 1000 ppm fast, a word clock pulled 0.1 %: a RateOffset cannot hold it, and
// the media clock's Rate can.
TEST(media_clock_generator, a_typed_rate_past_what_802_1as_carries_is_followed)
{
    EXPECT_FALSE(statusbar::realtime::rate_from_ratio(1.001).has_value());
    Rate const rate = *statusbar::realtime::rate_from_ratio<34>(1.001);
    MediaClockGenerator mcg{};
    auto const e = mcg.advance(gptp_at(k_base), rate, 12);
    EXPECT_EQ(mcg.ns_per_sample(), k_nominal_96k * ratio_of(rate));
    EXPECT_EQ((mcg.presentation_for(e.first_index + 96'000) - mcg.presentation_for(e.first_index)).count(), 1'001'000'000);
}

TEST(media_clock_generator, the_typed_index_for_inverts_presentation_for_and_due_is_one_offset_early)
{
    MediaClockGenerator mcg{};
    auto const e = mcg.advance(gptp_at(k_base), *statusbar::realtime::rate_from_ratio<34>(1.000045), 12);
    int wrong = 0;
    for (std::uint64_t n = e.first_index; n <= e.first_index + e.samples; ++n) {
        wrong += static_cast<int>(mcg.index_for(mcg.presentation_for(n)) != static_cast<std::int64_t>(n));
    }
    EXPECT_EQ(wrong, 0);
    EXPECT_EQ(mcg.due(12), mcg.presentation_for(e.first_index + e.samples + 12) - std::chrono::milliseconds{1});
}

// The defining property: a JITTERY wake input must yield SMOOTH, near-linear
// presentation timestamps -- that is the whole point (an audio interface recovers its
// media clock from these and warbles if they jitter).
TEST(media_clock_generator, deterministic_timestamps_reject_wake_jitter)
{
    constexpr double r = 1.000045;  // +45 ppm GPS ratio
    MediaClockGenerator mcg{MediaClockGenerator::Config{.sample_rate_hz = 96000.0, .presentation_offset_ns = 1'000'000}};

    std::mt19937 rng{777};
    std::normal_distribution<double> jitter{0.0, 60.0};  // 60 ns RMS wake jitter

    std::vector<std::pair<double, double>> pts;  // (sample_index, ts - base)
    for (int k = 0; k < 4000; ++k) {
        auto const gptp = k_base + static_cast<std::uint64_t>(std::llround((static_cast<double>(k) * k_wake_ns) + jitter(rng)));
        auto const e = mcg.advance(gptp, r, 12);
        if (k >= 500 && e.samples > 0) {  // post-warmup
            auto const ts = mcg.timestamp_for(e.first_index);
            pts.emplace_back(static_cast<double>(e.first_index), static_cast<double>(ts - k_base));
        }
    }

    // Least-squares line ts = a + b*index; the residual RMS is the OUTPUT jitter.
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    auto const n = static_cast<double>(pts.size());
    for (auto const& [x, y] : pts) {
        sx += x;
        sy += y;
        sxx += x * x;
        sxy += x * y;
    }
    double const b = ((n * sxy) - (sx * sy)) / ((n * sxx) - (sx * sx));
    double const a = (sy - (b * sx)) / n;
    double ss = 0;
    for (auto const& [x, y] : pts) {
        double const resid = y - (a + (b * x));
        ss += resid * resid;
    }
    double const resid_rms = std::sqrt(ss / n);

    EXPECT_TRUE(resid_rms < 15.0);                           // 60 ns in -> < 15 ns out
    EXPECT_TRUE(std::fabs(b - (k_nominal_96k * r)) < 0.01);  // slope == nominal * r
}

// The rate must be pinned to the GPS ratio, not the local PHC rate.
TEST(media_clock_generator, rate_pinned_to_gps_ratio)
{
    constexpr double r = 1.000100;  // +100 ppm
    MediaClockGenerator mcg{};
    for (int k = 0; k < 50; ++k) {
        mcg.advance(k_base + (static_cast<std::uint64_t>(k) * k_wake_ns), r, 12);
    }
    EXPECT_TRUE(std::fabs(mcg.ns_per_sample() - (k_nominal_96k * r)) < 1e-9);
    EXPECT_TRUE(std::fabs(mcg.ratio() - r) < 1e-12);
}

// Production must be paced to the GPS rate, and the newest sample's presentation
// stays ~one presentation-offset (1 ms) ahead of the wake -- so the offset does
// not slowly drain even though the timer ticks at the PHC rate.
TEST(media_clock_generator, gps_rate_pacing_and_offset)
{
    constexpr double r = 1.000045;
    constexpr double slope = k_nominal_96k * r;
    MediaClockGenerator mcg{MediaClockGenerator::Config{.sample_rate_hz = 96000.0, .presentation_offset_ns = 1'000'000}};

    constexpr int ticks = 8000;  // ~1 s of gPTP
    std::uint64_t total = 0;
    for (int k = 0; k < ticks; ++k) {
        auto const e = mcg.advance(k_base + (static_cast<std::uint64_t>(k) * k_wake_ns), r, 12);
        total += e.samples;
    }
    // Total tracks GPS samples up to the LAST wake: (ticks-1)*wake / slope.
    double const expected = (static_cast<double>(ticks - 1) * k_wake_ns) / slope;
    EXPECT_TRUE(std::fabs(static_cast<double>(total) - expected) < 5.0);

    // Newest emitted sample presents ~1 ms (one offset) ahead of the last wake.
    auto const gptp_last = k_base + (static_cast<std::uint64_t>(ticks - 1) * k_wake_ns);
    auto const ts_latest = mcg.timestamp_for(mcg.samples_emitted() - 1);
    auto const ahead = static_cast<std::int64_t>(ts_latest - gptp_last);
    bool const offset_ok = ahead > 950'000 && ahead < 1'050'000;  // ~1 ms +/- a packet
    EXPECT_TRUE(offset_ok);
}

// At a fixed anchor, timestamp_for() is exactly linear in the sample index
// (the per-sample step is the GPS-pinned slope, +/- 1 ns rounding).
// Packets run at the times due_ns() gives carry 12 samples each, whatever r is, and those times step
// by 12 samples of the media clock: 125 us of gPTP time at r = 1, more or less as r differs. Run
// on a 125 us grid of gPTP time instead, the same clock at r = 1.001 sends a packet of 11 now and
// then to keep up.
TEST(media_clock_generator, packets_run_when_due_carry_one_packets_samples_on_the_media_clocks_grid)
{
    for (double const r : {1.0, 1.001, 0.999}) {
        MediaClockGenerator mc{};
        (void)mc.advance(1'000'000'000ULL, r, 12);
        for (int k = 0; k < 2000; ++k) {
            std::uint64_t const due = mc.due_ns(12);
            std::uint64_t const before = mc.samples_emitted() == 0 ? 0 : mc.timestamp_for(mc.samples_emitted());
            EXPECT_EQ(mc.advance(due, r, 12).samples, 12U);
            auto const step = static_cast<double>(mc.timestamp_for(mc.samples_emitted()) - before);
            EXPECT_TRUE(std::abs(step - (12.0 * 1e9 / 96000.0 * r)) < 2.0);
        }
    }
    MediaClockGenerator gptp_grid{};
    (void)gptp_grid.advance(1'000'000'000ULL, 1.001, 12);
    bool short_packet = false;
    for (std::uint64_t k = 1; k <= 2000; ++k) {
        short_packet = short_packet || gptp_grid.advance(1'000'000'000ULL + (k * 125'000ULL), 1.001, 12).samples == 11U;
    }
    EXPECT_TRUE(short_packet);
}

TEST(media_clock_generator, timestamp_is_linear_in_index)
{
    constexpr double r = 1.000045;
    MediaClockGenerator mcg{};
    for (int k = 0; k < 200; ++k) {
        mcg.advance(k_base + (static_cast<std::uint64_t>(k) * k_wake_ns), r, 12);
    }
    auto const i0 = mcg.samples_emitted();
    auto const t0 = mcg.timestamp_for(i0);
    auto const t1 = mcg.timestamp_for(i0 + 1);
    auto const t1000 = mcg.timestamp_for(i0 + 1000);
    EXPECT_TRUE(std::llabs(static_cast<std::int64_t>(t1 - t0) - std::llround(k_nominal_96k * r)) <= 1);
    EXPECT_TRUE(std::llabs(static_cast<std::int64_t>(t1000 - t0) - std::llround(1000.0 * k_nominal_96k * r)) <= 1);
}

// The presentation phase is carried as integer ns + a [0,1) float fractional, so
// it must stay accurate over a LONG run (the float never holds the growing
// magnitude). After ~25 s of ticks the newest sample is still ~one offset ahead
// of the wake and the per-packet step is still exactly the slope.
TEST(media_clock_generator, long_run_float_accumulator_stays_accurate)
{
    constexpr double r = 1.000037;
    constexpr double slope = k_nominal_96k * r;
    MediaClockGenerator mcg{MediaClockGenerator::Config{.sample_rate_hz = 96000.0, .presentation_offset_ns = 1'000'000}};

    constexpr int ticks = 200'000;  // ~25 s of gPTP wakes
    for (int k = 0; k < ticks; ++k) {
        mcg.advance(k_base + (static_cast<std::uint64_t>(k) * k_wake_ns), r, 12);
    }

    // Pacing still holds the newest sample ~1 ms ahead of the last wake (no slow
    // float drift draining the offset).
    auto const gptp_last = k_base + (static_cast<std::uint64_t>(ticks - 1) * k_wake_ns);
    auto const ts_latest = mcg.timestamp_for(mcg.samples_emitted() - 1);
    auto const ahead = static_cast<std::int64_t>(ts_latest - gptp_last);
    EXPECT_TRUE(ahead > 950'000 && ahead < 1'050'000);

    // One packet's step is still exactly the slope after the long run.
    auto const i0 = mcg.samples_emitted();
    auto const step = static_cast<std::int64_t>(mcg.timestamp_for(i0 + 12) - mcg.timestamp_for(i0));
    EXPECT_TRUE(std::llabs(step - std::llround(12.0 * slope)) <= 1);
}

// index_for() is timestamp_for() backwards: over a long run, at r = 1 and 0.1 % either way, every
// sample of the last packets and of packets well before them maps back to its own index, and a time
// between two samples maps to the nearer.
TEST(media_clock_generator, index_for_inverts_timestamp_for)
{
    for (double const r : {1.0, 1.001, 0.999}) {
        MediaClockGenerator mc{};
        for (std::uint64_t k = 0; k < 100'000; ++k) {  // 12.5 s of packets
            (void)mc.advance(k_base + (k * k_wake_ns), r, 12);
        }
        auto const last = static_cast<std::int64_t>(mc.samples_emitted());
        for (std::int64_t n = last - 20'000; n < last + 200; ++n) {
            EXPECT_EQ(mc.index_for(mc.timestamp_for(static_cast<std::uint64_t>(n))), n);
        }
        auto const t = mc.timestamp_for(static_cast<std::uint64_t>(last - 5));
        auto const period = static_cast<std::uint64_t>(mc.ns_per_sample());
        EXPECT_EQ(mc.index_for(t + (period / 3)), last - 5);
        EXPECT_EQ(mc.index_for(t + ((2 * period) / 3)), last - 4);
    }
}

// Every whole nanosecond the fractional phase carries is a place timestamp_for() rounds: across
// a run of packets whose phase carries, each sample still maps back to itself.
TEST(media_clock_generator, index_for_holds_across_the_fraction_carrying)
{
    MediaClockGenerator mc{};
    for (std::uint64_t k = 0; k < 3; ++k) {
        (void)mc.advance(k_base + (k * k_wake_ns), 1.000037, 12);
    }
    for (std::uint64_t k = 3; k < 3'000; ++k) {
        auto const e = mc.advance(k_base + (k * k_wake_ns), 1.000037, 12);
        for (std::uint64_t i = e.first_index; i < e.first_index + e.samples; ++i) {
            EXPECT_EQ(mc.index_for(mc.timestamp_for(i)), static_cast<std::int64_t>(i));
        }
    }
}

// A re-anchor moves the grid onto the new timeline, and the indexes carry on: a time on the new
// timeline maps to the index the packet after the step has, and to none of the old timeline's.
TEST(media_clock_generator, index_for_follows_a_reanchor)
{
    MediaClockGenerator mc{};
    for (std::uint64_t k = 0; k < 100; ++k) {
        (void)mc.advance(k_base + (k * k_wake_ns), 1.0, 12);
    }
    std::uint64_t const jumped = k_base + (100ULL * k_wake_ns) + 10'000'000'000ULL;
    auto const e = mc.advance(jumped, 1.0, 12);
    EXPECT_EQ(mc.step_count(), std::uint64_t{1});
    EXPECT_EQ(mc.index_for(mc.timestamp_for(e.first_index)), static_cast<std::int64_t>(e.first_index));
    EXPECT_EQ(mc.index_for(jumped + 1'000'000), static_cast<std::int64_t>(e.first_index));
}

// A time before the anchor's first sample is a negative index, not one wrapped past 2^63.
TEST(media_clock_generator, index_for_before_the_anchor_is_negative)
{
    MediaClockGenerator mc{};
    (void)mc.advance(k_base, 1.0, 12);
    auto const first = mc.timestamp_for(0);
    EXPECT_EQ(mc.index_for(first - (96ULL * 10'417ULL)), std::int64_t{-96});
}

//
// Main test runner
//

// A gPTP timeline step (GM reboot / epoch reset) must re-anchor, not slow-catch-up.
// Forward jump: without re-anchoring the phase crawls at +1 sample/tick and emits
// dead-epoch timestamps for seconds; here the very next packet is on the new epoch.
TEST(media_clock_generator, reanchors_on_forward_gptp_step)
{
    constexpr std::uint64_t offset = 1'000'000;
    MediaClockGenerator mcg{MediaClockGenerator::Config{.sample_rate_hz = 96000.0, .presentation_offset_ns = offset}};
    for (int k = 0; k < 100; ++k) {
        mcg.advance(k_base + (static_cast<std::uint64_t>(k) * k_wake_ns), 1.0, 12);
    }
    EXPECT_EQ(mcg.step_count(), std::uint64_t{0});  // normal ticks never trip the step detector

    // GM reboot bumped the epoch by 10 s beyond the expected next wake.
    std::uint64_t const jumped = k_base + (100ULL * k_wake_ns) + 10'000'000'000ULL;
    auto const e = mcg.advance(jumped, 1.0, 12);
    EXPECT_EQ(mcg.step_count(), std::uint64_t{1});
    EXPECT_EQ(e.samples, std::uint32_t{12});                       // emits nominal, not a clamped catch-up
    EXPECT_EQ(mcg.timestamp_for(e.first_index), jumped + offset);  // on the NEW epoch
}

// Backward jump: the buggy path underflowed and clamped want to 0 -> stream stalled.
TEST(media_clock_generator, reanchors_on_backward_gptp_step)
{
    constexpr std::uint64_t offset = 1'000'000;
    MediaClockGenerator mcg{MediaClockGenerator::Config{.sample_rate_hz = 96000.0, .presentation_offset_ns = offset}};
    for (int k = 0; k < 100; ++k) {
        mcg.advance(k_base + (static_cast<std::uint64_t>(k) * k_wake_ns), 1.0, 12);
    }
    // The GM timeline reset to a much smaller epoch (5 s earlier).
    std::uint64_t const n_before = mcg.samples_emitted();
    std::uint64_t const reset = k_base - 5'000'000'000ULL;
    auto const e = mcg.advance(reset, 1.0, 12);
    EXPECT_EQ(mcg.step_count(), std::uint64_t{1});
    EXPECT_EQ(e.samples, std::uint32_t{12});  // keeps emitting -- the bug stalled at 0
    EXPECT_EQ(mcg.timestamp_for(e.first_index), reset + offset);
    // first_index stays monotonic across the re-anchor (n_ is not reset to 0).
    EXPECT_EQ(e.first_index, n_before);
}

TEST_MAIN(statusbar_ptpclient, ptpclient_media_clock_test)
