#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// NanoAVB ADP - Entity Discovery Advertiser
/// Skeleton class for ADP entity advertising per IEEE 1722.1 Clause 6

#include "statusbar/atdecc/atdecc.hpp"
#include "statusbar/atdecc/atdecc_adp_discovery.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb_base.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <array>
#include <chrono>
#include <compare>
#include <cstdint>
#include <cstring>
#include <expected>
#include <functional>
#include <ratio>
#include <span>
#include <utility>

namespace statusbar::nanoavb {

using ieee::Eui64;
using statusbar::failure;
using statusbar::Status;
using statusbar::success;
using tsn::ClockIdentity;
using namespace atdecc;
using namespace atdecc::aem;
using TimePoint = sm::TimePoint;

//
// ADP Advertiser Configuration
//
/// Configuration for ADP advertiser behavior
struct AdpAdvertiserConfig
{
    /// Valid time in 2-second units (0-31, default 31 = 62 seconds)
    uint8_t valid_time = 31;

    /// Reannounce interval (should be less than valid_time * 2 seconds)
    std::chrono::milliseconds reannounce_interval{10000};  // 10 seconds default

    /// Advertise by the state machine of Milan v1.3 5.6.3 and not by the
    /// two fields above: see NanoAvbAdpAdvertiser::use_milan_advertise(),
    /// which sets this and the valid_time Milan asks for.
    bool milan_advertise = false;
};

/// Milan v1.3 5.6.2: "The valid_time field shall be set to 10 in
/// ENTITY_AVAILABLE messages" (units of 2 s: 20 s).
inline constexpr uint8_t MILAN_ADP_VALID_TIME = 10;
/// The longest NanoAvbAdpAdvertiser::hold() keeps a started advertiser silent. A hold waits for something an
/// ENTITY_AVAILABLE is better sent after (a talker's MAAP addresses, 1.8 s when nothing contests them); a wait that
/// never ends, MAAP kept from ever acquiring, must not leave the entity undiscovered for good. A listener that probes
/// meanwhile is told TALKER_DEST_MAC_FAIL, as IEEE 1722.1-2021 Table 8-3 has it.
inline constexpr std::chrono::milliseconds ADP_HOLD_LIMIT{5000};
/// Milan v1.3 Table 5.55, TMR_ADVERTISE: "a timer with a fixed value of 5 seconds".
inline constexpr std::chrono::milliseconds MILAN_TMR_ADVERTISE{5000};
/// Milan v1.3 Table 5.55, TMR_DELAY: "a timer with a random value between 0 and 4 seconds".
inline constexpr std::chrono::milliseconds MILAN_ADP_TMR_DELAY_MAX{4000};
/// Milan v1.3 5.6.3.5.2, the start-up of an entity whose link is up: TMR_DELAY
/// is then a "random value between 0 and 2 seconds".
inline constexpr std::chrono::milliseconds MILAN_ADP_STARTUP_DELAY_MAX{2000};

//
// ADP Advertiser Callback Interface
//
/// Callbacks for ADP advertiser operations
/// The network layer implements these to send/receive ADP packets
struct AdpAdvertiserCallbacks
{
    /// Called when the advertiser needs to send an ADP packet
    /// @param adpdu The ADPDU to send (already in wire format)
    /// @return true if send was successful
    statusbar::sg14::inplace_function<bool(AdpDu const& adpdu), 64> send_adpdu;

    /// Called when the entity available index changes
    /// This can be used to notify other components that entity state changed
    statusbar::sg14::inplace_function<void(uint32_t available_index), 64> on_available_index_change;
};

//
// ADP Advertiser State
//
/// State of the ADP advertiser
enum class AdpAdvertiserState : uint8_t
{
    Stopped,      /// Not advertising
    Advertising,  /// Sending periodic Entity Available messages
    Departing,    /// Sent Entity Departing, transitioning to Stopped
};

//
// NanoAVB ADP Advertiser
//
/// NanoAvbAdpAdvertiser - skeleton class for ADP entity advertising.
/// Owns a copy of the entity descriptor (needed for entity_id during
/// advertisement) and handles the advertising schedule. Does NOT
/// directly send/receive packets - uses callback interface.
///
/// Holds the entity descriptor by value (312 bytes) rather than
/// referencing an external EntityModel so that Phase 5 of the AEM
/// refactor can delete the legacy vector-backed EntityModel entirely.
/// If runtime updates to the entity descriptor are needed, call
/// `set_entity()` followed by `notify_entity_changed()`.
class NanoAvbAdpAdvertiser
{
  public:
    /// Construct from a copy of the entity descriptor.
    /// @param entity The entity descriptor — entity_id is the only
    ///               field currently consumed, but a full DescriptorEntity
    ///               is copied in so future fields (capabilities, etc.)
    ///               are readily available.
    /// @param callbacks Callback interface for sending ADPDUs
    /// @param config Optional configuration for advertiser behavior
    explicit NanoAvbAdpAdvertiser(DescriptorEntity entity, AdpAdvertiserCallbacks callbacks = {}, AdpAdvertiserConfig config = {})
        : entity_{entity}
        , callbacks_{std::move(callbacks)}
        , config_{config}
        , random_state_{random_seed_from(entity.entity_id)}
    {
        // Initialize the ADPDU from the owned entity snapshot.
        update_adpdu_from_model();
    }

    /// Get the current advertiser state
    [[nodiscard]] auto state() const noexcept -> AdpAdvertiserState { return state_; }

    /// Get the current available index
    [[nodiscard]] auto available_index() const noexcept -> uint32_t { return available_index_; }

    /// Get the configured valid time (in 2-second units)
    [[nodiscard]] auto valid_time() const noexcept -> uint8_t { return config_.valid_time; }

    /// Get a reference to the current ADPDU
    [[nodiscard]] auto adpdu() const noexcept -> AdpDu const& { return adpdu_; }

    /// Set or update callbacks after construction
    /// This allows wiring up network handlers after both components are created
    /// @param callbacks The new callback interface
    auto set_callbacks(AdpAdvertiserCallbacks callbacks) -> void { callbacks_ = std::move(callbacks); }

    // State Control

    /// Start advertising (begin sending Entity Available messages)
    /// @param now Current time for scheduling
    /// @return Success or error if already advertising
    [[nodiscard]] auto start(TimePoint now) -> Status;

    /// Stop advertising (send Entity Departing and stop). An advertiser that
    /// is stopped already is left as it is: there is nothing the call can
    /// fail on.
    /// @param now Current time
    void stop(TimePoint now);

    /// The link went down: advertising pauses until the next start(), and
    /// nothing is sent. Milan v1.3 5.6.3.5.6 and 5.6.3.5.10: LINK_DOWN stops
    /// TMR_ADVERTISE or TMR_DELAY and goes to DOWN; only SHUTDOWN sends an
    /// ENTITY_DEPARTING (5.6.3.5.8, 5.6.3.5.11). available_index is kept:
    /// IEEE 1722.1-2021 6.2.2.15 resets it "when transmitting an
    /// ENTITY_DEPARTING or after a power cycle", and a link drop is neither.
    /// A Milan listener takes an index that does not grow for a talker that
    /// departed (5.6.4.5.2), and a controller for an entity that restarted.
    /// The start() after it is a LINK_UP (5.6.3.5.3). The availability cycle
    /// stays open: a stop() after it still sends ENTITY_DEPARTING (an entity
    /// shut down while paused, or a tool that reports the link down before
    /// it stops). Does nothing unless advertising.
    /// @param now Current time
    void link_down(TimePoint now);

    /// For a start: while @p on, nothing is sent; advertising and Milan's TMR_DELAY run as without it. Released at @p
    /// now, what is owed goes at once if its delay has ended, else when it does. Off by default; kept across stop().
    /// A hold ends by itself ADP_HOLD_LIMIT after the later of its being set and the start(): tick() releases it.
    void hold(bool on, TimePoint now);
    /// Release a hold that has lasted ADP_HOLD_LIMIT; true when it did.
    auto end_hold_past_its_limit(TimePoint now) -> bool;
    /// Whether hold() holds what is owed.
    [[nodiscard]] auto held() const noexcept -> bool { return held_; }

    // Entity State Changes

    /// Notify that entity state has changed
    /// This should be called whenever the entity model changes
    /// If currently advertising, sends an updated Entity Available immediately
    auto notify_entity_changed() -> void;

    /// Update the ADPDU from the current owned entity snapshot.
    /// Call this if `set_entity()` has been used to install an updated
    /// entity descriptor.
    auto update_adpdu_from_model() -> void;

    /// Replace the owned entity descriptor. Does not send a new
    /// advertisement on its own — call `notify_entity_changed()` after
    /// `set_entity()` to push the change onto the wire.
    /// @param entity The new entity descriptor.
    auto set_entity(DescriptorEntity const& entity) -> void { entity_ = entity; }

    /// Read-only access to the owned entity snapshot.
    [[nodiscard]] auto entity() const noexcept -> DescriptorEntity const& { return entity_; }

    /// Set the gPTP grandmaster information
    /// @param grandmaster_id The gPTP grandmaster ID (ClockIdentity)
    /// @param domain_number The gPTP domain number
    void set_gptp_info(ClockIdentity const& grandmaster_id, uint8_t domain_number)
    {
        adpdu_.gptp_grandmaster_id = grandmaster_id;
        adpdu_.gptp_domain_number = domain_number;
    }

    /// Set the interface index
    /// @param index The AVB interface index
    void set_interface_index(uint16_t index) { adpdu_.interface_index = index; }

    /// Set the identify control index and advertise it as valid.
    /// Sets the ADPDU identify_control_index and the AEM_IDENTIFY_CONTROL_INDEX_VALID
    /// entity-capability bit (IEEE 1722.1 6.2.1.10) so controllers know which CONTROL
    /// descriptor is the entity's IDENTIFY control. Remembered across
    /// update_adpdu_from_model() rebuilds — the index is discovered from the
    /// descriptor storage, not part of the ENTITY descriptor the rebuild copies.
    /// @param index The identify control descriptor index
    void set_identify_control_index(uint16_t index)
    {
        identify_control_index_ = index;
        identify_control_index_valid_ = true;
        adpdu_.identify_control_index = index;
        adpdu_.entity_capabilities.set_flag(atdecc::entity_capabilities::AEM_IDENTIFY_CONTROL_INDEX_VALID);
    }

    /// The identify control index advertised, or nullopt while none was set.
    [[nodiscard]] auto identify_control_index() const noexcept -> std::optional<uint16_t>
    {
        return identify_control_index_valid_ ? std::optional<uint16_t>{identify_control_index_} : std::nullopt;
    }

    // Packet Processing

    /// Process a received ADP packet
    /// @param adpdu The received ADPDU
    /// @param now Current time for timeout tracking
    auto receive_adpdu(AdpDu const& adpdu, TimePoint now) -> void;

    /// True for an ENTITY_DISCOVER for every entity or for this one (IEEE 1722.1-2021 Clause 6.2.6).
    [[nodiscard]] auto is_discover_for_us(AdpDu const& adpdu) const noexcept -> bool
    {
        return adpdu.is_entity_discover() && (adpdu.entity_id == Eui64{} || adpdu.entity_id == entity_.entity_id);
    }

    /// Hand the current ENTITY_AVAILABLE to @p send now (a local controller's DISCOVER), outside
    /// the advertise timers. A sent reply is a transmission: available_index advances (Clause
    /// 6.2.2.15). Its result is not counted in consecutive_send_failures(), which is the network's.
    template <typename Send>
    [[nodiscard]] auto reply_available(Send&& send) -> bool
    {
        adpdu_.set_message_type(ADP_MESSAGE_TYPE_ENTITY_AVAILABLE);
        return advance_available_index(std::forward<Send>(send)(std::as_const(adpdu_)));
    }

    /// Periodic tick - call this regularly to process timers
    /// @param now Current time for timer processing
    auto tick(TimePoint now) -> void;

    // Configuration

    /// Get the current configuration
    [[nodiscard]] auto config() const noexcept -> AdpAdvertiserConfig const& { return config_; }

    /// Update the configuration
    /// @param config The new advertiser configuration
    void set_config(AdpAdvertiserConfig const& config) noexcept
    {
        config_ = config;
        adpdu_.set_valid_time(config_.valid_time);
    }

    /// Get the number of consecutive send failures
    [[nodiscard]] auto consecutive_send_failures() const noexcept -> uint32_t { return consecutive_send_failures_; }

    // The Milan advertise state machine

    /// Advertise as Milan v1.3 5.6 has a PAAD-AE do it. Call before start().
    ///
    /// The ADPDU says valid_time 10 (5.6.2), and ENTITY_AVAILABLE goes out
    /// by the advertise state machine of 5.6.3 in place of a fixed interval:
    ///
    ///  - every ENTITY_AVAILABLE waits out TMR_DELAY first, a random time of
    ///    0 to 4 s (0 to 2 s for the first one after start-up), "to avoid
    ///    storms of ADP ENTITY_AVAILABLE messages, which could collapse the
    ///    network, when several devices are powered up simultaneously or
    ///    when a controller sends an ADP ENTITY_DISCOVER";
    ///  - after one is sent, TMR_ADVERTISE runs for 5 s and then asks for
    ///    the next, so they are 5 to 9 s apart;
    ///  - an ENTITY_DISCOVER for this entity or for all, and a change of
    ///    the entity (a new grandmaster: notify_entity_changed()), ask for
    ///    one at once when none is waiting, and are ignored while one is
    ///    (Table 5.56).
    ///
    /// An entity that does not call this advertises as before: at start(),
    /// every reannounce_interval, and at once for an ENTITY_DISCOVER or a
    /// change.
    void use_milan_advertise() noexcept
    {
        config_.milan_advertise = true;
        config_.valid_time = MILAN_ADP_VALID_TIME;
        adpdu_.set_valid_time(config_.valid_time);
    }

    /// Whether an ENTITY_AVAILABLE is waiting out its TMR_DELAY (the DELAY
    /// state of Milan v1.3 Table 5.54). False without use_milan_advertise().
    [[nodiscard]] auto milan_advertise_delayed() const noexcept -> bool
    {
        return config_.milan_advertise && state_ == AdpAdvertiserState::Advertising && milan_state_ == MilanAdvertise::Delay;
    }

    /// Replace the draw of TMR_DELAY: @p draw is given the longest delay
    /// allowed and answers one from 0 to that (an answer outside is brought
    /// inside). Without it the delay comes from a generator seeded with the
    /// entity ID, so that two entities do not draw the same sequence.
    void set_random_delay(statusbar::sg14::inplace_function<std::chrono::milliseconds(std::chrono::milliseconds), 64> draw)
    {
        random_delay_ = std::move(draw);
    }

  private:
    /// The two states of Milan v1.3 Table 5.54 an advertising entity is in;
    /// its DOWN is AdpAdvertiserState::Stopped.
    enum class MilanAdvertise : uint8_t
    {
        Delay,    ///< TMR_DELAY runs: an ENTITY_AVAILABLE is owed when it ends
        Waiting,  ///< TMR_ADVERTISE runs: nothing is owed until it ends or an event asks
    };

    /// A seed no two entities share and that is never zero (xorshift's fixed point).
    [[nodiscard]] static constexpr auto random_seed_from(Eui64 const& entity_id) noexcept -> uint32_t
    {
        uint64_t const id = entity_id.to_uint64();
        return (static_cast<uint32_t>(id ^ (id >> 32U)) ^ 0x9E3779B9U) | 1U;
    }

    /// A delay from 0 to @p longest, from set_random_delay()'s draw or our own.
    [[nodiscard]] auto draw_delay(std::chrono::milliseconds longest) noexcept -> std::chrono::milliseconds;
    /// Enter DELAY: an ENTITY_AVAILABLE is owed after a TMR_DELAY of at most @p longest.
    void begin_milan_delay(TimePoint now, std::chrono::milliseconds longest) noexcept;
    /// start() under Milan: 5.6.3.5.2 the first time, 5.6.3.5.3 (LINK_UP) after.
    void start_milan(TimePoint now) noexcept;
    /// Without Milan: an ENTITY_AVAILABLE at once, or owed while held.
    void start_at_once(TimePoint now);
    /// tick() under Milan: TMR_DELAY and TMR_ADVERTISE, and a change that asked.
    void tick_milan(TimePoint now);
    /// An ENTITY_DISCOVER that is for us, while advertising.
    void answer_discover(TimePoint now);
    /// Send Entity Available message
    /// @return true if send succeeded, false if send failed or no callback
    auto send_entity_available() -> bool;

    /// After an ENTITY_AVAILABLE @p sent, advance available_index and tell
    /// on_available_index_change (IEEE 1722.1-2021 Clause 6.2.2.15); returns @p sent.
    auto advance_available_index(bool sent) -> bool;

    /// Send Entity Departing message. An availability cycle ends with it:
    /// available_index starts again from zero (IEEE 1722.1-2021 6.2.2.15),
    /// so the first ENTITY_AVAILABLE after it carries 0, as after a power
    /// cycle, whether or not the PDU could be sent.
    /// @return true if send succeeded, false if send failed or no callback
    auto send_entity_departing() -> bool;
    /// The ENTITY_DEPARTING PDU of this entity: available_index zero on transmit.
    [[nodiscard]] auto departing_adpdu() const -> AdpDu;
    /// available_index back to zero, in the PDU and for whoever follows it (the ENTITY descriptor).
    void restart_available_index();

    DescriptorEntity entity_;  // Owned snapshot (~312 bytes) — see ctor for rationale
    AdpAdvertiserCallbacks callbacks_;
    AdpAdvertiserConfig config_;
    uint16_t identify_control_index_ = 0;
    bool identify_control_index_valid_ = false;

    AdpAdvertiserState state_ = AdpAdvertiserState::Stopped;
    AdpDu adpdu_;
    uint32_t available_index_ = 0;
    uint32_t consecutive_send_failures_ = 0;  // Track send failures for diagnostics
    TimePoint last_announce_time_;

    MilanAdvertise milan_state_ = MilanAdvertise::Delay;
    TimePoint milan_deadline_{};         ///< when TMR_DELAY (in Delay) or TMR_ADVERTISE (in Waiting) ends
    bool milan_started_before_ = false;  ///< a start() after the first is a LINK_UP
    bool milan_change_pending_ = false;  ///< notify_entity_changed() since the last tick()
    bool held_ = false;                  ///< see hold()
    TimePoint hold_since_{};             ///< the later of hold(true) and the start() under it: ADP_HOLD_LIMIT counts from here
    bool owed_ = false;                  ///< without Milan: start()'s ENTITY_AVAILABLE, held
    bool link_paused_ = false;           ///< link_down() since the last start(): stop() still departs
    uint32_t random_state_;              ///< xorshift32, for TMR_DELAY
    statusbar::sg14::inplace_function<std::chrono::milliseconds(std::chrono::milliseconds), 64> random_delay_{};
};

//
// NanoAVB ADP Discovery - Controller-side entity discovery
//

/// Callbacks for ADP discovery operations
struct AdpDiscoveryCallbacks
{
    /// Called to send an ADP packet (ENTITY_DISCOVER)
    statusbar::sg14::inplace_function<bool(AdpDu const&), 64> send_adpdu;

    /// Called when a new entity is discovered
    statusbar::sg14::inplace_function<void(atdecc::DiscoveredEntity const&), 64> on_entity_available;

    /// Called when an entity's state changes (new available_index)
    statusbar::sg14::inplace_function<void(atdecc::DiscoveredEntity const&), 64> on_entity_updated;

    /// Called when an entity departs or times out, told the time of the
    /// receive_adpdu()/tick() it fires from.
    statusbar::sg14::inplace_function<void(Eui64, sm::TimePoint), 64> on_entity_departing;
};

/// NanoAvbAdpDiscovery - discovers and tracks remote ATDECC entities
class NanoAvbAdpDiscovery
{
  public:
    using TimePoint = sm::TimePoint;

    explicit NanoAvbAdpDiscovery(AdpDiscoveryCallbacks callbacks = {});

    /// Set or update callbacks
    void set_callbacks(AdpDiscoveryCallbacks callbacks);

    /// Receive an ADPDU from the network
    void receive_adpdu(AdpDu const& adp, Eui48 const& src_mac, TimePoint now);

    /// Send broadcast ENTITY_DISCOVER
    void discover_all(TimePoint now = TimePoint::clock::now());

    /// Send targeted ENTITY_DISCOVER for a specific entity
    void discover(Eui64 const& target, TimePoint now = TimePoint::clock::now());

    /// Periodic tick for entity expiry checking
    void tick(TimePoint now);

    /// Find entity by ID
    [[nodiscard]] auto find_entity(Eui64 const& id) const -> atdecc::DiscoveredEntity const* { return ctx_.entities.find(id); }

    /// Get MAC address for a known entity
    [[nodiscard]] auto mac_for_entity(Eui64 const& id) const -> std::optional<Eui48> { return ctx_.entities.mac_for_entity(id); }

    /// Number of known entities
    [[nodiscard]] auto entity_count() const -> size_t { return ctx_.entities.count(); }

    /// Iterate over all known entities
    template <typename F>
    void for_each_entity(F&& fn) const
    {
        ctx_.entities.for_each(std::forward<F>(fn));
    }

  private:
    void wire_callbacks();

    AdpDiscoveryCallbacks callbacks_;
    /// The time of the receive_adpdu()/tick() being handled: what the
    /// departure callback is told (it fires from inside the state machine).
    TimePoint last_event_time_{};
    atdecc::DiscoveryContext ctx_;
    atdecc::AdpDiscoveryStateMachine<> sm_;
};

}  // namespace statusbar::nanoavb
