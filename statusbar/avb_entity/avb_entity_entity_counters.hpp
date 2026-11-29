#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The GET_COUNTERS counters of an AVB_INTERFACE and of a CLOCK_DOMAIN.
///
/// Milan v1.3 5.4.2.25 has GET_COUNTERS answered "for each AVB Interface, Clock Domain, Stream
/// Input and Stream Output of the currently set Configuration". The stream counters are
/// avb_entity_stream_counters.hpp's. These are the other two, with the bits of IEEE 1722.1-2021
/// 7.4.42, which Milan's Tables 5.10 and 5.12 keep:
///
/// - AVB_INTERFACE (Milan v1.3 5.3.6.3, Table 5.1): LINK_UP and LINK_DOWN, "the number of times
///   the link state has changed" from down to up and from up to down, kept so that "either
///   LINK_UP=LINK_DOWN ... or LINK_UP=LINK_DOWN+1"; GPTP_GM_CHANGED, "Number of gPTP GM changes".
///   The optional FRAMES_TX, FRAMES_RX and RX_CRC_ERROR of Table 5.2 are not kept.
/// - CLOCK_DOMAIN (Milan v1.3 5.3.11.2, Table 5.7): LOCKED and UNLOCKED, counted "each time the
///   media clock used in the Clock Domain gets locked", and unlocked, so that "either
///   LOCKED=UNLOCKED ... or LOCKED=UNLOCKED+1". What locked means is left to the entity.
///
/// Each counter is 32 bits and wraps to zero. Pure: told the events, no I/O. Reactor thread.

#include <array>
#include <cstdint>

namespace statusbar::avb_entity {

/// Milan v1.3 Table 5.1 for one AVB_INTERFACE.
class AvbInterfaceCounters
{
  public:
    /// Where each value is: bit value 1 << i of counters_valid is the value at [i] (IEEE
    /// 1722.1-2021 7.4.42, Milan v1.3 Table 5.10).
    enum Index : uint8_t
    {
        LINK_UP = 0,
        LINK_DOWN = 1,
        GPTP_GM_CHANGED = 5,
    };
    /// The counters_valid bits of Milan v1.3 Table 5.10's mandatory counters.
    static constexpr uint32_t VALID = (1U << LINK_UP) | (1U << LINK_DOWN) | (1U << GPTP_GM_CHANGED);

    /// The link came up; nothing when it was up already. True when a counter changed.
    auto link_went_up() noexcept -> bool
    {
        if (up_) {
            return false;
        }
        up_ = true;
        ++link_up_;
        return true;
    }
    /// The link went down; nothing when it was down already. True when a counter changed.
    auto link_went_down() noexcept -> bool
    {
        if (!up_) {
            return false;
        }
        up_ = false;
        ++link_down_;
        return true;
    }
    /// A grandmaster came into force: another than the last, or one where none was.
    void grandmaster_changed() noexcept { ++gm_changed_; }

    [[nodiscard]] auto link_up() const noexcept -> uint32_t { return link_up_; }
    [[nodiscard]] auto link_down() const noexcept -> uint32_t { return link_down_; }
    [[nodiscard]] auto gptp_gm_changed() const noexcept -> uint32_t { return gm_changed_; }

    /// The counters into a GET_COUNTERS answer: their bits into @p valid, their values at their slots of @p out.
    void fill(uint32_t& valid, std::array<uint32_t, 32>& out) const noexcept
    {
        valid |= VALID;
        out[LINK_UP] = link_up_;
        out[LINK_DOWN] = link_down_;
        out[GPTP_GM_CHANGED] = gm_changed_;
    }

  private:
    uint32_t link_up_{0};
    uint32_t link_down_{0};
    uint32_t gm_changed_{0};
    bool up_{false};
};

/// Milan v1.3 Table 5.7 for one CLOCK_DOMAIN.
class ClockDomainCounters
{
  public:
    /// Where each value is (IEEE 1722.1-2021 7.4.42, Milan v1.3 Table 5.12).
    enum Index : uint8_t
    {
        LOCKED = 0,
        UNLOCKED = 1,
    };
    static constexpr uint32_t VALID = (1U << LOCKED) | (1U << UNLOCKED);

    /// The media clock is @p locked now: a change from what it was is counted. True when one was.
    auto follow(bool const locked) noexcept -> bool
    {
        if (locked == locked_) {
            return false;
        }
        locked_ = locked;
        ++(locked ? locked_count_ : unlocked_count_);
        return true;
    }

    [[nodiscard]] auto locked() const noexcept -> uint32_t { return locked_count_; }
    [[nodiscard]] auto unlocked() const noexcept -> uint32_t { return unlocked_count_; }

    /// The counters into a GET_COUNTERS answer, as AvbInterfaceCounters::fill().
    void fill(uint32_t& valid, std::array<uint32_t, 32>& out) const noexcept
    {
        valid |= VALID;
        out[LOCKED] = locked_count_;
        out[UNLOCKED] = unlocked_count_;
    }

  private:
    uint32_t locked_count_{0};
    uint32_t unlocked_count_{0};
    bool locked_{false};
};

}  // namespace statusbar::avb_entity
