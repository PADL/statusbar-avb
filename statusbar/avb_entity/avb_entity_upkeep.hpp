#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// EntityUpkeep: a kit entity's reactor-side upkeep (link, gPTP, log drain,
/// timeouts, admission) as a Pollable, for a host whose main thread is a
/// net::MessageReactor. Reactor thread; see docs/AVB_ENTITY_KIT.md.

#include "statusbar/avb_entity/avb_entity_kit.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/logging/logging_collector.hpp"
#include "statusbar/logging/logging_sink.hpp"
#include "statusbar/net/net_message_reactor.hpp"

#include <chrono>
#include <cstdint>
#include <optional>
#include <string_view>

namespace statusbar::avb_entity {

class EntityUpkeep final : public net::Pollable
{
  public:
    /// How long the supervisor may sit in Init (no gPTP lock) before on_timeout.
    static constexpr auto GPTP_LOCK_TIMEOUT = std::chrono::seconds{10};
    static constexpr size_t MAX_LOG_CHANNELS = 2;  ///< the kit's ctl and media channels

    /// Upkeep for @p kit, draining its ctl and media log channels to @p sink
    /// (both must outlive this).
    EntityUpkeep(AvbEntityKit& kit, logging::LogSink& sink);

    /// The first link-up at @p now, a LinkMonitor on @p interface_name and the
    /// grandmaster-changed callback, for @p kit on @p reactor; each Link Up told the
    /// link's speed first (tell_link_speed_of). Once, after the kit has started
    /// (the gPTP handler exists from then on).
    static void attach(net::MessageReactor& reactor, AvbEntityKit& kit, std::string_view interface_name, sm::TimePoint now);
    /// The same link upkeep for AVB interface @p avb_interface of an entity on several: its first Link Up at
    /// @p now and a LinkMonitor on its network interface (entity_interface_name), each Link Up told that
    /// link's speed first (tell_link_speed_of). attach() does interface 0's; this is for each further one.
    /// Once per interface, after the kit has started.
    static void attach_interface(net::MessageReactor& reactor, AvbEntityKit& kit, uint16_t avb_interface, sm::TimePoint now);

    [[nodiscard]] auto fd() const noexcept -> int override { return -1; }
    void on_ready(int64_t /*now_ns*/) override {}
    void tick(int64_t now_ns) override;
    [[nodiscard]] auto finished() const noexcept -> bool override { return false; }

    /// Write out what has been logged (e.g. once more at shutdown).
    void drain() { (void)collector_.poll(sink_); }

  private:
    /// Log a change of interface 0's supervisor state, or of the entity's (AvbEntityHost::entity_state_string()) under
    /// EntityStateRule::every_ready, and restart the Init watchdog on a change of interface 0's.
    void notify_state(sm::TimePoint now);
    /// A grandmaster regained under the same identity, and the gPTP lock watchdog.
    void watch_gptp(sm::TimePoint now);

    AvbEntityKit& kit_;
    logging::LogSink& sink_;
    logging::LogCollector<MAX_LOG_CHANNELS> collector_;
    std::string_view last_state_;                 ///< interface 0's supervisor state, which the Init watchdog follows
    std::string_view last_logged_state_;          ///< interface 0's or, under every_ready, the entity's, as last logged
    std::optional<sm::TimePoint> state_since_{};  ///< the stay in this state began; unset before the first tick
    bool lock_timeout_reported_{false};           ///< the gPTP watchdog fired in this stay in Init
    bool had_grandmaster_{false};
};

}  // namespace statusbar::avb_entity
