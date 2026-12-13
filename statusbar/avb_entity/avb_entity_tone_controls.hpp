#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_tone_controls.hpp
/// @brief A tone's frequency and level, set through CONTROL descriptors while it plays.
///
/// An entity with a sine oscillator for each channel lets a controller set each tone through three CONTROLs
/// of its model, which it finds by their symbols (TONE_SYMBOLS), tone n counted from 1:
///
///   tone_<n>_frequency_hz   the tone's frequency in hertz: control type FREQUENCY, "used to specify the
///                           frequency of a receiver, transmitter or signal generator", whose "unit field's
///                           code is HERTZ" (IEEE 1722.1-2021 7.3.5.66);
///   tone_<n>_gain_dbfs      the tone's peak level in dBFS, 0 dBFS being full scale: control type GAIN,
///                           whose unit is "one of the level and loudness quantities" (7.3.5.5), here DBFS;
///   tone_<n>_mute           the tone silenced: control type MUTE, "a boolean value implemented using a
///                           CONTROL_LINEAR_UINT8 value type", where "Zero (0) is used to indicate unmuted,
///                           and 255 is used to indicate muted" (7.3.5.3).
///
/// The first two are each one LINEAR_FLOAT value with a multiplier of 0, so the number on the wire is the
/// number of hertz or of dBFS. A muted tone keeps its frequency and its gain, and has them again when it is
/// unmuted. The code is a menu and the model the selection: a tone whose model has no such control, or one
/// of another value type or unit, plays as the entity was configured, and is never muted.
///
/// The tones are made eight at a time (ToneBank). The oscillator runs in double precision: its coefficient
/// and its state are ToneFrame64, eight doubles, and one multiply and one subtract of that type make the
/// next sample of all eight tones as unit sines. A float coefficient would put a tone off its frequency for
/// as long as it plays, by up to 0.35 Hz at 20 Hz and 0.007 Hz at 1 kHz at 96 kHz, and float state lets
/// its level wander; in double both are far below anything a 24-bit sample can show. Each sample is then
/// made single precision, a ToneFrame of two vectors of four floats, and only then given each tone's level,
/// its gain and its mute, in float.
///
/// Two threads meet here. A SET_CONTROL is handled on the reactor thread and writes ToneTargets; the media
/// thread reads the targets once for each packet and aims its ToneBank at them. The oscillator is the
/// simplest there is and a change is made in the simplest way: a new frequency seeds the tone's oscillator
/// again at the phase the tone started with, and a new level is in force from the next sample. Either one
/// may put a step in the signal.

#include "statusbar/atdecc/atdecc_aem_control_accessors.hpp"
#include "statusbar/atdecc/atdecc_aem_control_values.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/atdecc/atdecc_aem_units.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/dsp/dsp_oscillator.hpp"
#include "statusbar/dsp/dsp_vec.hpp"
#include "statusbar/ieee/ieee.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string_view>

namespace statusbar::avb_entity {

/// The tones a model can give controls to: the channels of the widest Milan Base audio format.
inline constexpr size_t MAX_TONE_CONTROLS = 8;

/// The symbols of one tone's three CONTROLs.
struct ToneSymbols
{
    std::string_view frequency_hz;
    std::string_view gain_dbfs;
    std::string_view mute;
};

/// TONE_SYMBOLS[n - 1] names the controls of tone n.
inline constexpr std::array<ToneSymbols, MAX_TONE_CONTROLS> TONE_SYMBOLS{{
    {.frequency_hz = "tone_1_frequency_hz", .gain_dbfs = "tone_1_gain_dbfs", .mute = "tone_1_mute"},
    {.frequency_hz = "tone_2_frequency_hz", .gain_dbfs = "tone_2_gain_dbfs", .mute = "tone_2_mute"},
    {.frequency_hz = "tone_3_frequency_hz", .gain_dbfs = "tone_3_gain_dbfs", .mute = "tone_3_mute"},
    {.frequency_hz = "tone_4_frequency_hz", .gain_dbfs = "tone_4_gain_dbfs", .mute = "tone_4_mute"},
    {.frequency_hz = "tone_5_frequency_hz", .gain_dbfs = "tone_5_gain_dbfs", .mute = "tone_5_mute"},
    {.frequency_hz = "tone_6_frequency_hz", .gain_dbfs = "tone_6_gain_dbfs", .mute = "tone_6_mute"},
    {.frequency_hz = "tone_7_frequency_hz", .gain_dbfs = "tone_7_gain_dbfs", .mute = "tone_7_mute"},
    {.frequency_hz = "tone_8_frequency_hz", .gain_dbfs = "tone_8_gain_dbfs", .mute = "tone_8_mute"},
}};

/// The peak amplitude of a sine at @p dbfs: 1 at 0 dBFS, a tenth for each 20 dB below it.
[[nodiscard]] inline auto amplitude_of_dbfs(float const dbfs) noexcept -> float
{
    return std::pow(10.0F, dbfs / 20.0F);
}

/// Whether an oscillator at @p sample_rate_hz can play @p hz: a number above 0 and below half the rate.
/// Not a number is neither.
[[nodiscard]] constexpr auto tone_frequency_plays(float const hz, uint32_t const sample_rate_hz) noexcept -> bool
{
    return hz > 0.0F && hz < static_cast<float>(sample_rate_hz) / 2.0F;
}

/// Whether @p dbfs is a level a tone can have: a number at or below full scale.
[[nodiscard]] constexpr auto tone_level_plays(float const dbfs) noexcept -> bool
{
    return dbfs <= 0.0F;
}

/// The value a SET_CONTROL gives a control of one LINEAR_FLOAT value: its four octets in network order.
/// None when @p value is of another size.
[[nodiscard]] inline auto tone_control_payload(std::span<uint8_t const> const value) noexcept -> std::optional<float>
{
    if (value.size() != sizeof(float)) {
        return std::nullopt;
    }
    ieee::quadlet_t raw{};
    span_load(raw, value);
    return std::bit_cast<float>(raw.get());
}

/// The current value of the CONTROL descriptor @p descriptor (its octets as READ_DESCRIPTOR gives them)
/// when it is one LINEAR_FLOAT value in the unit @p unit_code with a multiplier of 0. None when it is
/// anything else: the number could not be read as hertz or as dBFS.
[[nodiscard]] inline auto tone_control_current(std::span<uint8_t const> const descriptor, uint8_t const unit_code) noexcept
    -> std::optional<float>
{
    if (descriptor.size() < atdecc::aem::DescriptorControl::LENGTH) {
        return std::nullopt;
    }
    atdecc::aem::DescriptorControl control{};
    span_load_padded(control, descriptor);
    auto const entry = atdecc::aem::linear_entry<float>(control, 0);
    bool const one_value_in_the_unit =
        entry.has_value() && control.number_of_values.get() == 1 && entry->unit == atdecc::aem::ControlUnits{0, unit_code};
    return one_value_in_the_unit ? std::optional<float>{entry->current()} : std::nullopt;
}

/// The value a SET_CONTROL gives a MUTE control: one octet, 0 for unmuted and 255 for muted (IEEE
/// 1722.1-2021 7.3.5.3). None when @p value is of another size or is another number.
[[nodiscard]] constexpr auto tone_mute_payload(std::span<uint8_t const> const value) noexcept -> std::optional<bool>
{
    bool const one_of_the_two = value.size() == 1 && (value[0] == 0 || value[0] == 255);
    return one_of_the_two ? std::optional<bool>{value[0] == 255} : std::nullopt;
}

/// Whether the CONTROL descriptor @p descriptor (its octets as READ_DESCRIPTOR gives them) is muted now,
/// when it is one LINEAR_UINT8 value with no unit whose current value is 0 or 255. None when it is anything
/// else: it could not be read as a mute.
[[nodiscard]] inline auto tone_mute_current(std::span<uint8_t const> const descriptor) noexcept -> std::optional<bool>
{
    if (descriptor.size() < atdecc::aem::DescriptorControl::LENGTH) {
        return std::nullopt;
    }
    atdecc::aem::DescriptorControl control{};
    span_load_padded(control, descriptor);
    auto const entry = atdecc::aem::linear_entry<uint8_t>(control, 0);
    bool const one_value_with_no_unit = entry.has_value() && control.number_of_values.get() == 1 &&
        entry->unit == atdecc::aem::ControlUnits{0, atdecc::aem::UNIT_CODE_UNITLESS};
    return one_value_with_no_unit ? tone_mute_payload(std::array<uint8_t, 1>{entry->current()}) : std::nullopt;
}

/// The level each tone sounds at, as its gain and its mute leave it: the gain's amplitude, and nothing
/// while the tone is muted. The gain is kept through a mute, and is the tone's again when it is unmuted.
/// One thread: the one that handles the SET_CONTROLs.
class ToneLevels
{
  public:
    /// Tone @p tone's gain is @p amplitude (peak, 1 = full scale). The amplitude it sounds at now.
    auto set_amplitude(size_t const tone, float const amplitude) noexcept -> float
    {
        amplitude_[tone] = amplitude;
        return sounding(tone);
    }
    /// Tone @p tone is @p muted. The amplitude it sounds at now.
    auto set_muted(size_t const tone, bool const muted) noexcept -> float
    {
        muted_[tone] = muted;
        return sounding(tone);
    }
    [[nodiscard]] auto sounding(size_t const tone) const noexcept -> float { return muted_[tone] ? 0.0F : amplitude_[tone]; }
    [[nodiscard]] auto muted(size_t const tone) const noexcept -> bool { return muted_[tone]; }

  private:
    std::array<float, MAX_TONE_CONTROLS> amplitude_{};
    std::array<bool, MAX_TONE_CONTROLS> muted_{};
};

/// What each tone is asked to be. Written by the reactor thread (a SET_CONTROL), read by the media thread
/// (once for each packet); each value is one atomic, so neither thread waits for the other. A frequency
/// and its level are set by separate commands and are read separately.
class ToneTargets
{
  public:
    void set_frequency(size_t const tone, float const hz) noexcept { frequency_hz_[tone].store(hz, std::memory_order_relaxed); }
    void set_amplitude(size_t const tone, float const amplitude) noexcept
    {
        amplitude_[tone].store(amplitude, std::memory_order_relaxed);
    }
    [[nodiscard]] auto frequency(size_t const tone) const noexcept -> float
    {
        return frequency_hz_[tone].load(std::memory_order_relaxed);
    }
    [[nodiscard]] auto amplitude(size_t const tone) const noexcept -> float
    {
        return amplitude_[tone].load(std::memory_order_relaxed);
    }

  private:
    std::array<std::atomic<float>, MAX_TONE_CONTROLS> frequency_hz_{};
    std::array<std::atomic<float>, MAX_TONE_CONTROLS> amplitude_{};
};

/// The sample of eight tones at once: two vectors of four floats. A 128-bit register holds each four, so
/// one operation on a ToneFrame is two operations of the CPU.
using ToneFrame = dsp::SIMDVec<dsp::simd_float32x4, 2>;

/// The oscillator's sample, coefficient and state: eight doubles, four vectors of two. A 128-bit register
/// holds each two, so one operation on a ToneFrame64 is four operations of the CPU, or eight on a processor
/// without vectors of doubles.
using ToneFrame64 = dsp::SIMDVec<dsp::simd_float64x2, 4>;

/// @p frame in single precision, tone by tone.
[[nodiscard]] inline auto tone_frame_of(ToneFrame64 const& frame) noexcept -> ToneFrame
{
    ToneFrame out{};
    for (size_t tone = 0; tone < dsp::simd_flattened_size<ToneFrame>::value; ++tone) {
        dsp::set_flattened_item(out, static_cast<float>(dsp::get_flattened_item(frame, tone)), tone);
    }
    return out;
}

/// The first out.size() tones of @p frame into @p out, tone 0 first: one frame of interleaved audio.
inline void store_tone_frame(ToneFrame const& frame, std::span<float> const out) noexcept
{
    std::array<float, dsp::simd_flattened_size<ToneFrame>::value> lanes{};
    std::ranges::copy(frame[0], lanes.begin());
    std::ranges::copy(frame[1], lanes.begin() + dsp::simd_size<dsp::simd_float32x4>::value);
    std::ranges::copy_n(lanes.begin(), static_cast<std::ptrdiff_t>(std::min(out.size(), lanes.size())), out.begin());
}

/// Eight sine tones made together by one oscillator whose sample, coefficient and state are each a
/// ToneFrame64, in double precision. Each tone has its own frequency, level and starting phase; its level
/// is applied in single precision, after the sample is made single precision. Media thread.
class ToneBank
{
  public:
    static constexpr size_t TONES = dsp::simd_flattened_size<ToneFrame>::value;
    static_assert(dsp::simd_flattened_size<ToneFrame64>::value == TONES, "one double for each tone");

    /// Tone @p tone from its next sample: @p hz at @p amplitude (peak, 1 = full scale), beginning at
    /// @p phase radians, at a sample rate of 1 / @p sample_rate_recip. A tone never set is silent.
    void set(size_t const tone, double const sample_rate_recip, float const hz, float const amplitude, double const phase) noexcept
    {
        sample_rate_recip_ = sample_rate_recip;
        phase_[tone] = phase;
        set_level(tone, amplitude);
        seed(tone, hz);
    }

    /// What tone @p tone is to be from here on. Another frequency seeds its oscillator again at the phase
    /// the tone began with, wherever it was; another amplitude is the next sample's. A tone aimed at what
    /// it is plays on untouched. The caller gives a frequency the oscillator can play
    /// (tone_frequency_plays).
    void aim(size_t const tone, float const hz, float const amplitude) noexcept
    {
        if (hz != hz_[tone]) {
            seed(tone, hz);
        }
        if (amplitude != amplitude_[tone]) {
            set_level(tone, amplitude);
        }
    }

    /// The next sample of all eight tones as unit sines, in double precision: before their levels.
    [[nodiscard]] auto unit() noexcept -> ToneFrame64 { return oscillator_(silence_); }

    /// The next sample of all eight tones at their levels, in single precision.
    [[nodiscard]] auto operator()() noexcept -> ToneFrame { return tone_frame_of(unit()) * level_; }

    /// The frequency tone @p tone runs at.
    [[nodiscard]] auto frequency_hz(size_t const tone) const noexcept -> float { return hz_[tone]; }
    /// The peak amplitude tone @p tone has.
    [[nodiscard]] auto amplitude(size_t const tone) const noexcept -> float { return amplitude_[tone]; }

  private:
    /// Tone @p tone's oscillator begun again at @p hz and the tone's own phase, as a unit sine.
    void seed(size_t const tone, float const hz) noexcept
    {
        hz_[tone] = hz;
        oscillator_.coeffs_.set_amplitude(1.0, tone);
        oscillator_.state_.set_frequency(
            dsp::FrequencyParameters<double>{
                .sample_rate_recip = sample_rate_recip_, .frequency = static_cast<double>(hz), .phase_in_radians = phase_[tone]},
            tone);
    }

    /// Tone @p tone's level from its next sample.
    void set_level(size_t const tone, float const amplitude) noexcept
    {
        amplitude_[tone] = amplitude;
        dsp::set_flattened_item(level_, amplitude, tone);
    }

    dsp::Oscillator<ToneFrame64> oscillator_{};
    /// What the oscillator adds its tones to: nothing.
    ToneFrame64 silence_{ToneFrame64::zero()};
    /// Each tone's level, in single precision: the amplitude its gain and its mute leave it.
    ToneFrame level_{ToneFrame::zero()};
    double sample_rate_recip_{0.0};
    std::array<double, TONES> phase_{};
    std::array<float, TONES> hz_{};
    std::array<float, TONES> amplitude_{};
};

static_assert(ToneBank::TONES == MAX_TONE_CONTROLS, "the tones with controls are those of the first bank");

/// One frame of interleaved audio from the next sample of each of @p banks: channel ch of @p out is tone
/// ch % 8 of bank ch / 8. A bank whose tones @p out has no room for is run all the same.
inline void store_tone_banks(std::span<ToneBank> const banks, std::span<float> const out) noexcept
{
    for (size_t bank = 0; bank < banks.size(); ++bank) {
        size_t const first = std::min(bank * ToneBank::TONES, out.size());
        store_tone_frame(banks[bank](), out.subspan(first, std::min(ToneBank::TONES, out.size() - first)));
    }
}

}  // namespace statusbar::avb_entity
