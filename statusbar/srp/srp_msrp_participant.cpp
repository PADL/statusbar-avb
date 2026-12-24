// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

//
// MsrpParticipant — out-of-line template definitions.
//
// Contains the implementation of every MsrpParticipantT<Limits> method
// along with the detail_msrp helper namespace. Explicit instantiation
// of MsrpParticipantT<DefaultMsrpLimits> (the only Limits type used in
// this tree) lives at the bottom; add another template class line here
// if you ever need a second variant.
//

#include "statusbar/srp/srp_msrp_participant.hpp"

#include "statusbar/srp/srp_mrp_pdu_writer.hpp"
#include "statusbar/status/throw_or_abort.hpp"

#include <algorithm>
#include <cstdio>  // stderr (diagnostic [srp-mrp] logging)
#include <optional>
#include <print>
#include <string_view>
#include <utility>

namespace statusbar::srp::msrp {

// ============================================================
// Implementation — out-of-line template method definitions
// ============================================================

namespace detail_msrp {

/// A Registrar state for a log line.
inline auto registrar_state_name(registrar_sm::Def::State s) noexcept -> char const*
{
    switch (s) {
        case registrar_sm::Def::State::In:
            return "In";
        case registrar_sm::Def::State::Lv:
            return "Lv";
        case registrar_sm::Def::State::Mt:
            return "Mt";
        case registrar_sm::Def::State::Start:
            return "Start";
        default:
            return "?";
    }
}

using mrp::AttributeEvent;

/// Translate an internal Applicant sndmsg (New/Join/In/Leave) into the
/// wire-level AttributeEvent. The Join->JoinIn/JoinMt and In->In/Mt
/// decision requires knowing the paired Registrar state — see
/// msrp.c:2002-2036.
constexpr auto translate_sndmsg(applicant_sm::SendMessage msg, bool registrar_is_in) noexcept -> AttributeEvent
{
    using applicant_sm::SendMessage;
    switch (msg) {
        case SendMessage::New:
            return AttributeEvent::New;
        case SendMessage::Join:
            return registrar_is_in ? AttributeEvent::JoinIn : AttributeEvent::JoinMt;
        case SendMessage::In:
            return registrar_is_in ? AttributeEvent::In : AttributeEvent::Mt;
        case SendMessage::Leave:
            return AttributeEvent::Lv;
        case SendMessage::None:
        default:
            return AttributeEvent::Mt;  // unreachable in practice; harmless default
    }
}

/// Translate a wire AttributeEvent into the Applicant/Registrar input
/// events that should be dispatched for this receive.
struct RxEvents
{
    applicant_sm::Def::Event applicant;
    registrar_sm::Def::Event registrar;
};

constexpr auto rx_events_for(AttributeEvent event) noexcept -> RxEvents
{
    switch (event) {
        case AttributeEvent::New:
            return {.applicant = applicant_sm::Def::Event::RNew, .registrar = registrar_sm::Def::Event::RNew};
        case AttributeEvent::JoinIn:
            return {.applicant = applicant_sm::Def::Event::RJoinIn, .registrar = registrar_sm::Def::Event::RJoinIn};
        case AttributeEvent::In:
            // Registrar ignores rIn! per Clause 10.7.8 Table 10-4
            return {.applicant = applicant_sm::Def::Event::RIn, .registrar = registrar_sm::Def::Event::Count};
        case AttributeEvent::JoinMt:
            return {.applicant = applicant_sm::Def::Event::RJoinMt, .registrar = registrar_sm::Def::Event::RJoinMt};
        case AttributeEvent::Mt:
            // Registrar ignores rMt! per Clause 10.7.8 Table 10-4
            return {.applicant = applicant_sm::Def::Event::RMt, .registrar = registrar_sm::Def::Event::Count};
        case AttributeEvent::Lv:
            return {.applicant = applicant_sm::Def::Event::RLeave, .registrar = registrar_sm::Def::Event::RLeave};
        default:
            return {.applicant = applicant_sm::Def::Event::Count, .registrar = registrar_sm::Def::Event::Count};
    }
}

/// Generic erase-remove for containers without std::erase_if support
/// (e.g. statusbar::sg14::inplace_vector).
template <typename Container, typename Pred>
void erase_if(Container& c, Pred pred)
{
    c.erase(std::remove_if(c.begin(), c.end(), pred), c.end());
}

/// The Talker Failed a Talker Advertise becomes when the latency it reports
/// has grown (IEEE 802.1Q 35.2.2.8.6): @p fv with Failure Code 7. An end
/// station names no bridge in the failure.
[[nodiscard]] inline auto latency_failure_of(TalkerAdvertiseFirstValue const& fv) noexcept -> TalkerFailedFirstValue
{
    TalkerFailedFirstValue failed{};
    failed.advertise = fv;
    failed.failure_code = static_cast<uint8_t>(FailureCode::ReportedLatencyHasChanged);
    return failed;
}

}  // namespace detail_msrp

// Convenience using-declarations so method bodies can refer to the
// mrp helpers and detail_msrp helpers unqualified, matching the
// pre-templatization code.
using detail_msrp::erase_if;
using detail_msrp::rx_events_for;
using detail_msrp::translate_sndmsg;
using mrp::AttributeEvent;

// ============================================================
// Construction / lifecycle
// ============================================================

template <class Limits>
MsrpParticipantT<Limits>::MsrpParticipantT(MsrpConfig const& config, uint64_t rng_seed)
    : config_{config}
    , port_{rng_seed, config.timers}
{
    if (auto const valid = config_.validate(); !valid) {
        statusbar::throw_or_abort(valid.error());
    }
    // Reserve all dynamic containers up front — no further allocations
    // occur during protocol processing. statusbar::sg14::inplace_vector::reserve()
    // is a static no-op that throws std::bad_alloc if the runtime size
    // exceeds the template capacity, so these calls serve as a runtime
    // capacity check against the MsrpCapacityLimits values.
    // NOLINTBEGIN(readability-static-accessed-through-instance)
    talker_adv_.reserve(config_.max_talker_advertise);
    talker_failed_.reserve(config_.max_talker_failed);
    listeners_.reserve(config_.max_listeners);
    domains_.reserve(config_.max_domains);
    // NOLINTEND(readability-static-accessed-through-instance)
    observers_.resize(config_.max_observers);                             // all slots initially free (id == 0)
    interesting_stream_ids_.reserve(config_.max_interesting_stream_ids);  // NOLINT(readability-static-accessed-through-instance)
}

template <class Limits>
void MsrpParticipantT<Limits>::set_send_pdu(SendPduFn fn)
{
    send_pdu_ = std::move(fn);
}

template <class Limits>
void MsrpParticipantT<Limits>::start(TimePoint now)
{
    port_.start(now);
    port_.disable_periodic(now);  // MSRP has no Periodic Transmission (IEEE 802.1Q-2022 5.18.3 c)
    rearm_leave_timer();          // stop() dropped the slot; Registrars may still be in Lv
}

template <class Limits>
void MsrpParticipantT<Limits>::stop() noexcept
{
    port_.stop();
    leaveall_owed_ = 0;
}

// ============================================================
// Observer subscription (slot-based, fixed capacity)
// ============================================================

template <class Limits>
auto MsrpParticipantT<Limits>::subscribe(Observer obs) -> SubscriptionId
{
    for (auto& slot : observers_) {
        if (slot.id == 0) {
            auto const id = next_subscription_id_++;
            // Guard against id==0 wraparound (never hand out the sentinel).
            if (next_subscription_id_ == 0) {
                next_subscription_id_ = 1;
            }
            slot.id = id;
            slot.obs = std::move(obs);
            return id;
        }
    }
    // Observer table full. Return 0 — the caller should check.
    return 0;
}

template <class Limits>
void MsrpParticipantT<Limits>::unsubscribe(SubscriptionId id)
{
    if (id == 0) {
        return;
    }
    for (auto& slot : observers_) {
        if (slot.id == id) {
            slot.id = 0;
            slot.obs = Observer{};
            return;
        }
    }
}

// ============================================================
// Streams this port listens to (sorted vector, binary searched)
// ============================================================

template <class Limits>
auto MsrpParticipantT<Limits>::follow_talker(tsn::StreamId const& id) -> Status
{
    if (follows_talker(id)) {
        return success();
    }
    if (followed_talkers_.size() == followed_talkers_.capacity()) {
        return failure(make_error_code(tsn::TsnError::attribute_table_full));
    }
    auto const key = id.to_uint64();
    followed_talkers_.insert(std::ranges::lower_bound(followed_talkers_, key), key);
    return success();
}

template <class Limits>
void MsrpParticipantT<Limits>::unfollow_talker(tsn::StreamId const& id)
{
    if (follows_talker(id)) {
        followed_talkers_.erase(std::ranges::lower_bound(followed_talkers_, id.to_uint64()));
    }
}

template <class Limits>
auto MsrpParticipantT<Limits>::follows_talker(tsn::StreamId const& id) const noexcept -> bool
{
    return std::ranges::binary_search(followed_talkers_, id.to_uint64());
}

// ============================================================
// Interesting Stream ID pruning (sorted vector, binary searched)
// ============================================================

template <class Limits>
auto MsrpParticipantT<Limits>::add_interesting_stream_id(tsn::StreamId const& id) -> Status
{
    auto const key = id.to_uint64();
    auto* const it = std::lower_bound(interesting_stream_ids_.begin(), interesting_stream_ids_.end(), key);
    if ((it != interesting_stream_ids_.end()) && (*it == key)) {
        return success();  // already present
    }
    if (interesting_stream_ids_.size() >= config_.max_interesting_stream_ids) {
        return failure(make_error_code(tsn::TsnError::interesting_table_full));
    }
    interesting_stream_ids_.insert(it, key);
    return success();
}

template <class Limits>
void MsrpParticipantT<Limits>::remove_interesting_stream_id(tsn::StreamId const& id)
{
    auto const key = id.to_uint64();
    auto* const it = std::lower_bound(interesting_stream_ids_.begin(), interesting_stream_ids_.end(), key);
    if ((it != interesting_stream_ids_.end()) && (*it == key)) {
        interesting_stream_ids_.erase(it);
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::clear_interesting_stream_ids() noexcept
{
    interesting_stream_ids_.clear();
}

template <class Limits>
auto MsrpParticipantT<Limits>::is_interesting(tsn::StreamId const& id) const noexcept -> bool
{
    if (!pruning_enabled_) {
        return true;
    }
    auto const key = id.to_uint64();
    return std::binary_search(interesting_stream_ids_.begin(), interesting_stream_ids_.end(), key);
}

// ============================================================
// Query API
// ============================================================

template <class Limits>
auto MsrpParticipantT<Limits>::find_talker_advertise(tsn::StreamId const& id) const noexcept -> TalkerAdvertiseFirstValue const*
{
    for (auto const& rec : talker_adv_) {
        if (rec.first_value.stream_id == id) {
            return &rec.first_value;
        }
    }
    return nullptr;
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_talker_failed(tsn::StreamId const& id) const noexcept -> TalkerFailedFirstValue const*
{
    for (auto const& rec : talker_failed_) {
        if (rec.first_value.advertise.stream_id == id) {
            return &rec.first_value;
        }
    }
    return nullptr;
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_registered_talker_advertise(tsn::StreamId const& id) const noexcept
    -> TalkerAdvertiseFirstValue const*
{
    for (auto const& rec : talker_adv_) {
        if ((rec.first_value.stream_id == id) && rec.registrar_is_registered()) {
            return &rec.first_value;
        }
    }
    return nullptr;
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_registered_talker_failed(tsn::StreamId const& id) const noexcept
    -> TalkerFailedFirstValue const*
{
    for (auto const& rec : talker_failed_) {
        if ((rec.first_value.advertise.stream_id == id) && rec.registrar_is_registered()) {
            return &rec.first_value;
        }
    }
    return nullptr;
}

template <class Limits>
auto MsrpParticipantT<Limits>::talker_registered_in(tsn::StreamId const& id) const noexcept -> bool
{
    auto const advertise = std::ranges::any_of(
        talker_adv_, [&id](auto const& rec) { return rec.first_value.stream_id == id && rec.registrar_is_in(); });
    return advertise || std::ranges::any_of(talker_failed_, [&id](auto const& rec) {
               return rec.first_value.advertise.stream_id == id && rec.registrar_is_in();
           });
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_registered_talker_advertise(Eui48 const& destination, uint16_t const vid) const noexcept
    -> TalkerAdvertiseFirstValue const*
{
    for (auto const& rec : talker_adv_) {
        auto const& fv = rec.first_value;
        if (fv.destination_address == destination && fv.vlan_identifier.get() == vid && rec.registrar_is_registered()) {
            return &fv;
        }
    }
    return nullptr;
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_registered_talker_failed(Eui48 const& destination, uint16_t const vid) const noexcept
    -> TalkerFailedFirstValue const*
{
    for (auto const& rec : talker_failed_) {
        auto const& fv = rec.first_value.advertise;
        if (fv.destination_address == destination && fv.vlan_identifier.get() == vid && rec.registrar_is_registered()) {
            return &rec.first_value;
        }
    }
    return nullptr;
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_listener(tsn::StreamId const& id) const noexcept -> ListenerRecord const*
{
    for (auto const& rec : listeners_) {
        if (rec.first_value.stream_id == id) {
            return &rec;
        }
    }
    return nullptr;
}

template <class Limits>
auto MsrpParticipantT<Limits>::listener_permits_transmit(tsn::StreamId const& stream_id) const noexcept -> bool
{
    auto const* rec = find_listener(stream_id);
    if (rec == nullptr) {
        return false;  // no listener declaration received yet
    }
    // Only peer-observed listener declarations authorize transmit;
    // a locally-declared listener doesn't prove anyone downstream
    // actually wants the stream.
    if (rec->operation != Operation::Register) {
        return false;
    }
    // Must be registered: Registrar In OR Lv (Leaving). Lv is the transient
    // window of a routine periodic LeaveAll refresh (In -> Lv -> In); the
    // attribute is still registered until the LeaveTimer expires to Mt. Gating
    // on In-only made the talker flap off on every ~10-15 s LeaveAll. See
    // ListenerRecord::registrar_is_registered (IEEE 802.1Q 10.7.7).
    if (!rec->registrar_is_registered()) {
        return false;
    }
    return (rec->substate == ListenerDeclaration::Ready) || (rec->substate == ListenerDeclaration::ReadyFailed);
}

template <class Limits>
auto MsrpParticipantT<Limits>::listener_registered(tsn::StreamId const& stream_id) const noexcept -> bool
{
    // A record this port declares (its own Listener) is no peer's request.
    auto const* rec = find_listener(stream_id);
    return (rec != nullptr) && (rec->operation == Operation::Register) && rec->registrar_is_registered();
}

template <class Limits>
auto MsrpParticipantT<Limits>::listener_permit_debug(tsn::StreamId const& stream_id) const noexcept -> ListenerPermitDebug
{  // NOLINT(statusbar-block-statements) a long block that waits for a split
    ListenerPermitDebug d;
    auto const* rec = find_listener(stream_id);
    if (rec == nullptr) {
        return d;  // has_record=false, permits=false
    }
    d.has_record = true;
    d.operation = rec->operation;
    d.registrar_in = rec->registrar_is_registered();  // gate criterion: In or Lv
    d.substate = rec->substate;
    d.permits = (rec->operation == Operation::Register) && d.registrar_in &&
        ((rec->substate == ListenerDeclaration::Ready) || (rec->substate == ListenerDeclaration::ReadyFailed));
    return d;
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_domain(uint8_t sr_class_id) const noexcept -> DomainFirstValue const*
{
    for (auto const& rec : domains_) {
        if (rec.first_value.sr_class_id.get() == sr_class_id) {
            return &rec.first_value;
        }
    }
    return nullptr;
}

// ============================================================
// Find-or-create helpers
// ============================================================

template <class Limits>
auto MsrpParticipantT<Limits>::find_or_create_talker_advertise(tsn::StreamId const& id)
    -> AttributeRecord<TalkerAdvertiseFirstValue>*
{
    return find_or_create(
        talker_adv_,
        config_.max_talker_advertise,
        id,
        [](auto const& r) { return r.first_value.stream_id; },
        [](auto& r, auto const& k) { r.first_value.stream_id = k; });
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_or_create_registered_talker_advertise(tsn::StreamId const& id)
    -> AttributeRecord<TalkerAdvertiseFirstValue>*
{
    return find_or_create(
        talker_adv_,
        talker_advertise_records_for_peer(id),
        id,
        [](auto const& r) { return r.first_value.stream_id; },
        [](auto& r, auto const& k) { r.first_value.stream_id = k; });
}

/// A record is the port's own while the port declares its value, or holds
/// the StreamID for a value that waits or has left (35.2.2.8).
template <class Limits>
auto MsrpParticipantT<Limits>::talker_advertise_records_for_peer(tsn::StreamId const& id) const noexcept -> size_t
{
    auto const own = [](auto const& rec) {
        return is_actively_declared(rec) || rec.pending_first_value.has_value() || rec.pending_not_before.has_value();
    };
    auto const present = static_cast<size_t>(std::count_if(talker_adv_.begin(), talker_adv_.end(), own));
    size_t const kept = own_talker_advertise_records_ - std::min(own_talker_advertise_records_, present) +
        records_kept_from(id, talker_adv_, [](auto const& rec) { return rec.first_value.stream_id; });
    return config_.max_talker_advertise - std::min(config_.max_talker_advertise, kept);
}

template <class Limits>
template <class Table, class StreamOf>
auto MsrpParticipantT<Limits>::records_kept_from(tsn::StreamId const& id, Table const& table, StreamOf stream_of) const noexcept
    -> size_t
{
    size_t const kept = std::max(followed_talker_records_, followed_talkers_.size());
    if ((kept == 0) || follows_talker(id)) {
        return 0;
    }
    auto const followed = [this, stream_of](auto const& rec) { return follows_talker(stream_of(rec)); };
    return kept - std::min(kept, static_cast<size_t>(std::count_if(table.begin(), table.end(), followed)));
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_or_create_registered_talker_failed(tsn::StreamId const& id)
    -> AttributeRecord<TalkerFailedFirstValue>*
{
    auto const stream_of = [](auto const& rec) { return rec.first_value.advertise.stream_id; };
    size_t const kept = records_kept_from(id, talker_failed_, stream_of);
    return find_or_create(
        talker_failed_,
        config_.max_talker_failed - std::min(config_.max_talker_failed, kept),
        id,
        stream_of,
        [](auto& r, auto const& k) { r.first_value.advertise.stream_id = k; });
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_or_create_talker_failed(tsn::StreamId const& id) -> AttributeRecord<TalkerFailedFirstValue>*
{
    return find_or_create(
        talker_failed_,
        config_.max_talker_failed,
        id,
        [](auto const& r) { return r.first_value.advertise.stream_id; },
        [](auto& r, auto const& k) { r.first_value.advertise.stream_id = k; });
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_or_create_listener(tsn::StreamId const& id) -> ListenerRecord*
{
    return find_or_create(
        listeners_,
        config_.max_listeners,
        id,
        [](auto const& r) { return r.first_value.stream_id; },
        [](auto& r, auto const& k) { r.first_value.stream_id = k; });
}

template <class Limits>
auto MsrpParticipantT<Limits>::find_or_create_domain(uint8_t sr_class_id) -> AttributeRecord<DomainFirstValue>*
{
    return find_or_create(
        domains_,
        config_.max_domains,
        sr_class_id,
        [](auto const& r) { return r.first_value.sr_class_id.get(); },
        [](auto& r, auto const& k) { r.first_value.sr_class_id = k; });
}

// ============================================================
// Local declaration API
// ============================================================

template <class Limits>
auto MsrpParticipantT<Limits>::declare_talker_advertise(TalkerAdvertiseFirstValue const& fv, TimePoint now) -> Status
{
    auto* rec_ptr = find_or_create_talker_advertise(fv.stream_id);
    if (rec_ptr == nullptr) {
        return failure(make_error_code(tsn::TsnError::attribute_table_full));
    }
    auto& rec = *rec_ptr;
    if (waits_out_the_old_value(rec, fv, now)) {
        rec.pending_first_value = fv;  // the old value has left: the newest one waits out the same two LeaveAll periods
        if (latency_still_greater(rec, fv)) {
            declare_latency_failure(fv, now);  // withdrawn during the wait and handed over again: failed as before
        }
    } else if (is_actively_declared(rec) && changes_the_attribute(rec.first_value, fv)) {
        change_declared_value(rec, fv, now);
    } else if (is_actively_declared(rec) && (fv.accumulated_latency.get() > rec.first_value.accumulated_latency.get())) {
        fail_talker_latency(rec, fv, now);
    } else {
        end_talker_wait(rec, now);  // the value that left is back, or its wait is over
        adopt_value(rec, fv, now);
    }
    port_.timers().start_join(now);
    return success();
}

template <class Limits>
void MsrpParticipantT<Limits>::end_talker_wait(AttributeRecord<TalkerAdvertiseFirstValue>& rec, TimePoint now)
{
    rec.pending_not_before.reset();
    if (std::exchange(rec.latency_wait, false)) {
        leave_latency_failure(rec.first_value.stream_id, now);
    }
}

template <class Limits>
auto MsrpParticipantT<Limits>::latency_still_greater(
    AttributeRecord<TalkerAdvertiseFirstValue> const& rec, TalkerAdvertiseFirstValue const& fv) noexcept -> bool
{
    return rec.latency_wait && (fv.accumulated_latency.get() > rec.first_value.accumulated_latency.get());
}

/// IEEE 802.1Q 35.2.2.8: "there must be at least two LeaveAllTime ... time
/// periods between when the Talker removes the existing Stream registration
/// and declares the new". The wait is running (pending_not_before) and
/// @p fv is another attribute than the one that left: it waits, taking the
/// place of any value already waiting. The value that left may come back at
/// any time, a waiting change or not: it is the same registration. A greater
/// latency than that of a value that left because its latency grew is
/// another attribute too (35.2.2.8.6).
template <class Limits>
auto MsrpParticipantT<Limits>::waits_out_the_old_value(
    AttributeRecord<TalkerAdvertiseFirstValue> const& rec, TalkerAdvertiseFirstValue const& fv, TimePoint now) noexcept -> bool
{
    bool const another = changes_the_attribute(rec.first_value, fv) || latency_still_greater(rec, fv);
    if ((!rec.pending_not_before.has_value()) || (!another)) {
        return false;
    }
    return rec.pending_first_value.has_value() || (now < *rec.pending_not_before);
}

template <class Limits>
auto MsrpParticipantT<Limits>::talker_value_hold() const noexcept -> std::chrono::milliseconds
{
    return 2 * port_.timers().config().leave_all_time_max;
}

/// The wait is counted from the Lv on the wire, which follows the withdrawal
/// within a JoinTime: that JoinTime is added, so that no less than the hold
/// lies between the Lv and the New of another value, whenever the Lv went.
/// The hold is two of the longest LeaveAll periods (30 s by Table 10-7) where
/// the standard asks for two LeaveAllTime; Milan v1.3 Table 5.3 has a talker
/// that lost its address wait "2 LeaveAll periods", and a test of that
/// measures 30 s from the Lv it saw. A record with nothing of ours on the
/// wire (a change whose old value has already left, or nothing declared at
/// all) keeps the wait it has.
template <class Limits>
void MsrpParticipantT<Limits>::hold_other_values_after_withdrawal(
    AttributeRecord<TalkerAdvertiseFirstValue>& rec, TimePoint now) const noexcept
{
    if (is_actively_declared(rec)) {
        rec.pending_not_before = now + talker_value_hold() + port_.timers().config().join_time;
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::forget_finished_holds(TimePoint now) noexcept
{
    for (auto& rec : talker_adv_) {
        if (rec.pending_not_before.has_value() && (!rec.pending_first_value.has_value()) && (now >= *rec.pending_not_before)) {
            rec.pending_not_before.reset();
        }
    }
}

/// IEEE 802.1Q 35.2.2.8.6: the latency a Talker Advertise reports "is not
/// intended to increase during the life of the reservation. If some event
/// occurs that would increase the latency beyond the original guarantee, MSRP
/// will change the Talker Advertise to a Talker Failed and report Failure
/// Code=7". The Advertise leaves and a Talker Failed carrying the new latency
/// is declared in its place; an end station names no bridge in the failure.
///
/// The reservation the bridges made is for the latency that left, and a
/// greater one is another registration under the StreamID: the Advertise
/// with the new latency waits two LeaveAll periods from the Lv (35.2.2.8),
/// as any changed value does, and is then declared New. The Talker Failed
/// stands until then and leaves as the Advertise is declared, which 35.2.6
/// lets one do in the other's place.
///
/// An Advertise whose Join never reached the wire has no reservation to
/// fail: the new value is declared at once. With no Talker Failed record to
/// be had (the table also holds every Talker Failed registered from the
/// network) the Advertise leaves and waits all the same.
template <class Limits>
void MsrpParticipantT<Limits>::fail_talker_latency(
    AttributeRecord<TalkerAdvertiseFirstValue>& rec, TalkerAdvertiseFirstValue const& fv, TimePoint now)
{
    change_declared_value(rec, fv, now);
    if (!rec.pending_first_value.has_value()) {
        return;
    }
    rec.latency_wait = true;
    declare_latency_failure(fv, now);
}

template <class Limits>
void MsrpParticipantT<Limits>::declare_latency_failure(TalkerAdvertiseFirstValue const& fv, TimePoint now)
{
    auto* const failed = find_or_create_talker_failed(fv.stream_id);
    if ((failed != nullptr) && (!is_actively_declared(*failed))) {
        declare_new_value(*failed, detail_msrp::latency_failure_of(fv), now);
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::leave_latency_failure(tsn::StreamId const& stream_id, TimePoint now)
{
    for (auto& rec : talker_failed_) {
        if ((rec.first_value.advertise.stream_id == stream_id) && (rec.operation == Operation::Declare)) {
            mrp::dispatch_applicant(rec, applicant_sm::Def::Event::Leave, now);
        }
    }
}

template <class Limits>
auto MsrpParticipantT<Limits>::hold_talker_value_after_restart(TalkerAdvertiseFirstValue const& previous, TimePoint now) -> Status
{
    if (find_talker_advertise(previous.stream_id) != nullptr) {
        return success();
    }
    auto* const rec = find_or_create_talker_advertise(previous.stream_id);
    if (rec == nullptr) {
        return failure(make_error_code(tsn::TsnError::attribute_table_full));
    }
    rec->first_value = previous;
    rec->pending_not_before = now + talker_value_hold();
    return success();
}

template <class Limits>
auto MsrpParticipantT<Limits>::talker_hold_running(tsn::StreamId const& stream_id) const noexcept -> bool
{
    for (auto const& rec : talker_adv_) {
        if (rec.first_value.stream_id == stream_id) {
            return rec.pending_first_value.has_value() || rec.pending_not_before.has_value();
        }
    }
    return false;
}

template <class Limits>
auto MsrpParticipantT<Limits>::talker_change_pending(tsn::StreamId const& stream_id) const noexcept -> bool
{
    for (auto const& rec : talker_adv_) {
        if (rec.first_value.stream_id == stream_id) {
            return rec.pending_first_value.has_value();
        }
    }
    return false;
}

template <class Limits>
auto MsrpParticipantT<Limits>::talker_latency_failed(tsn::StreamId const& stream_id) const noexcept -> bool
{
    for (auto const& rec : talker_adv_) {
        if (rec.first_value.stream_id == stream_id) {
            return rec.latency_wait && rec.pending_first_value.has_value();
        }
    }
    return false;
}

/// Whether @p next is another attribute than @p current under the same
/// StreamID: anything but AccumulatedLatency differs. AccumulatedLatency is
/// the one field 35.2.2.8.6 lets a Talker update in place.
template <class Limits>
auto MsrpParticipantT<Limits>::changes_the_attribute(
    TalkerAdvertiseFirstValue const& current, TalkerAdvertiseFirstValue const& next) noexcept -> bool
{
    auto latency_moved = current;
    latency_moved.accumulated_latency = next.accumulated_latency;
    return !(latency_moved == next);
}

/// Whether the record's value is ours on the wire, or about to be: a
/// declaration the applicant is still asserting (Vn/An/Aa/Qa/Vp/Ap/Qp) or
/// has yet to leave (La). An observer or idle applicant has nothing of ours
/// out there for a changed value to collide with.
template <class Limits>
template <class FirstValue>
auto MsrpParticipantT<Limits>::is_actively_declared(AttributeRecord<FirstValue> const& rec) noexcept -> bool
{
    using S = applicant_sm::Def::State;
    auto const s = rec.applicant_sm.current_state();
    return (rec.operation == Operation::Declare) &&
        ((s == S::Vn) || (s == S::An) || (s == S::Aa) || (s == S::Qa) || (s == S::Vp) || (s == S::Ap) || (s == S::Qp) ||
         (s == S::La));
}

/// The record takes @p fv as a value never declared before: New!.
template <class Limits>
template <class FirstValue>
void MsrpParticipantT<Limits>::declare_new_value(AttributeRecord<FirstValue>& rec, FirstValue const& fv, TimePoint now)
{
    rec.first_value = fv;
    rec.operation = Operation::Declare;
    rec.pending_first_value.reset();
    mrp::dispatch_applicant(rec, applicant_sm::Def::Event::New, now);
}

/// A first declaration, a same-value re-declaration or (for a Talker
/// Advertise) an AccumulatedLatency update: the value goes into the record in
/// place and the applicant is told New! or Join! as mark_declared decides.
template <class Limits>
template <class FirstValue>
void MsrpParticipantT<Limits>::adopt_value(AttributeRecord<FirstValue>& rec, FirstValue const& fv, TimePoint now)
{
    rec.first_value = fv;
    rec.pending_first_value.reset();
    mrp::dispatch_applicant(rec, mark_declared(rec), now);
}

/// A changed value under a declared key (a Talker Advertise's StreamID, a
/// Domain's SRclassID): leave the old one first. When the applicant now owes
/// an Lv (La), the new value waits on the record until that Lv has been
/// encoded (complete_pending_changes); when it owed nothing (Vp/Ap/Qp went to
/// Vo/Ao/Qo: our Join was never sent, or a LeaveAll already cleared it), the
/// new value is declared at once.
template <class Limits>
template <class FirstValue>
void MsrpParticipantT<Limits>::change_declared_value(AttributeRecord<FirstValue>& rec, FirstValue const& fv, TimePoint now)
{
    mrp::dispatch_applicant(rec, applicant_sm::Def::Event::Leave, now);
    if (rec.applicant_sm.current_state() == applicant_sm::Def::State::La) {
        rec.pending_first_value = fv;
        return;
    }
    declare_new_value(rec, fv, now);
}

/// After a PDU has been built: a record whose Lv went out in it (La + tx! is
/// Vo; a message skipped for space put its Applicants back in La, see
/// transmit_attribute_type, and waits) takes its pending value and declares
/// it New, once @p hold has passed since that Lv. A LeaveAll of ours in
/// between (La + txLA! is Lo, with no Lv owed) completes the change the same
/// way. Returns whether any record did.
template <class Limits>
template <class Table, class Completed>
auto MsrpParticipantT<Limits>::complete_value_changes(
    Table& table, std::chrono::milliseconds const hold, TimePoint now, Completed const& completed) -> bool
{
    bool any = false;
    for (auto& rec : table) {
        if (!change_may_complete(rec, hold, now)) {
            continue;
        }
        completed(rec);
        declare_new_value(rec, *rec.pending_first_value, now);
        any = true;
    }
    return any;
}

/// Whether the record has a new value waiting whose old one has left the wire
/// at least @p hold ago. The wait starts at the first pass that finds the Lv
/// gone.
template <class Limits>
template <class Record>
auto MsrpParticipantT<Limits>::change_may_complete(Record& rec, std::chrono::milliseconds const hold, TimePoint now) -> bool
{
    bool const lv_still_owed = rec.applicant_ctx.tx_pending || (rec.applicant_sm.current_state() == applicant_sm::Def::State::La);
    if ((!rec.pending_first_value.has_value()) || lv_still_owed) {
        return false;
    }
    if (!rec.pending_not_before.has_value()) {
        rec.pending_not_before = now + hold;
    }
    return now >= *rec.pending_not_before;
}

/// The changes a PDU's going out has settled. A Domain's new value follows
/// its Lv at once. A Talker Advertise's waits two LeaveAll periods: IEEE
/// 802.1Q 35.2.2.8, "there must be at least two LeaveAllTime ... time periods
/// between when the Talker removes the existing Stream registration and
/// declares the new", which Milan v1.3 5.3.7.4 repeats for its talkers.
template <class Limits>
void MsrpParticipantT<Limits>::complete_pending_changes(TimePoint now)
{
    bool const talkers =
        complete_value_changes(talker_adv_, talker_value_hold(), now, [&](auto& rec) { end_talker_wait(rec, now); });
    bool const domains =
        complete_value_changes(domains_, std::chrono::milliseconds{0}, now, [](auto& rec) { rec.pending_not_before.reset(); });
    forget_finished_holds(now);
    if (talkers || domains) {
        port_.timers().start_join(now);
    }
}

template <class Limits>
auto MsrpParticipantT<Limits>::declare_talker_failed(TalkerFailedFirstValue const& fv, TimePoint now) -> Status
{
    auto* rec_ptr = find_or_create_talker_failed(fv.advertise.stream_id);
    if (rec_ptr == nullptr) {
        return failure(make_error_code(tsn::TsnError::attribute_table_full));
    }
    adopt_value(*rec_ptr, fv, now);
    port_.timers().start_join(now);
    return success();
}

template <class Limits>
void MsrpParticipantT<Limits>::withdraw_talker(tsn::StreamId const& stream_id, TimePoint now)
{
    bool found = false;
    for (auto& rec : talker_adv_) {
        if (rec.first_value.stream_id == stream_id) {
            rec.pending_first_value.reset();  // a withdrawal cancels a change in flight
            hold_other_values_after_withdrawal(rec, now);
            mrp::dispatch_applicant(rec, applicant_sm::Def::Event::Leave, now);
            found = true;
        }
    }
    for (auto& rec : talker_failed_) {
        if (rec.first_value.advertise.stream_id == stream_id) {
            mrp::dispatch_applicant(rec, applicant_sm::Def::Event::Leave, now);
            found = true;
        }
    }
    if (found) {
        port_.timers().start_join(now);
    }
}

template <class Limits>
auto MsrpParticipantT<Limits>::declare_listener(tsn::StreamId const& stream_id, ListenerDeclaration decl, TimePoint now) -> Status
{
    auto* rec_ptr = find_or_create_listener(stream_id);
    if (rec_ptr == nullptr) {
        return failure(make_error_code(tsn::TsnError::attribute_table_full));
    }
    declare_listener_type(*rec_ptr, decl, now);
    port_.timers().start_join(now);
    return success();
}

/// A Listener's Declaration Type is not part of its FirstValue (the StreamID
/// alone): it rides the FourPackedEvents of the one attribute. A change of
/// type under a StreamID this port already declares is a Join carrying the
/// new FourPackedEvent, as IEEE 802.1Q 35.2.6 describes it: the receiver
/// behaves as though the old registration left and the new one joined, which
/// "allows an Applicant to indicate a change in a stream reservation ...
/// without having to issue both a withdrawal of the old attribute, and a
/// declaration of the new". Only a declaration the port was not making is New.
/// A quiet Applicant (QA, QP) takes no transition on Join! (Table 10-3), and
/// MSRP has no periodic! of its own (5.18.3 c), so a changed type is given
/// one periodic!: the event that has a quiet Applicant send its Join again.
template <class Limits>
void MsrpParticipantT<Limits>::declare_listener_type(ListenerRecord& rec, ListenerDeclaration decl, TimePoint now)
{
    bool const changed = (rec.operation == Operation::Declare) && (rec.substate != decl);
    auto const event = mark_declared(rec);
    rec.substate = decl;
    rec.applicant_ctx.clear_outputs();
    rec.applicant_sm.handle_event(rec.applicant_ctx, event, now);
    if (changed) {
        rec.applicant_ctx.clear_outputs();
        rec.applicant_sm.handle_event(rec.applicant_ctx, applicant_sm::Def::Event::Periodic, now);
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::withdraw_listener(tsn::StreamId const& stream_id, TimePoint now)
{
    for (auto& rec : listeners_) {
        if (rec.first_value.stream_id == stream_id) {
            rec.applicant_ctx.clear_outputs();
            rec.applicant_sm.handle_event(rec.applicant_ctx, applicant_sm::Def::Event::Leave, now);
            port_.timers().start_join(now);
            return;
        }
    }
}

template <class Limits>
auto MsrpParticipantT<Limits>::declare_domain(DomainFirstValue const& fv, TimePoint now) -> Status
{
    auto* rec_ptr = find_or_create_domain(fv.sr_class_id.get());
    if (rec_ptr == nullptr) {
        return failure(make_error_code(tsn::TsnError::attribute_table_full));
    }
    // A Domain is identified by its SRclassID; another priority or VID under
    // the same id is another attribute (10.7), left before it is declared.
    auto& rec = *rec_ptr;
    if (is_actively_declared(rec) && (!(rec.first_value == fv))) {
        change_declared_value(rec, fv, now);
    } else {
        adopt_value(rec, fv, now);
    }
    port_.timers().start_join(now);
    return success();
}

template <class Limits>
auto MsrpParticipantT<Limits>::domain_change_pending(uint8_t const sr_class_id) const noexcept -> bool
{
    for (auto const& rec : domains_) {
        if (rec.first_value.sr_class_id.get() == sr_class_id) {
            return rec.pending_first_value.has_value();
        }
    }
    return false;
}

template <class Limits>
void MsrpParticipantT<Limits>::withdraw_domain(uint8_t sr_class_id, TimePoint now)
{
    for (auto& rec : domains_) {
        if (rec.first_value.sr_class_id.get() == sr_class_id) {
            rec.pending_first_value.reset();  // a withdrawal cancels a change in flight
            mrp::dispatch_applicant(rec, applicant_sm::Def::Event::Leave, now);
            port_.timers().start_join(now);
            return;
        }
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::forget_registered_domains()
{
    detail_msrp::erase_if(domains_, [](auto const& rec) { return rec.operation == Operation::Register; });
    for (auto& rec : domains_) {
        rec.registrar_sm.reset();  // BEGIN!: Mt once the next event runs the UCT chain
        rec.registrar_ctx.clear_outputs();
        rec.leave_deadline.reset();
    }
    rearm_leave_timer();
}

// ============================================================
// Event loop — tick / next_deadline
// ============================================================

template <class Limits>
auto MsrpParticipantT<Limits>::next_deadline() const noexcept -> TimePoint
{
    return std::min(port_.timers().next_deadline(), next_hold_end(holds_checked_at_));
}

/// The earliest end of a wait (pending_not_before) later than @p after, or
/// TimePoint::max(). MSRP has no periodic! to look at the waits on its own.
template <class Limits>
auto MsrpParticipantT<Limits>::next_hold_end(TimePoint after) const noexcept -> TimePoint
{
    TimePoint earliest = TimePoint::max();
    auto const fold = [&](auto const& table) {
        for (auto const& rec : table) {
            if (rec.pending_not_before.has_value() && (*rec.pending_not_before > after)) {
                earliest = std::min(earliest, *rec.pending_not_before);
            }
        }
    };
    fold(talker_adv_);
    fold(domains_);
    return earliest;
}

template <class Limits>
void MsrpParticipantT<Limits>::tick(TimePoint now)
{
    auto const expired = port_.timers().tick(now);
    if ((!expired.any()) && (next_hold_end(holds_checked_at_) > now)) {
        return;
    }
    run_expired_timers(expired, now);
    end_holds(now);
    reclaim();
    request_transmit_if_owed(now);
}

/// A wait that has ended lets its value be declared. One whose Lv is still
/// owed is not reported again: the transmit pass that sends the Lv takes it.
template <class Limits>
void MsrpParticipantT<Limits>::end_holds(TimePoint now)
{
    if (next_hold_end(holds_checked_at_) <= now) {
        holds_checked_at_ = now;
        complete_pending_changes(now);
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::run_expired_timers(mrp::TimerScheduler::Expired const& expired, TimePoint now)
{
    // LeaveAll first (triggers TxLA events on all attributes), then Leave
    // (Registrar expiry), then Join (actual transmit). No Periodic: MSRP has
    // no Periodic Transmission (IEEE 802.1Q-2022 5.4.4 f, 5.18.3 c), so its
    // timer is never armed (start).
    if (expired.leaveall) {
        on_leaveall_timer(now);
    }
    if (expired.leave) {
        on_leave_timer(now);
    }
    if (expired.join) {
        on_join_timer(now);
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::request_transmit_if_owed(TimePoint now)
{
    auto const owes = [](auto const& table) {
        return std::ranges::any_of(table, [](auto const& rec) {
            return (rec.operation == Operation::Declare) && applicant_sm::Def::wants_transmit(rec.applicant_sm.current_state());
        });
    };
    if (owes(talker_adv_) || owes(talker_failed_) || owes(listeners_) || owes(domains_)) {
        port_.timers().start_join(now);
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::on_join_timer(TimePoint now)
{
    build_and_send_pdu(now);
}

template <class Limits>
void MsrpParticipantT<Limits>::transmit_pending(TimePoint now)
{
    build_and_send_pdu(now);
}

/// A Domain's new value waits for the Lv of the value it replaces. A port
/// that restarts owes no Lv: the bridge on the new link never heard the old
/// value. The new one is declared at once, so the LeaveAll of the restart
/// carries it and nothing of the old.
template <class Limits>
void MsrpParticipantT<Limits>::take_waiting_domains(TimePoint now)
{
    for (auto& rec : domains_) {
        if (rec.pending_first_value.has_value()) {
            rec.pending_not_before.reset();
            declare_new_value(rec, *rec.pending_first_value, now);
        }
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::restart_port(TimePoint now)
{
    take_waiting_domains(now);
    restart_registrations(now);
    rearm_leave_timer();
    on_leaveall_timer(now);  // the leavealltimer! of a Flush! (10.7.5.2); sends the PDU
    reclaim();
}

/// Flush! and Re-declare! on every attribute of the port (mrp::restart_attribute).
template <class Limits>
void MsrpParticipantT<Limits>::restart_registrations(TimePoint now)
{
    auto& timers = port_.timers();
    mrp::restart_attributes(talker_adv_, now, timers, [&](auto const& rec) { notify_talker_leave(rec.first_value.stream_id); });
    mrp::restart_attributes(
        talker_failed_, now, timers, [&](auto const& rec) { notify_talker_leave(rec.first_value.advertise.stream_id); });
    mrp::restart_attributes(listeners_, now, timers, [&](auto const& rec) { notify_listener_leave(rec.first_value.stream_id); });
    mrp::restart_attributes(domains_, now, timers, [&](auto const& rec) { notify_domain_leave(rec.first_value); });
}

template <class Limits>
void MsrpParticipantT<Limits>::on_leave_timer(TimePoint now)
{
    // The earliest Registrar leavetimer has expired. Fire LvTimer into each
    // Registrar whose OWN timer is due (10.7.4.2 runs one per Registrar): it
    // goes Lv -> Mt and notifies Leave. One that entered Lv later, in this
    // same tick's LeaveAll included, keeps its full LeaveTime.
    auto drive = [&](auto& records, auto&& notify_leave_id) {
        for (auto& rec : records) {
            if (!mrp::leave_due(rec, now)) {
                continue;
            }
            mrp::dispatch_registrar(rec, registrar_sm::Def::Event::LvTimer, now, port_.timers());
            if (rec.registrar_ctx.notify == registrar_sm::Notify::Leave) {
                notify_leave_id(rec);
            }
        }
    };
    drive(talker_adv_, [&](auto const& rec) { notify_talker_leave(rec.first_value.stream_id); });
    drive(talker_failed_, [&](auto const& rec) { notify_talker_leave(rec.first_value.advertise.stream_id); });
    drive(listeners_, [&](auto const& rec) { notify_listener_leave(rec.first_value.stream_id); });
    drive(domains_, [&](auto const& rec) { notify_domain_leave(rec.first_value); });
    rearm_leave_timer();
}

template <class Limits>
void MsrpParticipantT<Limits>::rearm_leave_timer() noexcept
{
    std::optional<TimePoint> earliest{};
    mrp::fold_earliest_leave(talker_adv_, earliest);
    mrp::fold_earliest_leave(talker_failed_, earliest);
    mrp::fold_earliest_leave(listeners_, earliest);
    mrp::fold_earliest_leave(domains_, earliest);
    mrp::rearm_leave(port_.timers(), earliest);
}

template <class Limits>
void MsrpParticipantT<Limits>::on_leaveall_timer(TimePoint now)
{
    // LeaveAll timer expired: drive the LeaveAll FSM, which rearms its own timer,
    // then fire TxLeaveAll on every per-attribute Applicant (so our own
    // declarations are RE-DECLARED in the LeaveAll PDU). After this, the next TX
    // pass includes the LeaveAll flag.
    port_.dispatch_leaveall(mrp::leaveall_sm::Def::Event::LvaTimer, now);
    if (suppress_leaveall_) {
        withhold_leaveall(now);
        return;
    }
    give_applicants_tx_leaveall(now);

    // The LeaveAll FSM is now in Active; dispatch Tx so it transitions back to
    // Passive with tx_leaveall_pending=true, and emit the PDU WITH the LeaveAll
    // flag set. Forwarding tx_leaveall_pending is what actually puts the LeaveAll
    // (and the re-declarations) on the wire. See build_and_send_pdu.
    auto const& lva_ctx = port_.dispatch_leaveall(mrp::leaveall_sm::Def::Event::Tx, now);
    build_and_send_pdu(now, lva_ctx.tx_leaveall_pending);
}

/// Suppress-LeaveAll workaround: the FSM is re-armed (on_leaveall_timer) but
/// we never originate a LeaveAll and never drive our applicants into the
/// leave path. Our declarations go out again when the peer's LeaveAll asks --
/// the earlier "sticky, never release" behaviour that an AVB bridge needs for
/// stable downstream forwarding. The FSM's pending Tx is consumed so it does
/// not get stuck Active, and leave_all=false keeps the bit off the wire.
template <class Limits>
void MsrpParticipantT<Limits>::withhold_leaveall(TimePoint now)
{
    port_.dispatch_leaveall(mrp::leaveall_sm::Def::Event::Tx, now);
    build_and_send_pdu(now, /*leave_all=*/false);
}

/// txLA! to every Applicant, so the LeaveAll PDU re-declares what we declare.
///
/// Deliberately NOT to our own Registrars (the spec's In + TxLeaveAll -> Lv).
/// That GC step assumes a peer re-declares the attribute within LeaveTime; a
/// non-compliant bridge (an AVB switch that re-declares only on ITS own ~12 s
/// LeaveAll, not in response to ours) does not, so we would age our own
/// ACTIVELY-SERVED registration to Mt every LeaveAll period -- closing the
/// talker gate (registrar not In) and freezing the stream. As an end-station
/// MAD-only participant we let the peer's LeaveAll/Leave (RLeaveAll/RLeave) be
/// the only thing that retires a registration; a received LeaveAll always
/// arrives with the peer's re-declare in the same PDU, so it never strands us.
template <class Limits>
void MsrpParticipantT<Limits>::give_applicants_tx_leaveall(TimePoint now)
{
    auto drive = [&](auto& records) {
        for (auto& rec : records) {
            mrp::dispatch_applicant(rec, applicant_sm::Def::Event::TxLeaveAll, now);
        }
    };
    drive(talker_adv_);
    drive(talker_failed_);
    drive(listeners_);
    drive(domains_);
}

// ============================================================
// Observer notifications
// ============================================================

template <class Limits>
void MsrpParticipantT<Limits>::notify_talker_advertise(TalkerAdvertiseFirstValue const& fv, Operation op)
{
    notify_all(&Observer::on_talker_advertise, fv, op);
}

template <class Limits>
void MsrpParticipantT<Limits>::notify_talker_failed(TalkerFailedFirstValue const& fv, Operation op)
{
    notify_all(&Observer::on_talker_failed, fv, op);
}

template <class Limits>
void MsrpParticipantT<Limits>::notify_talker_leave(tsn::StreamId const& id)
{
    notify_all(&Observer::on_talker_leave, id);
}

template <class Limits>
void MsrpParticipantT<Limits>::defer_talker_leave(tsn::StreamId const& id)
{
    if (rx_talker_leaves_.try_push_back(id) == nullptr) {
        notify_talker_leave(id);  // no room to hold it back: told as it was before
    }
}

template <class Limits>
auto MsrpParticipantT<Limits>::talker_registered(tsn::StreamId const& id) const -> bool
{
    return (find_registered_talker_advertise(id) != nullptr) || (find_registered_talker_failed(id) != nullptr);
}

template <class Limits>
void MsrpParticipantT<Limits>::tell_deferred_talker_leaves()
{
    // Taken out first: an observer may hand this participant another MSRPDU.
    auto const left = std::exchange(rx_talker_leaves_, {});
    for (auto const& id : left) {
        if (!talker_registered(id)) {
            notify_talker_leave(id);
        }
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::notify_listener(tsn::StreamId const& id, ListenerDeclaration decl, Operation op)
{
    notify_all(&Observer::on_listener, id, decl, op);
}

template <class Limits>
void MsrpParticipantT<Limits>::notify_listener_leave(tsn::StreamId const& id)
{
    notify_all(&Observer::on_listener_leave, id);
}

template <class Limits>
void MsrpParticipantT<Limits>::notify_domain(DomainFirstValue const& fv, Operation op)
{
    notify_all(&Observer::on_domain, fv, op);
}

template <class Limits>
void MsrpParticipantT<Limits>::notify_domain_leave(DomainFirstValue const& fv)
{
    notify_all(&Observer::on_domain_leave, fv);
}

// ============================================================
// Reclaim
// ============================================================

template <class Limits>
void MsrpParticipantT<Limits>::reclaim()
{
    auto is_dead = [](auto const& rec) { return rec.is_dead(); };
    detail_msrp::erase_if(talker_adv_, is_dead);
    detail_msrp::erase_if(talker_failed_, is_dead);
    detail_msrp::erase_if(listeners_, is_dead);
    detail_msrp::erase_if(domains_, is_dead);
}

// ============================================================
// PDU decode
// ============================================================

/// What mrp::read_pdu() reads of a received MSRPDU, handed to the
/// participant: a vector's LeaveAll as soon as its header is read, before
/// its FirstValue and events are known to be whole, then each value.
template <class Limits>
struct MsrpParticipantT<Limits>::RxVisitor : mrp::PduVisitor
{
    MsrpParticipantT& participant;
    TimePoint now;

    void vector_header(mrp::PduVectorHeader const& header)
    {
        if (header.leave_all) {
            participant.receive_leaveall(static_cast<AttributeType>(header.attribute_type), header.number_of_values, now);
        }
    }

    void value(mrp::PduVector const& vector, mrp::PduValue const& value)
    {
        participant.handle_rx_event(
            static_cast<AttributeType>(vector.header.attribute_type),
            vector.header.attribute_length,
            vector.first_value,
            value.index,
            value.event,
            static_cast<ListenerDeclaration>(value.four_packed_event),
            now);
    }
};

/// One received MSRPDU. Milan v1.3 4.2.7.1.2: what precedes an invalid field
/// has been processed; what follows it in the same AttributeList is
/// discarded, and so is every later Message (mrp::read_pdu).
template <class Limits>
void MsrpParticipantT<Limits>::receive_pdu(std::span<uint8_t const> pdu, TimePoint now)
{
    rx_leaveall_seen_ = false;
    RxVisitor visitor{{}, *this, now};
    mrp::PduRead const read = mrp::read_pdu(pdu, PDU_FORMAT, visitor);
    if (read == mrp::PduRead::Empty) {
        return;
    }
    malformed_pdu_count_ += mrp::is_malformed(read) ? 1 : 0;
    finish_receive(now);
}

/// A LeaveAll in a vector's header applies to every attribute of the
/// Message's type on this port, and restarts our own leavealltimer.
template <class Limits>
void MsrpParticipantT<Limits>::receive_leaveall(AttributeType const type, uint16_t const num_values, TimePoint now)
{
    rx_leaveall_seen_ = true;  // finish_receive re-declares at once (see there)
    // Diagnostic: a LeaveAll on the Listener type drives EVERY listener
    // registrar to Leaving (registrar_in -> false) until the next Join
    // re-registers it -- a prime suspect for the listener-ready flap.
    if (logger_ && (type == AttributeType::Listener)) {
        logger_->debug("msrp: Listener LeaveAll (num_values={}) -> all listener registrars leave", num_values);
    }
    for_each_record_of(type, [&](auto& rec) {
        mrp::dispatch_applicant(rec, applicant_sm::Def::Event::RLeaveAll, now);
        mrp::dispatch_registrar(rec, registrar_sm::Def::Event::RLeaveAll, now, port_.timers());
    });
    // Also ack the LeaveAll into our LeaveAll FSM to restart its timer.
    port_.dispatch_leaveall(mrp::leaveall_sm::Def::Event::RLeaveAll, now);
}

template <class Limits>
void MsrpParticipantT<Limits>::finish_receive(TimePoint now)
{
    // A received LeaveAll asked everyone to re-declare. Do it SYNCHRONOUSLY here
    // rather than only arming the join timer: the bridge that sent the
    // LeaveAll declares our (now-leaving) attributes as Mt toward downstream
    // listeners on its own join timer, and a re-declare that lands just
    // after that window makes the listener see our talker momentarily disappear
    // and tear down its reservation (observed feeding a downstream listener through an
    // AVB switch: the downstream stream stopped being forwarded). Emitting our re-declarations
    // immediately keeps our registration continuously visible to the bridge.
    tell_deferred_talker_leaves();
    if (rx_leaveall_seen_) {
        build_and_send_pdu(now);
    }
    // After processing received events, a join timer opportunity may
    // be needed so that state transitions triggered by rx events can
    // be transmitted.
    port_.timers().start_join(now);
}

template <class Limits>
void MsrpParticipantT<Limits>::handle_rx_event(
    AttributeType attr_type,
    uint8_t attr_length,
    std::span<uint8_t const> first_value_bytes,
    uint16_t value_index,
    AttributeEvent event,
    ListenerDeclaration decl,
    TimePoint now)
{
    auto const rx = detail_msrp::rx_events_for(event);
    if (rx.applicant == applicant_sm::Def::Event::Count) {
        return;  // unknown event
    }
    switch (attr_type) {
        case AttributeType::TalkerAdvertise:
            handle_talker_advertise_rx(attr_length, first_value_bytes, value_index, rx.applicant, rx.registrar, now);
            break;
        case AttributeType::TalkerFailed:
            handle_talker_failed_rx(attr_length, first_value_bytes, value_index, rx.applicant, rx.registrar, now);
            break;
        case AttributeType::Listener:
            handle_listener_rx(attr_length, first_value_bytes, value_index, rx.applicant, rx.registrar, decl, event, now);
            break;
        case AttributeType::Domain:
            handle_domain_rx(attr_length, first_value_bytes, value_index, rx.applicant, rx.registrar, now);
            break;
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::handle_talker_advertise_rx(
    uint8_t attr_length,
    std::span<uint8_t const> first_value_bytes,
    uint16_t value_index,
    applicant_sm::Def::Event applicant_event,
    registrar_sm::Def::Event registrar_event,
    TimePoint now)
{
    handle_peer_attr_rx<TalkerAdvertiseFirstValue>(
        attr_length,
        first_value_bytes,
        value_index,
        applicant_event,
        registrar_event,
        now,
        [this](TalkerAdvertiseFirstValue const& fv) { return is_interesting(fv.stream_id); },
        [this, registrar_event](TalkerAdvertiseFirstValue const& fv) {
            supersede_talker_registration(
                talker_failed_, fv.stream_id, registrar_event, [](auto const& rec) { return rec.first_value.advertise.stream_id; });
            return find_or_create_registered_talker_advertise(fv.stream_id);
        },
        [this](TalkerAdvertiseFirstValue const& fv) { notify_talker_advertise(fv, Operation::Register); },
        [this](TalkerAdvertiseFirstValue const& fv) { defer_talker_leave(fv.stream_id); });
}

template <class Limits>
void MsrpParticipantT<Limits>::handle_talker_failed_rx(
    uint8_t attr_length,
    std::span<uint8_t const> first_value_bytes,
    uint16_t value_index,
    applicant_sm::Def::Event applicant_event,
    registrar_sm::Def::Event registrar_event,
    TimePoint now)
{
    handle_peer_attr_rx<TalkerFailedFirstValue>(
        attr_length,
        first_value_bytes,
        value_index,
        applicant_event,
        registrar_event,
        now,
        [this](TalkerFailedFirstValue const& fv) { return is_interesting(fv.advertise.stream_id); },
        [this, registrar_event](TalkerFailedFirstValue const& fv) {
            supersede_talker_registration(
                talker_adv_, fv.advertise.stream_id, registrar_event, [](auto const& rec) { return rec.first_value.stream_id; });
            return find_or_create_registered_talker_failed(fv.advertise.stream_id);
        },
        [this](TalkerFailedFirstValue const& fv) { notify_talker_failed(fv, Operation::Register); },
        [this](TalkerFailedFirstValue const& fv) { defer_talker_leave(fv.advertise.stream_id); });
}

template <class Limits>
void MsrpParticipantT<Limits>::handle_listener_rx(
    uint8_t attr_length,
    std::span<uint8_t const> first_value_bytes,
    uint16_t value_index,
    applicant_sm::Def::Event applicant_event,
    registrar_sm::Def::Event registrar_event,
    ListenerDeclaration decl,
    AttributeEvent wire_event,
    TimePoint now)
{
    // IEEE 802.1Q-2022 Clause 35.2.2.7.2 a): an Ignore value is not defined in this MSRPDU and its
    // AttributeEvent is ignored on receive; a bridge fills the gaps of a Listener vector with them.
    if (attr_length < ListenerFirstValue::LENGTH || decl == ListenerDeclaration::Ignore) {
        return;
    }
    auto const fv = nth_value<ListenerFirstValue>(first_value_bytes, value_index);
    auto* rec_ptr = find_or_create_listener(fv.stream_id);
    if (rec_ptr == nullptr) {
        return;  // peer attribute, table full — silently drop
    }
    auto const before = adopt_listener_rx(*rec_ptr, fv, decl);
    drive_listener_rx(*rec_ptr, before, applicant_event, registrar_event, decl, wire_event, now);
}

template <class Limits>
auto MsrpParticipantT<Limits>::adopt_listener_rx(ListenerRecord& rec, ListenerFirstValue const& fv, ListenerDeclaration decl)
    -> ListenerRxBefore
{
    ListenerRxBefore const before{
        .state = rec.registrar_sm.current_state(), .was_registered = rec.registrar_is_registered(), .substate = rec.substate};
    // Adopt the received listener declaration ONLY for a pure peer registration. If
    // WE declare this StreamID, keep OUR substate (first_value is just the StreamID
    // here; substate is the payload) so our next JoinIn re-advertises our own.
    if (rec.operation == Operation::Register) {
        rec.first_value = fv;
        rec.substate = decl;
    } else if (rec.substate != decl) {
        ++foreign_declaration_conflict_count_;
    }
    return before;
}

template <class Limits>
void MsrpParticipantT<Limits>::drive_listener_rx(
    ListenerRecord& rec,
    ListenerRxBefore const& before,
    applicant_sm::Def::Event applicant_event,
    registrar_sm::Def::Event registrar_event,
    ListenerDeclaration decl,
    AttributeEvent wire_event,
    TimePoint now)
{
    mrp::dispatch_applicant(rec, applicant_event, now);
    if (registrar_event == registrar_sm::Def::Event::Count) {
        return;
    }
    drive_registrar(rec, registrar_event, now);
    log_listener_rx(rec, before.state, decl, wire_event);
    notify_listener_rx(rec, before, decl);
}

template <class Limits>
void MsrpParticipantT<Limits>::log_listener_rx(
    ListenerRecord const& rec, registrar_sm::Def::State state_before, ListenerDeclaration decl, AttributeEvent wire_event)
{
    // Diagnostic: a Listener attribute received for one of OUR talker streams --
    // print the wire MRP event and the registrar STATE transition, to trace what
    // drives the listener-ready flap ([srp-gate]). Seeing In<->Lv = a routine
    // LeaveAll refresh (benign once the gate accepts Lv); reaching Mt = the peer
    // truly de-registered (re-declaration / relay problem). `is_interesting`
    // keeps this to our streams.
    if (logger_ && logger_->enabled(logging::LogLevel::Debug) && is_interesting(rec.first_value.stream_id)) {
        logger_->debug(
            "msrp: listener rx sid={:016x} wire_event={} decl={} reg {}->{} lvtimer={}",
            rec.first_value.stream_id.to_uint64(),
            logging::static_str(attribute_event_name(wire_event)),
            logging::static_str(listener_declaration_name(decl)),
            logging::static_str(detail_msrp::registrar_state_name(state_before)),
            logging::static_str(detail_msrp::registrar_state_name(rec.registrar_sm.current_state())),
            rec.registrar_ctx.lvtimer_request);
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::notify_listener_rx(
    ListenerRecord const& rec, ListenerRxBefore const& before, ListenerDeclaration decl)
{
    // One indication per change, as for the other attribute types (see
    // notify_peer_rx): registered, a registered Declaration Type that changed
    // (IEEE 802.1Q 35.2.6, with no Leave between), and the registration ended.
    bool const registered = rec.registrar_is_registered();
    if (registered && ((!before.was_registered) || (before.substate != decl))) {
        notify_listener(rec.first_value.stream_id, decl, Operation::Register);
    } else if ((!registered) && before.was_registered) {
        notify_listener_leave(rec.first_value.stream_id);
    }
}

template <class Limits>
void MsrpParticipantT<Limits>::handle_domain_rx(
    uint8_t attr_length,
    std::span<uint8_t const> first_value_bytes,
    uint16_t value_index,
    applicant_sm::Def::Event applicant_event,
    registrar_sm::Def::Event registrar_event,
    TimePoint now)
{
    // Domain has no interesting-stream filter, so it passes an always-true predicate.
    // Multi-value Domain vectors increment SRclassID and SRclassPriority per value
    // (IEEE 802.1Q 35.2.2.9; AVnu MSRP.End.c.35.1.11 Part B), handled by
    // increment_first_value inside the shared spine; the VID is carried unchanged.
    handle_peer_attr_rx<DomainFirstValue>(
        attr_length,
        first_value_bytes,
        value_index,
        applicant_event,
        registrar_event,
        now,
        [](DomainFirstValue const&) { return true; },
        [this](DomainFirstValue const& fv) { return find_or_create_domain(fv.sr_class_id.get()); },
        [this](DomainFirstValue const& fv) { notify_domain(fv, Operation::Register); },
        [this](DomainFirstValue const& fv) { notify_domain_leave(fv); });
}

// ============================================================
// PDU encode
// ============================================================

namespace {

/// Records that go into one VectorAttribute: @p length of them from
/// @p begin. A length of 0 is no run.
struct Run
{
    size_t begin{0};
    size_t length{0};
};

/// Whether @p rec goes into this pass's message: its Applicant has a message
/// to send, and the attribute is ours to send.
///
/// End-station MAD-only participant: only attributes WE declared
/// (operation==Declare) are transmitted. Registered peer attributes
/// (operation==Register) are tracked by the Registrar -- so we learn remote
/// streams and can send Listener Ready -- but must never be re-declared on
/// the wire. Re-declaring a registered attribute is the MAP (propagation)
/// behaviour of a bridge port, not an end station: the observer applicant
/// states (Ao/Qo) fire the *optional* sIn (a_tx_in_optional), which on a
/// shared medium refreshes a shared registrar but on a point-to-point AVB
/// link is pure noise -- and worse, makes the bridge see a second source for
/// that StreamID and reject the reservation with TalkerFailed
/// (SrClassPriorityMismatch).
///
/// Sticky-Listener exception: with @p redeclare_registered, registered
/// attributes ARE re-emitted (the cfea332 echo, for the Listener type only
/// -- safe because a Listener has no two-source conflict). See
/// set_redeclare_registered_listeners() for the rationale (node-e -> the DSP
/// processor).
template <class Record>
auto goes_out(Record const& rec, bool const redeclare_registered) noexcept -> bool
{
    return rec.applicant_ctx.tx_pending && ((rec.operation == Operation::Declare) || redeclare_registered);
}

/// The records after @p begin that share its vector: each one's FirstValue
/// the one before it passed through increment_first_value() (the 35.1.11
/// increment chain), and each one going out. 0 when @p begin is past the
/// table.
template <class Table>
auto run_length_at(Table const& records, size_t const begin, bool const redeclare_registered) noexcept -> size_t
{
    if (begin >= records.size()) {
        return 0;
    }
    size_t length = 1;
    auto expected = records[begin].first_value;
    increment_first_value(expected);
    while (((begin + length) < records.size()) && goes_out(records[begin + length], redeclare_registered) &&
           (records[begin + length].first_value == expected)) {
        ++length;
        increment_first_value(expected);
    }
    return length;
}

/// The next run at or after @p from: a maximal sequence of records that go
/// out and whose FirstValues chain. It becomes ONE VectorAttribute with
/// NumberOfValues == its length; a record that cannot chain is a run of one.
template <class Table>
auto next_run(Table const& records, size_t const from, bool const redeclare_registered) noexcept -> Run
{
    size_t begin = from;
    while ((begin < records.size()) && (!goes_out(records[begin], redeclare_registered))) {
        ++begin;
    }
    return Run{.begin = begin, .length = run_length_at(records, begin, redeclare_registered)};
}

/// The AttributeEvent @p rec's Applicant sends.
template <class Record>
auto event_of(Record const& rec) noexcept -> AttributeEvent
{
    bool reg_in = false;
    if constexpr (requires { rec.registrar_is_in(); }) {
        reg_in = rec.registrar_is_in();
    }
    return translate_sndmsg(rec.applicant_ctx.send_msg, reg_in);
}

/// The FourPackedType of @p rec: a Listener's Declaration Type, 0 for a
/// record of any other type.
template <class Record>
auto four_packed_of(Record const& rec) noexcept -> uint8_t
{
    if constexpr (requires { rec.substate; }) {
        return static_cast<uint8_t>(rec.substate);
    } else {
        return 0;
    }
}

/// One VectorAttribute for @p run: its first record's FirstValue, then each
/// record's event and, for a Listener, its Declaration Type. Once it is in,
/// the records' transmits are consumed, so the next build does not send
/// them again.
template <class Table>
auto write_run(mrp::PduMessageWriter& message, Table& records, Run const run, bool const leave_all) -> Status
{
    auto const wrote = message.vector(
        leave_all,
        run.length,
        mrp::first_value_octets(records[run.begin].first_value),
        [&](size_t const i) { return event_of(records[run.begin + i]); },
        [&](size_t const i) { return four_packed_of(records[run.begin + i]); });
    for (size_t i = 0; wrote && (i < run.length); ++i) {
        records[run.begin + i].applicant_ctx.clear_outputs();
    }
    return wrote;
}

/// One VectorAttribute per run of @p records, the first carrying the
/// LeaveAll when @p leave_all. A LeaveAll with no run to ride goes out by
/// itself: the "LeaveAll-only" case of an LvaTimer expiry on an empty table.
template <class Table>
auto write_runs(mrp::PduMessageWriter& message, Table& records, bool const redeclare_registered, bool const leave_all) -> Status
{
    for (Run run = next_run(records, 0, redeclare_registered); run.length != 0;
         run = next_run(records, run.begin + run.length, redeclare_registered)) {
        bool const first = message.vector_count() == 0;
        if (auto const wrote = write_run(message, records, run, leave_all && first); !wrote) {
            return wrote;
        }
    }
    return leave_all && (message.vector_count() == 0) ? message.leave_all() : success();
}

/// Clear the transmit a record has pending but does not send (a registered
/// peer attribute whose observer applicant fired the optional sIn, a value
/// of ours that has left and answers a LeaveAll from LO). No run takes it,
/// so it is cleared here, whether a message is written or not, to keep the
/// flag from lingering into the next pass: a held Talker Advertise reads a
/// flag left set as its Lv still owed and never takes its new value.
template <class Table>
void drop_transmits_not_sent(Table& records, bool const redeclare_registered) noexcept
{
    for (auto& rec : records) {
        if (rec.applicant_ctx.tx_pending && (!goes_out(rec, redeclare_registered))) {
            rec.applicant_ctx.clear_outputs();
        }
    }
}

}  // namespace

/// One attribute type's Message into @p pdu, whole: the writer keeps room
/// for its EndMark and the PDU's, and sets its AttributeListLength once its
/// vectors are in. A Message that does not fit is taken out again and
/// counted in pdu_message_skip_count_; append_or_roll_back sees the count
/// move and puts the records' Applicants back as the pass found them, so the
/// next pass dispatches tx! to them again (see transmit_attribute_type).
/// False when no Message went in.
template <class Limits>
template <typename RecordVec>
auto MsrpParticipantT<Limits>::append_attribute_message(
    mrp::PduWriter& pdu, RecordVec& records, AttributeType attr_type, bool include_leave_all) -> bool
{
    bool const redeclare_registered = redeclare_registered_listeners_ && (attr_type == AttributeType::Listener);
    drop_transmits_not_sent(records, redeclare_registered);
    auto const wrote = pdu.message(static_cast<uint8_t>(attr_type), [&](mrp::PduMessageWriter& message) {
        return write_runs(message, records, redeclare_registered, include_leave_all);
    });
    if (wrote == mrp::PduMessageWrite::Dropped) {
        ++pdu_message_skip_count_;
    }
    return wrote == mrp::PduMessageWrite::Written;
}

/// One transmit pass: the PDU, then whatever the PDU's going out has
/// settled. A changed Talker Advertise whose Lv the pass encoded declares
/// its new value now, to ride the next PDU.
template <class Limits>
void MsrpParticipantT<Limits>::build_and_send_pdu(TimePoint now, bool leave_all)
{
    encode_and_send_pdu(now, leave_all);
    complete_pending_changes(now);
}

namespace {
/// The bit of leaveall_owed_ for the attribute type @p type.
constexpr auto leaveall_bit(AttributeType const type) noexcept -> uint8_t
{
    return static_cast<uint8_t>(1U << static_cast<unsigned>(type));
}

/// Every MSRP attribute type owes a LeaveAll: what one sLA asks for.
constexpr uint8_t LEAVEALL_EVERY_TYPE = leaveall_bit(AttributeType::TalkerAdvertise) | leaveall_bit(AttributeType::TalkerFailed) |
    leaveall_bit(AttributeType::Listener) | leaveall_bit(AttributeType::Domain);

/// The Applicant state of every record of @p recs, in order, into @p out.
template <class Table, class Saved>
void save_applicants(Table const& recs, Saved& out)
{
    out.clear();
    for (auto const& rec : recs) {
        out.push_back(rec.applicant_sm);
    }
}

/// Every record of @p recs back to the Applicant state @p saved holds for it,
/// with no transmit outputs: as if this pass had never given it tx!.
template <class Table, class Saved>
void restore_applicants_of(Table& recs, Saved const& saved)
{
    for (size_t i = 0; (i < recs.size()) && (i < saved.size()); ++i) {
        recs[i].applicant_sm = saved[i];
        recs[i].applicant_ctx.clear_outputs();
    }
}
}  // namespace

template <class Limits>
void MsrpParticipantT<Limits>::encode_and_send_pdu(TimePoint now, bool leave_all)
{
    if (leave_all) {
        leaveall_owed_ = LEAVEALL_EVERY_TYPE;
    }
    if ((leaveall_owed_ == 0) && (!transmit_owed())) {
        return;
    }
    ApplicantSnapshot const before = snapshot_applicants();
    bool const any_message = transmit_pass_shedding_optional(before, now);
    finish_pdu(any_message);
}

namespace {
/// Whether an Applicant of @p recs is in a state that sends a message on tx!.
template <class Table>
auto any_wants_transmit(Table const& recs) noexcept -> bool
{
    return std::ranges::any_of(
        recs, [](auto const& rec) { return applicant_sm::Def::wants_transmit(rec.applicant_sm.current_state()); });
}
}  // namespace

template <class Limits>
auto MsrpParticipantT<Limits>::transmit_owed() const noexcept -> bool
{
    return any_wants_transmit(talker_adv_) || any_wants_transmit(talker_failed_) || any_wants_transmit(listeners_) ||
        any_wants_transmit(domains_);
}

template <class Limits>
auto MsrpParticipantT<Limits>::snapshot_applicants() const -> ApplicantSnapshot
{
    ApplicantSnapshot snap{.leaveall_owed = leaveall_owed_};
    save_applicants(talker_adv_, snap.talker_adv);
    save_applicants(talker_failed_, snap.talker_failed);
    save_applicants(listeners_, snap.listeners);
    save_applicants(domains_, snap.domains);
    return snap;
}

template <class Limits>
void MsrpParticipantT<Limits>::restore_applicants(ApplicantSnapshot const& before)
{
    restore_applicants_of(talker_adv_, before.talker_adv);
    restore_applicants_of(talker_failed_, before.talker_failed);
    restore_applicants_of(listeners_, before.listeners);
    restore_applicants_of(domains_, before.domains);
    leaveall_owed_ = before.leaveall_owed;
}

/// The transmit pass, twice at most. First with every encoding; when a message
/// did not fit, again from the same Applicant states with the optional
/// encodings left out (Table 10-3's [sJ] and [sIn]: the settled talkers'
/// JoinIn refreshes, which would otherwise take the whole PDU every pass and
/// starve a required Leave for ever), so the required ones have the room. A
/// message that does not fit even then has its Applicants rolled back and
/// waits for the next join period.
template <class Limits>
auto MsrpParticipantT<Limits>::transmit_pass_shedding_optional(ApplicantSnapshot const& before, TimePoint now) -> bool
{
    PassResult const full = transmit_pass(before, now, /*shed_optional=*/false);
    if (!full.skipped) {
        return full.any_message;
    }
    restore_applicants(before);
    PassResult const required = transmit_pass(before, now, /*shed_optional=*/true);
    if (required.skipped) {
        port_.timers().start_join(now);
    }
    return required.any_message;
}

/// One message per attribute type, each type's Applicants given tx! as its
/// message is built, in the PDU's order. Each type that owes a LeaveAll
/// (leaveall_owed_) has it in its message. The PDU is built in the
/// participant's pre-allocated buffer (no per-tx heap) and is whole when the
/// pass returns: a pass that follows starts it again.
template <class Limits>
auto MsrpParticipantT<Limits>::transmit_pass(ApplicantSnapshot const& before, TimePoint now, bool shed_optional) -> PassResult
{
    size_t const skips_before = pdu_message_skip_count_;
    auto const pdu = mrp::write_pdu(
        pdu_buffer_, PDU_FORMAT, [&](mrp::PduWriter& messages) { transmit_every_type(messages, before, now, shed_optional); });
    return PassResult{.any_message = !pdu.empty(), .skipped = pdu_message_skip_count_ != skips_before};
}

template <class Limits>
void MsrpParticipantT<Limits>::transmit_every_type(
    mrp::PduWriter& pdu, ApplicantSnapshot const& before, TimePoint now, bool shed_optional)
{
    transmit_attribute_type(pdu, talker_adv_, before.talker_adv, AttributeType::TalkerAdvertise, now, shed_optional);
    transmit_attribute_type(pdu, talker_failed_, before.talker_failed, AttributeType::TalkerFailed, now, shed_optional);
    transmit_attribute_type(pdu, listeners_, before.listeners, AttributeType::Listener, now, shed_optional);
    transmit_attribute_type(pdu, domains_, before.domains, AttributeType::Domain, now, shed_optional);
}

/// One attribute type's share of a transmit pass: tx! to its Applicants, then
/// their message into the PDU. The transition an Applicant takes on tx! IS its
/// message going out (10.7.7, Table 10-3), so a message skipped for space
/// (10.7.6.3: it waits for a later PDU) rolls its Applicants back to where they
/// stood, and the next pass dispatches tx! to them again from there: a Leave
/// stays a Leave. Dispatching from the state the transition had reached would
/// replace the owed Leave with that state's optional In, or with nothing, and
/// the peers would never hear it. With @p shed_optional the optional encodings
/// are left out: their tx! transitions are self-loops, so not sending them
/// changes no state, which is the permission the brackets in Table 10-3 give.
/// The optional In or Mt of an Applicant that declares nothing is always left
/// out: a value this port has withdrawn is not put on the wire again as Mt.
template <class Limits>
template <class Table, class Saved>
void MsrpParticipantT<Limits>::transmit_attribute_type(
    mrp::PduWriter& pdu, Table& records, Saved const& before, AttributeType type, TimePoint now, bool shed_optional)
{
    for (auto& rec : records) {
        mrp::dispatch_applicant_tx(rec, now);
        bool const shed = shed_optional || applicant_sm::Def::is_observer(rec.applicant_sm.current_state());
        if (shed && (rec.applicant_ctx.encode == applicant_sm::Encoding::Optional)) {
            rec.applicant_ctx.clear_outputs();
        }
    }
    uint8_t const bit = leaveall_bit(type);
    bool const carry_la = (leaveall_owed_ & bit) != 0;
    bool const emitted = append_or_roll_back(pdu, records, before, type, carry_la);
    if (carry_la && emitted) {
        leaveall_owed_ = static_cast<uint8_t>(leaveall_owed_ & ~bit);
    }
}

/// The message into the PDU, or, when it did not fit, the Applicants back to
/// @p before: they did not transmit, so they did not see tx!.
template <class Limits>
template <class Table, class Saved>
auto MsrpParticipantT<Limits>::append_or_roll_back(
    mrp::PduWriter& pdu, Table& records, Saved const& before, AttributeType type, bool carry_la) -> bool
{
    size_t const skips_before = pdu_message_skip_count_;
    bool const emitted = append_attribute_message(pdu, records, type, carry_la);
    if (pdu_message_skip_count_ != skips_before) {
        restore_applicants_of(records, before);
        return false;
    }
    return emitted;
}

/// The PDU the pass built, to whoever sends.
template <class Limits>
void MsrpParticipantT<Limits>::finish_pdu(bool any_message)
{
    if (!any_message) {
        return;
    }
    if (send_pdu_) {
        (void)send_pdu_(pdu_buffer_.get_span());
    }
}

// ============================================================
// Explicit instantiation
// ============================================================

template class MsrpParticipantT<DefaultMsrpLimits>;
template class MsrpParticipantT<DiscoveryMsrpLimits>;

}  // namespace statusbar::srp::msrp
