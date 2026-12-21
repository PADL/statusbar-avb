// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The tones program with no local audio: statusbar-avb-tones.

#include "statusbar/avb_entity/avb_entity_tones_local_audio.hpp"

namespace statusbar::avb_entity {

namespace {

class NoLocalAudio final : public TonesLocalAudio
{
  public:
    void poll(sm::TimePoint) override {}
    void print_state() const override {}
    void stop() override {}
};

}  // namespace

auto tones_program_name() noexcept -> char const*
{
    return "statusbar-avb-tones";
}

auto tones_local_audio_summary() noexcept -> char const*
{
    return "";
}

void add_tones_local_audio_args(args::ArgumentSpecs&, TonesLocalAudioOptions&)
{}

auto make_tones_local_audio(TonesLocalAudioOptions const&, AvbEntityTones&) -> StatusValue<std::unique_ptr<TonesLocalAudio>>
{
    return success(std::unique_ptr<TonesLocalAudio>{std::make_unique<NoLocalAudio>()});
}

}  // namespace statusbar::avb_entity
