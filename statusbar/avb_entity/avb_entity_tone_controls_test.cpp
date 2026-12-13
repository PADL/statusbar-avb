// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_tone_controls.hpp"

#include "statusbar/atdecc/atdecc_aem_control_accessors.hpp"
#include "statusbar/atdecc/atdecc_aem_control_values.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_aem_units.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/dsp/dsp_constants.hpp"
#include "statusbar/dsp/dsp_oscillator.hpp"
#include "statusbar/dsp/dsp_vec.hpp"
#include "statusbar/test/test.hpp"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <numbers>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

using namespace statusbar;
using namespace statusbar::avb_entity;

namespace {

constexpr uint32_t RATE = 96'000;
constexpr double RATE_RECIP = 1.0 / static_cast<double>(RATE);

/// Whether @p a is within @p tolerance of @p b.
template <typename T>
auto near(T const a, T const b, T const tolerance) -> bool
{
    return std::abs(a - b) <= tolerance;
}

/// The next @p count frames of @p bank: eight tones each, interleaved.
auto play(ToneBank& bank, size_t const count) -> std::vector<float>
{
    std::vector<float> frames(count * ToneBank::TONES);
    for (size_t i = 0; i < count; ++i) {
        store_tone_frame(bank(), std::span{frames}.subspan(i * ToneBank::TONES, ToneBank::TONES));
    }
    return frames;
}

/// Tone @p tone's samples out of the interleaved @p frames.
auto tone_of(std::span<float const> const frames, size_t const tone) -> std::vector<float>
{
    std::vector<float> samples(frames.size() / ToneBank::TONES);
    for (size_t i = 0; i < samples.size(); ++i) {
        samples[i] = frames[(i * ToneBank::TONES) + tone];
    }
    return samples;
}

/// A bank of eight tones, tone n at (n + 1) * 500 Hz and (n + 1) / 10 of full scale, each a part of a turn ahead.
auto eight_tones() -> ToneBank
{
    ToneBank bank{};
    for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
        auto const n = static_cast<float>(tone + 1);
        bank.set(tone, RATE_RECIP, 500.0F * n, 0.1F * n, 0.5 * static_cast<double>(tone));
    }
    return bank;
}

/// The frequency of the tone in @p samples, in hertz: its whole cycles, from the first time the signal
/// goes from below zero to zero or above to the last time, over the samples they take.
auto frequency_of(std::span<float const> const samples) -> double
{
    size_t rises = 0;
    size_t first = 0;
    size_t last = 0;
    for (size_t i = 1; i < samples.size(); ++i) {
        if (samples[i - 1] < 0.0F && samples[i] >= 0.0F) {
            first = rises == 0 ? i : first;
            last = i;
            ++rises;
        }
    }
    return rises < 2 ? 0.0 : static_cast<double>(rises - 1) * static_cast<double>(RATE) / static_cast<double>(last - first);
}

/// The peak amplitude of the sine in @p samples, from its mean square: a sine of amplitude A has A * A / 2.
/// Right when @p samples hold whole cycles, where the largest sample may fall short of the peak.
auto amplitude_of(std::span<float const> const samples) -> float
{
    double sum = 0.0;
    for (float const s : samples) {
        sum += static_cast<double>(s) * static_cast<double>(s);
    }
    return static_cast<float>(std::sqrt(2.0 * sum / static_cast<double>(samples.size())));
}

/// A CONTROL descriptor of one LINEAR_FLOAT value @p current in @p unit, as READ_DESCRIPTOR gives it.
auto float_control(float const current, atdecc::aem::ControlUnits const unit) -> std::vector<uint8_t>
{
    atdecc::aem::LinearValueEntry<float> entry{};
    entry.set_minimum(-1000.0F);
    entry.set_maximum(100'000.0F);
    entry.set_default_value(current);
    entry.set_current(current);
    entry.unit = unit;
    std::array<atdecc::aem::LinearValueEntry<float>, 1> const entries{entry};
    atdecc::aem::DescriptorControl control{};
    EXPECT_TRUE(atdecc::aem::init_linear<float>(control, std::span<atdecc::aem::LinearValueEntry<float> const>{entries}));
    std::vector<uint8_t> octets(sizeof(control));
    span_store(std::span<uint8_t>{octets}, control);
    octets.resize(control.wire_size());
    return octets;
}

/// A CONTROL descriptor of one LINEAR_UINT8 value @p current in @p unit, as READ_DESCRIPTOR gives it.
auto octet_control(uint8_t const current, atdecc::aem::ControlUnits const unit) -> std::vector<uint8_t>
{
    atdecc::aem::LinearValueEntry<uint8_t> entry{};
    entry.set_maximum(255);
    entry.set_current(current);
    entry.unit = unit;
    std::array<atdecc::aem::LinearValueEntry<uint8_t>, 1> const entries{entry};
    atdecc::aem::DescriptorControl control{};
    EXPECT_TRUE(atdecc::aem::init_linear<uint8_t>(control, std::span<atdecc::aem::LinearValueEntry<uint8_t> const>{entries}));
    std::vector<uint8_t> octets(sizeof(control));
    span_store(std::span<uint8_t>{octets}, control);
    octets.resize(control.wire_size());
    return octets;
}

constexpr atdecc::aem::ControlUnits NO_UNIT{0, atdecc::aem::UNIT_CODE_UNITLESS};

/// A quarter of the step of a 24-bit sample, full scale being 1: 2^-25.
constexpr double QUARTER_OF_A_24_BIT_STEP = 1.0 / static_cast<double>(1U << 25U);

/// Tone @p tone's phase at its start in the precision runs: each a part of a turn ahead of the last.
auto start_phase(size_t const tone) -> double
{
    return 0.4 * static_cast<double>(tone);
}

/// The amplitude of a sine at @p w radians a sample whose two samples in a row are @p y then @p next: a
/// sine of amplitude A keeps y * y + next * next - 2 cos(w) y next equal to (A sin w) squared.
auto level_of(double const y, double const next, double const w) -> double
{
    return std::sqrt((next * next) + (y * y) - (2.0 * std::cos(w) * y * next)) / std::sin(w);
}

/// The phase of a sine at @p w radians a sample whose two samples in a row are @p y then @p next: that of
/// @p next.
auto phase_of(double const y, double const next, double const w) -> double
{
    return std::atan2(next * std::sin(w), (next * std::cos(w)) - y);
}

/// What a run of a bank's unit sines showed against exact sines.
struct Precision
{
    /// The largest difference of a sample from the exact sine's.
    double sample_error{0.0};
    /// The largest change of a tone's level from the start to the end.
    double level_change{0.0};
    /// The largest difference of a tone's frequency from its own, in hertz, from its phase at the end.
    double frequency_error_hz{0.0};
};

/// Eight tones of one frequency, each from its own phase, at a sample rate, held sample by sample against
/// the exact sine computed in double precision: tone t's sample n is sin((n + 1) w + its phase).
class PrecisionRun
{
  public:
    PrecisionRun(double const rate, float const hz)
        : w_{dsp::constants::two_pi<double>() * static_cast<double>(hz) * (1.0 / rate)}
    {
        for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
            bank_.set(tone, 1.0 / rate, hz, 1.0F, start_phase(tone));
        }
    }

    /// The next sample of every tone, held against the exact sine.
    void take()
    {
        auto const frame = bank_.unit();
        for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
            take(tone, dsp::get_flattened_item(frame, tone));
        }
        ++n_;
    }

    /// What the run showed, @p seconds of samples after its start.
    [[nodiscard]] auto result(double const seconds) const -> Precision
    {
        Precision shown{.sample_error = sample_error_};
        for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
            double const level = level_of(before_.at(tone), last_.at(tone), w_);
            shown.level_change = std::max(shown.level_change, std::abs(level - start_level_.at(tone)));
            double const hz = std::abs(phase_error(tone)) / (dsp::constants::two_pi<double>() * seconds);
            shown.frequency_error_hz = std::max(shown.frequency_error_hz, hz);
        }
        return shown;
    }

  private:
    void take(size_t const tone, double const y)
    {
        double const exact = std::sin((static_cast<double>(n_ + 1) * w_) + start_phase(tone));
        sample_error_ = std::max(sample_error_, std::abs(y - exact));
        start_level_.at(tone) = n_ == 1 ? level_of(last_.at(tone), y, w_) : start_level_.at(tone);
        before_.at(tone) = last_.at(tone);
        last_.at(tone) = y;
    }

    /// How far tone @p tone's phase at its last sample is from the exact sine's, in radians.
    [[nodiscard]] auto phase_error(size_t const tone) const -> double
    {
        double const exact = (static_cast<double>(n_) * w_) + start_phase(tone);
        return std::remainder(phase_of(before_.at(tone), last_.at(tone), w_) - exact, dsp::constants::two_pi<double>());
    }

    ToneBank bank_{};
    double w_;
    size_t n_{0};
    double sample_error_{0.0};
    std::array<double, ToneBank::TONES> start_level_{};
    std::array<double, ToneBank::TONES> before_{};
    std::array<double, ToneBank::TONES> last_{};
};

/// Ten seconds of eight tones of @p hz at @p rate, held against the exact sine.
auto precision_over_ten_seconds(double const rate, float const hz) -> Precision
{
    PrecisionRun run{rate, hz};
    for (size_t n = 0; n < static_cast<size_t>(10.0 * rate); ++n) {
        run.take();
    }
    return run.result(10.0);
}

}  // namespace

// The model compiler makes a symbol's code from its name (python/aemxml/flatten.py). These are the codes
// it gave the first tone's controls in examples/audio-tones-aaf.json, CONTROL 1 and CONTROL 2.
static_assert(symbol_code(TONE_SYMBOLS[0].frequency_hz) == 0xE5B7CCCCU);
static_assert(symbol_code(TONE_SYMBOLS[0].gain_dbfs) == 0xFDB8EDC6U);

TEST(tone_controls, a_tones_symbols_say_its_number_its_quantity_and_its_unit)
{
    EXPECT_TRUE(TONE_SYMBOLS[0].frequency_hz == "tone_1_frequency_hz");
    EXPECT_TRUE(TONE_SYMBOLS[0].gain_dbfs == "tone_1_gain_dbfs");
    EXPECT_TRUE(TONE_SYMBOLS[0].mute == "tone_1_mute");
    EXPECT_TRUE(TONE_SYMBOLS[7].frequency_hz == "tone_8_frequency_hz");
    EXPECT_TRUE(TONE_SYMBOLS[7].gain_dbfs == "tone_8_gain_dbfs");
    EXPECT_TRUE(TONE_SYMBOLS[7].mute == "tone_8_mute");
}

// IEEE 1722.1-2021 7.3.5.3: "Zero (0) is used to indicate unmuted, and 255 is used to indicate muted."
static_assert(tone_mute_payload(std::array<uint8_t, 1>{0}) == std::optional<bool>{false});
static_assert(tone_mute_payload(std::array<uint8_t, 1>{255}) == std::optional<bool>{true});
static_assert(!tone_mute_payload(std::array<uint8_t, 1>{1}).has_value());
static_assert(!tone_mute_payload(std::array<uint8_t, 1>{254}).has_value());
static_assert(!tone_mute_payload(std::array<uint8_t, 2>{0, 255}).has_value());
static_assert(!tone_mute_payload(std::span<uint8_t const>{}).has_value());

TEST(tone_controls, a_mute_is_read_from_a_control_of_one_octet_with_no_unit_that_holds_0_or_255)
{
    EXPECT_TRUE(tone_mute_current(octet_control(0, NO_UNIT)) == std::optional<bool>{false});
    EXPECT_TRUE(tone_mute_current(octet_control(255, NO_UNIT)) == std::optional<bool>{true});
    // Another number, a unit, a multiplier, another value type, and too few octets.
    EXPECT_FALSE(tone_mute_current(octet_control(7, NO_UNIT)).has_value());
    EXPECT_FALSE(tone_mute_current(octet_control(255, atdecc::aem::ControlUnits{0, atdecc::aem::UNIT_CODE_HERTZ})).has_value());
    EXPECT_FALSE(tone_mute_current(octet_control(255, atdecc::aem::ControlUnits{3, atdecc::aem::UNIT_CODE_UNITLESS})).has_value());
    EXPECT_FALSE(tone_mute_current(float_control(255.0F, NO_UNIT)).has_value());
    auto const muted = octet_control(255, NO_UNIT);
    EXPECT_FALSE(tone_mute_current(std::span<uint8_t const>{muted}.first(50)).has_value());
}

TEST(tone_controls, a_muted_tone_sounds_at_nothing_and_keeps_its_gain_for_when_it_is_unmuted)
{
    ToneLevels levels{};
    EXPECT_EQ(levels.set_amplitude(2, 0.5F), 0.5F);
    EXPECT_EQ(levels.set_muted(2, true), 0.0F);
    EXPECT_TRUE(levels.muted(2));
    // A gain set while muted is kept, and no other tone is muted with it.
    EXPECT_EQ(levels.set_amplitude(2, 0.25F), 0.0F);
    EXPECT_EQ(levels.set_amplitude(3, 0.75F), 0.75F);
    EXPECT_FALSE(levels.muted(3));
    EXPECT_EQ(levels.set_muted(2, false), 0.25F);
    EXPECT_EQ(levels.sounding(2), 0.25F);
    EXPECT_EQ(levels.sounding(3), 0.75F);
}

TEST(tone_controls, full_scale_is_0_dbfs_and_each_20_db_below_it_is_a_tenth)
{
    EXPECT_TRUE(near(amplitude_of_dbfs(0.0F), 1.0F, 1e-6F));
    EXPECT_TRUE(near(amplitude_of_dbfs(-20.0F), 0.1F, 1e-6F));
    EXPECT_TRUE(near(amplitude_of_dbfs(-40.0F), 0.01F, 1e-7F));
    EXPECT_TRUE(near(amplitude_of_dbfs(-6.0206F), 0.5F, 1e-5F));
    EXPECT_EQ(amplitude_of_dbfs(-std::numeric_limits<float>::infinity()), 0.0F);
}

TEST(tone_controls, a_tone_plays_a_frequency_above_zero_and_below_half_the_sample_rate)
{
    EXPECT_TRUE(tone_frequency_plays(1000.0F, RATE));
    EXPECT_TRUE(tone_frequency_plays(0.5F, RATE));
    EXPECT_TRUE(tone_frequency_plays(47'999.0F, RATE));
    EXPECT_FALSE(tone_frequency_plays(48'000.0F, RATE));
    EXPECT_FALSE(tone_frequency_plays(0.0F, RATE));
    EXPECT_FALSE(tone_frequency_plays(-1000.0F, RATE));
    EXPECT_FALSE(tone_frequency_plays(std::numeric_limits<float>::infinity(), RATE));
    EXPECT_FALSE(tone_frequency_plays(std::numeric_limits<float>::quiet_NaN(), RATE));
}

TEST(tone_controls, a_tone_has_a_level_at_or_below_full_scale)
{
    EXPECT_TRUE(tone_level_plays(0.0F));
    EXPECT_TRUE(tone_level_plays(-100.0F));
    EXPECT_FALSE(tone_level_plays(0.1F));
    EXPECT_FALSE(tone_level_plays(std::numeric_limits<float>::quiet_NaN()));
}

TEST(tone_controls, a_set_control_gives_one_float_in_network_order)
{
    std::array<uint8_t, 4> const thousand{0x44, 0x7A, 0x00, 0x00};  // 1000.0 as IEEE 754 single precision
    auto const value = tone_control_payload(thousand);
    EXPECT_TRUE(value.has_value());
    EXPECT_EQ(value.value_or(0.0F), 1000.0F);
    std::array<uint8_t, 4> const minus_twenty{0xC1, 0xA0, 0x00, 0x00};
    EXPECT_EQ(tone_control_payload(minus_twenty).value_or(0.0F), -20.0F);

    std::array<uint8_t, 8> const two_values{};
    EXPECT_FALSE(tone_control_payload(two_values).has_value());
    EXPECT_FALSE(tone_control_payload(std::span<uint8_t const>{thousand}.first(3)).has_value());
    EXPECT_FALSE(tone_control_payload({}).has_value());
}

TEST(tone_controls, the_current_value_is_read_from_a_control_of_one_float_in_the_unit)
{
    auto const hertz = float_control(440.0F, atdecc::aem::ControlUnits{0, atdecc::aem::UNIT_CODE_HERTZ});
    EXPECT_EQ(tone_control_current(hertz, atdecc::aem::UNIT_CODE_HERTZ).value_or(0.0F), 440.0F);
    auto const dbfs = float_control(-12.5F, atdecc::aem::ControlUnits{0, atdecc::aem::UNIT_CODE_DBFS});
    EXPECT_EQ(tone_control_current(dbfs, atdecc::aem::UNIT_CODE_DBFS).value_or(0.0F), -12.5F);
}

TEST(tone_controls, a_control_of_another_unit_multiplier_type_or_count_is_not_read)
{
    // Hertz asked for as dBFS, and kilohertz (a multiplier of 3) asked for as hertz.
    auto const hertz = float_control(440.0F, atdecc::aem::ControlUnits{0, atdecc::aem::UNIT_CODE_HERTZ});
    EXPECT_FALSE(tone_control_current(hertz, atdecc::aem::UNIT_CODE_DBFS).has_value());
    auto const kilohertz = float_control(1.0F, atdecc::aem::ControlUnits{3, atdecc::aem::UNIT_CODE_HERTZ});
    EXPECT_FALSE(tone_control_current(kilohertz, atdecc::aem::UNIT_CODE_HERTZ).has_value());

    // One LINEAR_UINT8 value (an IDENTIFY control), and two LINEAR_FLOAT values.
    atdecc::aem::DescriptorControl identify{};
    std::array<atdecc::aem::LinearValueEntry<uint8_t>, 1> const one_octet{};
    EXPECT_TRUE(atdecc::aem::init_linear<uint8_t>(identify, std::span<atdecc::aem::LinearValueEntry<uint8_t> const>{one_octet}));
    std::vector<uint8_t> octets(sizeof(identify));
    span_store(std::span<uint8_t>{octets}, identify);
    EXPECT_FALSE(tone_control_current(octets, atdecc::aem::UNIT_CODE_UNITLESS).has_value());

    atdecc::aem::LinearValueEntry<float> entry{};
    entry.unit = atdecc::aem::ControlUnits{0, atdecc::aem::UNIT_CODE_HERTZ};
    std::array<atdecc::aem::LinearValueEntry<float>, 2> const pair{entry, entry};
    atdecc::aem::DescriptorControl two{};
    EXPECT_TRUE(atdecc::aem::init_linear<float>(two, std::span<atdecc::aem::LinearValueEntry<float> const>{pair}));
    span_store(std::span<uint8_t>{octets}, two);
    EXPECT_FALSE(tone_control_current(octets, atdecc::aem::UNIT_CODE_HERTZ).has_value());

    // Fewer octets than a CONTROL descriptor's fixed part.
    EXPECT_FALSE(tone_control_current(std::span<uint8_t const>{hertz}.first(50), atdecc::aem::UNIT_CODE_HERTZ).has_value());
}

TEST(tone_controls, the_targets_keep_each_tones_frequency_and_amplitude_apart)
{
    ToneTargets targets{};
    for (size_t tone = 0; tone < MAX_TONE_CONTROLS; ++tone) {
        targets.set_frequency(tone, 100.0F * static_cast<float>(tone + 1));
        targets.set_amplitude(tone, 0.1F * static_cast<float>(tone + 1));
    }
    for (size_t tone = 0; tone < MAX_TONE_CONTROLS; ++tone) {
        EXPECT_EQ(targets.frequency(tone), 100.0F * static_cast<float>(tone + 1));
        EXPECT_EQ(targets.amplitude(tone), 0.1F * static_cast<float>(tone + 1));
    }
}

// The tones' sample is two vectors of four floats. Their oscillator's sample, coefficient and state are
// eight doubles, which the bank gives before their levels.
static_assert(sizeof(ToneFrame) == 8 * sizeof(float));
static_assert(dsp::simd_size<ToneFrame>::value == 2);
static_assert(dsp::simd_flattened_size<ToneFrame>::value == 8);
static_assert(sizeof(ToneFrame64) == 8 * sizeof(double));
static_assert(dsp::simd_flattened_size<ToneFrame64>::value == 8);
static_assert(std::is_same_v<decltype(dsp::Oscillator<ToneFrame64>::State::z1_), ToneFrame64>);
static_assert(std::is_same_v<decltype(std::declval<ToneBank&>().unit()), ToneFrame64>);
static_assert(std::is_same_v<decltype(std::declval<ToneBank&>()()), ToneFrame>);

TEST(tone_controls, a_frame_of_doubles_is_made_single_precision_tone_by_tone)
{
    ToneFrame64 frame{};
    for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
        dsp::set_flattened_item(frame, 0.1 * static_cast<double>(tone + 1), tone);
    }
    auto const single = tone_frame_of(frame);
    for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
        EXPECT_EQ(dsp::get_flattened_item(single, tone), static_cast<float>(0.1 * static_cast<double>(tone + 1)));
    }
}

// In double precision a 20 Hz tone keeps its frequency to well under a millionth of a hertz; a float
// coefficient would put it as much as 0.35 Hz off at 96 kHz. Ten seconds of every tone stay on the exact
// sine to a quarter of a 24-bit sample's step: what is left is the double coefficient's own rounding,
// which moves a 20 Hz tone by under a billionth of a hertz.
TEST(tone_controls, the_oscillator_holds_each_tone_to_the_exact_sine_in_double_precision)
{
    for (double const rate : {48'000.0, 96'000.0}) {
        for (float const hz : {20.0F, 1000.0F, 20'000.0F}) {
            auto const shown = precision_over_ten_seconds(rate, hz);
            EXPECT_TRUE(shown.sample_error < QUARTER_OF_A_24_BIT_STEP);
            EXPECT_TRUE(shown.frequency_error_hz < 1e-6);
            EXPECT_TRUE(shown.level_change < 1e-9);
        }
    }
}

TEST(tone_controls, a_sample_is_made_single_precision_and_then_given_its_tones_level)
{
    auto bank = eight_tones();
    auto alike = eight_tones();
    bank.aim(3, bank.frequency_hz(3), 0.0F);  // muted: its level is nothing
    alike.aim(3, alike.frequency_hz(3), 0.0F);
    for (int i = 0; i < 1000; ++i) {
        auto const heard = bank();
        auto const unit = alike.unit();
        for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
            auto const single = static_cast<float>(dsp::get_flattened_item(unit, tone));
            EXPECT_EQ(dsp::get_flattened_item(heard, tone), single * bank.amplitude(tone));
        }
    }
    EXPECT_EQ(bank.amplitude(3), 0.0F);
}

TEST(tone_controls, a_frame_is_stored_tone_0_first_and_as_many_tones_as_there_is_room_for)
{
    ToneFrame frame{};
    for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
        dsp::set_flattened_item(frame, static_cast<float>(tone + 1), tone);
    }
    std::array<float, 8> all{};
    store_tone_frame(frame, all);
    EXPECT_TRUE((all == std::array<float, 8>{1.0F, 2.0F, 3.0F, 4.0F, 5.0F, 6.0F, 7.0F, 8.0F}));

    std::array<float, 8> some{};
    store_tone_frame(frame, std::span{some}.first(6));
    EXPECT_TRUE((some == std::array<float, 8>{1.0F, 2.0F, 3.0F, 4.0F, 5.0F, 6.0F, 0.0F, 0.0F}));
    store_tone_frame(frame, std::span<float>{});
}

// Twelve channels are the eight tones of the first bank and the first four of the second.
TEST(tone_controls, the_channels_after_the_eighth_are_the_tones_of_the_next_bank)
{
    std::array<ToneBank, 2> banks{};
    std::array<ToneBank, 2> apart{};
    for (size_t ch = 0; ch < 16; ++ch) {
        auto const hz = 300.0F * static_cast<float>(ch + 1);
        banks.at(ch / 8).set(ch % 8, RATE_RECIP, hz, 0.5F, 0.1 * static_cast<double>(ch));
        apart.at(ch / 8).set(ch % 8, RATE_RECIP, hz, 0.5F, 0.1 * static_cast<double>(ch));
    }
    for (int frame = 0; frame < 500; ++frame) {
        std::array<float, 12> out{};
        store_tone_banks(banks, out);
        std::array<float, 8> first{};
        std::array<float, 8> second{};
        store_tone_frame(apart[0](), first);
        store_tone_frame(apart[1](), second);
        EXPECT_TRUE(std::ranges::equal(std::span{out}.first(8), first));
        EXPECT_TRUE(std::ranges::equal(std::span{out}.subspan(8), std::span{second}.first(4)));
    }
    // With room for fewer channels than the first bank has, the second bank's tones go nowhere.
    std::array<float, 6> few{};
    store_tone_banks(banks, few);
    std::array<float, 8> first{};
    store_tone_frame(apart[0](), first);
    EXPECT_TRUE(std::ranges::equal(few, std::span{first}.first(6)));
}

TEST(tone_controls, each_of_the_eight_tones_of_a_bank_has_its_own_frequency_and_level)
{
    auto bank = eight_tones();
    auto const second = play(bank, RATE);
    for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
        auto const n = static_cast<double>(tone + 1);
        auto const samples = tone_of(second, tone);
        // Single precision: the frequency to a part in a thousand, the level to a part in a hundred.
        EXPECT_TRUE(near(frequency_of(samples), 500.0 * n, 0.5 * n));
        EXPECT_TRUE(near(static_cast<double>(amplitude_of(samples)), 0.1 * n, 0.001 * n));
        EXPECT_EQ(bank.frequency_hz(tone), 500.0F * static_cast<float>(tone + 1));
        EXPECT_EQ(bank.amplitude(tone), 0.1F * static_cast<float>(tone + 1));
    }
}

TEST(tone_controls, a_tone_begins_at_its_phase)
{
    ToneBank bank{};
    // A quarter of a turn: the tone's first sample is one sample past its peak.
    bank.set(3, RATE_RECIP, 1000.0F, 1.0F, std::numbers::pi / 2.0);
    bank.set(4, RATE_RECIP, 1000.0F, 1.0F, 0.0);
    auto const first = play(bank, 1);
    double const w = 2.0 * std::numbers::pi * 1000.0 * RATE_RECIP;
    EXPECT_TRUE(near(static_cast<double>(first[3]), std::cos(w), 1e-5));
    EXPECT_TRUE(near(static_cast<double>(first[4]), std::sin(w), 1e-5));
}

TEST(tone_controls, a_tone_never_set_is_silent)
{
    ToneBank bank{};
    bank.set(0, RATE_RECIP, 1000.0F, 0.5F, 0.0);
    auto const frames = play(bank, 1000);
    for (size_t tone = 1; tone < ToneBank::TONES; ++tone) {
        EXPECT_EQ(amplitude_of(tone_of(frames, tone)), 0.0F);
    }
    EXPECT_TRUE(amplitude_of(tone_of(frames, 0)) > 0.4F);
}

TEST(tone_controls, a_bank_aimed_at_what_it_is_plays_on_untouched)
{
    auto aimed = eight_tones();
    auto left = eight_tones();
    for (int packet = 0; packet < 100; ++packet) {
        for (size_t tone = 0; tone < ToneBank::TONES; ++tone) {
            aimed.aim(tone, aimed.frequency_hz(tone), aimed.amplitude(tone));
        }
        EXPECT_TRUE(play(aimed, 12) == play(left, 12));
    }
}

TEST(tone_controls, another_frequency_moves_its_tone_and_no_other)
{
    auto aimed = eight_tones();
    auto left = eight_tones();
    (void)play(aimed, 777);
    (void)play(left, 777);
    aimed.aim(5, 440.0F, aimed.amplitude(5));
    EXPECT_EQ(aimed.frequency_hz(5), 440.0F);
    auto const heard = play(aimed, RATE);
    auto const other = play(left, RATE);

    EXPECT_TRUE(near(frequency_of(tone_of(heard, 5)), 440.0, 0.5));
    EXPECT_TRUE(near(amplitude_of(tone_of(heard, 5)), 0.6F, 0.006F));
    for (size_t const tone : {size_t{0}, size_t{4}, size_t{6}, size_t{7}}) {
        EXPECT_TRUE(tone_of(heard, tone) == tone_of(other, tone));
    }
}

TEST(tone_controls, another_level_moves_its_tone_from_the_next_sample_and_no_other)
{
    auto aimed = eight_tones();
    auto left = eight_tones();
    (void)play(aimed, 777);
    (void)play(left, 777);
    aimed.aim(2, aimed.frequency_hz(2), 0.6F);
    EXPECT_EQ(aimed.amplitude(2), 0.6F);
    auto const heard = play(aimed, RATE);
    auto const other = play(left, RATE);

    // Tone 2 was at 0.3: the same samples, each twice as large, from the first one on.
    auto const louder = tone_of(heard, 2);
    auto const as_it_was = tone_of(other, 2);
    for (size_t i = 0; i < 100; ++i) {
        EXPECT_TRUE(near(louder[i], 2.0F * as_it_was[i], 1e-6F));
    }
    EXPECT_TRUE(near(frequency_of(louder), 1500.0, 1.5));
    for (size_t const tone : {size_t{0}, size_t{1}, size_t{3}, size_t{7}}) {
        EXPECT_TRUE(tone_of(heard, tone) == tone_of(other, tone));
    }
}

TEST_MAIN(statusbar_avb_entity, avb_entity_tone_controls_test)
