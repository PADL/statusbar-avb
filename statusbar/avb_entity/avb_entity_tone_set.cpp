// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_tone_set.hpp"

#include "statusbar/atdecc/atdecc.hpp"

#include <algorithm>
#include <numbers>

namespace statusbar::avb_entity {

ToneSet::ToneSet(
    size_t const channels, uint32_t const sample_rate_hz, size_t const max_samples, std::pmr::memory_resource* const resource)
    : channels_{channels}
    , sample_rate_hz_{sample_rate_hz}
    , buffer_(max_samples * channels, 0.0F, resource)
    , banks_((channels + ToneBank::TONES - 1) / ToneBank::TONES, ToneBank{}, resource)
{}

void ToneSet::start(AvbEntityKit& kit, Defaults const defaults)
{
    kit_ = &kit;
    defaults_ = defaults;
    // A sine for each channel, each a part of a turn ahead of the one before.
    double const sr_recip = 1.0 / static_cast<double>(sample_rate_hz_);
    for (size_t ch = 0; ch < channels_; ++ch) {
        double const phase = 2.0 * std::numbers::pi * static_cast<double>(ch) / static_cast<double>(channels_);
        auto const begin = ch < MAX_TONE_CONTROLS
            ? bind_tone(ch)
            : ToneStart{.frequency_hz = static_cast<float>(defaults_.frequency_hz), .amplitude = defaults_.amplitude};
        banks_[ch / ToneBank::TONES].set(ch % ToneBank::TONES, sr_recip, begin.frequency_hz, begin.amplitude, phase);
    }
    kit_ = nullptr;
}

auto ToneSet::generate(size_t const samples) -> std::span<float const>
{
    for (size_t ch = 0; ch < std::min(channels_, MAX_TONE_CONTROLS); ++ch) {
        banks_.front().aim(ch, targets_.frequency(ch), targets_.amplitude(ch));
    }
    for (size_t i = 0; i < samples; ++i) {
        store_tone_banks(banks_, std::span{buffer_}.subspan(i * channels_, channels_));
    }
    return std::span<float const>{buffer_}.first(samples * channels_);
}

auto ToneSet::bind_tone(size_t const tone) -> ToneStart
{
    float const hz = bind_tone_frequency(tone);
    (void)levels_.set_amplitude(tone, bind_tone_gain(tone));
    ToneStart const begin{.frequency_hz = hz, .amplitude = levels_.set_muted(tone, bind_tone_mute(tone))};
    targets_.set_frequency(tone, begin.frequency_hz);
    targets_.set_amplitude(tone, begin.amplitude);
    return begin;
}

auto ToneSet::bind_tone_frequency(size_t const tone) -> float
{
    auto const model = model_tone_control(TONE_SYMBOLS[tone].frequency_hz, atdecc::aem::UNIT_CODE_HERTZ);
    auto const hz = tone_value_that_plays(model, model.has_value() && tone_frequency_plays(*model, sample_rate_hz_));
    if (!hz.has_value()) {
        return static_cast<float>(defaults_.frequency_hz);
    }
    bind_tone_control(TONE_SYMBOLS[tone].frequency_hz, [this, tone](std::span<uint8_t const> const value) -> uint8_t {
        return set_tone_frequency(tone, value);
    });
    ++control_counts_.frequency;
    return *hz;
}

auto ToneSet::bind_tone_gain(size_t const tone) -> float
{
    auto const model = model_tone_control(TONE_SYMBOLS[tone].gain_dbfs, atdecc::aem::UNIT_CODE_DBFS);
    auto const dbfs = tone_value_that_plays(model, model.has_value() && tone_level_plays(*model));
    if (!dbfs.has_value()) {
        return defaults_.amplitude;
    }
    bind_tone_control(TONE_SYMBOLS[tone].gain_dbfs, [this, tone](std::span<uint8_t const> const value) -> uint8_t {
        return set_tone_gain(tone, value);
    });
    ++control_counts_.gain;
    return amplitude_of_dbfs(*dbfs);
}

auto ToneSet::bind_tone_mute(size_t const tone) -> bool
{
    auto const descriptor = model_control(TONE_SYMBOLS[tone].mute);
    auto const muted = descriptor.has_value() ? tone_mute_current(*descriptor) : std::optional<bool>{};
    // A control of the tone's symbol that cannot be read as a mute is left out, and counted.
    control_counts_.unusable += descriptor.has_value() && !muted.has_value() ? 1U : 0U;
    if (muted.has_value()) {
        bind_tone_control(TONE_SYMBOLS[tone].mute, [this, tone](std::span<uint8_t const> const value) -> uint8_t {
            return set_tone_mute(tone, value);
        });
        ++control_counts_.mute;
    }
    return muted.value_or(false);
}

void ToneSet::bind_tone_control(std::string_view const symbol, AvbEntityKit::ControlChangedFn fn)
{
    // What a controller set a tone's control to is the tone's after a restart as well.
    kit_->on_control_symbol(symbol_code(symbol), std::move(fn));
    kit_->keep_control_value(symbol_code(symbol));
}

auto ToneSet::model_control(std::string_view const symbol) -> std::optional<std::span<uint8_t const>>
{
    auto const entry = kit_->host().descriptor_for_symbol(symbol_code(symbol));
    if (!entry.has_value() || entry->descriptor_type.get() != atdecc::aem::DESCRIPTOR_CONTROL) {
        return std::nullopt;
    }
    auto const descriptor = kit_->host().get_descriptor(
        atdecc::aem::DESCRIPTOR_CONTROL, entry->descriptor_index.get(), entry->configuration_index.get());
    return descriptor.has_value() ? std::optional{*descriptor} : std::nullopt;
}

auto ToneSet::model_tone_control(std::string_view const symbol, uint8_t const unit_code) -> std::optional<float>
{
    auto const descriptor = model_control(symbol);
    if (!descriptor.has_value()) {
        return std::nullopt;
    }
    auto const value = tone_control_current(*descriptor, unit_code);
    control_counts_.unusable += value.has_value() ? 0U : 1U;
    return value;
}

auto ToneSet::tone_value_that_plays(std::optional<float> const value, bool const plays) -> std::optional<float>
{
    if (value.has_value() && !plays) {
        ++control_counts_.unusable;
        return std::nullopt;
    }
    return value;
}

auto ToneSet::set_tone_frequency(size_t const tone, std::span<uint8_t const> const value) -> uint8_t
{
    auto const hz = tone_control_payload(value);
    if (!hz.has_value() || !tone_frequency_plays(*hz, sample_rate_hz_)) {
        return atdecc::AEM_STATUS_BAD_ARGUMENTS;
    }
    targets_.set_frequency(tone, *hz);
    return atdecc::AEM_STATUS_SUCCESS;
}

auto ToneSet::set_tone_gain(size_t const tone, std::span<uint8_t const> const value) -> uint8_t
{
    auto const dbfs = tone_control_payload(value);
    if (!dbfs.has_value() || !tone_level_plays(*dbfs)) {
        return atdecc::AEM_STATUS_BAD_ARGUMENTS;
    }
    targets_.set_amplitude(tone, levels_.set_amplitude(tone, amplitude_of_dbfs(*dbfs)));
    return atdecc::AEM_STATUS_SUCCESS;
}

auto ToneSet::set_tone_mute(size_t const tone, std::span<uint8_t const> const value) -> uint8_t
{
    auto const muted = tone_mute_payload(value);
    if (!muted.has_value()) {
        return atdecc::AEM_STATUS_BAD_ARGUMENTS;
    }
    targets_.set_amplitude(tone, levels_.set_muted(tone, *muted));
    return atdecc::AEM_STATUS_SUCCESS;
}

void ToneSet::map_memory(nanoavb::MemoryMap& map, std::string_view const at) const
{
    map.table(
        at, "audio buffer", buffer_, nanoavb::MemoryKind::model, "floats: the model's channels x a packet's samples and one more");
    map.table(at, "oscillator banks", banks_, nanoavb::MemoryKind::model, "one for each eight of the model's channels");
}

}  // namespace statusbar::avb_entity
