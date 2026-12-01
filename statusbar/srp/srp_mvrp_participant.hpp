#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

//
// MVRP Participant — IEEE 802.1Q-2014 Clause 11.2.6 / MRP (Clause 10).
//
// Scope: local endpoint only (not bridge capable). One MvrpParticipant
// instance per NIC (per 802.1Q "port"). In-process API; no daemon
// sockets. Observers subscribe via callbacks and receive notifications
// as the Registrar FSMs fire.
//
// All attribute and observer storage is fixed-capacity
// statusbar::sg14::inplace_vector: MVRP traffic is inherently bounded by
// PDU size, LeaveAll timing, and the small number of VLANs any
// endpoint ever declares. The compile-time capacity is supplied via
// the Limits template parameter; the default (DefaultMvrpLimits)
// covers every realistic endpoint use case.
//

#include "statusbar/buffer/buffer.hpp"
#include "statusbar/buffer/buffer_mutable_buffer.hpp"
#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/srp/srp_mrp_attribute.hpp"
#include "statusbar/srp/srp_mrp_participant.hpp"
#include "statusbar/srp/srp_mrp_timers.hpp"
#include "statusbar/srp/srp_mvrp.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/tsn/tsn_error.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <system_error>

namespace statusbar::srp::mvrp {

//
// Default compile-time capacity limits.
//
// Override by defining a struct with the same fields and instantiating
// MvrpParticipantT<MyLimits> directly.
//
struct DefaultMvrpLimits
{
    static constexpr size_t max_vlans = 16;
    static constexpr size_t max_observers = 4;
};

//
// MvrpConfig — runtime soft-cap + RNG seed settings.
//
// max_vlans / max_observers are runtime soft caps used to bound the
// table size during construction; they must be <= the corresponding
// template Limits fields or the underlying inplace_vector::reserve()
// call throws std::bad_alloc at construction.
//
struct MvrpConfig
{
    /// Runtime-requested maximum VlanIdentifier attribute records
    /// (local + peer). Must be <= Limits::max_vlans.
    size_t max_vlans = DefaultMvrpLimits::max_vlans;

    /// Runtime-requested Observer slot count. Must be <= Limits::max_observers.
    size_t max_observers = DefaultMvrpLimits::max_observers;

    /// The MRP timer durations of this port (IEEE 802.1Q Table 10-7 by
    /// default; see also MvrpParticipant::set_mrp_timers).
    mrp::TimerConfig timers{};
};

//
// Observer callback interface.
//
struct Observer
{
    /// A VLAN registration was observed (first time or refresh).
    statusbar::sg14::inplace_function<void(uint16_t vid, mrp::Operation op), 64> on_vlan_registered;

    /// A previously-registered VLAN was withdrawn (LvTimer expiry or received Lv).
    statusbar::sg14::inplace_function<void(uint16_t vid), 64> on_vlan_leave;
};

namespace detail_mvrp {

using mrp::AttributeEvent;
using mrp::AttributeListHeader;
using mrp::VectorAttributeHeader;

namespace applicant_sm = mrp::applicant_sm;
namespace registrar_sm = mrp::registrar_sm;

/// Translate internal sndmsg to wire AttributeEvent using paired Registrar state.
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
            return AttributeEvent::Mt;
    }
}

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
            return {.applicant = applicant_sm::Def::Event::RIn, .registrar = registrar_sm::Def::Event::Count};
        case AttributeEvent::JoinMt:
            return {.applicant = applicant_sm::Def::Event::RJoinMt, .registrar = registrar_sm::Def::Event::RJoinMt};
        case AttributeEvent::Mt:
            return {.applicant = applicant_sm::Def::Event::RMt, .registrar = registrar_sm::Def::Event::Count};
        case AttributeEvent::Lv:
            return {.applicant = applicant_sm::Def::Event::RLeave, .registrar = registrar_sm::Def::Event::RLeave};
        default:
            return {.applicant = applicant_sm::Def::Event::Count, .registrar = registrar_sm::Def::Event::Count};
    }
}

[[nodiscard]] inline auto append_u8(MutableBuffer& buf, uint8_t value) noexcept -> bool
{
    std::array<uint8_t, 1> const src{value};
    return static_cast<bool>(buf.append(std::span<uint8_t const>(src)));
}

[[nodiscard]] inline auto append_be16(MutableBuffer& buf, uint16_t value) noexcept -> bool
{
    std::array<uint8_t, 2> const src{
        static_cast<uint8_t>(value >> 8),
        static_cast<uint8_t>(value & 0xFFU),
    };
    return static_cast<bool>(buf.append(std::span<uint8_t const>(src)));
}

}  // namespace detail_mvrp

using mrp::AttributeRecord;
using mrp::Operation;
using mrp::PortState;
using sm::TimePoint;
using statusbar::MutableBuffer;
using statusbar::MutableBufferWithStorage;

namespace applicant_sm = mrp::applicant_sm;
namespace registrar_sm = mrp::registrar_sm;

//
// MvrpParticipantT — per-port MVRP protocol engine, parameterized on
// compile-time capacity limits.
//
template <class Limits = DefaultMvrpLimits>
class MvrpParticipantT
{
  public:
    using SubscriptionId = uint32_t;
    using SendPduFn = statusbar::sg14::inplace_function<bool(std::span<uint8_t const>), 64>;

    /// Conservative upper bound on the size of a single outgoing MVRPDU.
    static constexpr size_t MAX_PDU_BYTES = 1500;

    /// Construct with an explicit capacity configuration. `rng_seed`
    /// is forwarded to the TimerScheduler for LeaveAll randomization.
    ///
    /// Throws std::bad_alloc if config_.max_vlans > Limits::max_vlans
    /// or config_.max_observers > Limits::max_observers, and invalid_configuration for bad timers.
    explicit MvrpParticipantT(MvrpConfig const& config, uint64_t rng_seed = 0)
        : config_{config}
        , port_{rng_seed, config.timers}
    {
        if (!config_.timers.valid()) {
            statusbar::throw_or_abort(make_error_code(tsn::TsnError::invalid_configuration));
        }
        vlans_.reserve(config_.max_vlans);
        observers_.resize(config_.max_observers);
    }

    /// Other MRP timer durations from here on (a profile's): each timer takes
    /// its new duration when it is next armed. Returns false, changing
    /// nothing, for an invalid @p timers.
    auto set_mrp_timers(mrp::TimerConfig const& timers) noexcept -> bool { return port_.timers().set_config(timers); }

    /// The MRP timer durations in force.
    [[nodiscard]] auto mrp_timers() const noexcept -> mrp::TimerConfig const& { return port_.timers().config(); }

    /// Set or replace the outbound PDU callback.
    void set_send_pdu(SendPduFn fn) { send_pdu_ = std::move(fn); }

    /// The configuration the participant runs with.
    [[nodiscard]] auto config() const noexcept -> MvrpConfig const& { return config_; }

    /// Run BEGIN! on the per-port FSMs and arm initial timers. Call once
    /// after construction, and again after stop() for the next run.
    void start(TimePoint now)
    {
        port_.start(now);
        rearm_leave_timer();  // stop() dropped the slot; Registrars may still be in Lv
    }

    /// Stop all timers. FSMs retain their current state.
    void stop() noexcept { port_.stop(); }

    /// A transmit opportunity now rather than at the join timer: what every
    /// applicant has pending goes out in one MVRPDU through send_pdu, as the
    /// timer would have sent it. For the end of a run, so the Leave of a
    /// withdrawn VID reaches the bridge before the port goes away.
    void transmit_pending(TimePoint now) { build_and_send_pdu(now); }

    // -------------------- Observer subscription --------------------

    auto subscribe(Observer obs) -> SubscriptionId
    {
        for (auto& slot : observers_) {
            if (slot.id == 0) {
                auto const id = next_subscription_id_++;
                if (next_subscription_id_ == 0) {
                    next_subscription_id_ = 1;
                }
                slot.id = id;
                slot.obs = std::move(obs);
                return id;
            }
        }
        return 0;  // observer table full
    }

    void unsubscribe(SubscriptionId id)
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

    // -------------------- Local declaration API --------------------

    auto declare_vlan(uint16_t vid, TimePoint now) -> Status
    {
        if (vid == 0 || vid > 4094) {
            return failure(make_error_code(tsn::TsnError::invalid_vlan_id));
        }
        auto* rec_ptr = find_or_create_vlan(vid, config_.max_vlans);
        if (rec_ptr == nullptr) {
            return failure(make_error_code(tsn::TsnError::attribute_table_full));
        }
        declare_on(*rec_ptr, now);
        port_.timers().start_join(now);
        return success();
    }

    /// The Applicant of @p rec is told New! for a VLAN the port did not
    /// declare, Join! for one it did.
    static void declare_on(AttributeRecord<VlanIdentifierFirstValue>& rec, TimePoint now)
    {
        bool const is_new = (rec.operation == Operation::Register) &&
            (rec.applicant_sm.current_state() == applicant_sm::Def::State::Start ||
             rec.applicant_sm.current_state() == applicant_sm::Def::State::Vo);
        rec.operation = Operation::Declare;
        auto const event = is_new ? applicant_sm::Def::Event::New : applicant_sm::Def::Event::Join;
        mrp::dispatch_applicant(rec, event, now);
    }

    /// Withdraw @p vid: its Leave goes out at the next opportunity. A VID
    /// this port does not declare is left alone; there is nothing to fail.
    void withdraw_vlan(uint16_t vid, TimePoint now)
    {
        for (auto& rec : vlans_) {
            if (rec.first_value.get_vid() == vid) {
                mrp::dispatch_applicant(rec, applicant_sm::Def::Event::Leave, now);
                port_.timers().start_join(now);
                return;
            }
        }
    }

    /// Keep @p count of the VLAN records for the VLANs this port declares
    /// itself. The table also holds every VLAN the port registers from the
    /// network, from link-up on, and a station may declare its own later
    /// (after a Domain adopted from the wire moved it to another VLAN, at
    /// the latest): on a network with as many VLANs as the table has records
    /// there would be none left for it. A record is kept only while the
    /// port declares fewer VLANs than @p count: each VLAN it declares, or is
    /// still to send the Leave of, is one of them. While one is kept the
    /// network's VLANs hold the others and no more: a VLAN the port has
    /// withdrawn, which the bridge still declares, would be one too many of
    /// them and is forgotten once its Leave has gone, so the VLAN that
    /// replaces it has its record. Zero, the default, keeps nothing.
    void set_own_vlan_records(size_t const count) noexcept { own_vlan_records_ = count; }
    [[nodiscard]] auto own_vlan_records() const noexcept -> size_t { return own_vlan_records_; }

    // -------------------- Query API --------------------

    [[nodiscard]] auto vlan_count() const noexcept -> size_t { return vlans_.size(); }

    [[nodiscard]] auto has_vlan(uint16_t vid) const noexcept -> bool
    {
        for (auto const& rec : vlans_) {
            if (rec.first_value.get_vid() == vid) {
                return true;
            }
        }
        return false;
    }

    [[nodiscard]] auto is_vlan_registered(uint16_t vid) const noexcept -> bool
    {
        for (auto const& rec : vlans_) {
            if (rec.first_value.get_vid() == vid) {
                return rec.registrar_sm.current_state() == registrar_sm::Def::State::In;
            }
        }
        return false;
    }

    /// True while @p vid's registrar is Leaving (Lv). MVRP keeps the standard IN / rLv! -> LV (the
    /// Milan v1.2 Section 4.2.7.2.2 immediate leave is MSRP only).
    [[nodiscard]] auto is_vlan_leaving(uint16_t vid) const noexcept -> bool
    {
        for (auto const& rec : vlans_) {
            if (rec.first_value.get_vid() == vid) {
                return rec.registrar_sm.current_state() == registrar_sm::Def::State::Lv;
            }
        }
        return false;
    }

    // -------------------- PDU I/O --------------------

    /// One received MVRPDU. Milan v1.3 4.2.7.1.2: "an MRP implementation shall discard the
    /// information following an invalid field within the same Vector Attribute list, and any
    /// subsequent Messages received in the same MRPDU"; what stands before the invalid field is
    /// taken, as the same clause allows.
    void receive_pdu(std::span<uint8_t const> pdu, TimePoint now)
    {
        if (pdu.size() < 3 || pdu[0] != PROTOCOL_VERSION) {
            return;
        }
        decode_messages(pdu, now);
        port_.timers().start_join(now);
    }

    // -------------------- Event loop --------------------

    /// A LeaveAll sent now: our VIDs re-declared in it and the peer asked to re-declare its own (IEEE
    /// 802.1Q-2022 Clause 10.7.5.8), as MsrpParticipant::leave_all(); for a port whose link came back.
    void leave_all(TimePoint now) { on_leaveall_timer(now); }

    void tick(TimePoint now)
    {
        auto const expired = port_.timers().tick(now);
        if (!expired.any()) {
            return;
        }
        run_expired_timers(expired, now);
        reclaim();
        request_transmit_if_owed(now);
    }

    /// The link came back after it went away (IEEE 802.1Q 10.3): the VLANs the peer had declared are
    /// forgotten, each with its Leave to the observers (Flush!, 10.7.5.2), ours go out again
    /// (Re-declare!, 10.7.5.3) with a LeaveAll (the leavealltimer! of a Flush!), so the peer declares
    /// again at once (MsrpParticipant::restart_port).
    void restart_port(TimePoint now)
    {
        mrp::restart_attributes(
            vlans_, now, port_.timers(), [&](auto const& rec) { notify_vlan_leave(rec.first_value.get_vid()); });
        rearm_leave_timer();
        on_leaveall_timer(now);  // sends the PDU
        reclaim();
    }

    [[nodiscard]] auto next_deadline() const noexcept -> TimePoint { return port_.timers().next_deadline(); }

  private:
    struct ObserverSlot
    {
        SubscriptionId id{0};
        Observer obs{};
    };

    /// The timers that expired in one tick(), each given its turn.
    void run_expired_timers(mrp::TimerScheduler::Expired const& expired, TimePoint now)
    {
        if (expired.leaveall) {
            on_leaveall_timer(now);
        }
        if (expired.leave) {
            on_leave_timer(now);
        }
        if (expired.periodic) {
            on_periodic_timer(now);
        }
        if (expired.join) {
            on_join_timer(now);
        }
    }

    /// IEEE 802.1Q Table 10-3: an Applicant that still has a message to send
    /// has asked for a transmit opportunity, so the jointimer runs again (the
    /// second New of a declaration follows the first by one JoinTime).
    void request_transmit_if_owed(TimePoint now)
    {
        bool const owed = std::ranges::any_of(vlans_, [](auto const& rec) {
            return rec.operation == Operation::Declare && applicant_sm::Def::wants_transmit(rec.applicant_sm.current_state());
        });
        if (owed) {
            port_.timers().start_join(now);
        }
    }

    /// Whether @p rec is of a VLAN this port declares, or still owes the Leave of.
    [[nodiscard]] static auto is_own(AttributeRecord<VlanIdentifierFirstValue> const& rec) noexcept -> bool
    {
        using S = applicant_sm::Def::State;
        auto const s = rec.applicant_sm.current_state();
        return rec.operation == Operation::Declare && s != S::Start && s != S::Lo && !applicant_sm::Def::is_observer(s);
    }

    /// The records the network's VLANs may fill: all but those kept for
    /// VLANs of the port's own that have no record yet (set_own_vlan_records).
    [[nodiscard]] auto vlan_records_for_peer() const noexcept -> size_t
    {
        auto const present = static_cast<size_t>(std::ranges::count_if(vlans_, is_own));
        size_t const kept = own_vlan_records_ - std::min(own_vlan_records_, present);
        return config_.max_vlans - std::min(config_.max_vlans, kept);
    }

    /// A VLAN this port withdrew and the bridge still declares becomes one
    /// of the network's records. When that makes them more than they may
    /// fill, it is forgotten: the record it held is the one kept for the
    /// VLAN the port declares next.
    void forget_a_withdrawn_vlan_over_the_networks_share()
    {
        auto const others = static_cast<size_t>(std::ranges::count_if(vlans_, [](auto const& rec) { return !is_own(rec); }));
        if (others <= vlan_records_for_peer()) {
            return;
        }
        auto const withdrawn = [](auto const& rec) { return rec.operation == Operation::Declare && !is_own(rec); };
        if (auto* const rec = std::ranges::find_if(vlans_, withdrawn); rec != vlans_.end()) {
            vlans_.erase(rec);
        }
    }

    MvrpConfig config_;
    // VLAN records kept for the port's own declarations (set_own_vlan_records).
    size_t own_vlan_records_{0};
    statusbar::sg14::inplace_vector<AttributeRecord<VlanIdentifierFirstValue>, Limits::max_vlans> vlans_;
    PortState port_;
    SendPduFn send_pdu_{};
    MutableBufferWithStorage<MAX_PDU_BYTES> pdu_buffer_{};
    statusbar::sg14::inplace_vector<ObserverSlot, Limits::max_observers> observers_;
    SubscriptionId next_subscription_id_{1};

    // --- Timer expiry handlers ---

    void on_join_timer(TimePoint now) { build_and_send_pdu(now); }

    /// The earliest Registrar leavetimer has expired: LvTimer into each
    /// Registrar whose OWN timer is due (10.7.4.2 runs one per Registrar).
    /// One that entered Lv later, in this tick's LeaveAll included, keeps
    /// its full LeaveTime.
    void on_leave_timer(TimePoint now)
    {
        for (auto& rec : vlans_) {
            if (!mrp::leave_due(rec, now)) {
                continue;
            }
            mrp::dispatch_registrar(rec, registrar_sm::Def::Event::LvTimer, now, port_.timers());
            if (rec.registrar_ctx.notify == registrar_sm::Notify::Leave) {
                notify_vlan_leave(rec.first_value.get_vid());
            }
        }
        rearm_leave_timer();
    }

    /// The scheduler's Leave slot from the Registrars still in Lv.
    void rearm_leave_timer() noexcept
    {
        std::optional<TimePoint> earliest{};
        mrp::fold_earliest_leave(vlans_, earliest);
        mrp::rearm_leave(port_.timers(), earliest);
    }

    void on_leaveall_timer(TimePoint now)
    {
        port_.dispatch_leaveall(mrp::leaveall_sm::Def::Event::LvaTimer, now);
        for (auto& rec : vlans_) {
            mrp::dispatch_applicant(rec, applicant_sm::Def::Event::TxLeaveAll, now);
            mrp::dispatch_registrar(rec, registrar_sm::Def::Event::TxLeaveAll, now, port_.timers());
        }
        // Tx takes the LeaveAll FSM back to Passive with tx_leaveall_pending,
        // and that is what puts the LeaveAll on the wire (IEEE 802.1Q
        // 10.7.5.4): the PDU carries the LeaveAllEvent, so the peers' Registrars
        // go to Lv and their Applicants re-declare. Without it the peers only
        // saw our own re-declarations, and their registrations of our VLANs
        // flapped on every LeaveAll period.
        auto const& lva_ctx = port_.dispatch_leaveall(mrp::leaveall_sm::Def::Event::Tx, now);
        build_and_send_pdu(now, lva_ctx.tx_leaveall_pending);
    }

    void on_periodic_timer(TimePoint now)
    {
        port_.dispatch_periodic(mrp::periodic_sm::Def::Event::Periodic, now);
        for (auto& rec : vlans_) {
            mrp::dispatch_applicant(rec, applicant_sm::Def::Event::Periodic, now);
        }
        port_.timers().start_join(now);
    }

    // --- PDU processing ---

    /// The Messages of @p pdu, from the first: up to the PDU's EndMark, its end, or the first
    /// invalid field, where the rest of the PDU is discarded.
    void decode_messages(std::span<uint8_t const> pdu, TimePoint now)
    {
        size_t pos = 1;
        while (pos + 2 <= pdu.size() && mrp::read_doublet_at(pdu, pos) != mrp::END_MARK) {
            if (!decode_message(pdu, pos, now)) {
                return;
            }
        }
    }

    /// The Message at @p pos: its header, then its Vector Attribute list up to the list's
    /// EndMark. False at an invalid field.
    [[nodiscard]] auto decode_message(std::span<uint8_t const> pdu, size_t& pos, TimePoint now) -> bool
    {
        if (pos + detail_mvrp::AttributeListHeader::LENGTH > pdu.size()) {
            return false;
        }
        auto const hdr = loaded<detail_mvrp::AttributeListHeader>(pdu.subspan(pos));
        pos += detail_mvrp::AttributeListHeader::LENGTH;
        bool const vlan = static_cast<AttributeType>(hdr.attribute_type.get()) == AttributeType::VlanIdentifier;
        return vlan ? decode_vlan_list(hdr.attribute_length.get(), pdu, pos, now) : skip_unknown_list(pdu, pos);
    }

    /// The list of a Message of an attribute type this decoder does not know: it understands
    /// VlanIdentifier only, so such a Message has to end at once with its EndMark. Any other
    /// word there is an invalid field.
    [[nodiscard]] static auto skip_unknown_list(std::span<uint8_t const> pdu, size_t& pos) -> bool
    {
        if (pos + 2 > pdu.size()) {
            return true;  // the PDU ends here
        }
        if (mrp::read_doublet_at(pdu, pos) != mrp::END_MARK) {
            return false;
        }
        pos += 2;
        return true;
    }

    /// The Vector Attributes of a VlanIdentifier Message, up to the list's EndMark or the end of
    /// the PDU. False at an invalid field.
    [[nodiscard]] auto decode_vlan_list(uint8_t const attr_length, std::span<uint8_t const> pdu, size_t& pos, TimePoint now) -> bool
    {
        while (pos + 2 <= pdu.size()) {
            if (mrp::read_doublet_at(pdu, pos) == mrp::END_MARK) {
                pos += 2;
                return true;
            }
            if (!decode_vector_attribute(attr_length, pdu, pos, now)) {
                return false;
            }
        }
        return true;
    }

    /// One Vector Attribute as its fields give it, before anything is done with it.
    struct ReceivedVector
    {
        bool leave_all{false};
        uint16_t number_of_values{0};
        uint16_t first_vid{0};
        std::span<uint8_t const> events{};
    };

    /// The Vector Attribute at @p pos, with @p pos moved past it; nullopt when a field of it is
    /// short or runs past the PDU.
    [[nodiscard]] static auto parse_vector(uint8_t const attr_length, std::span<uint8_t const> payload, size_t& pos)
        -> std::optional<ReceivedVector>
    {
        // The FirstValue is checked against its FIXED length, not the attr_length the PDU gives:
        // a crafted attr_length under VlanIdentifierFirstValue::LENGTH near the end of the buffer
        // would pass a `pos + attr_length` check and still read LENGTH octets past the packet.
        size_t const first_value_at = pos + detail_mvrp::VectorAttributeHeader::LENGTH;
        if (attr_length < VlanIdentifierFirstValue::LENGTH || first_value_at + attr_length > payload.size()) {
            return std::nullopt;
        }
        auto const header = loaded<detail_mvrp::VectorAttributeHeader>(payload.subspan(pos));
        auto const first_value = loaded<VlanIdentifierFirstValue>(payload.subspan(first_value_at));
        pos = first_value_at + attr_length;
        return vector_with_events(header.get_leave_all(), header.get_number_of_values(), first_value.get_vid(), payload, pos);
    }

    /// A @p Field loaded from the front of @p from, which the caller has checked holds one.
    template <typename Field>
    [[nodiscard]] static auto loaded(std::span<uint8_t const> const from) -> Field
    {
        Field field;
        (void)load_unchecked(from, &field);
        return field;
    }

    /// The vector whose events begin at @p pos, with @p pos moved past them; nullopt when they run past the PDU.
    [[nodiscard]] static auto vector_with_events(
        bool const leave_all,
        uint16_t const number_of_values,
        uint16_t const first_vid,
        std::span<uint8_t const> payload,
        size_t& pos) -> std::optional<ReceivedVector>
    {
        size_t const octets = mrp::threepacked_octet_count(number_of_values);
        if (pos + octets > payload.size()) {
            return std::nullopt;
        }
        ReceivedVector const vector{
            .leave_all = leave_all,
            .number_of_values = number_of_values,
            .first_vid = first_vid,
            .events = payload.subspan(pos, octets)};
        pos += octets;
        return vector;
    }

    /// One Vector Attribute: its LeaveAll, then its events in order. Nothing of it is acted on
    /// before its fields are known to be whole. False at an invalid field: a field short or past
    /// the PDU, or an event that is none of the six.
    [[nodiscard]] auto decode_vector_attribute(uint8_t attr_length, std::span<uint8_t const> payload, size_t& pos, TimePoint now)
        -> bool
    {
        auto const vector = parse_vector(attr_length, payload, pos);
        if (!vector.has_value()) {
            return false;
        }
        if (vector->leave_all) {
            receive_leave_all(now);
        }
        return apply_vector_events(*vector, now);
    }

    void receive_leave_all(TimePoint now)
    {
        for (auto& rec : vlans_) {
            mrp::dispatch_applicant(rec, applicant_sm::Def::Event::RLeaveAll, now);
            mrp::dispatch_registrar(rec, registrar_sm::Def::Event::RLeaveAll, now, port_.timers());
        }
        port_.dispatch_leaveall(mrp::leaveall_sm::Def::Event::RLeaveAll, now);
    }

    /// The events of @p vector applied in order, each to the VID after the one before. False at
    /// the first that is none of the six AttributeEvents, with those before it applied.
    [[nodiscard]] auto apply_vector_events(ReceivedVector const& vector, TimePoint now) -> bool
    {
        for (uint16_t i = 0; i < vector.number_of_values; ++i) {
            mrp::AttributeEvent const event = mrp::nth_of_three(mrp::unpack3_events(vector.events[i / 3]), i);
            if (detail_mvrp::rx_events_for(event).applicant == applicant_sm::Def::Event::Count) {
                return false;
            }
            handle_rx_event(static_cast<uint16_t>(vector.first_vid + i), event, now);
        }
        return true;
    }

    void handle_rx_event(uint16_t vid, mrp::AttributeEvent event, TimePoint now)
    {
        auto const rx = detail_mvrp::rx_events_for(event);
        if (rx.applicant == applicant_sm::Def::Event::Count) {
            return;
        }
        // A peer's VLAN with no record to be had is dropped in silence.
        if (auto* const rec = find_or_create_vlan(vid, vlan_records_for_peer()); rec != nullptr) {
            apply_rx_events(*rec, rx, now);
        }
    }

    /// The Applicant and Registrar events of one received value, on its
    /// record, and the observers told of what the Registrar made of it.
    void apply_rx_events(AttributeRecord<VlanIdentifierFirstValue>& rec, detail_mvrp::RxEvents const& rx, TimePoint now)
    {
        uint16_t const vid = rec.first_value.get_vid();
        bool const was_registered = (rec.registrar_sm.current_state() == registrar_sm::Def::State::In);
        mrp::dispatch_applicant(rec, rx.applicant, now);
        if (rx.registrar != registrar_sm::Def::Event::Count) {
            mrp::dispatch_registrar(rec, rx.registrar, now, port_.timers());
            auto const n = rec.registrar_ctx.notify;
            if (n == registrar_sm::Notify::New || n == registrar_sm::Notify::Join) {
                notify_vlan_registered(vid, Operation::Register);
            } else if (n == registrar_sm::Notify::Leave && was_registered) {
                notify_vlan_leave(vid);
            }
        }
    }

    /// Encode and send one PDU: every attribute with a transmit pending, the
    /// first vector carrying the LeaveAllEvent when @p leave_all. A LeaveAll
    /// with nothing to declare goes out on its own, as a vector of no values
    /// (IEEE 802.1Q 10.8.2.6: the FirstValue field is present, NumberOfValues 0).
    void build_and_send_pdu(TimePoint now, bool leave_all = false)
    {
        if (!leave_all && !transmit_owed()) {
            return;
        }
        for (auto& rec : vlans_) {
            mrp::dispatch_applicant_tx(rec, now);
        }
        pdu_buffer_.rewind();
        if (!append_pdu_header()) {
            return;
        }
        append_vectors(leave_all);
        finish_and_send_pdu();
    }

    /// Whether a transmit opportunity has a message to carry: an Applicant
    /// in one of the states Table 10-3 has send a message on tx! (VN, AN, AA,
    /// LA, VP, AP, LO: the ones that asked for the opportunity, note 6).
    ///
    /// What the quiet and the observer states may send on tx! is the
    /// bracketed [sJ] and [s], and IEEE 802.1Q 10.7.6.3 and 10.7.6.5 say of
    /// those that "transmitting the value is not necessary for correct
    /// protocol operation": they are there to pack a vector that is going out
    /// anyway. So an opportunity where nobody owes anything sends no PDU. One
    /// where somebody does carries the optional values of the others too.
    ///
    /// This matters because every received PDU is followed by an
    /// opportunity. A participant that answered each with its optional
    /// values sent a PDU for every PDU it heard, and two of them on one LAN
    /// answered each other for ever, a JoinTime apart.
    [[nodiscard]] auto transmit_owed() const noexcept -> bool
    {
        return std::ranges::any_of(
            vlans_, [](auto const& rec) { return applicant_sm::Def::wants_transmit(rec.applicant_sm.current_state()); });
    }

    /// ProtocolVersion, AttributeType, AttributeLength.
    [[nodiscard]] auto append_pdu_header() -> bool
    {
        return detail_mvrp::append_u8(pdu_buffer_, PROTOCOL_VERSION) &&
            detail_mvrp::append_u8(pdu_buffer_, static_cast<uint8_t>(AttributeType::VlanIdentifier)) &&
            detail_mvrp::append_u8(pdu_buffer_, static_cast<uint8_t>(AttributeLength::VlanIdentifier));
    }

    /// The VectorAttributes: one of one value per attribute with a transmit
    /// pending, the first carrying the LeaveAllEvent when @p leave_all; a
    /// LeaveAll with nothing to declare as a vector of no values whose
    /// FirstValue (VID 0) declares nothing.
    void append_vectors(bool const leave_all)
    {
        bool leave_all_pending = leave_all;
        for (auto& rec : vlans_) {
            if (!rec.applicant_ctx.tx_pending) {
                continue;
            }
            if (!append_vlan_vector(rec, leave_all_pending)) {
                break;
            }
            leave_all_pending = false;
        }
        if (leave_all_pending) {
            (void)(append_vector_header(true, 0) && append_first_value(VlanIdentifierFirstValue{}));
        }
    }

    /// One VectorAttribute of one value for @p rec; the record's transmit is
    /// consumed once the whole vector is in the buffer.
    [[nodiscard]] auto append_vlan_vector(AttributeRecord<VlanIdentifierFirstValue>& rec, bool const leave_all) -> bool
    {
        if (!append_vector_header(leave_all, 1) || !append_first_value(rec.first_value) || !append_event(rec)) {
            return false;
        }
        rec.applicant_ctx.tx_pending = false;
        rec.applicant_ctx.send_msg = applicant_sm::SendMessage::None;
        rec.applicant_ctx.encode = applicant_sm::Encoding::None;
        return true;
    }

    [[nodiscard]] auto append_vector_header(bool const leave_all, uint16_t const number_of_values) -> bool
    {
        mrp::VectorAttributeHeader vh{};
        vh.set(leave_all, number_of_values);
        return detail_mvrp::append_be16(pdu_buffer_, vh.vector_header.get());
    }

    [[nodiscard]] auto append_first_value(VlanIdentifierFirstValue const& fv) -> bool
    {
        std::array<uint8_t, 2> fv_buf{};
        (void)store_unchecked(std::span<uint8_t>(fv_buf), fv);
        return static_cast<bool>(pdu_buffer_.append(std::span<uint8_t const>(fv_buf)));
    }

    /// The one ThreePacked octet of a one-value vector: the record's event, then two Mt.
    [[nodiscard]] auto append_event(AttributeRecord<VlanIdentifierFirstValue> const& rec) -> bool
    {
        auto const wire_event = detail_mvrp::translate_sndmsg(rec.applicant_ctx.send_msg, rec.registrar_is_in());
        return detail_mvrp::append_u8(pdu_buffer_, mrp::pack3_events(wire_event, mrp::AttributeEvent::Mt, mrp::AttributeEvent::Mt));
    }

    /// The two EndMarks, then the PDU to whoever sends.
    void finish_and_send_pdu()
    {
        (void)detail_mvrp::append_be16(pdu_buffer_, mrp::END_MARK);
        (void)detail_mvrp::append_be16(pdu_buffer_, mrp::END_MARK);
        if (send_pdu_) {
            (void)send_pdu_(pdu_buffer_.get_span());
        }
    }

    /// The record of @p vid, made when there is none and the table holds
    /// fewer than @p limit: all of it for a VLAN this port declares,
    /// vlan_records_for_peer() for one registered from the network.
    auto find_or_create_vlan(uint16_t vid, size_t const limit) -> AttributeRecord<VlanIdentifierFirstValue>*
    {
        for (auto& rec : vlans_) {
            if (rec.first_value.get_vid() == vid) {
                return &rec;
            }
        }
        if (vlans_.size() >= limit) {
            return nullptr;
        }
        AttributeRecord<VlanIdentifierFirstValue> rec{};
        rec.first_value.set_vid(vid);
        vlans_.push_back(rec);
        return &vlans_.back();
    }

    void reclaim()
    {
        auto const new_end = std::remove_if(vlans_.begin(), vlans_.end(), [](auto const& rec) { return rec.is_dead(); });
        vlans_.erase(new_end, vlans_.end());
        forget_a_withdrawn_vlan_over_the_networks_share();
    }

    void notify_vlan_registered(uint16_t vid, Operation op)
    {
        for (auto const& slot : observers_) {
            if (slot.id != 0 && slot.obs.on_vlan_registered) {
                slot.obs.on_vlan_registered(vid, op);
            }
        }
    }

    void notify_vlan_leave(uint16_t vid)
    {
        for (auto const& slot : observers_) {
            if (slot.id != 0 && slot.obs.on_vlan_leave) {
                slot.obs.on_vlan_leave(vid);
            }
        }
    }
};

/// Default instantiation — matches the historical capacity defaults.
using MvrpParticipant = MvrpParticipantT<>;

}  // namespace statusbar::srp::mvrp
