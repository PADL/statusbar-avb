#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_identify_led.hpp
/// @brief IdentifyLed: an LED that shows the entity's IDENTIFY control.
///
/// Milan v1.3 5.3.12: "When value is 255, the PAAD is expected to show, by some
/// visual/audible effect (for example blinking some LEDs), that it is in
/// identification mode", until the control is set back to 0.
///
/// The LED is one of the kernel's LED class: a directory with a `trigger` file
/// that names what drives the LED (the one in force in square brackets), and,
/// under the `timer` trigger, `delay_on` and `delay_off` in milliseconds. To
/// identify, the LED is handed to the timer trigger, which blinks it with no
/// work of ours; afterwards it goes back to the trigger it had (an SD card's
/// activity, say). Everything here is a short write to a named file, done on
/// the reactor thread when the control changes: no timer, no thread, no clock.

#include <filesystem>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <utility>

namespace statusbar::avb_entity {

class IdentifyLed
{
  public:
    /// How long the LED is on, and off, in each blink, in milliseconds.
    static constexpr std::string_view BLINK_MS = "250";

    /// The LED whose class directory is @p led_directory (/sys/class/leds/ACT, say).
    explicit IdentifyLed(std::filesystem::path led_directory)
        : directory_{std::move(led_directory)}
    {}
    IdentifyLed(IdentifyLed const&) = delete;
    auto operator=(IdentifyLed const&) -> IdentifyLed& = delete;
    /// An LED left blinking goes back to what it did.
    ~IdentifyLed() { (void)show(false); }

    /// Identification mode on (@p identifying) or off. On: the LED's trigger in force is remembered and
    /// the LED blinks. Off: the remembered trigger is back in force. Asked for what it already shows, it
    /// writes nothing. False when the LED could not be written (no such LED, or no right to it); the
    /// state asked for is kept all the same, so that an off after a failed on writes nothing.
    auto show(bool const identifying) -> bool
    {
        if (identifying == identifying_) {
            return true;
        }
        identifying_ = identifying;
        return identifying ? blink() : restore();
    }

    /// Whether the LED is showing identification mode.
    [[nodiscard]] auto identifying() const noexcept -> bool { return identifying_; }

    /// The trigger in force in @p triggers, the text of an LED's `trigger` file: the name in square
    /// brackets; none when no name is.
    [[nodiscard]] static auto trigger_in_force(std::string_view const triggers) -> std::optional<std::string>
    {
        auto const open = triggers.find('[');
        auto const close = triggers.find(']', open == std::string_view::npos ? 0 : open);
        if (open == std::string_view::npos || close == std::string_view::npos || close <= open + 1) {
            return std::nullopt;
        }
        return std::string{triggers.substr(open + 1, close - open - 1)};
    }

  private:
    [[nodiscard]] auto blink() -> bool
    {
        std::ifstream in{directory_ / "trigger"};
        std::string const triggers{std::istreambuf_iterator<char>{in}, std::istreambuf_iterator<char>{}};
        was_ = trigger_in_force(triggers).value_or("none");
        return write("trigger", "timer") && write("delay_on", BLINK_MS) && write("delay_off", BLINK_MS);
    }

    [[nodiscard]] auto restore() -> bool { return write("trigger", was_); }

    /// @p text into the LED's file @p name; false when it could not be written whole.
    [[nodiscard]] auto write(std::string_view const name, std::string_view const text) const -> bool
    {
        std::ofstream out{directory_ / name};
        out << text << '\n';
        out.flush();
        return out.good();
    }

    std::filesystem::path directory_;
    std::string was_{"none"};  ///< the trigger in force before the LED was taken to blink
    bool identifying_{false};
};

}  // namespace statusbar::avb_entity
