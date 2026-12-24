// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// InputMix tests: a talker's packets handed in channel by channel, placed on the media clock's grid,
// and added to this entity's packets D samples after they were presented; a talker on another clock
// muted, and played again once it holds still. Pure: no sockets, no threads, no clock but the media
// clock the tests drive on synthetic time.

#include "statusbar/avb_entity/avb_entity_input_mix.hpp"

#include "statusbar/test/test.hpp"

#include <algorithm>
#include <climits>
#include <cmath>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <random>
#include <span>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

constexpr uint32_t RATE = 96'000;
constexpr size_t CH = 8;
constexpr uint32_t PACKET = 12;
constexpr uint64_t START_NS = 1'000'000'000'000ULL;
constexpr uint64_t OFFSET_NS = 2'000'000;  // the presentation offset this entity sends with
constexpr int64_t D = 96;                  // 1 ms at 96 kHz
/// How far ahead of this entity's packet the talker's packet presents: it arrives 1.3 ms ahead of its
/// time, this entity makes its packets 2 ms ahead.
constexpr int64_t TALKER_AHEAD = -67;

/// The model's stream inputs: @p aaf AAF inputs of eight channels, and a CRF input, which is not mixed.
auto inputs(size_t const aaf) -> StreamSpecs
{
    StreamSpecs specs;
    for (size_t i = 0; i < aaf; ++i) {
        StreamSpec spec{};
        spec.index = static_cast<uint16_t>(i);
        spec.format.kind = StreamKind::aaf;
        spec.format.channels = CH;
        specs.push_back(spec);
    }
    StreamSpec crf{};
    crf.index = static_cast<uint16_t>(aaf);
    crf.format.kind = StreamKind::crf;
    specs.push_back(crf);
    return specs;
}

/// The talker's sample @p index of channel @p ch: distinct for each, and small enough that no sum clips.
auto talker_sample(int64_t const index, size_t const ch) -> float
{
    int64_t const n = ((index * static_cast<int64_t>(CH)) + static_cast<int64_t>(ch)) % 4001;
    return static_cast<float>(n - 2000) / 8000.0F;
}

/// The talker's sample @p index of channel @p ch as the mix adds it: ducked by its input gain.
auto heard(int64_t const index, size_t const ch) -> float
{
    return talker_sample(index, ch) * InputMix::INPUT_GAIN;
}

auto config(uint32_t const steady_blocks) -> InputMix::Config
{
    return InputMix::Config{.delay_ns = 1'000'000, .window_frames = 256, .lock_bound_ns = 0, .steady_blocks = steady_blocks};
}

/// This entity's media clock and its mix, with a talker on input 0: each step() a packet of this
/// entity's, made of @p audio_level (silence by default) and mixed.
class Bench
{
  public:
    Bench(double const r, uint32_t const steady_blocks)
        : r_{r}
        , mix_{inputs(1), CH, RATE, config(steady_blocks), std::pmr::get_default_resource()}
        , audio_(CH * InputMix::MAX_BLOCK_FRAMES, 0.0F)
    {
        (void)clock_.advance(START_NS, r_, PACKET);  // anchored: the talker's packets have a grid to fall on
    }

    /// The talker's packet of samples [@p first, @p first + frames), presented @p phase_ns off the
    /// grid, handed in channel by channel.
    void talk(int64_t const first, int64_t const phase_ns = 0, size_t const frames = PACKET, size_t const skip = CH)
    {
        auto const pts = static_cast<int64_t>(clock_.timestamp_for(static_cast<uint64_t>(first))) + phase_ns;
        for (size_t ch = 0; ch < CH; ++ch) {
            if (ch == skip) {
                continue;
            }
            std::vector<float> s(frames);
            for (size_t i = 0; i < frames; ++i) {
                s[i] = talker_sample(first + static_cast<int64_t>(i), ch);
            }
            if (counted_) {
                mix_.on_channel(0, static_cast<uint8_t>(ch), s, pts);
            } else {
                mix_.on_channel(0, static_cast<uint8_t>(ch), s, avtp::Nanoseconds{pts});
            }
        }
    }

    /// Whether talk() hands each presentation time as a count of nanoseconds, the older form.
    void hand_counts(bool const counted) { counted_ = counted; }

    /// The first index of the packet step() makes next.
    [[nodiscard]] auto next_index() const -> int64_t { return static_cast<int64_t>(clock_.samples_emitted()); }

    /// One packet of this entity's: its first index and what mix() handed back.
    auto step() -> std::pair<int64_t, std::vector<float>>
    {
        auto const e = clock_.advance(clock_.due_ns(PACKET), r_, PACKET);
        auto const audio = std::span<float const>{audio_}.first(e.samples * CH);
        auto const out = mix_.mix(clock_, e.first_index, audio, e.samples);
        last_was_audio_ = out.data() == audio.data();
        return {static_cast<int64_t>(e.first_index), std::vector<float>(out.begin(), out.end())};
    }

    void set_level(float const level) { std::ranges::fill(audio_, level); }
    [[nodiscard]] auto handed_back_audio() const noexcept -> bool { return last_was_audio_; }
    auto mix() -> InputMix& { return mix_; }
    auto clock() -> ptpclient::MediaClockGenerator& { return clock_; }

  private:
    double r_;
    ptpclient::MediaClockGenerator clock_{
        ptpclient::MediaClockGenerator::Config{.sample_rate_hz = RATE, .presentation_offset_ns = OFFSET_NS}};
    InputMix mix_;
    std::vector<float> audio_;
    bool last_was_audio_{false};
    bool counted_{false};
};

/// The samples of @p out (a packet beginning at @p first) that are not the talker's sample @p shift
/// earlier than D before them, ducked by the mix's input gain.
auto mismatches(int64_t const first, std::vector<float> const& out, int64_t const shift = 0) -> size_t
{
    size_t wrong = 0;
    for (size_t i = 0; i < out.size() / CH; ++i) {
        for (size_t ch = 0; ch < CH; ++ch) {
            wrong += out[(i * CH) + ch] == heard(first + static_cast<int64_t>(i) - D - shift, ch) ? 0U : 1U;
        }
    }
    return wrong;
}

/// The samples of @p out (a packet beginning at @p first) whose talker sample, D before them, is in
/// [@p lo, @p hi): added to @p silent when every channel of one is silence, and to the return when one
/// that is not is not the talker's sample.
auto wrong_around(int64_t const first, std::vector<float> const& out, int64_t const lo, int64_t const hi, size_t& silent) -> size_t
{
    size_t wrong = 0;
    for (size_t i = 0; i < out.size() / CH; ++i) {
        int64_t const from = first + static_cast<int64_t>(i) - D;
        auto const frame = std::span<float const>{out}.subspan(i * CH, CH);
        bool const held_back = from >= lo && from < hi;
        silent += held_back && std::ranges::all_of(frame, [](float const s) { return s == 0.0F; }) ? 1U : 0U;
        for (size_t ch = 0; !held_back && ch < CH; ++ch) {
            wrong += frame[ch] == heard(from, ch) ? 0U : 1U;
        }
    }
    return wrong;
}

/// Whether every sample of @p out is @p value.
auto all_of(std::vector<float> const& out, float const value) -> bool
{
    return std::ranges::all_of(out, [value](float const s) { return s == value; });
}

}  // namespace

// The defining property: on a shared media clock each of the talker's samples is played exactly D
// samples after it was presented, at the clock's nominal rate and 0.1 % either way.
TEST(input_mix, each_input_sample_plays_exactly_d_later)
{
    for (double const r : {1.0, 1.001, 0.999}) {
        Bench bench{r, 8};
        size_t checked = 0;
        size_t wrong = 0;
        for (int k = 0; k < 2'000; ++k) {
            bench.talk(bench.next_index() + TALKER_AHEAD);
            auto const [first, out] = bench.step();
            if (k > 40) {  // locked, and the samples D back were all sent
                wrong += mismatches(first, out);
                checked += out.size();
            }
        }
        EXPECT_EQ(wrong, size_t{0});
        EXPECT_TRUE(checked > 100'000);
        auto const counts = bench.mix().counts(0);
        EXPECT_TRUE(counts.locked);
        EXPECT_EQ(counts.lock_losses, uint64_t{0});
        EXPECT_EQ(counts.frames_late, uint64_t{0});
        EXPECT_EQ(bench.mix().clips(), uint64_t{0});
    }
}

// A talker whose samples stand a steady part of a period off this entity's grid, either way, keeps their
// places: the phase its first packet had is taken off every packet's presentation time.
TEST(input_mix, an_input_off_the_grid_plays_on_it)
{
    for (int64_t const phase_ns : {int64_t{4'000}, int64_t{-4'000}}) {  // of a period of 10'417 ns
        Bench bench{1.0, 8};
        size_t wrong = 0;
        for (int k = 0; k < 200; ++k) {
            bench.talk(bench.next_index() + TALKER_AHEAD, phase_ns);
            auto const [first, out] = bench.step();
            wrong += k > 40 ? mismatches(first, out) : 0U;
        }
        EXPECT_EQ(wrong, size_t{0});
        EXPECT_TRUE(bench.mix().counts(0).locked);
    }
}

// A presentation time handed as a count of nanoseconds is the same time: a talker that drifts across
// the grid, loses lock and comes back plays sample for sample what it plays handed as a duration,
// and counts the same.
TEST(input_mix, a_time_handed_as_a_count_plays_the_same)
{
    Bench typed{1.0, 8};
    Bench counted{1.0, 8};
    counted.hand_counts(true);
    size_t differing = 0;
    for (int k = 0; k < 600; ++k) {
        int64_t const phase_ns = (k > 200 && k < 400) ? (k - 200) * 60 : 0;  // out past the bound, then back
        typed.talk(typed.next_index() + TALKER_AHEAD, phase_ns);
        counted.talk(counted.next_index() + TALKER_AHEAD, phase_ns);
        differing += typed.step() == counted.step() ? 0U : 1U;
    }
    EXPECT_EQ(differing, size_t{0});
    auto const a = typed.mix().counts(0);
    auto const b = counted.mix().counts(0);
    EXPECT_TRUE(a.lock_losses > 0);  // the drift was seen
    EXPECT_TRUE(a.locked);
    EXPECT_EQ(a.lock_losses, b.lock_losses);
    EXPECT_EQ(a.blocks_muted, b.blocks_muted);
    EXPECT_EQ(a.frames_written, b.frames_written);
    EXPECT_EQ(a.frames_late, b.frames_late);
    EXPECT_EQ(b.locked, a.locked);
}

// A channel that never comes plays silence, though the pipe's slot its packet is gathered in held
// a full packet before (the pipe's slots are reused every 16 packets).
TEST(input_mix, a_channel_that_never_comes_is_silent)
{
    constexpr size_t MISSING = 3;
    Bench bench{1.0, 8};
    size_t silent = 0;
    size_t played = 0;
    for (int k = 0; k < 400; ++k) {
        bool const skipping = k >= 200;
        bench.talk(bench.next_index() + TALKER_AHEAD, 0, PACKET, skipping ? MISSING : CH);
        auto const [first, out] = bench.step();
        if (k < 240) {  // the packets with every channel are still being played
            continue;
        }
        for (size_t i = 0; i < out.size() / CH; ++i) {
            silent += out[(i * CH) + MISSING] == 0.0F ? 1U : 0U;
            played += out[(i * CH) + MISSING - 1] == heard(first + static_cast<int64_t>(i) - D, MISSING - 1) ? 1U : 0U;
        }
    }
    EXPECT_EQ(silent, size_t{160 * PACKET});
    EXPECT_EQ(played, size_t{160 * PACKET});
}

// Packets that arrive in bunches, and presentation times a few hundred nanoseconds off the grid, as a
// talker's recovered clock leaves them: nothing is lost, and every sample keeps its place.
TEST(input_mix, jitter_within_the_margin_costs_nothing)
{
    Bench bench{1.0, 8};
    std::mt19937 rng{42};
    std::uniform_int_distribution<int64_t> off_grid{-300, 300};
    std::vector<int64_t> held;
    size_t wrong = 0;
    for (int k = 0; k < 2'000; ++k) {
        held.push_back(bench.next_index() + TALKER_AHEAD);
        if (k % 2 == 1) {  // every other wake, two packets at once
            for (int64_t const first : held) {
                bench.talk(first, off_grid(rng));
            }
            held.clear();
        }
        auto const [first, out] = bench.step();
        wrong += k > 40 ? mismatches(first, out) : 0U;
    }
    EXPECT_EQ(wrong, size_t{0});
    auto const counts = bench.mix().counts(0);
    EXPECT_EQ(counts.frames_late, uint64_t{0});
    EXPECT_EQ(counts.lock_losses, uint64_t{0});
    EXPECT_EQ(counts.blocks_dropped, uint64_t{0});
    EXPECT_TRUE(counts.fill_min > 0 && counts.fill_max < 256);
}

// A packet that comes after its read point is counted as late and plays as silence; the packets
// around it play as before.
TEST(input_mix, a_late_packet_is_counted_and_silent)
{
    Bench bench{1.0, 8};
    std::optional<int64_t> late_first;
    size_t wrong = 0;
    size_t silent = 0;
    for (int k = 0; k < 400; ++k) {
        int64_t const first = bench.next_index() + TALKER_AHEAD;
        if (k == 200) {
            late_first = first;  // held back five packets: past its read point when it comes
        } else {
            bench.talk(first);
        }
        if (k == 205) {
            bench.talk(*late_first);
        }
        auto const [at, out] = bench.step();
        // Until a packet is held back: an index no packet reaches, with room for a packet after it.
        int64_t const lo = late_first.value_or(INT64_MAX - static_cast<int64_t>(PACKET));
        wrong += k > 40 ? wrong_around(at, out, lo, lo + static_cast<int64_t>(PACKET), silent) : 0U;
    }
    EXPECT_EQ(bench.mix().counts(0).frames_late, uint64_t{PACKET});
    EXPECT_EQ(silent, size_t{PACKET});
    EXPECT_EQ(wrong, size_t{0});
}

// A talker on another clock (100 ppm fast) drifts across the grid: the input is muted once its phase
// has moved past the bound, and counted. When the talker locks again (its phase holds still, most of
// a sample off), the input plays again and every sample keeps one place: D after the sample it
// lies nearest, or the one after it, as the phase was when the input was last taken as steady. Any
// change of place happened while it was muted.
TEST(input_mix, a_drifting_input_is_muted_and_recovers)
{
    Bench bench{1.0, 8};
    double drift_ns = 0.0;
    size_t muted_packets = 0;
    for (int k = 0; k < 600; ++k) {  // 75 ms at 100 ppm: 7.5 us of drift, past the 2.6 us bound
        drift_ns += 125'000.0 * 1e-4;
        bench.talk(bench.next_index() + TALKER_AHEAD, std::llround(drift_ns));
        auto const [at, out] = bench.step();
        muted_packets += k > 40 && bench.handed_back_audio() ? 1U : 0U;
    }
    auto const drifting = bench.mix().counts(0);
    EXPECT_TRUE(drifting.lock_losses >= 1);
    EXPECT_TRUE(drifting.blocks_muted > 0);
    EXPECT_TRUE(muted_packets > 0);
    // Locked again, 7.5 us late.
    auto const held = std::llround(drift_ns);
    std::optional<int64_t> shift;
    size_t wrong = 0;
    for (int k = 0; k < 400; ++k) {
        bench.talk(bench.next_index() + TALKER_AHEAD, held);
        auto const [at, out] = bench.step();
        if (k > 40 && !shift) {
            shift = mismatches(at, out, 0) == 0 ? 0 : 1;
        }
        wrong += k > 40 ? mismatches(at, out, *shift) : 0U;
    }
    EXPECT_EQ(wrong, size_t{0});
    EXPECT_TRUE(bench.mix().counts(0).locked);
    EXPECT_EQ(bench.mix().counts(0).lock_losses, drifting.lock_losses);
}

// An input plays only once its phase has held for steady_blocks packets: by default 800, 100 ms. The
// first packet is the reference, so the 800th plays.
TEST(input_mix, an_input_plays_after_its_steady_packets)
{
    Bench bench{1.0, 800};
    size_t first_played = 0;
    for (size_t k = 0; k < 1'000 && first_played == 0; ++k) {
        bench.talk(bench.next_index() + TALKER_AHEAD);
        (void)bench.step();
        first_played = bench.handed_back_audio() ? 0 : k;
    }
    EXPECT_EQ(first_played, size_t{799});
}

// The sum is clamped to full scale, and each clamped sample counted.
TEST(input_mix, clipping_is_clamped_and_counted)
{
    Bench bench{1.0, 8};
    bench.set_level(0.95F);
    uint64_t over = 0;
    for (int k = 0; k < 200; ++k) {
        bench.talk(bench.next_index() + TALKER_AHEAD);
        auto const [at, out] = bench.step();
        for (size_t i = 0; k > 40 && i < out.size(); ++i) {
            float const want = 0.95F + heard(at + static_cast<int64_t>(i / CH) - D, i % CH);
            over += want > 1.0F ? 1U : 0U;
            EXPECT_TRUE(out[i] == std::fmin(want, 1.0F));
        }
    }
    EXPECT_TRUE(over > 0);
    EXPECT_TRUE(bench.mix().clips() >= over);
}

// With nothing received, mix() hands back the very audio it was given: the entity's output is what
// it was before there was a mix. A model with no AAF input mixes nothing at all.
TEST(input_mix, with_no_input_the_audio_is_handed_back_untouched)
{
    Bench bench{1.0, 8};
    bench.set_level(0.25F);
    for (int k = 0; k < 100; ++k) {
        auto const [at, out] = bench.step();
        EXPECT_TRUE(bench.handed_back_audio());
        EXPECT_TRUE(all_of(out, 0.25F));
    }
    InputMix none{inputs(0), CH, RATE, InputMix::Config{}, std::pmr::get_default_resource()};
    EXPECT_EQ(none.inputs(), size_t{0});
    std::vector<float> const audio(CH * PACKET, 0.5F);
    EXPECT_TRUE(none.mix(bench.clock(), 0, audio, PACKET).data() == audio.data());
}

// A model's AAF inputs are mixed and its CRF input is not; each input has its own buffer.
TEST(input_mix, the_models_aaf_inputs_are_the_ones_mixed)
{
    InputMix mix{inputs(2), CH, RATE, InputMix::Config{}, std::pmr::get_default_resource()};
    EXPECT_EQ(mix.inputs(), size_t{2});
    EXPECT_EQ(mix.stream_index(1), uint16_t{1});
    EXPECT_EQ(mix.delay_frames(), D);
    EXPECT_EQ(mix.lock_bound_ns(), int64_t{2604});
    nanoavb::MemoryMap map;
    mix.map_memory(map, "mix");
    EXPECT_TRUE(map.total() > 2 * 256 * CH * sizeof(float));
}

TEST_MAIN(statusbar_avb_entity, avb_entity_input_mix_test)
