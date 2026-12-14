#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_identify_led_none.hpp
/// @brief IdentifyLed for a build with no LED to show the IDENTIFY control on
/// (STATUSBAR_IDENTIFY_LED=none, cmake/avb_platform_choices.cmake).
///
/// Included through avb_entity_identify_led_chosen.hpp, which the build writes.
/// It keeps the state asked for and shows it nowhere, so the kit's IDENTIFY
/// control works as before and a board links no file streams for an LED it
/// does not have. The sysfs LED is avb_entity_identify_led.hpp.

#include <string_view>

namespace statusbar::avb_entity {

class IdentifyLed
{
  public:
    /// No LED: @p led names one this build cannot drive.
    explicit IdentifyLed(std::string_view /*led*/) noexcept {}
    IdentifyLed(IdentifyLed const&) = delete;
    auto operator=(IdentifyLed const&) -> IdentifyLed& = delete;
    ~IdentifyLed() = default;

    /// Identification mode on (@p identifying) or off, kept and shown nowhere: always false.
    auto show(bool const identifying) noexcept -> bool
    {
        identifying_ = identifying;
        return false;
    }

    /// Whether identification mode was asked for.
    [[nodiscard]] auto identifying() const noexcept -> bool { return identifying_; }

  private:
    bool identifying_{false};
};

}  // namespace statusbar::avb_entity
