#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// NanoAVB SRP - MVRP/MSRP handler skeletons
/// Skeleton classes for MRP-based stream reservation protocols

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb_base.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/srp/srp_capacity.hpp"
#include "statusbar/srp/srp_msrp_participant.hpp"
#include "statusbar/srp/srp_mvrp_participant.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/tsn/tsn.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <functional>
#include <optional>
#include <span>
#include <utility>

namespace statusbar::nanoavb {

using ieee::Eui48;
using ieee::Eui64;
using statusbar::failure;
using statusbar::Status;
using statusbar::StatusValue;
using statusbar::success;
using statusbar::srp::mrp::AttributeEvent;
using tsn::StreamId;
using TimePoint = sm::TimePoint;

//
// MVRP Types
//
/// VLAN registration state
enum class VlanState : uint8_t
{
    Unregistered,
    Registered,
    Pending,
    Failed,
};

/// VLAN registration info
struct VlanInfo
{
    uint16_t vlan_id = 0;
    VlanState state = VlanState::Unregistered;
};

//
// MSRP Types
//
/// Stream reservation state (for talker)
enum class TalkerReservationState : uint8_t
{
    Idle,
    Advertising,
    Ready,
    /// Handed a greater latency than the one its reservation was made with
    /// (IEEE 802.1Q 35.2.2.8.6): its Talker Advertise has left, a Talker
    /// Failed with Failure Code 7 stands for it, and the Advertise with the
    /// new latency is declared two LeaveAll periods on (35.2.2.8). Not to be
    /// sent meanwhile (MsrpHandler::talker_advertise).
    Failed,
    /// Its parameters are known and nothing is declared: no listener has
    /// asked for the stream (MsrpHandler::set_talker_waits_for_listener).
    Waiting,
};

/// Stream reservation state (for listener)
enum class ListenerReservationState : uint8_t
{
    Idle,
    AskingFailed,
    Ready,
    ReadyFailed,
    /// Attached with nothing declared: neither a Talker Advertise nor a
    /// Talker Failed is registered for the stream (MsrpHandler::listener_attach).
    Waiting,
};

/// Talker stream info for MSRP
struct TalkerStreamSrpInfo
{
    StreamId stream_id{};
    Eui48 dest_address{};
    uint16_t vlan_id = srp::DEFAULT_SR_CLASS_A_VID;
    uint16_t max_frame_size = 0;
    uint16_t max_interval_frames = 0;
    uint8_t priority = srp::SR_CLASS_A_PRIORITY;
    uint32_t accumulated_latency = 0;
    TalkerReservationState state = TalkerReservationState::Idle;
    uint8_t failure_code = 0;
    Eui64 failure_bridge_id{};
};

/// A remote Talker attribute this port registers for a stream: what a
/// Milan sink compares with the parameters it probed (Milan v1.3 5.3.8.8).
struct RegisteredTalker
{
    Eui48 dest_address{};
    uint16_t vlan_id{0};
    /// The attribute is a Talker Failed, not a Talker Advertise.
    bool failed{false};
    /// The attribute's AccumulatedLatency in nanoseconds (IEEE 802.1Q-2022 35.2.2.8.6).
    uint32_t accumulated_latency{0};
    /// A Talker Failed's FailureInformation (35.2.2.8.7); zero for a Talker Advertise.
    uint8_t failure_code{0};
    Eui64 failure_bridge_id{};
};

/// What MSRP has of one of this port's talker streams: whether its Talker
/// attribute is on the wire, and the Listener attribute a peer registers for
/// the stream, if any. Milan v1.3 Table 5.9 makes a stream output's flags of
/// the two.
struct TalkerRegistration
{
    bool declared{false};
    std::optional<statusbar::srp::msrp::ListenerDeclaration> listener{};

    auto operator==(TalkerRegistration const&) const noexcept -> bool = default;
};

/// The one Talker attribute a listener stream follows: the destination
/// address and VLAN a Milan sink was given by its talker's PROBE_TX_RESPONSE
/// (Milan v1.3 5.3.8.8, 5.3.8.9). A listener stream without one follows any
/// Talker attribute of its StreamID, as IEEE 802.1Q has it.
struct TalkerMatch
{
    Eui48 dest_address{};
    /// 0: the answer named no VLAN. An IEEE 1722.1 talker sends 0 for "the
    /// VLAN of the SRP Domain attribute" (IEEE 1722.1-2021 8.2.1.17; a Milan
    /// talker names its VLAN, Table 5.48), and a Talker attribute on any
    /// VLAN is the one.
    uint16_t vlan_id{0};

    [[nodiscard]] constexpr auto admits(RegisteredTalker const& talker) const noexcept -> bool
    {
        return (talker.dest_address == dest_address) && ((vlan_id == 0) || (talker.vlan_id == vlan_id));
    }
};

/// Listener stream info for MSRP: one record per talker stream this port
/// listens to, however many of its inputs are bound to that stream.
struct ListenerStreamSrpInfo
{
    StreamId stream_id{};
    ListenerReservationState state = ListenerReservationState::Idle;
    /// Inputs attached to the stream. The Listener declaration stands on the
    /// wire while this is above zero and is withdrawn when the last goes.
    uint16_t attached{0};
    /// The only Talker attribute the stream follows, when its last attach
    /// named one (MsrpHandler::listener_attach); none: any of its StreamID.
    std::optional<TalkerMatch> follows{};
};

/// Domain info for MSRP: one SR class's SRclassID, SRclassPriority and SRclassVID (IEEE 802.1Q-2022 Clause 35.2.2.9).
struct DomainInfo
{
    uint8_t sr_class_id = 6;  // Class A
    uint8_t sr_class_priority = 3;
    uint16_t sr_class_vid = 2;

    [[nodiscard]] constexpr auto operator==(DomainInfo const&) const noexcept -> bool = default;
};

/// The default Class B Domain (IEEE 802.1Q-2022 Clause 35.2.2.9): SRclassID 5, priority 2, VID 2.
inline constexpr DomainInfo CLASS_B_DOMAIN{
    .sr_class_id = statusbar::srp::msrp::SR_CLASS_B,
    .sr_class_priority = srp::SR_CLASS_B_PRIORITY,
    .sr_class_vid = srp::DEFAULT_SR_CLASS_B_VID};

/// The MSRP participant's tables at the full capacity of @p Limits. The records kept for the
/// port's own streams are MsrpHandler::keep_talker_records() and keep_input_records().
template <class Limits = statusbar::srp::msrp::DefaultMsrpLimits>
[[nodiscard]] constexpr auto entity_msrp_config() noexcept -> statusbar::srp::msrp::MsrpConfig
{
    statusbar::srp::msrp::MsrpConfig config{};
    config.max_talker_advertise = Limits::max_talker_advertise;
    config.max_talker_failed = Limits::max_talker_failed;
    config.max_listeners = Limits::max_listeners;
    config.max_interesting_stream_ids = std::min(config.max_interesting_stream_ids, Limits::max_interesting_stream_ids);
    return config;
}

//
// MVRP Handler Callback Interface
//
/// Callbacks for MVRP operations
/// The network layer implements these to send/receive MVRP packets
struct MvrpCallbacks
{
    /// Called when the handler needs to send an MVRP packet
    /// @param packet The raw MVRP packet data to send
    /// @return true if send was successful
    statusbar::sg14::inplace_function<bool(std::span<uint8_t const> packet), 64> send_packet;

    /// Called when VLAN registration state changes
    statusbar::sg14::inplace_function<void(uint16_t vlan_id, VlanState state), 64> on_vlan_state_change;
};

//
// MVRP Handler
//
/// MvrpHandler - skeleton class for MVRP VLAN registration
/// Uses statusbar::srp::mvrp structures
/// Does NOT directly send/receive packets - uses callback interface
/// Milan's MRP timers (Milan v1.3 4.2.7.1.1, Table 4.3): joinTime 200 ms,
/// LeaveTime 5000 ms, a leavealltimer of 10 to 15 s and a 1000 ms
/// periodictimer, which MVRP runs and MSRP does not (IEEE 802.1Q-2022
/// 5.18.3 c: MSRP has no Periodic Transmission). The long LeaveTime goes with the Registrar's instant leave
/// (4.2.7.2.2, set_instant_leave), which sees an explicit withdrawal at once.
inline constexpr statusbar::srp::mrp::TimerConfig MILAN_MRP_TIMERS{
    .join_time = std::chrono::milliseconds{200},
    .leave_time = std::chrono::milliseconds{5000},
    .leave_all_time_min = std::chrono::milliseconds{10000},
    .leave_all_time_max = std::chrono::milliseconds{15000},
    .periodic_time = std::chrono::milliseconds{1000},
};

class MvrpHandler
{
  public:
    /// Construct with an explicit MVRP config and callbacks. The
    /// config is forwarded to the underlying MvrpParticipant and
    /// determines the fixed capacity for all attribute and observer
    /// tables; sizing must be decided at program initialization time.
    explicit MvrpHandler(statusbar::srp::mvrp::MvrpConfig const& config, MvrpCallbacks callbacks = {})
        : callbacks_{std::move(callbacks)}
        , participant_{config}
    {
        // vlans_ is fixed-capacity (inplace_vector); nothing to reserve. The
        // participant_ ctor already validates config.max_vlans against the
        // compile-time limit (throws std::bad_alloc if it exceeds capacity).
        //
        // The participant sends through this handler, once and for good: every
        // PDU goes to whatever send_packet is in force at that moment, so a
        // callback replaced by set_callbacks() or cleared by drop_sender() is
        // never outlived by a copy inside the participant. `this` is stable:
        // the handler is neither copied nor moved (below).
        participant_.set_send_pdu([this](std::span<uint8_t const> const packet) { return send(packet); });
    }
    MvrpHandler(MvrpHandler const&) = delete;
    MvrpHandler(MvrpHandler&&) = delete;
    auto operator=(MvrpHandler const&) -> MvrpHandler& = delete;
    auto operator=(MvrpHandler&&) -> MvrpHandler& = delete;
    ~MvrpHandler() = default;

    /// Get the MVRP EtherType
    [[nodiscard]] static constexpr auto ethertype() noexcept -> uint16_t { return srp::MVRP_ETHERTYPE; }

    /// Get the MVRP multicast address
    [[nodiscard]] static constexpr auto multicast_address() noexcept -> uint64_t { return srp::MVRP_MULTICAST_ADDRESS; }

    /// Set or update callbacks after construction
    /// This allows wiring up network handlers after both components are created
    /// @param callbacks The new callback interface
    void set_callbacks(MvrpCallbacks callbacks) { callbacks_ = std::move(callbacks); }

    /// Install just the sender, leaving the other hooks as they are
    /// (set_callbacks replaces the whole struct; this updates one field).
    /// For the owner of the network path, which comes and goes with the
    /// run, while the hooks are the entity's and are installed once.
    void set_send_packet(decltype(MvrpCallbacks::send_packet) send) { callbacks_.send_packet = std::move(send); }

    /// The MRP timer durations of this port from here on (see
    /// MsrpHandler::set_mrp_timers). An invalid @p timers is refused: the
    /// call fails and the durations in force stay.
    [[nodiscard]] auto set_mrp_timers(statusbar::srp::mrp::TimerConfig const& timers) noexcept -> Status
    {
        if (!participant_.set_mrp_timers(timers)) {
            return failure(make_error_code(NanoAvbError::InvalidConfiguration));
        }
        return success();
    }

    /// The MRP timer durations in force.
    [[nodiscard]] auto mrp_timers() const noexcept -> statusbar::srp::mrp::TimerConfig const& { return participant_.mrp_timers(); }

    /// Forget the sender: nothing goes out until set_send_packet() or
    /// set_callbacks() installs another. For the owner of the network path
    /// to call before it takes that path away, so a Leave or re-declaration
    /// that falls due in between has nowhere stale to go. The other hooks stay.
    void drop_sender() noexcept { callbacks_.send_packet = {}; }

    /// Register a VLAN
    /// @param vlan_id The VLAN ID to register (1-4094)
    /// @return InvalidVlanId for an id that is no VLAN, and VlanTableFull
    /// when there is no room for it: every slot of the handler holds a VLAN
    /// declared, or the participant refused the declaration because its
    /// table, which also holds every VLAN the port has registered from the
    /// network, is full. A VLAN there was no room for is not declared and
    /// declares_vlan() says so; it waits, and a tick() declares it once there
    /// is room, until withdraw_vlan() or withdraw_all() lets go of it.
    [[nodiscard]] auto register_vlan(uint16_t vlan_id, TimePoint now) -> Status;

    /// Keep @p vlans of the participant's VLAN records for the VLANs this
    /// port declares (MvrpParticipant::set_own_vlan_records): the VLANs the
    /// bridge declares, which arrive from link-up on, cannot take them. An
    /// entity keeps one, for the VLAN of its SR class Domain, told before
    /// the link comes up; a VLAN that replaces it (a Domain adopted from the
    /// wire) then has the record of the one it replaces once that one's
    /// Leave has gone, and a tick() declares it. A sink's VLAN counts as the
    /// port's own while it is declared and has no record kept for it: it
    /// waits for room when there is none. Zero, the default, keeps nothing.
    void keep_vlan_records(size_t const vlans) noexcept { participant_.set_own_vlan_records(vlans); }
    [[nodiscard]] auto vlan_records_kept() const noexcept -> size_t { return participant_.own_vlan_records(); }

    /// MVRPDUs received with an invalid field (MvrpParticipant::malformed_pdu_count).
    [[nodiscard]] auto malformed_pdu_count() const noexcept -> size_t { return participant_.malformed_pdu_count(); }

    /// Withdraw a VLAN registration, or stop waiting for the room to make it.
    /// A VLAN this port never registered is left as it is: there is nothing
    /// the call can fail on.
    /// @param vlan_id The VLAN ID to withdraw
    void withdraw_vlan(uint16_t vlan_id, TimePoint now);

    /// The end of a run: withdraw every VLAN this port registered and send
    /// the Leaves now rather than at a join timer a stopping reactor never
    /// reaches. Nothing registered: nothing sent.
    void withdraw_all(TimePoint now);

    /// The link came back after it went away: the VLANs registered before are forgotten and ours
    /// declared again with a LeaveAll (MvrpParticipant::restart_port). Nothing before the first start.
    void restart_port(TimePoint const now)
    {
        if (started_) {
            participant_.restart_port(now);
        }
    }

    /// The VLANs this entity's settled Milan sinks use, all of them (Milan
    /// v1.3 4.4.1: a Listener declares a VID attribute for each). A VLAN
    /// that enters the list is declared and one that leaves it is withdrawn.
    /// register_vlan() and this hold a VLAN each on their own: it is declared
    /// while either holds it, so a sink that leaves the entity's own VLAN
    /// takes nothing away, and withdraw_vlan() leaves a sink's VLAN declared.
    /// An id outside 1 to 4094, a repeat and an id there is no room for (see
    /// register_vlan) are left out of the list. The last waits: a tick()
    /// declares it and puts it in the list once there is room, while the
    /// sinks still use it.
    void set_sink_vlans(std::span<uint16_t const> vlans, TimePoint now);

    /// The VLANs set_sink_vlans() last took.
    [[nodiscard]] auto sink_vlans() const noexcept -> std::span<uint16_t const> { return sink_vlans_; }

    /// Get the registration state of a VLAN
    /// @param vlan_id The VLAN ID to query
    [[nodiscard]] auto get_vlan_state(uint16_t vlan_id) const noexcept -> VlanState;

    /// Whether this end declares @p vlan_id: register_vlan() or a sink's VLAN
    /// (set_sink_vlans) holds it and its Join is in force.
    [[nodiscard]] auto declares_vlan(uint16_t const vlan_id) const noexcept -> bool
    {
        return get_vlan_state(vlan_id) != VlanState::Unregistered;
    }

    /// Whether the peer (the bridge) declares @p vlan_id to this port: the
    /// participant's Registrar for it is IN (IEEE 802.1Q 10.7.8).
    [[nodiscard]] auto peer_declares_vlan(uint16_t const vlan_id) const noexcept -> bool
    {
        return participant_.is_vlan_registered(vlan_id);
    }

    /// Process a received MVRP packet
    /// @param packet The raw MVRP packet data
    /// @param now Current time for timeout tracking
    auto receive_packet(std::span<uint8_t const> packet, TimePoint now) -> void;

    /// Periodic tick - call this regularly to process timers
    /// @param now Current time for timer processing
    auto tick(TimePoint now) -> void;

    /// Get all registered VLANs
    [[nodiscard]] auto vlans() const noexcept -> std::span<VlanInfo const> { return vlans_; }

    /// Whether the participant is running: started (BEGIN!) by the first use
    /// of a run, stopped by withdraw_all() at its end.
    [[nodiscard]] auto started() const noexcept -> bool { return started_; }

    /// When this port's MRP timers next need tick(), on the clock tick() is
    /// told, as nanoseconds; nullopt while the participant is not running.
    /// The loop that drives the handler must not sleep past it: a jointimer
    /// served late sends its message late.
    [[nodiscard]] auto next_deadline_ns() const noexcept -> std::optional<int64_t>
    {
        auto const next = participant_.next_deadline();
        if ((!started_) || (next == TimePoint::max())) {
            return std::nullopt;
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(next.time_since_epoch()).count();
    }

    /// Its tables (MemoryMap).
    void map_memory(MemoryMap& map, std::string_view const at) const
    {
        map.member(at, "VLANs", sizeof(vlans_), MemoryKind::build, "DefaultMvrpLimits::max_vlans");
        map.member(at, "participant", sizeof(participant_), MemoryKind::build, "MVRP attribute tables, DefaultMvrpLimits");
    }

  private:
    /// The one way a PDU leaves: through the send_packet in force now.
    auto send(std::span<uint8_t const> const packet) -> bool
    {
        return callbacks_.send_packet ? callbacks_.send_packet(packet) : false;
    }

    using VlanIds = statusbar::sg14::inplace_vector<uint16_t, statusbar::srp::mvrp::DefaultMvrpLimits::max_vlans>;

    /// Declare @p vlan_id, whoever holds it: the participant's Join, then its
    /// slot in vlans_. A declaration the participant refuses leaves vlans_
    /// saying what is true: the VLAN is not declared.
    [[nodiscard]] auto declare(uint16_t vlan_id, TimePoint now) -> Status;
    /// The participant's Join for @p vlan_id, the participant started for
    /// it when this is the run's first use. False when it was refused.
    [[nodiscard]] auto join(uint16_t vlan_id, TimePoint now) -> bool;
    /// The slot @p vlan_id is declared in: its own, a free one, or one a
    /// withdrawn VLAN left. Null when every slot holds a VLAN declared.
    [[nodiscard]] auto slot_for(uint16_t vlan_id) noexcept -> VlanInfo*;
    /// Withdraw @p vlan_id, which nobody holds any more.
    void undeclare(uint16_t vlan_id, TimePoint now);
    /// @p vlan_id of a new sink list goes into @p next, declared when nobody
    /// held it, or into @p waiting when there was no room to declare it.
    void take_sink_vlan(VlanIds& next, VlanIds& waiting, uint16_t vlan_id, TimePoint now);
    /// The VLANs of @p waiting there is now room for, declared and moved to @p held.
    void declare_waiting(VlanIds& waiting, VlanIds& held, TimePoint now);
    /// The end of a run: nobody holds a VLAN or waits for one.
    void release_holds() noexcept
    {
        entity_vlans_.clear();
        sink_vlans_.clear();
        entity_waiting_.clear();
        sink_waiting_.clear();
    }

    MvrpCallbacks callbacks_;
    // Fixed-capacity (no heap): VLAN count per endpoint is tiny in practice.
    // Capacity matches the wrapped MvrpParticipant's compile-time limit.
    statusbar::sg14::inplace_vector<VlanInfo, statusbar::srp::mvrp::DefaultMvrpLimits::max_vlans> vlans_;
    /// The VLANs register_vlan() holds.
    VlanIds entity_vlans_{};
    /// The VLANs set_sink_vlans() holds.
    VlanIds sink_vlans_{};
    /// The VLANs register_vlan() was asked for with no room to declare them.
    VlanIds entity_waiting_{};
    /// The VLANs of the sinks' list there was no room to declare.
    VlanIds sink_waiting_{};
    statusbar::srp::mvrp::MvrpParticipant participant_;
    bool started_{false};
};

//
// MSRP Handler Callback Interface
//
/// Callbacks for MSRP operations
/// The network layer implements these to send/receive MSRP packets
struct MsrpCallbacks
{
    /// Called when the handler needs to send an MSRP packet
    /// @param packet The raw MSRP packet data to send
    /// @return true if send was successful
    statusbar::sg14::inplace_function<bool(std::span<uint8_t const> packet), 64> send_packet;

    /// Called when talker stream reservation state changes, told the time of
    /// the call that changed it. Reserved: the handler declares its own talker
    /// state from talker_advertise()/talker_withdraw() and fires nothing here
    /// yet; a consumer written against it gets the time once it does.
    statusbar::sg14::inplace_function<void(StreamId const& stream_id, TalkerReservationState state, TimePoint now), 64>
        on_talker_state_change;

    /// Called when an attached listener stream's declaration changes because
    /// the remote talker's registration did (Waiting, Ready and AskingFailed,
    /// see on_remote_talker_changed). Fires from receive_packet()/tick(), told that
    /// call's time: a Milan sink's re-probe timer starts from the event's
    /// instant, not from whatever the consumer has lying around.
    statusbar::sg14::inplace_function<void(StreamId const& stream_id, ListenerReservationState state, TimePoint now), 64>
        on_listener_state_change;

    /// Called when a remote Talker attribute (Advertise or Failed) for
    /// @p stream_id was registered, refreshed, changed or withdrawn, whether
    /// or not a listener here is attached to the stream. Fires from
    /// receive_packet()/tick(), told that call's time, after the handler has
    /// brought its own Listener declaration up to date: registered_talker()
    /// inside the callback is what stands now.
    statusbar::sg14::inplace_function<void(StreamId const& stream_id, TimePoint now), 64> on_remote_talker;

    /// Called when the set of remote listeners for one of OUR advertised talker
    /// streams changes. `ready` is true when at least one registered listener
    /// permits transmit on `stream_id` (the talker may start sending), false
    /// otherwise. Fires from receive_packet()/tick() on listener register/leave,
    /// told that call's time: the talker drives its own SM from it. It also
    /// fires, with `ready` true, from inside the talker_advertise() that hands
    /// over a stream whose Listener was registered before the handler had the
    /// stream: no register would follow to tell of that one.
    statusbar::sg14::inplace_function<void(StreamId const& stream_id, bool ready, TimePoint now), 64> on_talker_listener;

    /// Called when the Class A Domain in force changed: adopted from the
    /// wire (Milan v1.3 4.2.7.2.1, see MsrpHandler::set_adopt_domain), told
    /// the time of the receive_packet() that brought the peer's; or back to
    /// the configured one (MsrpHandler::return_to_configured_domain), told
    /// the time of the startup or Link Up. The Domain now declared; the
    /// entity takes its VLAN and priority to its streams.
    statusbar::sg14::inplace_function<void(DomainInfo const& domain, TimePoint now), 64> on_domain_adopted;
};

//
// MSRP Handler
//
/// MsrpHandler - skeleton class for MSRP stream reservation
/// @tparam MaxStreams Compile-time capacity for talker/listener stream tracking; a withdrawn
///         (Idle) entry is reused by the next new StreamID
/// @tparam Limits The MSRP participant's table capacities
template <
    size_t MaxStreams = std::max<size_t>(32, statusbar::srp::MAX_ENTITY_STREAMS),
    class Limits = statusbar::srp::msrp::DefaultMsrpLimits>
class MsrpHandler
{
  public:
    explicit MsrpHandler(statusbar::srp::msrp::MsrpConfig const& config, MsrpCallbacks callbacks = {})
        : callbacks_{std::move(callbacks)}
        , participant_{with_own_observer(config)}
    {
        // The participant sends through this handler, once and for good: every
        // PDU goes to whatever send_packet is in force at that moment, so a
        // callback replaced by set_callbacks() or cleared by drop_sender() is
        // never outlived by a copy inside the participant.
        participant_.set_send_pdu([this](std::span<uint8_t const> const packet) { return send(packet); });
        // Observe remote listener declarations so we can tell a talker when a
        // listener becomes ready (or stops being ready) for one of its streams.
        // Safe: the handler is neither copied nor moved (below), so `this` is
        // stable for the lifetime of the captured observer and sender.
        // The subscription is taken: it is the first, and with_own_observer()
        // made the slot it goes into.
        (void)participant_.subscribe(statusbar::srp::msrp::Observer{
            .on_talker_advertise =
                [this](statusbar::srp::msrp::TalkerAdvertiseFirstValue const& fv, statusbar::srp::msrp::Operation op) {
                    if (op == statusbar::srp::msrp::Operation::Register) {
                        on_remote_talker_changed(fv.stream_id);
                    }
                },
            .on_talker_failed =
                [this](statusbar::srp::msrp::TalkerFailedFirstValue const& fv, statusbar::srp::msrp::Operation op) {
                    if (op == statusbar::srp::msrp::Operation::Register) {
                        on_remote_talker_changed(fv.advertise.stream_id);
                    }
                },
            .on_talker_leave = [this](tsn::StreamId const& sid) { on_remote_talker_changed(sid); },
            .on_listener = [this](
                               tsn::StreamId const& sid,
                               statusbar::srp::msrp::ListenerDeclaration /*decl*/,
                               statusbar::srp::msrp::Operation /*op*/) { notify_talker_listener(sid); },
            .on_listener_leave = [this](tsn::StreamId const& sid) { notify_talker_listener(sid); },
            .on_domain =
                [this](statusbar::srp::msrp::DomainFirstValue const& fv, statusbar::srp::msrp::Operation op) {
                    on_remote_domain(fv, op);
                },
        });
    }

    MsrpHandler(MsrpHandler const&) = delete;
    MsrpHandler(MsrpHandler&&) = delete;
    auto operator=(MsrpHandler const&) -> MsrpHandler& = delete;
    auto operator=(MsrpHandler&&) -> MsrpHandler& = delete;
    ~MsrpHandler() = default;

    [[nodiscard]] static constexpr auto ethertype() noexcept -> uint16_t { return srp::MSRP_ETHERTYPE; }
    [[nodiscard]] static constexpr auto multicast_address() noexcept -> uint64_t { return srp::MSRP_MULTICAST_ADDRESS; }

    void set_callbacks(MsrpCallbacks callbacks) { callbacks_ = std::move(callbacks); }

    /// Install just the sender, leaving the other hooks as they are
    /// (set_callbacks replaces the whole struct; this updates one field).
    /// For the owner of the network path, which comes and goes with the
    /// run, while the hooks (on_domain_adopted, on_talker_listener, ...)
    /// are the entity's and are installed once, before the first start.
    void set_send_packet(decltype(MsrpCallbacks::send_packet) send) { callbacks_.send_packet = std::move(send); }

    /// Forget the sender: nothing goes out until set_send_packet() or
    /// set_callbacks() installs another. For the owner of the network path
    /// to call before it takes that path away, so a Leave or re-declaration
    /// that falls due in between has nowhere stale to go. The other hooks stay.
    void drop_sender() noexcept { callbacks_.send_packet = {}; }

    /// Forward a reactor-thread logger to the MSRP participant (Debug-level
    /// MRP event diagnostics).
    void set_logger(logging::Logger const log) noexcept { participant_.set_logger(log); }

    /// Set just the on_talker_listener hook without disturbing the others
    /// (set_callbacks replaces the whole struct; this updates one field).
    void set_on_talker_listener(statusbar::sg14::inplace_function<void(StreamId const&, bool, TimePoint), 64> cb)
    {
        callbacks_.on_talker_listener = std::move(cb);
    }

    /// Set just the on_remote_talker hook without disturbing the others.
    void set_on_remote_talker(statusbar::sg14::inplace_function<void(StreamId const&, TimePoint), 64> cb)
    {
        callbacks_.on_remote_talker = std::move(cb);
    }

    /// Set just the on_listener_state_change hook without disturbing the others.
    void set_on_listener_state_change(
        statusbar::sg14::inplace_function<void(StreamId const&, ListenerReservationState, TimePoint), 64> cb)
    {
        callbacks_.on_listener_state_change = std::move(cb);
    }

    /// Set just the on_domain_adopted hook without disturbing the others.
    void set_on_domain_adopted(statusbar::sg14::inplace_function<void(DomainInfo const&, TimePoint), 64> cb)
    {
        callbacks_.on_domain_adopted = std::move(cb);
    }

    /// Milan v1.3 4.2.7.2.1: a PAAD declares Class A with priority 3 and VLAN 2
    /// and, on receiving a Class A Domain with other parameters, "shall update
    /// its parameters using the received FirstValue and start declaring a
    /// matching MSRP Domain attribute". On, a registered Class A Domain that
    /// differs from ours replaces our priority and VLAN (Class B follows the
    /// VLAN), is re-declared (the old value leaves first) and is reported to
    /// on_domain_adopted. Off by default: IEEE 802.1Q keeps our own.
    void set_adopt_domain(bool const on) noexcept { adopt_domain_ = on; }
    [[nodiscard]] auto adopts_domain() const noexcept -> bool { return adopt_domain_; }

    /// A port that runs the Domain's SR class alone (IEEE 802.1Q-2022 Clause 35.2.1.4): it declares
    /// that class's Domain only, and adopts (set_adopt_domain) a Domain of that class, Class A or B.
    /// Off by default: Class A and Class B are declared and a Class A Domain is adopted. Set before declare_domain().
    void set_single_sr_class(bool const on) noexcept { single_sr_class_ = on; }
    [[nodiscard]] auto single_sr_class() const noexcept -> bool { return single_sr_class_; }

    /// Milan v1.3 4.2.7.2.2 instant leave for every Registrar of this port
    /// (see MsrpParticipant::set_instant_leave).
    void set_instant_leave(bool const on) noexcept { participant_.set_instant_leave(on); }
    [[nodiscard]] auto instant_leave() const noexcept -> bool { return participant_.instant_leave(); }

    /// The MRP timer durations of this port from here on: IEEE 802.1Q Table
    /// 10-7's (statusbar::srp::mrp::TimerConfig{}) or a profile's, such as
    /// MILAN_MRP_TIMERS. An invalid @p timers is refused: the call fails and
    /// the durations in force stay.
    [[nodiscard]] auto set_mrp_timers(statusbar::srp::mrp::TimerConfig const& timers) noexcept -> Status
    {
        return participant_.set_mrp_timers(timers);
    }

    /// The MRP timer durations in force.
    [[nodiscard]] auto mrp_timers() const noexcept -> statusbar::srp::mrp::TimerConfig const& { return participant_.mrp_timers(); }

    /// Diagnostic breakdown of why the talker gate is open/closed for a stream
    /// (record present? operation? registrar In? Ready substate?), for logging
    /// the listener-ready flap. See MsrpParticipant::listener_permit_debug.
    [[nodiscard]] auto listener_permit_debug(StreamId const& stream_id) const noexcept
    {
        return participant_.listener_permit_debug(stream_id);
    }
    /// The configured Domain: declared until an adoption replaces it, and
    /// declared again after return_to_configured_domain().
    void set_domain(DomainInfo const& domain) noexcept
    {
        configured_domain_ = domain;
        domain_ = domain;
    }
    /// The Domain in force: the configured one, or the one adopted from the wire.
    [[nodiscard]] auto domain() const noexcept -> DomainInfo const& { return domain_; }

    /// Milan v1.3 4.2.7.2.1: "After startup or a Link Up event, a PAAD shall
    /// use SR Class Priority 3 and Default VLAN ID 2 for Class A" (here: the
    /// Domain set_domain() gave) "and send MSRPDUs declaring an MSRP Domain
    /// for Class A using these parameters". The peers' registered Domains are
    /// forgotten, so the next Class A Domain received is adopted afresh rather
    /// than taken for one already registered. When the adopted Domain differed,
    /// the configured one is declared again (the adopted value leaves first,
    /// 802.1Q 10.7) and on_domain_adopted hears it; returns whether it did.
    /// The link came back after it went away: what the bridge had declared on this port is
    /// forgotten, each with its Leave (a listener stream goes back to waiting for its Talker
    /// attribute), and every declaration of ours goes out again with a LeaveAll, so the bridge
    /// declares again at once instead of at its own next LeaveAll (MsrpParticipant::restart_port).
    /// Nothing before the first start. The hooks the flush calls
    /// (on_talker_listener, on_listener_state_change, on_remote_talker) are
    /// told @p now, and a Listener withdrawn with its Talker attribute
    /// leaves at @p now.
    void restart_port(TimePoint const now)
    {
        if (started_) {
            last_event_time_ = now;
            participant_.restart_port(now);
        }
    }

    auto return_to_configured_domain(TimePoint const now) -> bool
    {
        participant_.forget_registered_domains();
        if (domain_ == configured_domain_) {
            return false;
        }
        take_domain(configured_domain_, now);
        return true;
    }

    /// Sticky-Listener workaround passthrough. When enabled, registered Listener
    /// attributes are re-declared on every LeaveAll pass so a bridge
    /// keeps the forwarding path to a downstream listener warm. Needed when
    /// feeding a downstream listener through an AVB switch (the strict
    /// end-station change silenced the echo).
    /// See MsrpParticipant::set_redeclare_registered_listeners.
    void set_redeclare_registered_listeners(bool enabled) noexcept { participant_.set_redeclare_registered_listeners(enabled); }

    /// Suppress-LeaveAll workaround passthrough. When enabled, this participant
    /// never originates a LeaveAll; it declares again when the peer's LeaveAll
    /// asks. Needed when feeding a downstream listener through an AVB switch
    /// whose stream forwarding blinks when we send periodic LeaveAlls. See
    /// MsrpParticipant::set_suppress_leaveall.
    void set_suppress_leaveall(bool enabled) noexcept { participant_.set_suppress_leaveall(enabled); }

    /// How long a PROBE_TX_COMMAND keeps a stream's Talker attribute
    /// declared with no Listener registered (Milan v1.3 4.3.3.1).
    static constexpr std::chrono::seconds TALKER_PROBE_VALIDITY{15};

    /// Milan v1.3 4.3.3.1: a Talker attribute is declared only while some
    /// listener wants the stream, "to avoid declaring talker attributes for
    /// Streams that are not requested by any Listener, saving network
    /// resources". With this on, talker_advertise() hands the handler the
    /// stream's parameters and the handler declares them while either
    /// condition of 4.3.3.1 (2) holds: a PROBE_TX_COMMAND for the stream
    /// came in the last 15 seconds (note_talker_probe), or this port is
    /// registering a Listener attribute for its StreamID. It withdraws the
    /// attribute when neither holds any more, and the stream is then
    /// TalkerReservationState::Waiting. Off (the default, IEEE 1722.1's
    /// way) every stream handed to talker_advertise() is declared at once.
    /// Turning it off does not declare what is waiting: the entity
    /// advertises again.
    void set_talker_waits_for_listener(bool const wait) noexcept { talker_waits_for_listener_ = wait; }
    [[nodiscard]] auto talker_waits_for_listener() const noexcept -> bool { return talker_waits_for_listener_; }

    /// Milan v1.3 4.3.3.1 condition 1: whether the talker streams'
    /// destination addresses are the entity's to use ("allocated by the MAAP
    /// protocol and no conflict is being reported"). While they are not, a
    /// handler that waits for a listener declares no Talker attribute and
    /// withdraws, at its next tick(), the ones it had declared. True until
    /// told otherwise; not consulted unless set_talker_waits_for_listener().
    void set_talker_addresses_valid(bool const valid) noexcept { talker_addresses_valid_ = valid; }
    [[nodiscard]] auto talker_addresses_valid() const noexcept -> bool { return talker_addresses_valid_; }

    /// Keep @p streams of the participant's Talker Advertise records for the
    /// talker streams this port will be handed. The participant registers
    /// every stream its bridge declares, from link-up on, in the table its
    /// own declarations go into, and an entity hands its streams over later
    /// (after gPTP has a grandmaster and its addresses are defended): on a
    /// network with as many streams as the table has records there would be
    /// none left for talker_advertise(). Told before the link comes up, with
    /// the number of talker streams the entity has on this port. Zero, the
    /// default, keeps nothing.
    void keep_talker_records(size_t const streams) noexcept { participant_.set_own_talker_advertise_records(streams); }
    [[nodiscard]] auto talker_records_kept() const noexcept -> size_t { return participant_.own_talker_advertise_records(); }

    /// MSRPDUs received with an invalid field (MsrpParticipantT::malformed_pdu_count).
    [[nodiscard]] auto malformed_pdu_count() const noexcept -> size_t { return participant_.malformed_pdu_count(); }

    /// Keep a Talker Advertise and a Talker Failed record of the
    /// participant's for each of the @p inputs stream inputs this port has.
    /// An input attached before its talker is there declares nothing until
    /// the talker's attribute is registered, and on a network with as many
    /// streams as the table has records there would be no record for that
    /// attribute: the input would wait for a talker that is there. Told
    /// before the link comes up, as keep_talker_records() is. A stream an
    /// input attaches to is kept for from the attach on without it.
    void keep_input_records(size_t const inputs) noexcept { participant_.set_followed_talker_records(inputs); }
    [[nodiscard]] auto input_records_kept() const noexcept -> size_t { return participant_.followed_talker_records(); }

    /// A PROBE_TX_COMMAND (IEEE 1722.1's CONNECT_TX_COMMAND) for talker
    /// stream @p stream_id arrived at @p now. Remembered for
    /// TALKER_PROBE_VALIDITY whether or not the stream has been handed to
    /// talker_advertise() yet, and a waiting stream is declared at once: the
    /// listener that probed starts looking for the attribute as soon as it
    /// has the response. Nothing unless set_talker_waits_for_listener().
    void note_talker_probe(StreamId const& stream_id, TimePoint const now)
    {
        if (!talker_waits_for_listener_) {
            return;
        }
        remember_talker_probe(stream_id, now);
        follow_talker_demand(now);
    }

    /// This talker stream's parameters, to declare as a Talker Advertise: at
    /// once, or under set_talker_waits_for_listener() while a listener wants
    /// the stream. Called again with other parameters for a stream already
    /// declared, the participant leaves the old value first and holds the
    /// new one for two LeaveAll periods (IEEE 802.1Q 35.2.2.8).
    ///
    /// A stream handed over here that the handler did not have (one new to
    /// it, or one the entity withdrew) may have a Listener registered
    /// already: on_talker_listener is told of one that permits transmit from
    /// inside this call, with @p now (hand_talker_over).
    ///
    /// A declared stream handed a greater AccumulatedLatency is failed (IEEE
    /// 802.1Q 35.2.2.8.6: the latency reported "is not intended to increase
    /// during the life of the reservation"): it reads
    /// TalkerReservationState::Failed with failure_code 7,
    /// on_talker_listener is told false from inside this call, its Advertise
    /// leaves and a Talker Failed with Failure Code 7 and the new latency is
    /// declared in its place. The Advertise with the new latency is declared
    /// two LeaveAll periods after the old one left (35.2.2.8); a tick() then
    /// finds the stream Advertising again and tells on_talker_listener of
    /// the Listener still registered, as at a handover. A Listener that
    /// registers meanwhile is told of as not ready. Handed the latency it
    /// had, a failed stream is declared again at once. A stream that waits
    /// for a listener has no reservation and fails nothing.
    ///
    /// A failure is the handler's table being full, or the participant
    /// refusing the declaration because its attribute table is: that table
    /// also holds every Talker Advertise the port has registered from the
    /// network. The talker table is then as it was before the call, nothing
    /// is declared and nothing is told of the stream; the call may be made
    /// again.
    [[nodiscard]] auto talker_advertise(TalkerStreamSrpInfo const& info, TimePoint now) -> StatusValue<size_t>
    {
        auto const before = talker_record(info.stream_id);
        auto const idx = remember_talker(info);
        if (!idx) {
            return idx;
        }
        ensure_started(now);
        if (Status const handed = hand_talker_over(talker_streams_[*idx], now); !handed) {
            put_talker_back(*idx, before);
            return failure(handed.error());
        }
        return idx;
    }

    /// The parameters this station declared for a talker stream before it
    /// restarted (an entity keeps them in its state directory), told before
    /// the stream is handed to talker_advertise(). When the stream now has
    /// other parameters under the same StreamID, its Talker Advertise is held
    /// back for two LeaveAll periods from @p now (IEEE 802.1Q 35.2.2.8), as it
    /// is after a change within one run; with the same parameters nothing
    /// waits. AccumulatedLatency is no part of the comparison. Nothing is
    /// declared here.
    [[nodiscard]] auto talker_hold_after_restart(TalkerStreamSrpInfo const& previous, TimePoint const now) -> Status
    {
        statusbar::srp::msrp::TalkerAdvertiseFirstValue fv{};
        fill_talker_frames_and_tspec(previous, fv);
        fill_talker_priority_and_latency(previous, fv);
        return participant_.hold_talker_value_after_restart(fv, now);
    }

    /// Whether this port declares @p stream_id's Talker Advertise now. A stream that waits for a
    /// listener is not, nor one a Talker Failed stands for (IEEE 802.1Q-2022 Clause 35.2.2.8.6).
    [[nodiscard]] auto talker_declared(StreamId const& stream_id) const noexcept -> bool
    {
        auto const* talker = get_talker_stream(stream_id);
        return talker != nullptr &&
            (talker->state == TalkerReservationState::Advertising || talker->state == TalkerReservationState::Ready);
    }

    /// Whether @p stream_id's Talker Advertise is held back: handed to
    /// talker_advertise() with parameters that have to wait out the value
    /// they replace. A stream so held has no Talker attribute of ours on the
    /// wire and is not to be sent.
    [[nodiscard]] auto talker_held(StreamId const& stream_id) const noexcept -> bool
    {
        return participant_.talker_change_pending(stream_id);
    }

    /// Whether a wait is running for @p stream_id's Talker Advertise, a value
    /// waiting or not (MsrpParticipant::talker_hold_running()). While it is,
    /// what the bridges last had registered for the StreamID is the value
    /// from before: an entity that keeps its declared values for the next
    /// start keeps that one until the wait is over.
    [[nodiscard]] auto talker_hold_running(StreamId const& stream_id) const noexcept -> bool
    {
        return participant_.talker_hold_running(stream_id);
    }

    [[nodiscard]] auto talker_withdraw(StreamId const& stream_id, TimePoint now) -> Status
    {
        for (auto& stream : talker_streams_) {
            if (stream.stream_id == stream_id) {
                stream.state = TalkerReservationState::Idle;
                stream.failure_code = 0;
                participant_.withdraw_talker(stream_id, now);
                return success();
            }
        }
        return failure(make_error_code(NanoAvbError::InvalidStreamIndex));
    }

    /// Declare this port's MSRP SR class Domains on the VID in use so the bridge does not treat the
    /// port as an SRP domain boundary (IEEE 802.1Q-2022 Clauses 35.2.1.4, 35.2.2.9): Class B at priority
    /// 2 and Class A at the Domain's, or the Domain's class alone under set_single_sr_class(). Idempotent;
    /// the one start of a run after withdraw_all() (resume()).
    /// A failure is the participant refusing a class (its Domain table is
    /// full of classes registered from the network): the other class is
    /// declared all the same, and the failure is the refused one's. With
    /// one record left it goes to Class A, the class the streams use.
    [[nodiscard]] auto declare_domain(TimePoint now) -> Status
    {
        bool const resumed = std::exchange(withdrawn_, false);
        ensure_started(now);
        Status const declared = declare_sr_classes(now);
        if (resumed) {
            resume(now);
        }
        return declared;
    }

    /// Whether Class B, declared first, would take a record Class A then
    /// lacks: Class B has none yet and the table has room for one more only.
    [[nodiscard]] auto class_a_takes_the_last_record() const noexcept -> bool
    {
        return (participant_.domain_records_free() < 2) && (participant_.find_domain(statusbar::srp::msrp::SR_CLASS_B) == nullptr);
    }

    /// The Domain's SR class alone (set_single_sr_class()), else Class B at its default priority 2 and
    /// Class A at the Domain's priority, both on its VLAN. A class refused is the failure returned.
    [[nodiscard]] auto declare_sr_classes(TimePoint now) -> Status
    {
        if (single_sr_class_) {
            return declare_sr_class(domain_.sr_class_id, domain_.sr_class_priority, now);
        }
        // Class B's record is made first, so the two go out as one vector
        // from {5, 2, VID}, unless that would leave none for Class A.
        if (class_a_takes_the_last_record()) {
            Status const class_a = declare_sr_class(statusbar::srp::msrp::SR_CLASS_A, domain_.sr_class_priority, now);
            Status const class_b = declare_sr_class(statusbar::srp::msrp::SR_CLASS_B, srp::SR_CLASS_B_PRIORITY, now);
            return class_a ? class_b : class_a;
        }
        Status const class_b = declare_sr_class(statusbar::srp::msrp::SR_CLASS_B, srp::SR_CLASS_B_PRIORITY, now);
        Status const class_a = declare_sr_class(statusbar::srp::msrp::SR_CLASS_A, domain_.sr_class_priority, now);
        return class_b ? class_a : class_b;
    }

    /// Declare one SR class Domain on the handler's VLAN.
    [[nodiscard]] auto declare_sr_class(uint8_t const sr_class_id, uint8_t const priority, TimePoint now) -> Status
    {
        statusbar::srp::msrp::DomainFirstValue fv{};
        fv.sr_class_id = sr_class_id;
        fv.sr_class_priority = priority;
        fv.sr_class_vid = domain_.sr_class_vid;
        return participant_.declare_domain(fv, now);
    }

    /// Whether withdraw_all() ended a run and no declare_domain() has begun one since: the next resumes.
    [[nodiscard]] auto withdrawn() const noexcept -> bool { return withdrawn_; }

    [[nodiscard]] auto get_talker_stream(StreamId const& stream_id) const noexcept -> TalkerStreamSrpInfo const*
    {
        for (auto const& stream : talker_streams_) {
            if (stream.stream_id == stream_id) {
                return &stream;
            }
        }
        return nullptr;
    }

    /// One more input attached to @p stream_id, declared Ready. A Listener
    /// attribute is identified by its StreamID (IEEE 802.1Q 35.2.2.8), so a
    /// port has one declaration per stream however many inputs are bound to
    /// it: the record counts the inputs and the declaration follows the
    /// count (see listener_withdraw). Returns the record's index.
    ///
    /// A declaration the participant refuses (its attribute table, which
    /// also holds the Listeners registered from the network, is full) leaves
    /// the input attached and the stream Waiting with nothing declared: the
    /// call is taken, listener_waits_for_room() says so, and each tick()
    /// tries again, declaring what the talker's registration then calls for
    /// (listener_state_wanted). A failure is the handler's own table being
    /// full: the input is then not attached.
    [[nodiscard]] auto listener_ready(StreamId const& stream_id, TimePoint now) -> StatusValue<size_t>
    {
        return attach_declared_listener(stream_id, ListenerReservationState::Ready, now);
    }

    /// One more input attached to @p stream_id, declared Asking Failed. It
    /// waits for room, and fails, as listener_ready() does.
    [[nodiscard]] auto listener_asking_failed(StreamId const& stream_id, TimePoint now) -> Status
    {
        auto const idx = attach_declared_listener(stream_id, ListenerReservationState::AskingFailed, now);
        return idx ? success() : Status{failure(idx.error())};
    }

    /// One input lets go of @p stream_id. The declaration is withdrawn from
    /// the wire only when the last input attached to the stream has gone:
    /// two inputs bound to one talker stream share one Listener declaration,
    /// and the first to unbind must not take it from the other. A stream no
    /// input is attached to is left as it is: there is nothing the call can
    /// fail on.
    void listener_withdraw(StreamId const& stream_id, TimePoint now)
    {  // NOLINT(statusbar-block-statements) the counted record released, then the wire's Leave
        size_t const idx = listener_index(stream_id);
        if ((idx == listener_streams_.size()) || (listener_streams_[idx].attached == 0)) {
            return;
        }
        if (--listener_streams_[idx].attached > 0) {
            return;
        }
        bool const declared = listener_is_declared(listener_streams_[idx].state);
        // Idle, and following nothing: the next attach says what it follows.
        listener_streams_[idx] = ListenerStreamSrpInfo{.stream_id = stream_id};
        participant_.unfollow_talker(stream_id);
        if (declared) {
            participant_.withdraw_listener(stream_id, now);
        }
    }

    /// The end of a run: withdraw every talker, every listener and the
    /// domain this port declared, and send their Leaves now. A withdrawal
    /// alone only queues its Leave for the next join timer, which a
    /// stopping reactor never reaches, and the bridge would then keep this
    /// port's reservations until its own LeaveAll lapsed. Nothing declared:
    /// nothing sent. The participant then stops; the next use of this
    /// handler starts it again (BEGIN!, IEEE 802.1Q-2022 10.7.5.1), as the
    /// first did. A listener attached Waiting stays attached, for the next
    /// run's declare_domain().
    void withdraw_all(TimePoint now)
    {  // NOLINT(statusbar-block-statements) every declaration withdrawn, kind by kind
        withdrawn_ = true;
        for (auto const& stream : listener_streams_) {
            participant_.unfollow_talker(stream.stream_id);  // a Waiting one is followed again when the next run resumes
        }
        if (!started_) {
            return;
        }
        withdraw_talkers(now);
        withdraw_listeners(now);
        withdraw_domains_and_send(now);
        stop_participant();
    }

    /// Whether the participant is running: started (BEGIN!) by the first use
    /// of a run, stopped by withdraw_all() at its end.
    [[nodiscard]] auto started() const noexcept -> bool { return started_; }

    /// When this port's MRP timers next need tick(), on the clock tick() is
    /// told, as nanoseconds; nullopt while the participant is not running.
    /// The loop that drives the handler must not sleep past it: a jointimer
    /// served late sends its message late.
    [[nodiscard]] auto next_deadline_ns() const noexcept -> std::optional<int64_t>
    {
        // The MRP timers, or sooner the moment a probe stops holding a
        // stream's Talker attribute up (set_talker_waits_for_listener).
        auto const next = std::min(participant_.next_deadline(), next_talker_probe_expiry());
        if ((!started_) || (next == TimePoint::max())) {
            return std::nullopt;
        }
        return std::chrono::duration_cast<std::chrono::nanoseconds>(next.time_since_epoch()).count();
    }

    [[nodiscard]] auto get_listener_stream(StreamId const& stream_id) const noexcept -> ListenerStreamSrpInfo const*
    {
        for (auto const& stream : listener_streams_) {
            if (stream.stream_id == stream_id) {
                return &stream;
            }
        }
        return nullptr;
    }

    /// A peer's Talker Advertise / Talker Failed for @p stream_id while its registrar holds it,
    /// or nullptr; never our own (Milan v1.2 Section 5.3.8.8).
    [[nodiscard]] auto peer_talker_advertise(StreamId const& stream_id) const noexcept
        -> statusbar::srp::msrp::TalkerAdvertiseFirstValue const*
    {
        return participant_.find_registered_talker_advertise(stream_id);
    }
    [[nodiscard]] auto peer_talker_failed(StreamId const& stream_id) const noexcept
        -> statusbar::srp::msrp::TalkerFailedFirstValue const*
    {
        return participant_.find_registered_talker_failed(stream_id);
    }
    /// Whether a peer's Talker Advertise or Failed for @p stream_id is registered In, not Leaving.
    [[nodiscard]] auto peer_talker_in(StreamId const& stream_id) const noexcept -> bool
    {
        return participant_.talker_registered_in(stream_id);
    }

    /// A peer's registered Talker Advertise / Talker Failed for the stream sent to @p destination on
    /// @p vid, or nullptr (IEEE 802.1Q-2022 Clause 35.2.2.8.3: one stream per destination).
    [[nodiscard]] auto peer_talker_advertise(Eui48 const& destination, uint16_t const vid) const noexcept
        -> statusbar::srp::msrp::TalkerAdvertiseFirstValue const*
    {
        return participant_.find_registered_talker_advertise(destination, vid);
    }
    [[nodiscard]] auto peer_talker_failed(Eui48 const& destination, uint16_t const vid) const noexcept
        -> statusbar::srp::msrp::TalkerFailedFirstValue const*
    {
        return participant_.find_registered_talker_failed(destination, vid);
    }

    /// Subscribe @p observer to the participant's registrations beside this handler's own; it is
    /// called after the handler has followed each one. See MsrpParticipant::subscribe.
    [[nodiscard]] auto subscribe(statusbar::srp::msrp::Observer observer) ->
        typename statusbar::srp::msrp::MsrpParticipantT<Limits>::SubscriptionId
    {
        return participant_.subscribe(std::move(observer));
    }

    /// The registered (peer-declared, registrar In or Leaving) Listener
    /// declaration for one of our talker streams, or Ignore when none:
    /// Ready, ReadyFailed or AskingFailed.
    [[nodiscard]] auto registered_listener(StreamId const& stream_id) const noexcept -> statusbar::srp::msrp::ListenerDeclaration
    {
        auto const d = participant_.listener_permit_debug(stream_id);
        if (!d.has_record || d.operation != statusbar::srp::msrp::Operation::Register || !d.registrar_in) {
            return statusbar::srp::msrp::ListenerDeclaration::Ignore;
        }
        return d.substate;
    }

    /// The remote Talker attribute this port registers for @p stream_id,
    /// a Talker Failed before a Talker Advertise when both are (IEEE 802.1Q
    /// 35.2.6), nullopt with neither.
    [[nodiscard]] auto registered_talker(StreamId const& stream_id) const noexcept -> std::optional<RegisteredTalker>
    {
        return registered_talker(stream_id, std::nullopt);
    }

    /// As above, counting only an attribute @p only admits when it names
    /// one: an attribute of the StreamID on another destination address or
    /// VLAN is then as good as none.
    [[nodiscard]] auto registered_talker(StreamId const& stream_id, std::optional<TalkerMatch> const& only) const noexcept
        -> std::optional<RegisteredTalker>
    {
        auto const* failed = participant_.find_registered_talker_failed(stream_id);
        if ((failed != nullptr) && admitted(only, registered_talker_from(failed->advertise, true))) {
            return registered_failed_talker_from(*failed);
        }
        auto const* advertise = participant_.find_registered_talker_advertise(stream_id);
        if ((advertise != nullptr) && admitted(only, registered_talker_from(*advertise, false))) {
            return registered_talker_from(*advertise, false);
        }
        return std::nullopt;
    }

    /// Whether one of this port's talker streams is declared (Advertise or
    /// Failed) while a peer's Listener Asking Failed is registered for it:
    /// REGISTERING_FAILED in a Milan GET_TX_STATE_RESPONSE (v1.3 Table 5.23).
    [[nodiscard]] auto talker_listener_asking_failed(StreamId const& stream_id) const noexcept -> bool
    {
        auto const* talker = get_talker_stream(stream_id);
        auto const* listener = participant_.find_listener(stream_id);
        return (talker != nullptr) && talker_is_declared(talker->state) && (listener != nullptr) &&
            (listener->operation == statusbar::srp::msrp::Operation::Register) && listener->registrar_is_registered() &&
            (listener->substate == statusbar::srp::msrp::ListenerDeclaration::AskingFailed);
    }

    /// The declaration and registration state of this port's talker stream
    /// @p stream_id (TalkerRegistration); neither, for a stream that is not
    /// one of this port's.
    [[nodiscard]] auto talker_registration(StreamId const& stream_id) const noexcept -> TalkerRegistration
    {
        auto const* talker = get_talker_stream(stream_id);
        auto const* listener = participant_.find_listener(stream_id);
        bool const registered = (talker != nullptr) && (listener != nullptr) &&
            (listener->operation == statusbar::srp::msrp::Operation::Register) && listener->registrar_is_registered();
        return TalkerRegistration{
            .declared = (talker != nullptr) && talker_is_declared(talker->state),
            .listener = registered ? std::optional{listener->substate} : std::nullopt};
    }

    /// True when the talker's Advertise is registered from the wire and no
    /// Talker Failed has replaced it — the 802.1Q condition for a listener
    /// to declare Ready.
    [[nodiscard]] auto talker_advertise_registered(StreamId const& stream_id) const noexcept -> bool
    {
        return talker_advertise_registered(stream_id, std::nullopt);
    }
    /// As above, counting only a Talker Advertise or Failed on @p talker's destination and VLAN (any without one).
    [[nodiscard]] auto talker_advertise_registered(
        StreamId const& stream_id, std::optional<TalkerMatch> const& talker) const noexcept -> bool
    {
        return listener_state_wanted(stream_id, talker) == ListenerReservationState::Ready;
    }
    /// A peer's Talker Failed for @p stream_id is registered on @p talker's destination and VLAN (any without one).
    [[nodiscard]] auto talker_failed_registered(StreamId const& stream_id, std::optional<TalkerMatch> const& talker) const noexcept
        -> bool
    {
        auto const registered = registered_talker(stream_id, talker);
        return registered.has_value() && registered->failed;
    }

    /// What an attached listener declares while neither a Talker Advertise
    /// nor a Talker Failed is registered for its stream. Waiting (the
    /// default) declares nothing until one is; false declares Listener
    /// Asking Failed at once, the other choice IEEE 802.1Q 35.1.2.2 and Milan
    /// v1.3 5.3.8.5 leave open, which then changes type when the talker's
    /// attribute arrives. Set before the listeners attach.
    void set_listener_waits_for_talker(bool const wait) noexcept { listener_waits_for_talker_ = wait; }

    /// What an attached listener holds for @p stream_id as the talker's
    /// registration stands now. IEEE 802.1Q 35.1.2.2: Ready for a registered
    /// Talker Advertise, Asking Failed for a registered Talker Failed (which
    /// takes precedence when both are, 35.2.6). With neither registered the
    /// listener is Waiting and declares nothing, which Milan v1.3 5.3.8.5
    /// allows ("may either be declaring a Listener Asking Failed attribute,
    /// or not be declaring anything") and 802.1Q does too: it sets no order
    /// between the two declarations. set_listener_waits_for_talker(false)
    /// makes that case Asking Failed. With @p only, a Talker attribute it
    /// does not admit is not registered as far as this listener goes.
    [[nodiscard]] auto listener_state_wanted(
        StreamId const& stream_id, std::optional<TalkerMatch> const& only = std::nullopt) const noexcept -> ListenerReservationState
    {
        auto const talker = registered_talker(stream_id, only);
        if (!talker.has_value()) {
            return listener_waits_for_talker_ ? ListenerReservationState::Waiting : ListenerReservationState::AskingFailed;
        }
        return talker->failed ? ListenerReservationState::AskingFailed : ListenerReservationState::Ready;
    }

    /// One more input attached to @p stream_id with nothing declared: the
    /// talker has registered neither an Advertise nor a Failed yet. The
    /// declaration is made when one arrives (see on_remote_talker_changed).
    [[nodiscard]] auto listener_waiting(StreamId const& stream_id, TimePoint now) -> Status
    {
        if (auto const attached = attach_waiting(stream_id, now); !attached) {
            return failure(attached.error());
        }
        ensure_started(now);
        return success();
    }

    /// Attach this listener to @p stream_id and hold what the talker's
    /// registration calls for (listener_state_wanted): Listener Ready,
    /// Listener Asking Failed, or nothing while Waiting. While attached the
    /// listener follows the talker's registration (on_remote_talker_changed):
    /// the first declaration is made when the talker's attribute arrives, so
    /// a bridge first learns of this listener as a new registration of the
    /// type that holds, and the declaration is withdrawn when the talker's
    /// attribute has gone. Returns the state held: Waiting too when the
    /// participant refused the declaration the registration calls for (see
    /// listener_ready(); listener_waits_for_room() tells the two apart). Use
    /// instead of listener_ready() when the talker may not be up yet, as
    /// with an ACMP fast-connect at boot.
    ///
    /// With @p only the listener follows that Talker attribute alone, from
    /// the attach on: one of its StreamID on another destination address or
    /// VLAN leaves it Waiting. A Milan sink attaches so, with what it probed
    /// (Milan v1.3 5.3.8.5: Listener Ready goes with a Talker Advertise "with
    /// matching SRP parameters"). All inputs of a stream share its record,
    /// and the last attach, or listener_follow(), decides what the record
    /// follows.
    [[nodiscard]] auto listener_attach(
        StreamId const& stream_id, TimePoint now, std::optional<TalkerMatch> const& only = std::nullopt)
        -> StatusValue<ListenerReservationState>
    {
        auto const state = listener_state_wanted(stream_id, only);
        auto const attached = attach_as(stream_id, state, now);
        // Recorded even when the attach failed: an earlier connection's match is not this one's.
        if (auto* const entry = std::ranges::find(listener_streams_, stream_id, &ListenerStreamSrpInfo::stream_id);
            entry != listener_streams_.end()) {
            entry->follows = only;
        }
        if (!attached) {
            return failure(attached.error());
        }
        return success(listener_streams_[listener_index(stream_id)].state);
    }

    /// Whether @p stream_id is attached and declares nothing though its
    /// talker's registration calls for a declaration: the participant
    /// refused it for want of a record (its table also holds the Listeners
    /// registered from the network), and each tick() tries again.
    [[nodiscard]] auto listener_waits_for_room(StreamId const& stream_id) const noexcept -> bool
    {
        auto const* const stream = get_listener_stream(stream_id);
        return (stream != nullptr) && (stream->state == ListenerReservationState::Waiting) &&
            (listener_state_wanted(stream_id, stream->follows) != ListenerReservationState::Waiting);
    }

    /// An attached stream follows @p only from @p now on, with no input
    /// attached or let go: what an input already on the stream calls when it
    /// is given another Talker attribute to follow, as a Milan sink that
    /// settles again on another destination address or VLAN is (Milan v1.3
    /// 5.3.8.5: Listener Ready goes with a Talker Advertise "with matching
    /// SRP parameters"). The declaration is re-derived at once from what is
    /// registered: a Ready held for the attribute left behind is withdrawn
    /// unless the new one is registered too, and it is declared again when
    /// that one arrives. Returns the state held, as listener_attach() does,
    /// and calls no on_listener_state_change hook; Idle, and nothing done,
    /// for a stream no input is attached to.
    [[nodiscard]] auto listener_follow(StreamId const& stream_id, std::optional<TalkerMatch> const& only, TimePoint const now)
        -> ListenerReservationState
    {
        size_t const idx = listener_index(stream_id);
        if ((idx == listener_streams_.size()) || (!listener_is_attached(listener_streams_[idx].state))) {
            return ListenerReservationState::Idle;
        }
        auto& stream = listener_streams_[idx];
        stream.follows = only;
        if (auto const want = listener_state_wanted(stream_id, only); want != stream.state) {
            last_event_time_ = now;
            (void)move_attached_listener(stream, want, now);  // refused: the state returned is the one still held
        }
        return stream.state;
    }

    auto receive_packet(std::span<uint8_t const> packet, TimePoint now) -> void
    {
        if (packet.size() < 3) {
            return;
        }
        if (!started_) {
            participant_.start(now);
            started_ = true;
        }
        last_event_time_ = now;
        participant_.receive_pdu(packet, now);
    }

    auto tick(TimePoint now) -> void
    {
        if (!started_) {
            participant_.start(now);
            started_ = true;
        }
        last_event_time_ = now;
        participant_.tick(now);
        follow_talker_demand(now);
        follow_failed_talkers(now);
        retry_refused_listeners(now);
    }

    [[nodiscard]] auto talker_streams() const noexcept -> std::span<TalkerStreamSrpInfo const> { return talker_streams_; }
    [[nodiscard]] auto listener_streams() const noexcept -> std::span<ListenerStreamSrpInfo const> { return listener_streams_; }

    /// Its tables, sized for the build's streams (MemoryMap).
    void map_memory(MemoryMap& map, std::string_view const at) const
    {
        map.member(
            at,
            "talker streams",
            sizeof(talker_streams_) + sizeof(talker_probes_),
            MemoryKind::build,
            "STATUSBAR_MAX_ENTITY_STREAMS");
        map.member(at, "listener streams", sizeof(listener_streams_), MemoryKind::build, "STATUSBAR_MAX_ENTITY_STREAMS");
        map.member(
            at, "participant", sizeof(participant_), MemoryKind::build, "MSRP attribute tables, STATUSBAR_MAX_ENTITY_STREAMS");
    }

  private:
    /// A PROBE_TX_COMMAND remembered for a talker stream (note_talker_probe).
    struct TalkerProbe
    {
        StreamId stream_id{};
        TimePoint at{};
    };

    /// Every talker that is advertising or waiting, withdrawn (withdraw_all).
    /// The probes go with them: the run they asked in is over.
    void withdraw_talkers(TimePoint now)
    {
        for (auto& stream : talker_streams_) {
            if (stream.state != TalkerReservationState::Idle) {
                stream.state = TalkerReservationState::Idle;
                stream.failure_code = 0;
                participant_.withdraw_talker(stream.stream_id, now);
            }
        }
        talker_probes_.clear();
    }

    /// @p info into the talker table, its state kept (Idle for a stream new
    /// to it). The table's index, or a failure when it is full: a model with
    /// more talker streams than MaxStreams is refused, not a crash.
    [[nodiscard]] auto remember_talker(TalkerStreamSrpInfo const& info) -> StatusValue<size_t>
    {
        auto const idx = stream_slot(talker_streams_, info.stream_id, TalkerReservationState::Idle);
        if (!idx) {
            return failure(make_error_code(NanoAvbError::SrpRegistrationFailed));
        }
        TalkerStreamSrpInfo entry = info;
        entry.state = talker_state_at(*idx, info.stream_id);
        store_stream(talker_streams_, *idx, entry);
        return *idx;
    }

    /// The state of talker table entry @p idx when it is @p stream_id's, else Idle (a new or reused entry).
    [[nodiscard]] auto talker_state_at(size_t const idx, StreamId const& stream_id) const noexcept -> TalkerReservationState
    {
        bool const known = idx < talker_streams_.size() && talker_streams_[idx].stream_id == stream_id;
        return known ? talker_streams_[idx].state : TalkerReservationState::Idle;
    }

    /// Declare @p stream's Talker Advertise with the parameters it holds. A
    /// declaration the participant refuses (its attribute table is full)
    /// leaves the stream in the state it had: nothing of it went to the wire.
    [[nodiscard]] auto declare_talker(TalkerStreamSrpInfo& stream, TimePoint const now) -> Status
    {
        statusbar::srp::msrp::TalkerAdvertiseFirstValue fv{};
        fill_talker_frames_and_tspec(stream, fv);
        fill_talker_priority_and_latency(stream, fv);
        Status const declared = participant_.declare_talker_advertise(fv, now);
        if (declared) {
            take_declared_state(stream, now);
        }
        return declared;
    }

    /// Failure Code 7 of IEEE 802.1Q-2022 Table 35-6: Reported latency has changed.
    static constexpr uint8_t LATENCY_HAS_CHANGED{7};

    /// What @p stream reads now that the participant has its value: Failed
    /// while a latency greater than the one it was declared with waits out
    /// the two LeaveAll periods (35.2.2.8.6, 35.2.2.8), Advertising
    /// otherwise. A stream that turns Failed is not to be sent:
    /// on_talker_listener is told false at @p now. One that is Failed no
    /// longer (its Advertise went out with the new latency, or it was handed
    /// the latency it had) is told of the Listener it has registered, as a
    /// stream handed over is.
    void take_declared_state(TalkerStreamSrpInfo& stream, TimePoint const now)
    {
        bool const fails = participant_.talker_latency_failed(stream.stream_id);
        bool const failed = stream.state == TalkerReservationState::Failed;
        stream.state = fails ? TalkerReservationState::Failed : TalkerReservationState::Advertising;
        stream.failure_code = fails ? LATENCY_HAS_CHANGED : uint8_t{0};
        if (fails && (!failed) && callbacks_.on_talker_listener) {
            callbacks_.on_talker_listener(stream.stream_id, false, now);
        } else if (failed && (!fails)) {
            tell_of_registered_listener(stream.stream_id, now);
        }
    }

    /// Each Failed stream whose Advertise the participant has declared again
    /// (the two LeaveAll periods are over) reads Advertising from @p now and
    /// is told of its Listener (take_declared_state).
    void follow_failed_talkers(TimePoint const now)
    {
        for (auto& stream : talker_streams_) {
            if (stream.state == TalkerReservationState::Failed) {
                take_declared_state(stream, now);
            }
        }
    }

    /// A copy of the talker table entry remember_talker() puts @p stream_id in (its own, or a
    /// withdrawn one it reuses), when there is one.
    [[nodiscard]] auto talker_record(StreamId const& stream_id) const -> std::optional<TalkerStreamSrpInfo>
    {
        auto const idx = stream_slot(talker_streams_, stream_id, TalkerReservationState::Idle);
        bool const held = idx.has_value() && *idx < talker_streams_.size();
        return held ? std::optional<TalkerStreamSrpInfo>{talker_streams_[*idx]} : std::nullopt;
    }

    /// The talker table as it was before a handover the participant
    /// refused: @p before back in entry @p idx, or the entry gone when the
    /// stream was new to the table (a new entry is the last one).
    void put_talker_back(size_t const idx, std::optional<TalkerStreamSrpInfo> const& before)
    {
        if (before.has_value()) {
            talker_streams_[idx] = *before;
        } else {
            talker_streams_.erase(talker_streams_.begin() + idx, talker_streams_.end());
        }
    }

    static void fill_talker_frames_and_tspec(
        TalkerStreamSrpInfo const& stream, statusbar::srp::msrp::TalkerAdvertiseFirstValue& fv) noexcept
    {
        fv.stream_id = stream.stream_id;
        fv.destination_address = stream.dest_address;
        fv.vlan_identifier = stream.vlan_id;
        fv.max_frame_size = stream.max_frame_size;
        fv.max_interval_frames = stream.max_interval_frames;
    }

    static void fill_talker_priority_and_latency(
        TalkerStreamSrpInfo const& stream, statusbar::srp::msrp::TalkerAdvertiseFirstValue& fv) noexcept
    {
        fv.set_priority(stream.priority);
        fv.set_rank(statusbar::srp::msrp::RANK_NON_EMERGENCY);
        fv.accumulated_latency = stream.accumulated_latency;
    }

    /// @p stream, in the table with the parameters just handed over, is
    /// declared or left waiting as talker_wanted() says. When the handler did
    /// not have it before (Idle: new to the table, or withdrawn), the
    /// Listener the port may already have registered for it is told of. A
    /// declaration the participant refuses is the failure returned, and
    /// nothing is told of a stream that was not declared. Nor is a Listener
    /// told of for a stream handed over Failed (take_declared_state): that
    /// waits until it is advertised.
    [[nodiscard]] auto hand_talker_over(TalkerStreamSrpInfo& stream, TimePoint const now) -> Status
    {
        bool const had = stream.state != TalkerReservationState::Idle;
        if (!talker_wanted(stream.stream_id, now)) {
            stand_talker_down(stream, now);
        } else if (Status const declared = declare_talker(stream, now); !declared) {
            return declared;
        }
        if ((!had) && (stream.state != TalkerReservationState::Failed)) {
            tell_of_registered_listener(stream.stream_id, now);
        }
        return success();
    }

    /// A Listener registered for @p sid that permits transmit, told to
    /// on_talker_listener at @p now. MRP indicates a registration once, when
    /// it is made (IEEE 802.1Q-2022 Table 10-4: Join on MT to IN; a rJoinIn!
    /// in IN and a LeaveAll's IN, LV, IN indicate nothing), and
    /// notify_talker_listener() passes an indication on only for a stream in
    /// the table. One made before the stream was handed over (a talker back
    /// from a restart, its bridge still declaring the Listener of the stream
    /// it was sending) is therefore never indicated again: it is read here,
    /// once. A Listener that does not permit transmit is not told of: no
    /// change is the same as nothing told yet.
    void tell_of_registered_listener(StreamId const& sid, TimePoint const now)
    {
        if (callbacks_.on_talker_listener && participant_.listener_permits_transmit(sid)) {
            callbacks_.on_talker_listener(sid, true, now);
        }
    }

    /// @p stream waits for a listener: what it declared, a Talker Advertise
    /// or the Talker Failed of a latency that grew, is withdrawn.
    void stand_talker_down(TalkerStreamSrpInfo& stream, TimePoint const now)
    {
        if (talker_is_declared(stream.state)) {
            participant_.withdraw_talker(stream.stream_id, now);
        }
        stream.state = TalkerReservationState::Waiting;
        stream.failure_code = 0;
    }

    /// Whether @p stream_id's Talker attribute is to be declared now. Always,
    /// where the handler does not wait for a listener. Where it does, Milan
    /// v1.3 4.3.3.1: the addresses are valid (condition 1), and a probe came
    /// within TALKER_PROBE_VALIDITY or a Listener attribute for the stream
    /// is registered on this port (condition 2).
    [[nodiscard]] auto talker_wanted(StreamId const& stream_id, TimePoint const now) const noexcept -> bool
    {
        if (!talker_waits_for_listener_) {
            return true;
        }
        return talker_addresses_valid_ && (talker_probed_recently(stream_id, now) || participant_.listener_registered(stream_id));
    }

    [[nodiscard]] auto talker_probed_recently(StreamId const& stream_id, TimePoint const now) const noexcept -> bool
    {
        for (auto const& probe : talker_probes_) {
            if ((probe.stream_id == stream_id) && ((now - probe.at) < TALKER_PROBE_VALIDITY)) {
                return true;
            }
        }
        return false;
    }

    /// The probe for @p stream_id at @p now, over any earlier one for the stream.
    void remember_talker_probe(StreamId const& stream_id, TimePoint const now)
    {
        if (auto* slot = talker_probe_slot(stream_id); slot != nullptr) {
            *slot = TalkerProbe{.stream_id = stream_id, .at = now};
        }
    }

    /// The entry a probe for @p stream_id goes into: the stream's own, else
    /// a new one, else (the table full of other streams' probes) the oldest.
    [[nodiscard]] auto talker_probe_slot(StreamId const& stream_id) noexcept -> TalkerProbe*
    {
        TalkerProbe* oldest = nullptr;
        for (auto& probe : talker_probes_) {
            if (probe.stream_id == stream_id) {
                return &probe;
            }
            oldest = ((oldest == nullptr) || (probe.at < oldest->at)) ? &probe : oldest;
        }
        auto* fresh = talker_probes_.try_push_back(TalkerProbe{});
        return fresh != nullptr ? fresh : oldest;
    }

    /// Declare the waiting streams a listener now wants and withdraw the
    /// declared ones no listener wants any more, then forget the probes
    /// that have run out. Nothing unless set_talker_waits_for_listener().
    void follow_talker_demand(TimePoint const now)
    {
        if (!talker_waits_for_listener_) {
            return;
        }
        for (auto& stream : talker_streams_) {
            follow_talker_demand_for(stream, now);
        }
        auto const run_out = [now](TalkerProbe const& probe) { return (now - probe.at) >= TALKER_PROBE_VALIDITY; };
        talker_probes_.erase(std::remove_if(talker_probes_.begin(), talker_probes_.end(), run_out), talker_probes_.end());
    }

    void follow_talker_demand_for(TalkerStreamSrpInfo& stream, TimePoint const now)
    {
        bool const wanted = talker_wanted(stream.stream_id, now);
        if ((stream.state == TalkerReservationState::Waiting) && wanted) {
            // Refused (the participant's attribute table is full): the stream
            // stays Waiting, and this runs again at every tick() while it is wanted.
            (void)declare_talker(stream, now);
        } else if (talker_is_declared(stream.state) && (!wanted)) {
            stand_talker_down(stream, now);
        }
    }

    /// When the earliest remembered probe stops counting: follow_talker_demand()
    /// must run then, to withdraw what only that probe held up. Never in the
    /// past of the last tick(), which drops the probes that have run out.
    [[nodiscard]] auto next_talker_probe_expiry() const noexcept -> TimePoint
    {
        auto next = TimePoint::max();
        for (auto const& probe : talker_probes_) {
            next = std::min(next, probe.at + TALKER_PROBE_VALIDITY);
        }
        return next;
    }

    /// Every listener that is declared, withdrawn (withdraw_all); one still Waiting stays attached:
    /// the next run declares it when its talker is registered (follow_waiting_listeners).
    void withdraw_listeners(TimePoint now)
    {
        for (auto& stream : listener_streams_) {
            if (stream.state == ListenerReservationState::Waiting) {
                continue;  // never declared; its inputs stay attached
            }
            if (listener_is_declared(stream.state)) {
                participant_.withdraw_listener(stream.stream_id, now);
            }
            stream.state = ListenerReservationState::Idle;
            stream.attached = 0;
        }
    }

    /// A run's start after withdraw_all(): the peer's registrations of the last run forgotten and asked for again
    /// (MsrpParticipant::restart_port()), then every Waiting listener re-checked against what is registered, at @p now.
    void resume(TimePoint now)
    {
        last_event_time_ = now;
        participant_.restart_port(now);
        follow_waiting_listeners(now);
    }

    /// Every Waiting listener re-checked against the peer's registrations, at @p now.
    void follow_waiting_listeners(TimePoint now)
    {
        for (size_t i = 0; i < listener_streams_.size(); ++i) {
            if (listener_streams_[i].state == ListenerReservationState::Waiting) {
                (void)participant_.follow_talker(listener_streams_[i].stream_id);  // refused past max_listeners, as at attach
                follow_remote_talker(listener_streams_[i].stream_id, now);
            }
        }
    }

    /// Attach @p stream_id in @p state (Ready, Waiting or Asking Failed) at @p now.
    [[nodiscard]] auto attach_as(StreamId const& stream_id, ListenerReservationState const state, TimePoint now) -> Status
    {
        if (state != ListenerReservationState::Ready) {
            return state == ListenerReservationState::Waiting ? attach_waiting(stream_id, now)
                                                              : listener_asking_failed(stream_id, now);
        }
        if (auto const r = listener_ready(stream_id, now); !r) {
            return failure(r.error());
        }
        return success();
    }

    /// The index of @p stream_id's record, or listener_streams_.size().
    [[nodiscard]] auto listener_index(StreamId const& stream_id) const noexcept -> size_t
    {
        for (size_t i = 0; i < listener_streams_.size(); ++i) {
            if (listener_streams_[i].stream_id == stream_id) {
                return i;
            }
        }
        return listener_streams_.size();
    }

    /// The index of @p stream_id's entry in @p streams, else of a withdrawn (@p idle) entry to reuse,
    /// else the end while there is room; nullopt when the table is full.
    template <class Streams, class State>
    [[nodiscard]] static auto stream_slot(Streams const& streams, StreamId const& stream_id, State const idle) noexcept
        -> std::optional<size_t>
    {
        auto found = std::ranges::find(streams, stream_id, &Streams::value_type::stream_id);
        if (found == streams.end()) {
            found = std::ranges::find(streams, idle, &Streams::value_type::state);
        }
        if (found != streams.end()) {
            return static_cast<size_t>(found - streams.begin());
        }
        return streams.size() < MaxStreams ? std::optional<size_t>{streams.size()} : std::nullopt;
    }

    /// Put @p entry at @p idx of @p streams (a stream_slot() index: an entry, or the end).
    template <class Streams, class Entry>
    static void store_stream(Streams& streams, size_t const idx, Entry const& entry) noexcept
    {
        if (idx < streams.size()) {
            streams[idx] = entry;
            return;
        }
        (void)streams.try_push_back(entry);
    }

    /// The record for @p stream_id, made when there is none, put in @p state
    /// with one more input attached. All inputs of one stream share its
    /// state: Ready or Asking Failed is a fact about the talker's
    /// registration, not about the input. Fails when the table is full.
    [[nodiscard]] auto attach_listener_record(StreamId const& stream_id, ListenerReservationState state) -> StatusValue<size_t>
    {  // NOLINT(statusbar-block-statements) the counted record found or made, in order
        auto const idx = stream_slot(listener_streams_, stream_id, ListenerReservationState::Idle);
        if (!idx) {
            // Reject rather than throw when the reservation table is full (reactor path).
            return failure(make_error_code(NanoAvbError::SrpRegistrationFailed));
        }
        if (*idx == listener_streams_.size() || listener_streams_[*idx].stream_id != stream_id) {
            store_stream(listener_streams_, *idx, ListenerStreamSrpInfo{.stream_id = stream_id});
        }
        auto& record = listener_streams_[*idx];
        record.state = state;
        count_attached_input(record);
        return *idx;
    }

    /// One more input on @p record: the participant keeps a record for the
    /// talker's attribute from the first on (MsrpParticipantT::follow_talker).
    void count_attached_input(ListenerStreamSrpInfo& record)
    {
        ++record.attached;
        // Refused only past the participant's max_listeners: attached all the same, with no record kept.
        (void)participant_.follow_talker(record.stream_id);
    }

    /// One more input attached to @p stream_id in Waiting: counted, nothing declared (a
    /// declaration the record still had is withdrawn).
    [[nodiscard]] auto attach_waiting(StreamId const& stream_id, TimePoint now) -> Status
    {
        size_t const idx = listener_index(stream_id);
        bool const declared = idx < listener_streams_.size() && listener_is_declared(listener_streams_[idx].state);
        if (auto const r = attach_listener_record(stream_id, ListenerReservationState::Waiting); !r) {
            return failure(r.error());
        }
        if (declared) {
            participant_.withdraw_listener(stream_id, now);
        }
        return success();
    }

    /// Whether a record in @p state has a Listener declaration on the wire.
    [[nodiscard]] static constexpr auto listener_is_declared(ListenerReservationState const state) noexcept -> bool
    {
        return state != ListenerReservationState::Idle && state != ListenerReservationState::Waiting;
    }

    /// One more input attached to @p stream_id and the stream declared in
    /// @p state, Ready or Asking Failed. A declaration the participant
    /// refuses (a first one, its attribute table full) leaves the input
    /// attached and the stream Waiting, which is what is true of it, and
    /// tick() tries again (retry_refused_listeners).
    [[nodiscard]] auto attach_declared_listener(
        StreamId const& stream_id, ListenerReservationState const state, TimePoint const now) -> StatusValue<size_t>
    {
        auto const idx = attach_listener_record(stream_id, state);
        if (!idx) {
            return idx;
        }
        ensure_started(now);
        if (!participant_.declare_listener(stream_id, listener_declaration(state), now)) {
            listener_streams_[*idx].state = ListenerReservationState::Waiting;
            listener_refused_ = true;
        }
        return idx;
    }

    /// The Listener declaration that goes with @p state, Ready or Asking Failed.
    [[nodiscard]] static constexpr auto listener_declaration(ListenerReservationState const state) noexcept
        -> statusbar::srp::msrp::ListenerDeclaration
    {
        return state == ListenerReservationState::Ready ? statusbar::srp::msrp::ListenerDeclaration::Ready
                                                        : statusbar::srp::msrp::ListenerDeclaration::AskingFailed;
    }

    void ensure_started(TimePoint now)
    {
        if (!started_) {
            participant_.start(now);
            started_ = true;
        }
    }

    /// @p config with an Observer slot for the handler itself. Everything
    /// the handler tells its hooks it hears as the participant's observer:
    /// built on a configuration with no slot it would hear nothing, declare
    /// no Listener and never tell a talker of one.
    [[nodiscard]] static auto with_own_observer(statusbar::srp::msrp::MsrpConfig config) noexcept
        -> statusbar::srp::msrp::MsrpConfig
    {
        config.max_observers = std::max<size_t>(config.max_observers, 1);
        return config;
    }

    /// The Domains this port declared, withdrawn, and every Leave pending
    /// sent now (withdraw_all).
    void withdraw_domains_and_send(TimePoint now)
    {
        participant_.withdraw_domain(statusbar::srp::msrp::SR_CLASS_A, now);
        participant_.withdraw_domain(statusbar::srp::msrp::SR_CLASS_B, now);
        transmit_now(now);
    }

    /// The end of the run for the participant: its timers stopped, and the
    /// next receive_packet()/tick()/declaration starts it again from BEGIN!.
    void stop_participant() noexcept
    {
        participant_.stop();
        started_ = false;
    }

    /// What the applicants have pending, sent now through the send_packet in
    /// force.
    void transmit_now(TimePoint now) { participant_.transmit_pending(now); }

    /// The one way a PDU leaves: through the send_packet in force now.
    auto send(std::span<uint8_t const> const packet) -> bool
    {
        return callbacks_.send_packet ? callbacks_.send_packet(packet) : false;
    }

    /// Forward a listener register/leave for one of OUR talker streams to the
    /// on_talker_listener hook, reporting the aggregate "may transmit" state
    /// and the time of the receive_packet()/tick() this fires from.
    /// A stream that is Failed (its latency grew) may not be sent whatever
    /// its Listener says: it is told of as not ready.
    void notify_talker_listener(tsn::StreamId const& sid)
    {
        auto const* const stream = get_talker_stream(sid);
        if ((stream != nullptr) && callbacks_.on_talker_listener) {
            bool const failed = stream->state == TalkerReservationState::Failed;
            callbacks_.on_talker_listener(sid, (!failed) && participant_.listener_permits_transmit(sid), last_event_time_);
        }
    }

    /// Whether a Domain from the wire names something a stream could move to.
    /// IEEE 802.1Q-2022 Table 9-2 reserves VID 0 (priority-tagged, no VLAN)
    /// and VID 4095, and a priority is three bits (Table 9-3 names 0 to 7):
    /// a Domain carrying either is a peer's mistake, not a VLAN to join.
    [[nodiscard]] static constexpr auto adoptable(statusbar::srp::msrp::DomainFirstValue const& fv) noexcept -> bool
    {
        uint16_t const vid = fv.sr_class_vid.get();
        return (vid >= 1) && (vid <= 4094) && (fv.sr_class_priority.get() <= 7);
    }

    /// A Domain registered from the wire. Under adoption, a Class A Domain (the
    /// Domain's own class under set_single_sr_class()) whose priority or VLAN
    /// differs from ours becomes ours (see set_adopt_domain); anything else -
    /// another class, the same values, a VID or priority outside what 802.1Q
    /// allows - is noted and left alone, the Domain in force kept.
    void on_remote_domain(statusbar::srp::msrp::DomainFirstValue const& fv, statusbar::srp::msrp::Operation const op)
    {  // NOLINT(statusbar-block-statements) the adoption's checks, then the new Domain declared
        uint8_t const followed = single_sr_class_ ? domain_.sr_class_id : uint8_t{statusbar::srp::msrp::SR_CLASS_A};
        bool const our_class = fv.sr_class_id.get() == followed;
        bool const same =
            (fv.sr_class_priority.get() == domain_.sr_class_priority) && (fv.sr_class_vid.get() == domain_.sr_class_vid);
        if (!adopt_domain_ || op != statusbar::srp::msrp::Operation::Register || !our_class || same || !adoptable(fv)) {
            return;
        }
        if (withdrawn_) {
            return;  // withdrawn: nothing declares until the next run's declare_domain(), which receives it again
        }
        take_domain(
            DomainInfo{
                .sr_class_id = domain_.sr_class_id,
                .sr_class_priority = fv.sr_class_priority.get(),
                .sr_class_vid = fv.sr_class_vid.get()},
            last_event_time_);
    }

    /// @p domain is the Class A Domain in force from @p now: declared (the
    /// value it replaces leaves first, 802.1Q 10.7) and reported to
    /// on_domain_adopted, told @p now.
    ///
    /// Class A's declaration is taken here whatever the Domain table holds:
    /// its record is there already. An adoption follows a Class A Domain
    /// registered from the wire, which made the record, and a return to the
    /// configured Domain follows forget_registered_domains(), after which the
    /// table holds this port's own classes alone. Class B can be refused, on
    /// a port that received two other classes before it declared any: it is
    /// then not declared, as declare_domain() told its caller it was not.
    void take_domain(DomainInfo const& domain, TimePoint const now)
    {
        domain_ = domain;
        last_event_time_ = now;
        // Class A is taken (its record is there, see above), and the adoption
        // reported below is of Class A; a refusal can only be Class B's.
        (void)declare_domain(now);
        if (callbacks_.on_domain_adopted) {
            callbacks_.on_domain_adopted(domain_, now);
        }
    }

    /// The remote talker's registration for @p sid changed: an attached listener's declaration re-derived
    /// (Ready while the Advertise is registered, Asking Failed when it goes) and reported to on_listener_state_change,
    /// told the time of the receive_packet()/tick() this fires from (a leave once the MRPDU is read).
    void on_remote_talker_changed(tsn::StreamId const& sid)
    {
        follow_remote_talker(sid, last_event_time_);
        if (callbacks_.on_remote_talker) {
            callbacks_.on_remote_talker(sid, last_event_time_);  // the receive or tick this fires from
        }
    }

    /// Whether a listener that follows @p only (any attribute, with none) counts @p talker.
    [[nodiscard]] static constexpr auto admitted(std::optional<TalkerMatch> const& only, RegisteredTalker const& talker) noexcept
        -> bool
    {
        return (!only.has_value()) || only->admits(talker);
    }

    [[nodiscard]] static auto registered_talker_from(
        statusbar::srp::msrp::TalkerAdvertiseFirstValue const& value, bool const failed) noexcept -> RegisteredTalker
    {
        return RegisteredTalker{
            .dest_address = value.destination_address,
            .vlan_id = value.vlan_identifier.get(),
            .failed = failed,
            .accumulated_latency = value.accumulated_latency.get()};
    }

    [[nodiscard]] static auto registered_failed_talker_from(statusbar::srp::msrp::TalkerFailedFirstValue const& value) noexcept
        -> RegisteredTalker
    {
        auto talker = registered_talker_from(value.advertise, true);
        talker.failure_code = value.failure_code.get();
        talker.failure_bridge_id = value.failure_bridge_id;
        return talker;
    }

    /// A talker stream whose attribute is on the wire.
    [[nodiscard]] static constexpr auto talker_is_declared(TalkerReservationState const state) noexcept -> bool
    {
        return (state == TalkerReservationState::Advertising) || (state == TalkerReservationState::Ready) ||
            (state == TalkerReservationState::Failed);
    }

    /// The attached listener of @p sid re-derived from the talker's registration, declared or withdrawn at @p now.
    void follow_remote_talker(tsn::StreamId const& sid, TimePoint now)
    {
        if (withdrawn_) {
            return;  // between withdraw_all() and the next declare_domain(): nothing declares
        }
        for (auto& stream : listener_streams_) {
            if (stream.stream_id == sid) {
                redeclare_attached_listener(stream, now);
                return;
            }
        }
    }

    /// Whether an input is attached to a stream in @p state (anything but
    /// Idle and the unused Ready Failed).
    [[nodiscard]] static constexpr auto listener_is_attached(ListenerReservationState const state) noexcept -> bool
    {
        return (state == ListenerReservationState::Ready) || (state == ListenerReservationState::AskingFailed) ||
            (state == ListenerReservationState::Waiting);
    }

    /// Attached stream @p stream to @p want at @p now: its Listener withdrawn while it waits, else
    /// declared Ready or Asking Failed. Whether it moved: a declaration the participant refuses (a
    /// first one, its attribute table full) leaves the stream as it was (retry_refused_listeners).
    [[nodiscard]] auto move_attached_listener(
        ListenerStreamSrpInfo& stream, ListenerReservationState const want, TimePoint const now) -> bool
    {
        if (!listener_is_declared(want)) {
            stream.state = want;
            participant_.withdraw_listener(stream.stream_id, now);
            return true;
        }
        if (!participant_.declare_listener(stream.stream_id, listener_declaration(want), now)) {
            listener_refused_ = true;
            return false;
        }
        stream.state = want;
        return true;
    }

    /// After a Listener declaration was refused: every attached stream that
    /// declares nothing is taken again to what the talker's registration
    /// calls for, at each tick() until none is refused. Without a refusal
    /// the listeners follow the registration events alone, and nothing is
    /// done here.
    void retry_refused_listeners(TimePoint const now)
    {
        if (!std::exchange(listener_refused_, false)) {
            return;
        }
        for (auto& stream : listener_streams_) {
            if (stream.state == ListenerReservationState::Waiting) {
                redeclare_attached_listener(stream, now);
            }
        }
    }

    /// Re-derive one attached listener stream's declaration from the remote
    /// talker's registration and declare it at @p now when it changed, telling the
    /// on_listener_state_change hook that time. A stream that is not
    /// attached (Idle/withdrawn) has nothing to re-declare.
    void redeclare_attached_listener(ListenerStreamSrpInfo& stream, TimePoint now)
    {
        ListenerReservationState const want = listener_state_wanted(stream.stream_id, stream.follows);
        if ((!listener_is_attached(stream.state)) || (stream.state == want)) {
            return;
        }
        if (move_attached_listener(stream, want, now) && callbacks_.on_listener_state_change) {
            callbacks_.on_listener_state_change(stream.stream_id, stream.state, now);
        }
    }

    MsrpCallbacks callbacks_;
    bool listener_waits_for_talker_{true};   ///< see set_listener_waits_for_talker
    DomainInfo domain_;                      ///< the Domain in force (configured, or adopted from the wire)
    DomainInfo configured_domain_;           ///< what set_domain() gave; return_to_configured_domain() goes back to it
    bool adopt_domain_{false};               ///< Milan v1.3 4.2.7.2.1 Domain adoption (set_adopt_domain)
    bool single_sr_class_{false};            ///< the Domain's SR class alone (set_single_sr_class)
    bool talker_waits_for_listener_{false};  ///< Milan v1.3 4.3.3.1 (set_talker_waits_for_listener)
    bool talker_addresses_valid_{true};      ///< Milan v1.3 4.3.3.1 condition 1 (set_talker_addresses_valid)
    statusbar::sg14::inplace_vector<TalkerStreamSrpInfo, MaxStreams> talker_streams_;
    statusbar::sg14::inplace_vector<TalkerProbe, MaxStreams> talker_probes_;
    statusbar::sg14::inplace_vector<ListenerStreamSrpInfo, MaxStreams> listener_streams_;
    statusbar::srp::msrp::MsrpParticipantT<Limits> participant_;
    TimePoint last_event_time_{};   ///< time of the current receive_packet()/tick() (for observer re-declares)
    bool listener_refused_{false};  ///< a Listener declaration was refused since the last retry (retry_refused_listeners)
    bool started_{false};
    bool withdrawn_{false};  ///< withdraw_all() ran and no declare_domain() has begun a run since
};

}  // namespace statusbar::nanoavb
