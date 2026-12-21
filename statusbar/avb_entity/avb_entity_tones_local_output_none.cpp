// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

// The tones program with no local output: statusbar-avb-tones.

#include "statusbar/avb_entity/avb_entity_tones_local_output.hpp"

namespace statusbar::avb_entity {

namespace {

class NoOutput final : public TonesLocalOutput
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

auto tones_local_output_summary() noexcept -> char const*
{
    return "";
}

void add_tones_local_output_args(args::ArgumentSpecs&, TonesLocalOutputOptions&)
{}

auto make_tones_local_output(TonesLocalOutputOptions const&, AvbEntityTones&) -> StatusValue<std::unique_ptr<TonesLocalOutput>>
{
    return success(std::unique_ptr<TonesLocalOutput>{std::make_unique<NoOutput>()});
}

}  // namespace statusbar::avb_entity
