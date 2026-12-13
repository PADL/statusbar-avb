#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The tones of an entity whose model may give each one a frequency, a gain and a mute CONTROL
/// (avb_entity_tone_controls.hpp): a sine for each channel, eight to an oscillator bank, each aimed
/// at what its controls ask, and the buffer they are made into. The audio entity and the tones
/// entity both play their tones through one, so the same model makes the same audio in both.

#include "statusbar/avb_entity/avb_entity_kit.hpp"
#include "statusbar/avb_entity/avb_entity_tone_controls.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>
#include <span>
#include <string_view>
#include <vector>

namespace statusbar::avb_entity {

/// How the model's tone controls were taken: the tones whose frequency follows a CONTROL, those whose
/// level does, those a CONTROL mutes, and the controls of the model that carry a tone's symbol and are
/// not what a tone can take (one LINEAR_FLOAT value in hertz or dBFS that a tone can have, or one
/// LINEAR_UINT8 mute of 0 or 255), which are left out.
struct ToneControlCounts
{
    size_t frequency{0};
    size_t gain{0};
    size_t mute{0};
    size_t unusable{0};
};

class ToneSet
{
  public:
    /// What a tone the model gives no control plays.
    struct Defaults
    {
        double frequency_hz;
        float amplitude;
    };

    /// @p channels tones at @p sample_rate_hz, with room for @p max_samples frames of them, taken now
    /// from @p resource.
    ToneSet(size_t channels, uint32_t sample_rate_hz, size_t max_samples, std::pmr::memory_resource* resource);

    // The kit's SET_CONTROL hooks hold the set's address: it stays where it was made.
    ToneSet(ToneSet const&) = delete;
    auto operator=(ToneSet const&) -> ToneSet& = delete;
    ToneSet(ToneSet&&) = delete;
    auto operator=(ToneSet&&) -> ToneSet& = delete;
    ~ToneSet() = default;

    /// Begin every tone, each a part of a turn ahead of the one before: at its controls' values where
    /// @p kit's model has them, with the controls bound to it and their values kept across a restart,
    /// and as @p defaults where it has not. Once, before the media thread runs.
    void start(AvbEntityKit& kit, Defaults defaults);

    /// @p samples frames of the tones into the buffer, interleaved; each tone with controls is first
    /// aimed at what they ask for now. The frames made. Media thread.
    auto generate(size_t samples) -> std::span<float const>;

    /// The buffer the frames are made in, for what fills it in their place (the audio entity's tunnel).
    [[nodiscard]] auto buffer() noexcept -> std::pmr::vector<float>& { return buffer_; }
    [[nodiscard]] auto channels() const noexcept -> size_t { return channels_; }
    [[nodiscard]] auto control_counts() const noexcept -> ToneControlCounts { return control_counts_; }

    /// Its blocks, sized from the model's channels (MemoryMap).
    void map_memory(nanoavb::MemoryMap& map, std::string_view at) const;

  private:
    /// What a tone begins as.
    struct ToneStart
    {
        float frequency_hz;
        float amplitude;
    };
    /// What tone @p tone begins as, with its controls bound and its targets set.
    [[nodiscard]] auto bind_tone(size_t tone) -> ToneStart;
    /// Tone @p tone's frequency CONTROL bound to it when the model has a usable one: the frequency it
    /// holds, or the default one.
    [[nodiscard]] auto bind_tone_frequency(size_t tone) -> float;
    /// The same for the tone's gain CONTROL: the amplitude of the level it holds, or the default one.
    [[nodiscard]] auto bind_tone_gain(size_t tone) -> float;
    /// Tone @p tone's MUTE CONTROL bound to it when the model has a usable one: whether it holds the
    /// tone muted. A tone with none is never muted.
    [[nodiscard]] auto bind_tone_mute(size_t tone) -> bool;
    /// The CONTROL of symbol @p symbol handed to @p fn at each SET_CONTROL, and its value kept across
    /// a restart (AvbEntityKit::keep_control_value).
    void bind_tone_control(std::string_view symbol, AvbEntityKit::ControlChangedFn fn);
    /// The descriptor of the model's CONTROL of symbol @p symbol as READ_DESCRIPTOR gives it, when the
    /// model has one.
    [[nodiscard]] auto model_control(std::string_view symbol) -> std::optional<std::span<uint8_t const>>;
    /// The current value of the model's CONTROL of symbol @p symbol when it is one LINEAR_FLOAT value in
    /// @p unit_code; none when the model has no such control, and none, counted as unusable, when its
    /// control is anything else.
    [[nodiscard]] auto model_tone_control(std::string_view symbol, uint8_t unit_code) -> std::optional<float>;
    /// @p value when there is one and it @p plays. One that does not is counted as unusable and gives
    /// none: the control's own value is one no tone can have.
    [[nodiscard]] auto tone_value_that_plays(std::optional<float> value, bool plays) -> std::optional<float>;
    /// A SET_CONTROL of tone @p tone's frequency: BAD_ARGUMENTS unless it is one float a tone can play
    /// (tone_frequency_plays), whatever range the model gave the control. Reactor thread.
    [[nodiscard]] auto set_tone_frequency(size_t tone, std::span<uint8_t const> value) -> uint8_t;
    /// A SET_CONTROL of tone @p tone's level in dBFS, likewise (tone_level_plays). Reactor thread.
    [[nodiscard]] auto set_tone_gain(size_t tone, std::span<uint8_t const> value) -> uint8_t;
    /// A SET_CONTROL of tone @p tone's mute: BAD_ARGUMENTS unless it is one octet of 0 or 255. Reactor thread.
    [[nodiscard]] auto set_tone_mute(size_t tone, std::span<uint8_t const> value) -> uint8_t;

    size_t channels_;
    uint32_t sample_rate_hz_;
    Defaults defaults_{.frequency_hz = 1000.0, .amplitude = 0.1F};
    /// The kit whose model start() binds the controls of; nothing after.
    AvbEntityKit* kit_{nullptr};
    std::pmr::vector<float> buffer_;
    /// The tones, eight to a bank: channel ch is tone ch % 8 of bank ch / 8. Media thread once the
    /// entity runs.
    std::pmr::vector<ToneBank> banks_;
    /// What the controls ask of the tones of the first bank: written by SET_CONTROL on the reactor
    /// thread, read by the media thread once a packet.
    ToneTargets targets_{};
    /// Each tone's gain and mute as its controls leave them; what targets_ is told of the level.
    ToneLevels levels_{};
    ToneControlCounts control_counts_{};
};

}  // namespace statusbar::avb_entity
