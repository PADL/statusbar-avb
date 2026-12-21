// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

/// @file avb_entity_tones_local_output.hpp
/// @brief Where a tones program plays, on the host it runs on, the audio its entity's outputs carry.
///
/// A build of the tones program (avb_entity_tones_tool.cpp) has one local output, chosen by the
/// source it is linked with: none (avb_entity_tones_local_output_none.cpp), which is
/// statusbar-avb-tones, or PipeWire (avb_entity_tones_local_output_pipewire.cpp), which is
/// statusbar-avb-tones-pipewire. The output is told each packet's audio by the entity
/// (AvbEntityTones::set_on_output_audio) and is looked at from the program's main loop.

#include "statusbar/args/args.hpp"
#include "statusbar/avb_entity/avb_entity_tones.hpp"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <cstdint>
#include <memory>
#include <string>

namespace statusbar::avb_entity {

/// What the command line says of the local output. A build with none takes none of it.
struct TonesLocalOutputOptions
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
};

class TonesLocalOutput
{
  public:
    TonesLocalOutput() = default;
    virtual ~TonesLocalOutput() = default;
    TonesLocalOutput(TonesLocalOutput const&) = delete;
    auto operator=(TonesLocalOutput const&) -> TonesLocalOutput& = delete;
    TonesLocalOutput(TonesLocalOutput&&) = delete;
    auto operator=(TonesLocalOutput&&) -> TonesLocalOutput& = delete;

    /// One look at the output at @p now, from the program's main loop: an output that is not
    /// playing is started, and one that failed to start is tried again some seconds later. The
    /// entity runs the same whatever the output does.
    virtual void poll(sm::TimePoint now) = 0;
    /// What the output is doing, printed.
    virtual void print_state() const = 0;
    /// The output ended, with what it counted kept for print_state(). For when the entity's media
    /// thread has stopped: nothing is told the output after it, and an output left playing would
    /// run out of audio and count that.
    virtual void stop() = 0;
};

/// The name of this build's program.
[[nodiscard]] auto tones_program_name() noexcept -> char const*;
/// One line, for the usage, on what this build's program plays to.
[[nodiscard]] auto tones_local_output_summary() noexcept -> char const*;
/// The arguments of this build's output added to @p specs, each read into @p options.
void add_tones_local_output_args(args::ArgumentSpecs& specs, TonesLocalOutputOptions& options);
/// This build's output for @p entity, which is told the entity's audio from here on. Before the
/// entity starts; the output is ended, and let go, before the entity is. What the output cannot
/// be made from (@p options, or the entity's rate) is refused here; a host with nothing to play
/// to is not, and is tried again by poll().
[[nodiscard]] auto make_tones_local_output(TonesLocalOutputOptions const& options, AvbEntityTones& entity)
    -> StatusValue<std::unique_ptr<TonesLocalOutput>>;

}  // namespace statusbar::avb_entity
