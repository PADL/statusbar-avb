// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

/// @file avb_entity_tones_local_audio.hpp
/// @brief A tones program's audio on the host it runs on: where it plays what its entity's outputs
/// carry, and what it adds to the tones from there.
///
/// A build of the tones program (avb_entity_tones_tool.cpp) has one local audio, chosen by the
/// source it is linked with: none (avb_entity_tones_local_audio_none.cpp), which is
/// statusbar-avb-tones, or PipeWire (avb_entity_tones_local_audio_pipewire.cpp), which is
/// statusbar-avb-tones-pipewire. Its output is told each packet's audio by the entity
/// (AvbEntityTones::set_on_output_audio); its input, when it has one, adds to each packet's tones
/// (AvbEntityTones::set_local_input). It is looked at from the program's main loop.

#include "statusbar/args/args.hpp"
#include "statusbar/avb_entity/avb_entity_option_range.hpp"
#include "statusbar/avb_entity/avb_entity_tones.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace statusbar::avb_entity {

/// What the command line says of the local audio. A build with none takes none of it.
/// The most audio held between the entity and the host's audio, in milliseconds. At any rate the
/// entity runs, that many milliseconds of frames is a count an int32_t holds.
inline constexpr uint32_t MAX_LOCAL_AUDIO_FILL_MS = 10'000;

struct TonesLocalAudioOptions
{
    /// Channels played to. The entity's channels are folded onto them (ChannelFold), so every one
    /// has content: a display takes 2, 6 or 8.
    uint32_t channels{2};
    /// The node.name of the sink played to; empty for the default sink.
    std::string target{};
    /// The audio held between the entity and the output, in milliseconds: what covers a late wake
    /// of either side.
    uint32_t fill_ms{22};
    /// The name other programs show for the stream.
    std::string node_name{"statusbar-avb-tones"};

    /// Whether there is an input: audio captured on the host, added to the tones at unity.
    bool capture{false};
    /// Channels captured. They are spread onto the entity's channels (ChannelSpread), so every one
    /// has content: stereo puts left on the even channels and right on the odd.
    uint32_t capture_channels{2};
    /// The node.name of the source captured; empty for the default source.
    std::string capture_target{};
    /// The audio held between the input and the entity, in milliseconds.
    uint32_t capture_fill_ms{22};
    /// Whether what a sink plays is captured in place of a source: capture_target then names the
    /// sink, and empty is the default sink.
    bool capture_sink_monitor{false};

    /// The first option given a value outside its range (avb_entity_option_range.hpp): the tool
    /// does not start when one is named.
    OptionRangeNote option_range{};
};

class TonesLocalAudio
{
  public:
    TonesLocalAudio() = default;
    virtual ~TonesLocalAudio() = default;
    TonesLocalAudio(TonesLocalAudio const&) = delete;
    auto operator=(TonesLocalAudio const&) -> TonesLocalAudio& = delete;
    TonesLocalAudio(TonesLocalAudio&&) = delete;
    auto operator=(TonesLocalAudio&&) -> TonesLocalAudio& = delete;

    /// One look at the local audio at @p now, from the program's main loop: a stream that is not
    /// running is started, and one that failed to start is tried again some seconds later. The
    /// entity runs the same whatever the local audio does.
    virtual void poll(sm::TimePoint now) = 0;
    /// What the local audio is doing, printed.
    virtual void print_state() const = 0;
    /// The local audio ended, with what it counted kept for print_state(). For when the entity's
    /// media thread has stopped: nothing is told the output after it, and an output left playing
    /// would run out of audio and count that.
    virtual void stop() = 0;
};

/// The name of this build's program.
[[nodiscard]] auto tones_program_name() noexcept -> char const*;
/// A line or two, for the usage, on what this build's program plays to and captures.
[[nodiscard]] auto tones_local_audio_summary() noexcept -> char const*;
/// The arguments of this build's local audio added to @p specs, each read into @p options.
void add_tones_local_audio_args(args::ArgumentSpecs& specs, TonesLocalAudioOptions& options);
/// This build's local audio for @p entity, whose output is told the entity's audio from here on.
/// Before the entity starts; the local audio is ended, and let go, before the entity is. What it
/// cannot be made from (@p options, or the entity's rate) is refused here; a host with nothing to
/// play to is not, and is tried again by poll().
[[nodiscard]] auto make_tones_local_audio(TonesLocalAudioOptions const& options, AvbEntityTones& entity)
    -> StatusValue<std::unique_ptr<TonesLocalAudio>>;

}  // namespace statusbar::avb_entity
