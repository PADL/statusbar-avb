#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

//
// MSRP Participant — IEEE 802.1Q-2014 Clause 35.
//
// Scope: local endpoint only (not bridge capable). One MsrpParticipant
// instance per NIC (per 802.1Q "port"). In-process API: no daemon
// sockets, no notification wire protocol. Observers subscribe via
// inplace_function callbacks and receive per-attribute notifications as
// the Registrar FSMs fire.
//
// PDU I/O is via a user-supplied callback (`set_send_pdu`) for
// transmit and explicit `receive_pdu()` for ingress. Timers are
// driven via `tick()` and `next_deadline()` for integration with any
// event loop.
//
// Implements:
//   - TalkerAdvertise / TalkerFailed attribute types (Clause 35.2.2.4)
//   - Listener attribute type with 4-packed substates Ignore /
//     AskingFailed / Ready / ReadyFailed (Clause 35.2.2.7.2)
//   - Domain attribute type (Clause 35.2.2.9)
//   - Per-attribute Applicant + Registrar FSMs via
//     statusbar::srp::mrp::PortState and the dispatch helpers
//   - JoinTimer / LeaveTimer / LeaveAllTimer / PeriodicTimer
//   - LeaveAll broadcast emission on timer expiry
//   - Reclaim sweep for fully-decayed attributes
//   - Interesting Stream ID pruning (mrp.c MSRP optional feature)
//
// Does NOT implement:
//   - MMRP (out of scope for local endpoint)
//   - MSRP_AGGREGATE_DOMAINS_VECTORS coalescing (singleton vectors only)
//   - Multi-value vector encode coalescing (singleton vectors only on tx;
//     decode handles multi-value vectors correctly)
//

#include "statusbar/buffer/buffer_mutable_buffer.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/srp/srp_capacity.hpp"
#include "statusbar/srp/srp_mrp_attribute.hpp"
#include "statusbar/srp/srp_mrp_participant.hpp"
#include "statusbar/srp/srp_msrp.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/tsn/tsn_error.hpp"
#include "statusbar/tsn/tsn_stream_id.hpp"

#include <algorithm>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>

namespace statusbar::srp::msrp {

/// Default compile-time capacity limits for MSRP attribute tables.
/// Override by defining a struct with the same fields and passing
/// it as the Limits template parameter.
struct DefaultMsrpLimits
{
    /// Own talker streams, the peer's advertises for our listener streams, and the foreign
    /// advertises a bridge propagates.
    static constexpr size_t max_talker_advertise = std::max<size_t>(64, (2 * MAX_ENTITY_STREAMS) + 16);
    /// One peer TalkerFailed per listener stream.
    static constexpr size_t max_talker_failed = std::max<size_t>(32, MAX_ENTITY_STREAMS);
    /// Its own Listener declarations and the peers' declarations for its talker streams.
    static constexpr size_t max_listeners = std::max<size_t>(64, (2 * MAX_ENTITY_STREAMS) + 16);
    static constexpr size_t max_domains = 8;
    static constexpr size_t max_observers = 16;
    static constexpr size_t max_interesting_stream_ids = std::max<size_t>(32, MAX_ENTITY_STREAMS + 16);
};

/// Back-compat alias.
using MsrpCapacityLimits = DefaultMsrpLimits;

/// Limits for an end station that finds streams by destination among every Talker attribute a
/// bridge propagates (IEEE 802.1Q-2022 Clause 35.2.2.8.3); the tables are fixed, about 70 KiB.
struct DiscoveryMsrpLimits
{
    static constexpr size_t max_talker_advertise = 256;
    static constexpr size_t max_talker_failed = 256;
    static constexpr size_t max_listeners = 64;
    static constexpr size_t max_domains = 8;
    static constexpr size_t max_observers = 16;
    static constexpr size_t max_interesting_stream_ids = std::max<size_t>(32, MAX_ENTITY_STREAMS + 16);
};

using mrp::AttributeRecord;
using mrp::Operation;
using mrp::PortState;
using sm::TimePoint;
using statusbar::MutableBuffer;
using statusbar::MutableBufferWithStorage;
namespace applicant_sm = mrp::applicant_sm;
namespace registrar_sm = mrp::registrar_sm;

//
// MSRP Listener record — extends AttributeRecord with a per-attribute
// ListenerDeclaration substate aggregated from peer PDUs.
//
struct ListenerRecord
{
    ListenerFirstValue first_value{};
    Operation operation{Operation::Register};

    /// Per-attribute listener declaration substate
    /// (Clause 35.2.2.7.2). Updated on receive from peer; encoded
    /// into the outgoing 4-packed declarations field on tx.
    ListenerDeclaration substate{ListenerDeclaration::Ignore};

    applicant_sm::Context applicant_ctx{};
    applicant_sm::Machine applicant_sm{};
    registrar_sm::Context registrar_ctx{};
    registrar_sm::Machine registrar_sm{};
    /// See AttributeRecord::leave_deadline.
    std::optional<TimePoint> leave_deadline{};
    bool should_reclaim{false};

    [[nodiscard]] auto registrar_is_in() const noexcept -> bool
    {
        return registrar_sm.current_state() == registrar_sm::Def::State::In;
    }

    /// A registration is valid while the registrar is In OR Lv (Leaving): per
    /// IEEE 802.1Q 10.7.7 the attribute stays registered through the LeaveTimer
    /// window, so a routine periodic LeaveAll refresh (In -> Lv -> In, every
    /// ~10-15 s) must NOT be seen as a deregistration. Only Mt (LeaveTimer
    /// expired with no re-Join) means the peer truly left. Gating reservations
    /// (e.g. talker transmit) on In-only makes them flap on every LeaveAll.
    [[nodiscard]] auto registrar_is_registered() const noexcept -> bool
    {
        auto const s = registrar_sm.current_state();
        return s == registrar_sm::Def::State::In || s == registrar_sm::Def::State::Lv;
    }

    /// Whether the Registrar holds nothing: Mt, or Start, the state before
    /// its first event. No peer may ever declare the Listener this port
    /// declares, so its Registrar can stay in Start for the record's life.
    [[nodiscard]] auto registrar_is_empty() const noexcept -> bool
    {
        auto const s = registrar_sm.current_state();
        return s == registrar_sm::Def::State::Mt || s == registrar_sm::Def::State::Start;
    }

    [[nodiscard]] auto is_dead() const noexcept -> bool
    {
        return applicant_sm.current_state() == applicant_sm::Def::State::Vo && registrar_is_empty();
    }
};

//
// MsrpConfig — capacity limits resolved at construction time.
//
// All attribute / observer / interesting-stream containers are reserved
// up front at the configured maximums. At run time, the protocol engine
// allocates nothing: local declarations that would exceed their limit
// return `tsn::TsnError::attribute_table_full`, and peer-observed attributes
// are silently dropped (the peer will retransmit on its next periodic
// cycle if we later free capacity).
//
struct MsrpConfig
{
    /// Maximum TalkerAdvertise records (both locally declared and
    /// peer-observed). Sizing guidance:
    ///   - Listener-role endpoint: (interesting streams you track)
    ///     — one peer record per stream you want to receive. When
    ///     pruning is enabled, this is bounded by
    ///     max_interesting_stream_ids.
    ///   - Talker-role endpoint: (streams you produce) — one local
    ///     record per stream you advertise.
    ///   - Mixed: sum of the above.
    ///
    /// When pruning is enabled, peer records cannot exceed
    /// max_interesting_stream_ids, so a safe lower bound is
    /// (max_local_talker_streams + max_interesting_stream_ids).
    size_t max_talker_advertise = std::max<size_t>(16, MAX_ENTITY_STREAMS + 8);  // the entity's streams and peers

    /// Maximum TalkerFailed records. Almost always peer-observed: a bridge
    /// or upstream endpoint reporting a reservation failure for a stream it
    /// could not forward, whether or not this station listens to it. A
    /// Talker Failed with no record is dropped in silence, and an input
    /// bound to that stream then waits where it should declare Asking
    /// Failed: so as many as the participant can hold. The port's own
    /// Talker Failed for a latency that grew (declare_talker_advertise)
    /// takes one too.
    size_t max_talker_failed = DefaultMsrpLimits::max_talker_failed;

    /// Maximum Listener attribute records (both locally declared
    /// and peer-observed). Sizing guidance:
    ///   - Listener-role: (streams you consume) — local declarations.
    ///   - Talker-role: (streams you produce) — on a point-to-point
    ///     link the peer aggregates all downstream listeners for one
    ///     of your streams into a single declaration per stream. It
    ///     is that peer-observed declaration (with substate Ready or
    ///     ReadyFailed) that authorizes the talker application to
    ///     begin transmitting media frames per IEEE 802.1Q-2014
    ///     Clause 35. See MsrpParticipant::listener_permits_transmit.
    ///   - Mixed: sum of the above.
    size_t max_listeners = std::max<size_t>(16, MAX_ENTITY_STREAMS + 8);  // the entity's streams and peers

    /// Maximum Domain records. Typically 2 (SR Class A + B).
    size_t max_domains = 2;

    /// Maximum simultaneous Observer subscriptions.
    size_t max_observers = 4;

    /// Maximum Interesting Stream IDs for the optional pruning filter.
    /// Must be <= max_talker_advertise so the pruning set cannot grow
    /// larger than the storage that would hold the matching peer
    /// records.
    size_t max_interesting_stream_ids = std::max<size_t>(16, MAX_ENTITY_STREAMS + 8);

    /// The MRP timer durations of this port (IEEE 802.1Q Table 10-7 by
    /// default; see also MsrpParticipant::set_mrp_timers).
    mrp::TimerConfig timers{};

    /// Check invariants. Returns Success if the config is
    /// self-consistent, otherwise a tsn::TsnError.
    [[nodiscard]] auto validate() const noexcept -> Status
    {
        if (max_interesting_stream_ids > max_talker_advertise || !timers.valid()) {
            return failure(make_error_code(tsn::TsnError::invalid_configuration));
        }
        return success();
    }
};

//
// Observer callback interface.
//
// Each callback is optional (nullable inplace_function). Notifications
// are delivered synchronously from within tick(), receive_pdu(), or
// the declare_* / withdraw_* API entry points, on the calling thread.
//
struct Observer
{
    /// A TalkerAdvertise attribute became registered (new) or was
    /// refreshed (join). `op` indicates whether the declaration came
    /// from a local client or from a peer.
    statusbar::sg14::inplace_function<void(TalkerAdvertiseFirstValue const&, Operation op), 64> on_talker_advertise;

    /// A TalkerFailed attribute became registered.
    statusbar::sg14::inplace_function<void(TalkerFailedFirstValue const&, Operation op), 64> on_talker_failed;

    /// A previously-registered Talker (Advertise or Failed) was
    /// withdrawn. Provides the tsn::StreamId since both attribute types
    /// share the same identity.
    statusbar::sg14::inplace_function<void(tsn::StreamId const&), 64> on_talker_leave;

    /// A Listener attribute became registered or changed substate.
    statusbar::sg14::inplace_function<void(tsn::StreamId const&, ListenerDeclaration, Operation op), 64> on_listener;

    /// A previously-registered Listener was withdrawn.
    statusbar::sg14::inplace_function<void(tsn::StreamId const&), 64> on_listener_leave;

    /// A Domain attribute became registered.
    statusbar::sg14::inplace_function<void(DomainFirstValue const&, Operation op), 64> on_domain;

    /// A previously-registered Domain was withdrawn.
    statusbar::sg14::inplace_function<void(DomainFirstValue const&), 64> on_domain_leave;
};

//
// MsrpParticipantT — per-port MSRP protocol engine, parameterized
// on compile-time capacity limits.
//
template <class Limits = DefaultMsrpLimits>
class MsrpParticipantT
{
  public:
    using SubscriptionId = uint32_t;
    using SendPduFn = statusbar::sg14::inplace_function<bool(std::span<uint8_t const>), 64>;

    /// Install the (single caller-thread) logger; the MRP event diagnostics
    /// ([srp-mrp] listener registrar traces, LeaveAll) are emitted at Debug
    /// level only when a logger is set.
    void set_logger(logging::Logger const log) noexcept { logger_ = log; }

    /// Conservative upper bound on the size of a single outgoing
    /// MSRPDU. The participant allocates one fixed-size buffer of
    /// this length at construction time and reuses it on every
    /// transmit, so this value is a hard cap — PDUs are never split
    /// across buffers, attributes that would overflow are dropped
    /// (MRP retransmission recovers them on the next cycle).
    static constexpr size_t MAX_PDU_BYTES = 1500;

    /// Construct with an explicit capacity configuration. The config
    /// is validated; an invalid config will cause the constructor to
    /// throw std::system_error with tsn::TsnError::invalid_configuration.
    /// The rng_seed is forwarded to the TimerScheduler for LeaveAll
    /// interval randomization (pass nonzero for deterministic tests,
    /// zero for std::random_device seeding).
    explicit MsrpParticipantT(MsrpConfig const& config, uint64_t rng_seed = 0);

    /// Set or replace the outbound PDU callback. Called by the
    /// participant whenever it needs to transmit an MSRPDU.
    void set_send_pdu(SendPduFn fn);

    /// Run BEGIN! on the LeaveAll and Periodic FSMs and arm the initial
    /// timers. Call once after construction, and again after stop() for the
    /// next run; the attribute database is kept across the two.
    void start(TimePoint now);

    /// Stop all timers. FSMs retain their current state; attribute
    /// database is preserved. Safe to call multiple times.
    void stop() noexcept;

    // -------------------- Observer subscription --------------------

    /// Register an Observer. Returns a handle for unsubscribe().
    /// Observers are not ordered and are invoked in unspecified order.
    auto subscribe(Observer obs) -> SubscriptionId;

    /// Remove a previously registered Observer. Safe on unknown IDs.
    void unsubscribe(SubscriptionId id);

    // -------------------- Local declaration API --------------------

    /// Declare a Talker Advertise attribute. Creates a new attribute record
    /// (if absent) and triggers Applicant New! or Join! as appropriate, arming
    /// the join timer. Re-declaring a StreamID already on the wire with a
    /// changed DataFrameParameters, TSpec or PriorityAndRank is a different
    /// attribute (IEEE 802.1Q-2022 Clause 10.7; a bridge refuses a changed
    /// FirstValue under a registered StreamID, Table 35-6 code 16): the old
    /// value is left (Lv!) first and the new one declared New! two LeaveAll
    /// periods after that Lv has been encoded (35.2.2.8: "at least two
    /// LeaveAllTime ... time periods between when the Talker removes the
    /// existing Stream registration and declares the new"). Until then
    /// find_talker_advertise() answers the old value, which is no longer
    /// declared, and talker_change_pending() is true. The same wait holds
    /// after withdraw_talker(): the registration is as much removed by a
    /// withdrawal as by a change, so another value declared under the
    /// StreamID inside two LeaveAll periods of the withdrawal waits them out,
    /// while the value that was withdrawn may be declared again at once. A change
    /// to AccumulatedLatency alone stays in place when it is a decrease. An
    /// increase fails the reservation (35.2.2.8.6: the reported latency is
    /// not to increase during its life): the Advertise leaves, a Talker
    /// Failed with Failure Code 7 and the new latency is declared in its
    /// place, and the Advertise with the new latency is declared New two
    /// LeaveAll periods after the old one left, when the Talker Failed
    /// leaves. talker_latency_failed() is true meanwhile, and
    /// talker_change_pending() with it. The latency the Advertise had may be
    /// declared again at once, as any value that left may; a withdrawal
    /// during the wait does not shorten it for a greater latency.
    ///
    /// A failure is the Talker Advertise table being full.
    auto declare_talker_advertise(TalkerAdvertiseFirstValue const& fv, TimePoint now) -> Status;

    /// Whether @p stream_id's Talker Advertise left because its latency grew
    /// and the value with the greater latency still waits to be declared
    /// (declare_talker_advertise): the stream is failed until it is.
    [[nodiscard]] auto talker_latency_failed(tsn::StreamId const& stream_id) const noexcept -> bool;

    /// Whether a re-declared Talker Advertise for @p stream_id is still
    /// waiting: for the Lv of its previous value to go out, then for the two
    /// LeaveAll periods before its new value may be declared.
    [[nodiscard]] auto talker_change_pending(tsn::StreamId const& stream_id) const noexcept -> bool;

    /// The Talker Advertise this station declared for a StreamID before it
    /// restarted, as it last was, told at the start of the new run. The
    /// registration the old run removed (or left to time out) is as much "the
    /// existing Stream registration" of 35.2.2.8 as one this participant
    /// withdrew itself, and nothing in a participant just started remembers
    /// it: so another value declared under the StreamID within two LeaveAll
    /// periods of @p now waits them out, as after withdraw_talker(), and
    /// talker_change_pending() is true meanwhile. The value @p previous may be
    /// declared at once: it is the same registration.
    ///
    /// Nothing is declared and nothing is sent by this call. A StreamID this
    /// participant already has a Talker Advertise record for is left as it
    /// is: what this run did with it decides.
    auto hold_talker_value_after_restart(TalkerAdvertiseFirstValue const& previous, TimePoint now) -> Status;

    /// Whether a wait is running for @p stream_id's Talker Advertise: a value
    /// is waiting (talker_change_pending()), or another value than the one
    /// last declared would have to wait, as it does after a change, a
    /// withdrawal or a restart told by hold_talker_value_after_restart().
    /// While it is, the value the bridges last had registered is the old one.
    [[nodiscard]] auto talker_hold_running(tsn::StreamId const& stream_id) const noexcept -> bool;

    /// Declare a Talker Failed attribute (used when a previously
    /// advertised talker cannot meet reservation requirements).
    auto declare_talker_failed(TalkerFailedFirstValue const& fv, TimePoint now) -> Status;

    /// Milan v1.3 4.2.7.2.2: a Registrar in IN that receives Lv goes straight
    /// to MT instead of waiting out the leavetimer. Off by default (IEEE
    /// 802.1Q-2022 Table 10-4 as written).
    void set_instant_leave(bool const on) noexcept { instant_leave_ = on; }
    [[nodiscard]] auto instant_leave() const noexcept -> bool { return instant_leave_; }

    /// Other MRP timer durations from here on (a profile's, such as Milan
    /// v1.3 Table 4.3): each timer takes its new duration when it is next
    /// armed. An invalid @p timers is refused.
    auto set_mrp_timers(mrp::TimerConfig const& timers) noexcept -> Status
    {
        if (!port_.timers().set_config(timers)) {
            return failure(make_error_code(tsn::TsnError::invalid_configuration));
        }
        return success();
    }

    /// The MRP timer durations in force.
    [[nodiscard]] auto mrp_timers() const noexcept -> mrp::TimerConfig const& { return port_.timers().config(); }

    /// Withdraw any Talker attribute (Advertise or Failed) matching
    /// `stream_id`. Fires Applicant Lv! event which drives the state
    /// through LA -> VO and reclaim.
    void withdraw_talker(tsn::StreamId const& stream_id, TimePoint now);

    /// Declare local Listener interest in a stream. A first declaration is
    /// told New!. A change of Declaration Type under a StreamID this port
    /// already declares (Asking Failed to Ready when the Talker Advertise
    /// arrives, and back) is a Join that carries the new FourPackedEvent,
    /// with no Leave before it: IEEE 802.1Q 35.2.6 has the receiver treat a
    /// JoinIn or JoinMt whose FourPackedEvent changed as the old registration
    /// leaving and the new one joining.
    auto declare_listener(tsn::StreamId const& stream_id, ListenerDeclaration decl, TimePoint now) -> Status;

    /// Withdraw local Listener interest.
    void withdraw_listener(tsn::StreamId const& stream_id, TimePoint now);

    /// Declare an SR class Domain. Re-declaring an SRclassID already on the
    /// wire with another priority or VID is a different attribute (IEEE
    /// 802.1Q-2022 Clause 10.7): the old value is left (Lv!) first and the new
    /// one declared New! once that Lv has been encoded, so for one JoinTime
    /// domain_change_pending() is true and the peer never registers both
    /// values at once. A same-value re-declaration just joins again.
    auto declare_domain(DomainFirstValue const& fv, TimePoint now) -> Status;

    /// Whether a re-declared Domain for @p sr_class_id is still waiting for
    /// the Lv of its previous value to go out.
    [[nodiscard]] auto domain_change_pending(uint8_t sr_class_id) const noexcept -> bool;

    /// Withdraw an SR class Domain by its sr_class_id.
    void withdraw_domain(uint8_t sr_class_id, TimePoint now);

    /// Forget every Domain the peers registered, as a Link Up leaves them: a
    /// Domain only ever registered from the wire goes from the database, and
    /// a Domain we declare keeps its Applicant and forgets what its Registrar
    /// saw. The next Domain received registers as new and is reported to
    /// the observers as such, where a Domain still registered would be a
    /// silent refresh (Milan v1.3 4.2.7.2.1: after startup or a Link Up the
    /// PAAD declares the default Domain again and adopts afresh).
    void forget_registered_domains();

    // -------------------- Query API --------------------

    /// Look up a locally known Talker Advertise by tsn::StreamId.
    [[nodiscard]] auto find_talker_advertise(tsn::StreamId const& id) const noexcept -> TalkerAdvertiseFirstValue const*;

    /// Look up a locally known Talker Failed by tsn::StreamId.
    [[nodiscard]] auto find_talker_failed(tsn::StreamId const& id) const noexcept -> TalkerFailedFirstValue const*;

    /// The Talker Advertise for @p id while a peer's declaration of it is
    /// registered on this port (Registrar In, or Lv until its leavetimer
    /// expires), or nullptr. find_talker_advertise() also answers a record
    /// this port declares itself and one whose registration has lapsed and
    /// waits for the reclaim sweep, which is what an observer told of a
    /// Leave still finds.
    [[nodiscard]] auto find_registered_talker_advertise(tsn::StreamId const& id) const noexcept -> TalkerAdvertiseFirstValue const*;

    /// The Talker Failed for @p id while a peer's declaration of it is
    /// registered on this port, or nullptr.
    [[nodiscard]] auto find_registered_talker_failed(tsn::StreamId const& id) const noexcept -> TalkerFailedFirstValue const*;

    /// Whether a peer's Talker Advertise or Talker Failed for @p id is registered In, not Leaving:
    /// what a leave just processed leaves behind.
    [[nodiscard]] auto talker_registered_in(tsn::StreamId const& id) const noexcept -> bool;

    /// The registered Talker Advertise whose DataFrameParameters are @p destination and @p vid, or
    /// nullptr; the first if several (IEEE 802.1Q-2022 Clause 35.2.2.8.3 allows one per destination).
    [[nodiscard]] auto find_registered_talker_advertise(Eui48 const& destination, uint16_t vid) const noexcept
        -> TalkerAdvertiseFirstValue const*;

    /// The registered Talker Failed whose DataFrameParameters are @p destination and @p vid, or nullptr.
    [[nodiscard]] auto find_registered_talker_failed(Eui48 const& destination, uint16_t vid) const noexcept
        -> TalkerFailedFirstValue const*;

    /// Look up a locally known Listener by tsn::StreamId and return its
    /// current substate if found.
    [[nodiscard]] auto find_listener(tsn::StreamId const& id) const noexcept -> ListenerRecord const*;

    /// Returns true if the peer listener state for this stream
    /// authorizes the application to transmit media frames (Ready or
    /// ReadyFailed), false otherwise (Ignore, AskingFailed, or no
    /// listener declaration received yet).
    ///
    /// IEEE 802.1Q-2014 Clause 35 requires that a talker not transmit
    /// stream frames until at least one downstream listener has
    /// declared Ready. On a point-to-point link the peer bridge
    /// aggregates all downstream listeners into a single declaration
    /// for each stream; this helper checks the latest such peer
    /// declaration for the given stream id.
    ///
    /// Typical use:
    /// \code
    ///   msrp.declare_talker_advertise(my_fv, now);
    ///   // ... observer fires on_listener(sid, Ready, Register) ...
    ///   if (msrp.listener_permits_transmit(my_sid)) {
    ///       audio_pipeline.enable();
    ///   }
    /// \endcode
    [[nodiscard]] auto listener_permits_transmit(tsn::StreamId const& stream_id) const noexcept -> bool;

    /// Whether this port is registering a peer's Listener attribute for
    /// @p stream_id, of any Declaration Type (Asking Failed included): the
    /// Registrar is In or Lv. Milan v1.3 4.3.3.1 asks a talker exactly this
    /// before it declares the stream ("the PAAD is registering a Listener
    /// attribute that matches the Stream ID"); whether the listener also
    /// permits transmit is listener_permits_transmit()'s question.
    [[nodiscard]] auto listener_registered(tsn::StreamId const& stream_id) const noexcept -> bool;

    /// Diagnostic breakdown of listener_permits_transmit for one stream id: the
    /// exact reason the talker gate is open or closed, for logging the
    /// listener-ready flap. `permits` equals listener_permits_transmit().
    struct ListenerPermitDebug
    {
        bool has_record{false};
        Operation operation{Operation::Register};
        bool registrar_in{false};
        ListenerDeclaration substate{ListenerDeclaration::Ignore};
        bool permits{false};
    };
    [[nodiscard]] auto listener_permit_debug(tsn::StreamId const& stream_id) const noexcept -> ListenerPermitDebug;

    /// Look up a locally known Domain by sr_class_id.
    [[nodiscard]] auto find_domain(uint8_t sr_class_id) const noexcept -> DomainFirstValue const*;

    /// Number of active attributes of each type.
    [[nodiscard]] auto talker_advertise_count() const noexcept -> size_t { return talker_adv_.size(); }
    [[nodiscard]] auto talker_failed_count() const noexcept -> size_t { return talker_failed_.size(); }
    [[nodiscard]] auto listener_count() const noexcept -> size_t { return listeners_.size(); }
    [[nodiscard]] auto domain_count() const noexcept -> size_t { return domains_.size(); }
    /// How many more Domain records the table can hold: its classes, this
    /// port's and those registered from the network, each take one.
    [[nodiscard]] auto domain_records_free() const noexcept -> size_t
    {
        return config_.max_domains - std::min(config_.max_domains, domains_.size());
    }

    /// Count of attribute messages skipped because the whole message would not fit
    /// in the current PDU (their records stay tx_pending and retransmit on the next
    /// build). Non-zero means the declared attribute set exceeds one MSRPDU and is
    /// being spread across successive PDUs -- expected 0 at normal deployment scale.
    [[nodiscard]] auto pdu_message_skip_count() const noexcept -> size_t { return pdu_message_skip_count_; }

    /// Count of received attributes whose StreamID matches one WE are locally
    /// declaring but whose payload differs -- a StreamIdInUseByAnotherTalker
    /// conflict (802.1Q-2018 35.2.4). We keep our own value (never adopt the
    /// peer's); a non-zero count means another station is declaring our StreamID.
    [[nodiscard]] auto foreign_declaration_conflict_count() const noexcept -> size_t { return foreign_declaration_conflict_count_; }

    /// Count of received MSRPDUs of our ProtocolVersion with an invalid field
    /// (IEEE 802.1Q-2022 10.8): too short to hold an EndMark, a Message or
    /// VectorAttribute that runs past its list or the PDU, or an AttributeEvent
    /// outside the six. What came before the field was processed and the rest
    /// discarded (Milan v1.3 4.2.7.1.2). Zero on a link whose stations all
    /// encode as the standard has it.
    [[nodiscard]] auto malformed_pdu_count() const noexcept -> size_t { return malformed_pdu_count_; }

    // -------------------- PDU I/O --------------------

    /// Parse an inbound MSRPDU. The supplied span should cover the
    /// MSRP payload only (version octet through final EndMark), not
    /// the Ethernet / VLAN framing. Decoded events are dispatched to
    /// the per-attribute FSMs and observer notifications fire as a
    /// side effect.
    void receive_pdu(std::span<uint8_t const> pdu, TimePoint now);

    // -------------------- Event loop --------------------

    /// Check timers against `now` and process any expired ones.
    /// May trigger PDU emission (via the send_pdu callback) and
    /// observer notifications.
    void tick(TimePoint now);

    /// A transmit opportunity now rather than at the join timer: what every
    /// applicant has pending goes out in one MSRPDU through send_pdu, as the
    /// timer would have sent it. For the end of a run: the Leaves of what was
    /// just withdrawn reach the peer before the port goes away, instead of
    /// waiting on a join timer a stopping reactor never ticks - without them
    /// the bridge keeps the reservations until its own LeaveAll lapses.
    void transmit_pending(TimePoint now);

    /// The link came back after it went away (IEEE 802.1Q 10.3): what the peer had declared is
    /// forgotten, each registration with its Leave to the observers (Flush!, 10.7.5.2), every
    /// declaration of ours goes out again (Re-declare!, 10.7.5.3), and with them a LeaveAll (the
    /// leavealltimer! that comes with a Flush!), so the peer declares again at once instead of at
    /// its next LeaveAll. Under set_suppress_leaveall() the declarations go out without it.
    void restart_port(TimePoint now);

    /// Earliest upcoming timer deadline. Returns TimePoint::max() if
    /// no timers are running. Use to schedule a poll/epoll wait.
    [[nodiscard]] auto next_deadline() const noexcept -> TimePoint;

    // -------------------- Records kept for the port's own declarations --------------------

    /// Keep @p count Talker Advertise records for this port's own
    /// declarations. The table holds what the port declares and what it
    /// registers from its peer alike, and a bridge declares every stream of
    /// its network to an end station, from link-up on: on a network with as
    /// many streams as the table has records, they would take every one
    /// before the port declares its own. A Talker Advertise registered from
    /// the peer is given a record only while that leaves @p count free, less
    /// the port's own that already have one. One that is not is dropped, as
    /// it is when the table is full: the peer declares it again at the next
    /// LeaveAll. Zero, the default, keeps nothing.
    void set_own_talker_advertise_records(size_t const count) noexcept { own_talker_advertise_records_ = count; }

    [[nodiscard]] auto own_talker_advertise_records() const noexcept -> size_t { return own_talker_advertise_records_; }

    // -------------------- Records kept for the streams this port listens to --------------------

    /// Keep a Talker Advertise and a Talker Failed record for each of
    /// @p count streams this port will listen to (follow_talker), whichever
    /// they turn out to be. The peer's other streams are given a record only
    /// while that leaves these free, less those the followed streams already
    /// have; a stream that gets none is dropped as when the table is full.
    /// Told before the link comes up, since a record taken is not taken
    /// back. Streams followed beyond @p count are kept for as well, from
    /// then on. Zero, the default, keeps nothing in advance.
    void set_followed_talker_records(size_t const count) noexcept { followed_talker_records_ = count; }

    [[nodiscard]] auto followed_talker_records() const noexcept -> size_t { return followed_talker_records_; }

    /// An application of this port listens to @p id: the peer's Talker
    /// attribute for it may take a record kept for followed streams. Needed
    /// before the talker is there and before any Listener is declared, since
    /// the declaration waits for the registration. Again for a stream
    /// already followed changes nothing. Fails when Limits::max_listeners
    /// streams are followed: this one then shares the records with the rest
    /// of the network.
    [[nodiscard]] auto follow_talker(tsn::StreamId const& id) -> Status;

    /// No application listens to @p id any more. A record it has stays until
    /// the peer withdraws the attribute, as any other stream's does.
    void unfollow_talker(tsn::StreamId const& id);

    [[nodiscard]] auto follows_talker(tsn::StreamId const& id) const noexcept -> bool;

    // -------------------- Interesting Stream ID pruning --------------------

    /// Enable or disable the optional Interesting Stream ID pruning
    /// filter. When enabled, TalkerAdvertise / TalkerFailed attributes
    /// learned from peers are only retained if their tsn::StreamId matches
    /// an entry in the interesting set. See mrp.c:556, 3596-3625.
    void set_pruning_enabled(bool enabled) noexcept { pruning_enabled_ = enabled; }

    [[nodiscard]] auto pruning_enabled() const noexcept -> bool { return pruning_enabled_; }

    /// Sticky-Listener workaround. When enabled, REGISTERED (operation==Register)
    /// Listener attributes are re-declared on every LeaveAll pass, not
    /// just our own declarations. This re-introduces, for the Listener type ONLY,
    /// the "sticky, never released" echo that cfea332 removed: an end station that
    /// is a TALKER holds a registered Listener record for its own stream (the
    /// downstream listener's Listener-Ready, propagated back to us by the bridge),
    /// and echoing it keeps the bridge's forwarding path to that listener warm.
    /// We deliberately do NOT extend this to the Talker type: re-declaring a
    /// registered TalkerAdvertise makes the bridge see a SECOND source for the
    /// StreamID and reject it with TalkerFailed code 19. A Listener has no such
    /// two-source conflict, so this echo is safe.
    /// Observed need: a downstream listener reached through an AVB switch stops
    /// being forwarded after the strict end-station change silenced the Listener
    /// echo. Default OFF (strict end-station behaviour); enable per host where a
    /// bridge needs the refresh.
    void set_redeclare_registered_listeners(bool enabled) noexcept { redeclare_registered_listeners_ = enabled; }

    [[nodiscard]] auto redeclare_registered_listeners() const noexcept -> bool { return redeclare_registered_listeners_; }

    /// Suppress-LeaveAll workaround. When enabled, the periodic LeaveAll timer
    /// NEVER transmits a LeaveAll on the wire and never drives our applicants
    /// into the leave/re-declare path: our attributes are declared again only
    /// when the peer's LeaveAll asks for it (MSRP has no Periodic
    /// Transmission, IEEE 802.1Q-2022 5.18.3 c), and never RELEASED. This
    /// reproduces an earlier era (when a hardcoded leave_all_flag=false meant
    /// we never sent a LeaveAll) that fed a downstream listener through an AVB
    /// switch reliably. Hypothesis: the switch installs stream forwarding on a
    /// listener join but drops it when our LeaveAll drives the registration
    /// through Leaving, and only re-installs on a fresh join -- so a periodic
    /// LeaveAll makes the downstream forwarding blink. We still RECEIVE and
    /// honour peer LeaveAlls; we just don't
    /// originate them. Default OFF (spec-compliant periodic LeaveAll); enable per
    /// host that talks to a bridge with this behaviour.
    void set_suppress_leaveall(bool enabled) noexcept { suppress_leaveall_ = enabled; }

    [[nodiscard]] auto suppress_leaveall() const noexcept -> bool { return suppress_leaveall_; }

    /// Add a tsn::StreamId to the interesting set. Has no effect if the
    /// pruning filter is disabled. Returns failure if table is full.
    [[nodiscard]] auto add_interesting_stream_id(tsn::StreamId const& id) -> Status;

    /// Remove a tsn::StreamId from the interesting set.
    void remove_interesting_stream_id(tsn::StreamId const& id);

    /// Clear all interesting stream IDs.
    void clear_interesting_stream_ids() noexcept;

    [[nodiscard]] auto interesting_stream_id_count() const noexcept -> size_t { return interesting_stream_ids_.size(); }

  private:
    /// Slot entry for Observer subscriptions. `id == 0` indicates a
    /// free slot; the subscription search starts from index 0.
    struct ObserverSlot
    {
        SubscriptionId id{0};
        Observer obs{};
    };

    //
    // --- Configuration (captured at construction) ---
    //
    MsrpConfig config_;

    //
    // --- Attribute database ---
    // std::vector reserved once at construction to the configured
    // maximum. Linear-searched for lookup; AVB endpoint scale
    // (typically < 32 attributes per type) makes this faster than
    // any hashing.
    //
    statusbar::sg14::inplace_vector<AttributeRecord<TalkerAdvertiseFirstValue>, Limits::max_talker_advertise> talker_adv_;
    statusbar::sg14::inplace_vector<AttributeRecord<TalkerFailedFirstValue>, Limits::max_talker_failed> talker_failed_;
    statusbar::sg14::inplace_vector<ListenerRecord, Limits::max_listeners> listeners_;
    statusbar::sg14::inplace_vector<AttributeRecord<DomainFirstValue>, Limits::max_domains> domains_;

    /// Milan v1.3 4.2.7.2.2 instant leave (see set_instant_leave).
    bool instant_leave_{false};

    //
    // --- Shared per-port state ---
    //
    PortState port_;
    SendPduFn send_pdu_{};

    //
    // --- Outgoing PDU buffer ---
    // Single fixed-size buffer owned by the participant; reset and
    // reused on every build_and_send_pdu() call. No heap allocation
    // on the TX hot path.
    //
    MutableBufferWithStorage<MAX_PDU_BYTES> pdu_buffer_{};
    /// See pdu_message_skip_count(): messages skipped for not fitting the PDU.
    size_t pdu_message_skip_count_{0};
    /// See foreign_declaration_conflict_count(): peer declared our StreamID.
    size_t foreign_declaration_conflict_count_{0};
    /// See malformed_pdu_count(): MSRPDUs with an invalid field.
    size_t malformed_pdu_count_{0};

    //
    // --- Observer subscriptions (slot-based, fixed capacity) ---
    //
    statusbar::sg14::inplace_vector<ObserverSlot, Limits::max_observers> observers_;
    SubscriptionId next_subscription_id_{1};

    //
    // --- Interesting Stream ID pruning ---
    // Sorted inplace_vector<uint64_t> — binary search for contains(),
    // insert-sorted for add(). Capacity fixed at compile time.
    //
    bool pruning_enabled_{false};
    // Talker Advertise records kept for the port's own declarations (set_own_talker_advertise_records).
    size_t own_talker_advertise_records_{0};
    // Records of each Talker type kept for followed streams (set_followed_talker_records), and those
    // streams, sorted (follow_talker).
    size_t followed_talker_records_{0};
    statusbar::sg14::inplace_vector<uint64_t, Limits::max_listeners> followed_talkers_;
    // Sticky-Listener workaround (see set_redeclare_registered_listeners). When
    // true, registered Listener attributes are re-declared like our own.
    bool redeclare_registered_listeners_{false};
    // Suppress-LeaveAll workaround (see set_suppress_leaveall). When true, we
    // never originate a LeaveAll.
    bool suppress_leaveall_{false};
    // The attribute types (a bit at 1 << AttributeType) whose message still
    // owes the LeaveAll of our last sLA. A LeaveAll applies on receipt to the
    // attributes of its message's type only (IEEE 802.1Q-2022 10.8.2.6), so
    // each type's message carries one; a message that did not fit carries its
    // type's in a later PDU.
    uint8_t leaveall_owed_{0};
    // The last tick() that looked at the waits (next_hold_end): a wait that
    // ended by then is not a deadline again.
    TimePoint holds_checked_at_{TimePoint::min()};
    statusbar::sg14::inplace_vector<uint64_t, Limits::max_interesting_stream_ids> interesting_stream_ids_;

    // Set by decode_vector_attribute when a received PDU carries a LeaveAll;
    // receive_pdu uses it to re-declare our attributes IMMEDIATELY rather than
    // waiting the full JoinTime (~100 ms). A bridge that issued the LeaveAll
    // declares our just-leaving registration as Mt toward downstream listeners on
    // its own join timer (~100 ms); a re-declare that lands just after that
    // window lets the listener (a DSP processor reached through an AVB switch) see our
    // talker blink out and drop its reservation. Re-declaring synchronously beats
    // that window.
    bool rx_leaveall_seen_{false};
    /// The Talker registrations the events of the MSRPDU being read have ended (defer_talker_leave): room
    /// for each Talker Advertise and each Talker Failed there can be, since a leave of either type is held.
    statusbar::sg14::inplace_vector<tsn::StreamId, Limits::max_talker_advertise + Limits::max_talker_failed> rx_talker_leaves_;

    // ============================================================
    // Internal helpers
    // ============================================================

    //
    // Re-declaration with a changed value (see declare_talker_advertise and
    // declare_domain): the old value leaves first, the new one follows.
    //
    /// 35.2.2.8.6: a Talker Advertise whose latency would increase becomes a
    /// Talker Failed with Failure Code 7 (Reported latency has changed), and
    /// the Advertise with the new latency waits out 35.2.2.8.
    void fail_talker_latency(AttributeRecord<TalkerAdvertiseFirstValue>& rec, TalkerAdvertiseFirstValue const& fv, TimePoint now);
    /// The Talker Failed that stands for @p fv's stream while its Advertise
    /// waits, declared New unless the port declares it already. Nothing with
    /// no record to be had.
    void declare_latency_failure(TalkerAdvertiseFirstValue const& fv, TimePoint now);
    /// The Talker Failed this port declares for @p stream_id leaves.
    void leave_latency_failure(tsn::StreamId const& stream_id, TimePoint now);
    /// The wait on @p rec is over for the value about to be declared, and
    /// the Talker Failed of a latency that grew leaves with it.
    void end_talker_wait(AttributeRecord<TalkerAdvertiseFirstValue>& rec, TimePoint now);
    /// Whether @p fv carries a greater latency than the value of @p rec that
    /// left for one (AttributeRecord::latency_wait).
    [[nodiscard]] static auto latency_still_greater(
        AttributeRecord<TalkerAdvertiseFirstValue> const& rec, TalkerAdvertiseFirstValue const& fv) noexcept -> bool;
    [[nodiscard]] static auto changes_the_attribute(
        TalkerAdvertiseFirstValue const& current, TalkerAdvertiseFirstValue const& next) noexcept -> bool;
    template <class FirstValue>
    [[nodiscard]] static auto is_actively_declared(AttributeRecord<FirstValue> const& rec) noexcept -> bool;
    template <class FirstValue>
    static void declare_new_value(AttributeRecord<FirstValue>& rec, FirstValue const& fv, TimePoint now);
    template <class FirstValue>
    static void adopt_value(AttributeRecord<FirstValue>& rec, FirstValue const& fv, TimePoint now);
    /// The Listener record takes @p decl as this port's Declaration Type.
    static void declare_listener_type(ListenerRecord& rec, ListenerDeclaration decl, TimePoint now);
    template <class FirstValue>
    static void change_declared_value(AttributeRecord<FirstValue>& rec, FirstValue const& fv, TimePoint now);
    template <class Table, class Completed>
    [[nodiscard]] static auto complete_value_changes(
        Table& table, std::chrono::milliseconds hold, TimePoint now, Completed const& completed) -> bool;
    template <class Record>
    [[nodiscard]] static auto change_may_complete(Record& rec, std::chrono::milliseconds hold, TimePoint now) -> bool;
    void complete_pending_changes(TimePoint now);
    void restart_registrations(TimePoint now);
    /// Each Domain value that waits for another's Lv is declared now (a port restart owes none).
    void take_waiting_domains(TimePoint now);
    /// Two LeaveAll periods: what IEEE 802.1Q 35.2.2.8 puts between a Talker
    /// removing a Stream registration and declaring another under its StreamID.
    [[nodiscard]] auto talker_value_hold() const noexcept -> std::chrono::milliseconds;
    /// Whether @p fv has to wait on @p rec for the value that left to be gone long enough.
    [[nodiscard]] static auto waits_out_the_old_value(
        AttributeRecord<TalkerAdvertiseFirstValue> const& rec, TalkerAdvertiseFirstValue const& fv, TimePoint now) noexcept -> bool;
    /// A Talker Advertise is being withdrawn: start, or keep, the wait another value must respect.
    void hold_other_values_after_withdrawal(AttributeRecord<TalkerAdvertiseFirstValue>& rec, TimePoint now) const noexcept;
    /// Forget the waits that have run out with no value waiting on them, so their records can decay.
    void forget_finished_holds(TimePoint now) noexcept;

    //
    // Timer expiry handlers
    //
    void on_join_timer(TimePoint now);
    void on_leave_timer(TimePoint now);
    /// The scheduler's Leave slot from the Registrars still in Lv.
    void rearm_leave_timer() noexcept;
    void on_leaveall_timer(TimePoint now);
    void withhold_leaveall(TimePoint now);
    void give_applicants_tx_leaveall(TimePoint now);
    [[nodiscard]] auto next_hold_end(TimePoint after) const noexcept -> TimePoint;
    void end_holds(TimePoint now);
    /// The timers that expired in one tick(), each given its turn.
    void run_expired_timers(mrp::TimerScheduler::Expired const& expired, TimePoint now);
    /// IEEE 802.1Q Table 10-3: an Applicant that still has a message to send
    /// has asked for a transmit opportunity, so the jointimer runs again. It
    /// is what puts the second New of a declaration, and the second Join
    /// after a LeaveAll, one JoinTime after the first.
    void request_transmit_if_owed(TimePoint now);

    //
    // PDU decode. Each step answers false for an invalid field, which ends
    // the decoding of the PDU (Milan v1.3 4.2.7.1.2).
    //
    /// One Message's header: its type, AttributeLength and where its
    /// AttributeList begins and ends in the PDU.
    struct RxMessage
    {
        AttributeType type{};
        uint8_t attr_length{0};
        size_t list_begin{0};
        size_t list_end{0};
    };
    /// One vector's FirstValue and packed events, as spans of the PDU.
    struct RxVector
    {
        std::span<uint8_t const> first_value{};
        std::span<uint8_t const> events{};
        std::span<uint8_t const> declarations{};
    };
    /// False when an invalid field cut the PDU short (malformed_pdu_count).
    [[nodiscard]] auto decode_messages(std::span<uint8_t const> pdu, TimePoint now) -> bool;
    [[nodiscard]] static auto parse_message_header(std::span<uint8_t const> pdu, size_t pos) -> std::optional<RxMessage>;
    [[nodiscard]] auto decode_message(std::span<uint8_t const> pdu, size_t& pos, TimePoint now) -> bool;
    [[nodiscard]] auto decode_attribute_list(RxMessage const& message, std::span<uint8_t const> payload, TimePoint now) -> bool;
    [[nodiscard]] auto decode_vector_attribute(
        RxMessage const& message, std::span<uint8_t const> payload, size_t& pos, TimePoint now) -> bool;
    void receive_leaveall(AttributeType type, uint16_t num_values, TimePoint now);
    [[nodiscard]] auto decode_vector_values(
        RxMessage const& message, uint16_t num_values, std::span<uint8_t const> payload, size_t& pos, TimePoint now) -> bool;
    [[nodiscard]] auto deliver_vector_values(RxMessage const& message, uint16_t num_values, RxVector const& vector, TimePoint now)
        -> bool;
    /// What follows the decoding of a PDU: the re-declaration a received
    /// LeaveAll asks for, and a transmit opportunity.
    void finish_receive(TimePoint now);

    /// @p fn on every record of one attribute type.
    template <class Fn>
    void for_each_record_of(AttributeType const type, Fn fn)
    {
        if (type == AttributeType::TalkerAdvertise) {
            std::ranges::for_each(talker_adv_, fn);
        } else if (type == AttributeType::TalkerFailed) {
            std::ranges::for_each(talker_failed_, fn);
        } else if (type == AttributeType::Listener) {
            std::ranges::for_each(listeners_, fn);
        } else if (type == AttributeType::Domain) {
            std::ranges::for_each(domains_, fn);
        }
    }

    void handle_rx_event(
        AttributeType attr_type,
        uint8_t attr_length,
        std::span<uint8_t const> first_value_bytes,
        uint16_t value_index,
        mrp::AttributeEvent event,
        ListenerDeclaration decl,  // meaningful only for Listener
        TimePoint now);

    /// Shared spine for the three "peer attribute registration" rx handlers
    /// (TalkerAdvertise / TalkerFailed / Domain), which differ only by first-value
    /// type, key extraction, the optional is_interesting gate, and which observer
    /// notifications fire. Listener rx is deliberately NOT routed through here -- it
    /// carries a ListenerDeclaration substate and its own registrar-flap diagnostic,
    /// so it stays specialized.
    ///
    /// @p interesting returns whether to process this attribute at all (Domain passes
    /// an always-true predicate -- it has no interesting-stream filter). @p find_rec
    /// maps the parsed first value to its record (nullptr when the table is full).
    /// @p notify_register / @p notify_leave fire the type-specific observer callbacks
    /// with the record's authoritative first value.
    template <class FirstValue, class Interesting, class FindRec, class NotifyRegister, class NotifyLeave>
    void handle_peer_attr_rx(
        uint8_t attr_length,
        std::span<uint8_t const> first_value_bytes,
        uint16_t value_index,
        applicant_sm::Def::Event applicant_event,
        registrar_sm::Def::Event registrar_event,
        TimePoint now,
        Interesting interesting,
        FindRec find_rec,
        NotifyRegister notify_register,
        NotifyLeave notify_leave)
    {  // NOLINT(statusbar-block-statements): one received attribute through both state machines
        if (attr_length < FirstValue::LENGTH) {
            return;
        }
        FirstValue fv;
        (void)load_unchecked(first_value_bytes, &fv);
        for (uint16_t k = 0; k < value_index; ++k) {
            increment_first_value(fv);
        }
        if (!interesting(fv)) {
            return;
        }
        auto* rec_ptr = find_rec(fv);
        if (rec_ptr == nullptr || leaves_another_talker_attribute(*rec_ptr, fv, registrar_event)) {
            return;  // peer attribute, table full -- silently drop; or an Lv of another attribute
        }
        settle_peer_rx(*rec_ptr, fv, applicant_event, registrar_event, now, notify_register, notify_leave);
    }

    /// What settle_peer_rx saw of a record before the machines ran.
    struct PeerRxBefore
    {
        bool was_registered{false};  ///< the Registrar was In or Lv
        bool value_changed{false};   ///< a peer's registered value differs from the one received
    };

    /// The second half of handle_peer_attr_rx: the record takes the received
    /// value or counts the conflict, both state machines run, and observers
    /// are told what registered or left.
    template <class Record, class FirstValue, class NotifyRegister, class NotifyLeave>
    void settle_peer_rx(
        Record& rec,
        FirstValue const& fv,
        applicant_sm::Def::Event applicant_event,
        registrar_sm::Def::Event registrar_event,
        TimePoint now,
        NotifyRegister notify_register,
        NotifyLeave notify_leave)
    {
        PeerRxBefore const before = adopt_peer_rx(rec, fv);
        mrp::dispatch_applicant(rec, applicant_event, now);
        if (registrar_event == registrar_sm::Def::Event::Count) {
            return;
        }
        drive_registrar(rec, registrar_event, now);
        notify_peer_rx(rec, fv, before, notify_register, notify_leave);
    }

    /// Adopt the received payload ONLY for a pure peer registration. If WE are
    /// locally declaring this key, a peer declaring the same one is a conflict
    /// (802.1Q-2018 35.2.4): keep OUR value so our next JoinIn re-advertises our
    /// own params, not the peer's.
    template <class Record, class FirstValue>
    auto adopt_peer_rx(Record& rec, FirstValue const& fv) -> PeerRxBefore
    {
        bool const differs = !(rec.first_value == fv);
        PeerRxBefore const before{
            .was_registered = rec.registrar_is_registered(), .value_changed = rec.operation == Operation::Register && differs};
        if (rec.operation == Operation::Register) {
            rec.first_value = fv;
        } else if (differs) {
            ++foreign_declaration_conflict_count_;
        }
        return before;
    }

    /// Observers hear of a registration once: when the attribute becomes
    /// registered, and again only when a registered peer value changes. A
    /// repeated New, and the Join that follows a LeaveAll while the Registrar
    /// is in LV, change nothing an application acts on (the AVnu end station
    /// tests want each indication shown one time). They hear of a Leave once
    /// too, when the registration ends: the leavetimer expiring (see
    /// on_leave_timer) or, with instant leave, the Lv itself. A value this
    /// port declares itself is reported whenever a registration event brings
    /// a peer's differing one, which a Domain adopter needs. Observers are
    /// given the received value; a Leave names the value that was registered.
    template <class Record, class FirstValue, class NotifyRegister, class NotifyLeave>
    static void notify_peer_rx(
        Record const& rec,
        FirstValue const& fv,
        PeerRxBefore const& before,
        NotifyRegister notify_register,
        NotifyLeave notify_leave)
    {
        bool const registered = rec.registrar_is_registered();
        bool const conflict = rec.operation == Operation::Declare && rec.registrar_ctx.notify != registrar_sm::Notify::None &&
            !(rec.first_value == fv);
        if (registered && (!before.was_registered || before.value_changed || conflict)) {
            notify_register(fv);
        } else if (!registered && before.was_registered) {
            notify_leave(rec.first_value);
        }
    }

    /// IEEE 802.1Q 35.2.6: a registration event for a Talker attribute of one
    /// type (Advertise or Failed) replaces a registration of the other type
    /// under the same StreamID, as though that one had left with its
    /// leavetimer expired at once. The application is not told of a Leave:
    /// the stream is still declared, under its new type. @p stream_of reads
    /// the StreamID of a record of @p other.
    template <class Table, class StreamOf>
    void supersede_talker_registration(
        Table& other, tsn::StreamId const& stream_id, registrar_sm::Def::Event const event, StreamOf stream_of)
    {
        using E = registrar_sm::Def::Event;
        if (event != E::RNew && event != E::RJoinIn && event != E::RJoinMt) {
            return;
        }
        for (auto& rec : other) {
            if (stream_of(rec) == stream_id && rec.registrar_is_registered()) {
                rec.registrar_sm.reset();
                rec.registrar_ctx.clear_outputs();
                rec.leave_deadline.reset();
            }
        }
    }

    /// Dispatch a received event to a record's Registrar. With instant leave
    /// on (Milan v1.3 4.2.7.2.2, set_instant_leave), IN / rLv! goes straight on
    /// to MT instead of starting the leavetimer, so an explicit withdrawal is
    /// seen the moment it arrives; everything else keeps 802.1Q Table 10-4.
    template <class Record>
    void drive_registrar(Record& rec, registrar_sm::Def::Event const event, TimePoint now)
    {
        mrp::dispatch_registrar(rec, event, now, port_.timers());
        bool const left_in =
            event == registrar_sm::Def::Event::RLeave && rec.registrar_sm.current_state() == registrar_sm::Def::State::Lv;
        if (instant_leave_ && left_in) {
            mrp::dispatch_registrar(rec, registrar_sm::Def::Event::LvTimer, now, port_.timers());
        }
    }

    // Per-AttributeType rx handlers. Each is invoked by handle_rx_event
    // after translating the wire AttributeEvent to Applicant/Registrar
    // events. Keeps handle_rx_event down to a dispatch switch.
    void handle_talker_advertise_rx(
        uint8_t attr_length,
        std::span<uint8_t const> first_value_bytes,
        uint16_t value_index,
        applicant_sm::Def::Event applicant_event,
        registrar_sm::Def::Event registrar_event,
        TimePoint now);

    void handle_talker_failed_rx(
        uint8_t attr_length,
        std::span<uint8_t const> first_value_bytes,
        uint16_t value_index,
        applicant_sm::Def::Event applicant_event,
        registrar_sm::Def::Event registrar_event,
        TimePoint now);

    /// What handle_listener_rx saw before the machines ran.
    struct ListenerRxBefore
    {
        registrar_sm::Def::State state{registrar_sm::Def::State::Mt};
        bool was_registered{false};
        ListenerDeclaration substate{ListenerDeclaration::Ignore};
    };
    auto adopt_listener_rx(ListenerRecord& rec, ListenerFirstValue const& fv, ListenerDeclaration decl) -> ListenerRxBefore;
    void drive_listener_rx(
        ListenerRecord& rec,
        ListenerRxBefore const& before,
        applicant_sm::Def::Event applicant_event,
        registrar_sm::Def::Event registrar_event,
        ListenerDeclaration decl,
        AttributeEvent wire_event,
        TimePoint now);
    void log_listener_rx(
        ListenerRecord const& rec, registrar_sm::Def::State state_before, ListenerDeclaration decl, AttributeEvent wire_event);
    void notify_listener_rx(ListenerRecord const& rec, ListenerRxBefore const& before, ListenerDeclaration decl);
    void handle_listener_rx(
        uint8_t attr_length,
        std::span<uint8_t const> first_value_bytes,
        uint16_t value_index,
        applicant_sm::Def::Event applicant_event,
        registrar_sm::Def::Event registrar_event,
        ListenerDeclaration decl,
        AttributeEvent wire_event,
        TimePoint now);

    void handle_domain_rx(
        uint8_t attr_length,
        std::span<uint8_t const> first_value_bytes,
        uint16_t value_index,
        applicant_sm::Def::Event applicant_event,
        registrar_sm::Def::Event registrar_event,
        TimePoint now);

    //
    // PDU encode
    //
    void build_and_send_pdu(TimePoint now, bool leave_all = false);
    /// The PDU itself: one message per attribute type, each type's applicants
    /// given tx! as its message is built, through send_pdu.
    void encode_and_send_pdu(TimePoint now, bool leave_all);

    /// Whether a transmit opportunity has a message to carry: an Applicant
    /// of any attribute type in one of the states Table 10-3 has send a
    /// message on tx! (VN, AN, AA, LA, VP, AP, LO: the ones that asked for the
    /// opportunity, note 6). What the quiet and the observer states may send
    /// is the bracketed [sJ] and [s], of which IEEE 802.1Q 10.7.6.3 and
    /// 10.7.6.5 say "transmitting the value is not necessary for correct
    /// protocol operation". An opportunity where nobody owes anything sends
    /// no PDU; one where somebody does carries the optional values too.
    /// Every received PDU is followed by an opportunity (finish_receive), so
    /// without this a participant sent a PDU for every PDU it heard.
    [[nodiscard]] auto transmit_owed() const noexcept -> bool;

    /// The Applicant state of every record as a transmit pass found it, and
    /// the LeaveAlls it owed: what a message skipped for space is rolled back
    /// to (transmit_attribute_type, transmit_pass_shedding_optional).
    struct ApplicantSnapshot
    {
        statusbar::sg14::inplace_vector<applicant_sm::Machine, Limits::max_talker_advertise> talker_adv;
        statusbar::sg14::inplace_vector<applicant_sm::Machine, Limits::max_talker_failed> talker_failed;
        statusbar::sg14::inplace_vector<applicant_sm::Machine, Limits::max_listeners> listeners;
        statusbar::sg14::inplace_vector<applicant_sm::Machine, Limits::max_domains> domains;
        uint8_t leaveall_owed{0};
    };
    struct PassResult
    {
        bool any_message;
        bool skipped;  ///< a message did not fit (pdu_message_skip_count moved)
    };
    [[nodiscard]] auto snapshot_applicants() const -> ApplicantSnapshot;
    void restore_applicants(ApplicantSnapshot const& before);
    [[nodiscard]] auto transmit_pass_shedding_optional(ApplicantSnapshot const& before, TimePoint now) -> bool;
    [[nodiscard]] auto transmit_pass(ApplicantSnapshot const& before, TimePoint now, bool shed_optional) -> PassResult;
    [[nodiscard]] auto begin_pdu() -> bool;
    template <class Table, class Saved>
    [[nodiscard]] auto transmit_attribute_type(
        Table& records, Saved const& before, AttributeType type, uint8_t attr_length, TimePoint now, bool shed_optional) -> bool;
    template <class Table, class Saved>
    [[nodiscard]] auto append_or_roll_back(
        Table& records, Saved const& before, AttributeType type, uint8_t attr_length, bool carry_la) -> bool;
    void finish_pdu(bool any_message);

    template <typename RecordVec>
    auto append_attribute_message(
        MutableBuffer& out, RecordVec& records, AttributeType attr_type, uint8_t attr_length, bool include_leave_all) -> bool;

    //
    // Lookup helpers (mutable). Return nullptr if the attribute does
    // not exist AND the table is at its configured max capacity.
    // Callers that are servicing a local declare_* request should
    // translate nullptr into tsn::TsnError::attribute_table_full; callers
    // servicing a peer-observed attribute should silently drop.
    //
    auto find_or_create_talker_advertise(tsn::StreamId const& id) -> AttributeRecord<TalkerAdvertiseFirstValue>*;
    /// The same for a Talker Advertise registered from the peer: nullptr
    /// also when a new record would take one of those kept for the port's
    /// own declarations (set_own_talker_advertise_records) or for a stream
    /// this port listens to (set_followed_talker_records) and @p id is none.
    auto find_or_create_registered_talker_advertise(tsn::StreamId const& id) -> AttributeRecord<TalkerAdvertiseFirstValue>*;
    /// How many records the Talker Advertise table may hold once a record
    /// new to it is the peer's, for stream @p id: all of them, less those
    /// kept for the port's own declarations that have no record yet, and
    /// less those kept for followed streams unless @p id is one.
    [[nodiscard]] auto talker_advertise_records_for_peer(tsn::StreamId const& id) const noexcept -> size_t;
    /// How many records of @p table are kept for followed streams that have
    /// none in it, when stream @p id asks for one: none of them when it is
    /// followed itself. @p stream_of reads the StreamID of a record.
    template <class Table, class StreamOf>
    [[nodiscard]] auto records_kept_from(tsn::StreamId const& id, Table const& table, StreamOf stream_of) const noexcept -> size_t;
    /// A Talker Failed registered from the peer: nullptr also when a new
    /// record would take one kept for a stream this port listens to.
    auto find_or_create_registered_talker_failed(tsn::StreamId const& id) -> AttributeRecord<TalkerFailedFirstValue>*;
    auto find_or_create_talker_failed(tsn::StreamId const& id) -> AttributeRecord<TalkerFailedFirstValue>*;
    auto find_or_create_listener(tsn::StreamId const& id) -> ListenerRecord*;
    auto find_or_create_domain(uint8_t sr_class_id) -> AttributeRecord<DomainFirstValue>*;

    /// Generic linear-search-or-append over a capacity-bounded attribute table.
    /// Returns the existing record whose key (via @p key_of) matches @p key, else a
    /// freshly appended one with @p key_set applied, else nullptr if the table is full.
    /// Backs the four find_or_create_* wrappers (they differ only by container/limit/key).
    template <class Container, class Key, class KeyOf, class KeySet>
    auto find_or_create(Container& table, size_t cap, Key const& key, KeyOf key_of, KeySet key_set) ->
        typename Container::value_type*
    {
        for (auto& rec : table) {
            if (key_of(rec) == key) {
                return &rec;
            }
        }
        if (table.size() >= cap) {
            return nullptr;
        }
        typename Container::value_type rec{};
        key_set(rec, key);
        table.push_back(rec);
        return &table.back();
    }

    /// The applicant event for a local declaration: New! when the port is not
    /// making this declaration (its Applicant is idle in Start or Vo: never
    /// declared, or withdrawn with its Leave sent), Join! when the declaration
    /// stands or its Leave has not gone out yet. IEEE 802.1Q Table 10-3 starts
    /// a new declaration in VN, which sends New.
    template <class Record>
    [[nodiscard]] static auto first_declare_event(Record const& rec) noexcept -> applicant_sm::Def::Event
    {
        bool const idle = rec.applicant_sm.current_state() == applicant_sm::Def::State::Start ||
            rec.applicant_sm.current_state() == applicant_sm::Def::State::Vo;
        return idle ? applicant_sm::Def::Event::New : applicant_sm::Def::Event::Join;
    }

    /// Marks the record as one this port declares and answers the applicant
    /// event that goes with it. Every declare_* handler takes its event from
    /// here.
    template <class Record>
    [[nodiscard]] static auto mark_declared(Record& rec) noexcept -> applicant_sm::Def::Event
    {
        rec.operation = Operation::Declare;
        return first_declare_event(rec);
    }

    //
    // Reclaim sweep — remove fully-decayed attributes.
    //
    void reclaim();

    //
    // Observer notification helpers
    //

    /// Fan out to every subscribed observer's @p member callback (when set), passing
    /// @p args. Replaces seven byte-identical "for slot: if set, call" loops.
    template <class Member, class... Args>
    void notify_all(Member Observer::* member, Args const&... args)
    {
        for (auto const& slot : observers_) {
            if (slot.id != 0 && (slot.obs.*member)) {
                (slot.obs.*member)(args...);
            }
        }
    }

    void notify_talker_advertise(TalkerAdvertiseFirstValue const& fv, Operation op);
    void notify_talker_failed(TalkerFailedFirstValue const& fv, Operation op);
    void notify_talker_leave(tsn::StreamId const& id);
    /// A received event ended a Talker registration of @p id (an instant leave). The observers hear of it
    /// when the whole MSRPDU has been read (tell_deferred_talker_leaves), not here: a station that turns its
    /// Talker Advertise into a Talker Failed sends the Lv of the one and the New of the other in one
    /// MSRPDU, the Advertise's Message first, and between the two the stream is not declared by anyone's
    /// account but the order of the Messages.
    void defer_talker_leave(tsn::StreamId const& id);
    /// The observers are told of each deferred leave whose stream neither Talker type has registered now.
    /// IEEE 802.1Q 35.2.6: a declaration of the other type replaces a registration, and the application
    /// is not told of a Leave.
    void tell_deferred_talker_leaves();
    /// Whether a peer's Talker Advertise or Talker Failed for @p id is registered.
    [[nodiscard]] auto talker_registered(tsn::StreamId const& id) const -> bool;
    /// An Lv (@p event) of a peer Talker attribute @p fv on another destination or VLAN than @p rec's registered
    /// one: it leaves an attribute not registered, so @p rec stays. A join adopts its value (a talker that moved).
    template <class Record>
    [[nodiscard]] static auto leaves_another_talker_attribute(
        Record const& rec, TalkerAdvertiseFirstValue const& fv, registrar_sm::Def::Event const event) noexcept -> bool
    {
        return leaving(event) && rec.operation == Operation::Register && rec.registrar_is_registered() &&
            !same_stream(rec.first_value, fv);
    }
    template <class Record>
    [[nodiscard]] static auto leaves_another_talker_attribute(
        Record const& rec, TalkerFailedFirstValue const& fv, registrar_sm::Def::Event const event) noexcept -> bool
    {
        return leaving(event) && rec.operation == Operation::Register && rec.registrar_is_registered() &&
            !same_stream(rec.first_value.advertise, fv.advertise);
    }
    /// Any other attribute (a Domain): never.
    template <class Record, class FirstValue>
    [[nodiscard]] static auto leaves_another_talker_attribute(
        Record const& /*rec*/, FirstValue const& /*fv*/, registrar_sm::Def::Event /*event*/) noexcept -> bool
    {
        return false;
    }
    [[nodiscard]] static auto leaving(registrar_sm::Def::Event const event) noexcept -> bool
    {
        return event == registrar_sm::Def::Event::RLeave;  // instant leave is the same event (set_instant_leave)
    }
    [[nodiscard]] static auto same_stream(TalkerAdvertiseFirstValue const& a, TalkerAdvertiseFirstValue const& b) noexcept -> bool
    {
        return a.destination_address == b.destination_address && a.vlan_identifier.get() == b.vlan_identifier.get();
    }
    void notify_listener(tsn::StreamId const& id, ListenerDeclaration decl, Operation op);
    void notify_listener_leave(tsn::StreamId const& id);
    void notify_domain(DomainFirstValue const& fv, Operation op);
    void notify_domain_leave(DomainFirstValue const& fv);

    //
    // Interesting Stream ID predicate.
    // Returns true if (pruning is disabled) OR (stream_id is in the
    // interesting set). Applied only to talker-type attributes
    // learned from peer PDUs.
    //
    [[nodiscard]] auto is_interesting(tsn::StreamId const& id) const noexcept -> bool;

    std::optional<logging::Logger> logger_{};
};

// ============================================================
// Implementation in msrp_participant.cpp
// ============================================================
// All out-of-line definitions for MsrpParticipantT<Limits> live in
// msrp_participant.cpp, which also contains the detail_msrp helper
// namespace and the explicit instantiation:
//
//   template class MsrpParticipantT<DefaultMsrpLimits>;
//
// If you introduce a new Limits type, add a matching explicit
// instantiation line in that .cpp.

/// Back-compat alias — default capacity.
using MsrpParticipant = MsrpParticipantT<>;
/// A participant sized for stream discovery by destination.
using DiscoveryMsrpParticipant = MsrpParticipantT<DiscoveryMsrpLimits>;

}  // namespace statusbar::srp::msrp
