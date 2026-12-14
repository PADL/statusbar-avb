#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_start_gate.hpp
/// @brief StartGate: when an entity's media may run, and what to do with a
/// packet found due.
///
/// A listener can take its media clock from a talker's AVTP timestamps (a Mac
/// clocks its whole AVB device from the stream it receives), so a talker must
/// not put a stream on the wire while its own clock is still settling: gPTP
/// not yet locked, or a step of the clock just made. And a listener judges an
/// input's frames late or early against the same clock, so while it settles
/// what the inputs bring is not handed on either. The gate holds both until
/// gPTP has gone live and no change of the clock has come for SETTLE.
///
/// Then the first packet anchors the media clock, once. After that a packet
/// found late is dropped, never a cause to anchor again: only a change of the
/// clock does that, and a change holds the media until it settles again, so
/// an anchor always follows a hold. Lateness alone, from a loop running
/// behind, never makes the timeline jump.
///
/// Library code: it is told every instant (the loop's uptime) and reads no
/// clock. One thread, the media loop, owns it.

#include <cstdint>
#include <optional>

namespace statusbar::avb_entity {

/// What the media loop does at a wake with the packet the media clock says is due.
enum class PacketAction : uint8_t
{
    hold,       ///< the clock is settling: no packet is made, nothing received is handed on
    anchor,     ///< the first packet after a hold: the media clock takes now as its start
    wait,       ///< no packet is due yet
    send,       ///< the packet is due and in time
    drop_late,  ///< the packet is too late to send: it is made, counted and not sent
};

class StartGate
{
  public:
    struct Config
    {
        /// How long after the last change of the clock, and after gPTP went live, before the media may run.
        int64_t settle_ns{2'000'000'000};
        /// A packet this late or later is dropped, not sent.
        int64_t late_limit_ns{100'000};
    };

    explicit StartGate(Config const config) noexcept
        : config_{config}
    {}

    /// gPTP has gone live (@p live) or is no longer, told at @p uptime_ns.
    void gptp_live(bool const live, int64_t const uptime_ns) noexcept
    {
        if (live && !live_) {
            changed_at_ = uptime_ns;
        }
        live_ = live;
    }

    /// The clock was stepped, or its rate set anew, at @p uptime_ns.
    void clock_changed(int64_t const uptime_ns) noexcept { changed_at_ = uptime_ns; }

    /// Whether the media may run at @p uptime_ns.
    [[nodiscard]] auto settled(int64_t const uptime_ns) const noexcept -> bool
    {
        return live_ && changed_at_ && uptime_ns - *changed_at_ >= config_.settle_ns;
    }

    /// What to do at @p uptime_ns with the packet due @p late_ns ago (negative: not yet due),
    /// or with none when the media clock has no packet due (it has not been anchored).
    [[nodiscard]] auto action(int64_t const uptime_ns, std::optional<int64_t> const late_ns) noexcept -> PacketAction
    {
        if (!settled(uptime_ns)) {
            anchored_ = false;
            return PacketAction::hold;
        }
        if (!anchored_ || !late_ns) {
            anchored_ = true;
            return PacketAction::anchor;
        }
        return action_when_anchored(*late_ns);
    }

    /// Whether the media clock has been anchored since the last hold.
    [[nodiscard]] auto anchored() const noexcept -> bool { return anchored_; }

  private:
    [[nodiscard]] auto action_when_anchored(int64_t const late_ns) const noexcept -> PacketAction
    {
        if (late_ns < 0) {
            return PacketAction::wait;
        }
        return late_ns >= config_.late_limit_ns ? PacketAction::drop_late : PacketAction::send;
    }

    Config config_;
    bool live_{false};
    std::optional<int64_t> changed_at_;
    bool anchored_{false};
};

}  // namespace statusbar::avb_entity
