#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Two MRP participants of one kind, A and B, on one simulated LAN, driven
/// through their public API by a byte string read as a list of operations:
/// declarations and withdrawals from small pools of values (so attributes
/// collide and change), synthetic time passing with tick(), stop() and
/// start(), restart_port(), transmit_pending(), and the PDUs each has sent
/// delivered to the other or dropped. After every operation it checks what
/// IEEE 802.1Q-2022 makes certain of a PDU we send: it fits the frame the
/// participant uses, its first octet is the ProtocolVersion (10.8.1.2 a), and
/// the other participant reads it whole (malformed_pdu_count() stays 0).
///
/// For the API fuzzers (srp_msrp_api_fuzzer.cpp, srp_mvrp_api_fuzzer.cpp),
/// which hand it arbitrary bytes, and for srp_mrp_api_drive_test.cpp, which
/// hands it bytes from a seeded generator. The time is synthetic: nothing
/// here reads a clock or sleeps.

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/sm/sm_core.hpp"
#include "statusbar/srp/srp_msrp.hpp"
#include "statusbar/srp/srp_msrp_participant.hpp"
#include "statusbar/srp/srp_mvrp.hpp"
#include "statusbar/srp/srp_mvrp_participant.hpp"
#include "statusbar/status/status.hpp"
#include "statusbar/tsn/tsn_stream_id.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <span>
#include <utility>
#include <vector>

namespace statusbar::srp::api_drive {

using TimePoint = sm::TimePoint;

/// The input, one octet at a time. Past its end every octet reads 0, so an
/// operation cut short by the end of the input still runs.
class OpReader
{
  public:
    explicit OpReader(std::span<uint8_t const> const bytes) noexcept
        : bytes_{bytes}
    {}

    [[nodiscard]] auto done() const noexcept -> bool { return pos_ >= bytes_.size(); }

    [[nodiscard]] auto next() noexcept -> uint8_t { return done() ? uint8_t{0} : bytes_[pos_++]; }

    /// The next octet modulo @p n, which is not 0.
    [[nodiscard]] auto pick(size_t const n) noexcept -> size_t { return next() % n; }

  private:
    std::span<uint8_t const> bytes_;
    size_t pos_{0};
};

/// What one run did and the first check that failed, if one did.
struct DriveResult
{
    size_t steps{0};
    size_t pdus_sent{0};
    size_t pdus_delivered{0};
    /// The longest PDU either sent, in octets.
    size_t longest_pdu{0};
    /// Declarations the participant refused (a full table, an invalid VID).
    size_t refusals{0};
    /// The check that failed, or null while every check held.
    char const* failure{nullptr};
    /// The operation (counted from 1) after which it failed.
    size_t failed_step{0};

    [[nodiscard]] auto ok() const noexcept -> bool { return failure == nullptr; }
};

/// The time an advance takes: on either side of the JoinTime, the
/// LeaveTime, the LeaveAll period and the two LeaveAll periods of a
/// changed Talker Advertise's wait (IEEE 802.1Q-2022 Table 10-7, 35.2.2.8),
/// so each timer expires early, on time and late.
inline constexpr std::array<uint16_t, 20> time_steps_ms{
    1, 7, 50, 99, 100, 101, 199, 200, 201, 333, 600, 999, 1000, 1001, 2500, 5000, 9999, 10000, 15000, 30001,
};

/// A and B and the link between them. @p Kind gives the participant type,
/// its configurations, the pool sizes and the operations of its own.
template <class Kind>
class Lan
{
  public:
    using Participant = typename Kind::Participant;

    /// The operations every kind has; Kind's own are numbered after them.
    static constexpr size_t common_op_count = 8;

    /// @p choice picks the configuration both participants run with.
    explicit Lan(uint8_t const choice)
        : a_{Kind::config(choice), 0xa1}
        , b_{Kind::config(choice), 0xb2}
        , pool_{Kind::pool_size(choice)}
    {
        a_.set_send_pdu([this](std::span<uint8_t const> const pdu) { return sent(0, pdu); });
        b_.set_send_pdu([this](std::span<uint8_t const> const pdu) { return sent(1, pdu); });
        start(0);
        start(1);
    }

    Lan(Lan const&) = delete;
    Lan(Lan&&) = delete;
    auto operator=(Lan const&) -> Lan& = delete;
    auto operator=(Lan&&) -> Lan& = delete;
    ~Lan() = default;

    [[nodiscard]] auto side(size_t const i) noexcept -> Participant& { return i == 0 ? a_ : b_; }
    [[nodiscard]] auto now() const noexcept -> TimePoint { return now_; }
    /// How many values the value pools of this run hold.
    [[nodiscard]] auto pool() const noexcept -> size_t { return pool_; }
    [[nodiscard]] auto result() const noexcept -> DriveResult const& { return result_; }

    /// Count a declaration the participant refused.
    void count(Status const& status) noexcept
    {
        if (!status.has_value()) {
            ++result_.refusals;
        }
    }

    /// Read one operation from @p in, run it, and check both participants.
    void step(OpReader& in)
    {
        ++result_.steps;
        size_t const op = in.pick(common_op_count + Kind::op_count);
        if (op < common_op_count) {
            run_common(op, in);
        } else {
            Kind::run_op(*this, op - common_op_count, in);
        }
        check(a_.malformed_pdu_count() == 0, "A could not read whole a PDU that B sent");
        check(b_.malformed_pdu_count() == 0, "B could not read whole a PDU that A sent");
    }

  private:
    using CommonOp = void (Lan::*)(OpReader&);

    void run_common(size_t const op, OpReader& in)
    {
        static constexpr std::array<CommonOp, common_op_count> ops{
            &Lan::deliver,
            &Lan::deliver,
            &Lan::drop,
            &Lan::advance,
            &Lan::to_deadline,
            &Lan::toggle_run,
            &Lan::restart,
            &Lan::transmit,
        };
        (this->*ops[op])(in);
    }

    void check(bool const holds, char const* what) noexcept
    {
        if (!holds && result_.ok()) {
            result_.failure = what;
            result_.failed_step = result_.steps;
        }
    }

    /// The send_pdu of side @p from: the PDU waits in its outbox for a
    /// deliver or a drop.
    auto sent(size_t const from, std::span<uint8_t const> const pdu) -> bool
    {
        ++result_.pdus_sent;
        result_.longest_pdu = std::max(result_.longest_pdu, pdu.size());
        check(!pdu.empty() && pdu.size() <= Participant::MAX_PDU_BYTES, "a PDU sent is empty or longer than the frame");
        check(pdu.empty() || pdu[0] == Kind::protocol_version, "a PDU sent does not open with the ProtocolVersion");
        outbox_[from].emplace_back(pdu.begin(), pdu.end());
        return true;
    }

    void start(size_t const i)
    {
        side(i).start(now_);
        running_[i] = true;
    }

    /// Deliver what one side has sent to the other, in order. A stopped port
    /// has no link: what is sent to it is lost.
    void deliver(OpReader& in)
    {
        size_t const from = in.pick(2);
        auto const pdus = std::exchange(outbox_[from], {});
        size_t const to = 1 - from;
        if (!running_[to]) {
            return;
        }
        for (auto const& pdu : pdus) {
            receive(to, pdu);
        }
    }

    void receive(size_t const to, std::vector<uint8_t> const& pdu)
    {
        ++result_.pdus_delivered;
        side(to).receive_pdu(std::span<uint8_t const>(pdu.data(), pdu.size()), now_);
    }

    void drop(OpReader& in) { outbox_[in.pick(2)].clear(); }

    void advance(OpReader& in)
    {
        now_ += std::chrono::milliseconds{time_steps_ms[in.pick(time_steps_ms.size())]};
        tick_running();
    }

    /// Time moves on to the earliest deadline either running side has.
    void to_deadline(OpReader& /*in*/)
    {
        auto const next = std::min(deadline_of(0), deadline_of(1));
        if (next == TimePoint::max()) {
            return;
        }
        now_ = std::max(now_, next);
        tick_running();
    }

    [[nodiscard]] auto deadline_of(size_t const i) noexcept -> TimePoint
    {
        return running_[i] ? side(i).next_deadline() : TimePoint::max();
    }

    void tick_running()
    {
        for (size_t i = 0; i < 2; ++i) {
            if (running_[i]) {
                side(i).tick(now_);
            }
        }
    }

    void toggle_run(OpReader& in)
    {
        size_t const i = in.pick(2);
        if (!running_[i]) {
            start(i);
            return;
        }
        side(i).stop();
        running_[i] = false;
    }

    void restart(OpReader& in)
    {
        size_t const i = in.pick(2);
        if (running_[i]) {
            side(i).restart_port(now_);
        }
    }

    void transmit(OpReader& in)
    {
        size_t const i = in.pick(2);
        if (running_[i]) {
            side(i).transmit_pending(now_);
        }
    }

    Participant a_;
    Participant b_;
    size_t pool_;
    TimePoint now_{TimePoint{} + std::chrono::seconds(1)};
    std::array<bool, 2> running_{};
    std::array<std::vector<std::vector<uint8_t>>, 2> outbox_{};
    DriveResult result_{};
};

/// Run the operations @p bytes holds on a new LAN of @p Kind. The first
/// octet picks the configuration.
template <class Kind>
[[nodiscard]] auto drive(std::span<uint8_t const> const bytes) -> DriveResult
{
    OpReader in{bytes};
    auto const lan = std::make_unique<Lan<Kind>>(in.next());
    while (!in.done() && lan->result().ok()) {
        lan->step(in);
    }
    return lan->result();
}

// ------------------------------------------------------------ MSRP

namespace detail_msrp_drive {

/// The values a Talker Advertise of the pool may take besides its StreamID.
/// The second and third change only the AccumulatedLatency, up and down
/// (35.2.2.8.6); the fourth is another attribute under the same StreamID.
struct TalkerVariant
{
    uint16_t vid;
    uint16_t max_frame_size;
    uint8_t priority;
    uint32_t latency;
};

inline constexpr std::array<TalkerVariant, 4> talker_variants{{
    {.vid = 2, .max_frame_size = 224, .priority = 3, .latency = 125000},
    {.vid = 2, .max_frame_size = 224, .priority = 3, .latency = 500000},
    {.vid = 2, .max_frame_size = 224, .priority = 3, .latency = 50000},
    {.vid = 3, .max_frame_size = 80, .priority = 2, .latency = 125000},
}};

/// Every StreamID of the pool has one MAC, so A and B declare the same ones.
[[nodiscard]] inline auto stream_id(size_t const index) -> tsn::StreamId
{
    return tsn::StreamId{ieee::Eui48{0x02, 0x00, 0x5e, 0x10, 0x00, 0x01}, static_cast<uint16_t>(index + 1)};
}

/// The DataFrameParameters: consecutive StreamIDs have consecutive
/// addresses, so a run of them makes one vector.
[[nodiscard]] inline auto data_frame(size_t const index, TalkerVariant const& v) -> msrp::TalkerAdvertiseFirstValue
{
    msrp::TalkerAdvertiseFirstValue fv{};
    fv.stream_id = stream_id(index);
    fv.destination_address.from_uint64(0x91e0f0000000ULL + index);
    fv.vlan_identifier = v.vid;
    return fv;
}

inline void set_tspec_and_priority(msrp::TalkerAdvertiseFirstValue& fv, TalkerVariant const& v) noexcept
{
    fv.max_frame_size = v.max_frame_size;
    fv.max_interval_frames = 1;
    fv.set_priority(v.priority);
    fv.set_rank(msrp::RANK_NON_EMERGENCY);
}

[[nodiscard]] inline auto talker_advertise(size_t const index, size_t const variant) -> msrp::TalkerAdvertiseFirstValue
{
    auto const& v = talker_variants[variant % talker_variants.size()];
    auto fv = data_frame(index, v);
    set_tspec_and_priority(fv, v);
    fv.accumulated_latency = v.latency;
    return fv;
}

/// SR class A and B, each with its usual priority and VID or a changed one.
[[nodiscard]] inline auto domain(size_t const class_index, size_t const variant) -> msrp::DomainFirstValue
{
    msrp::DomainFirstValue fv{};
    fv.sr_class_id = static_cast<uint8_t>(class_index == 0 ? msrp::SR_CLASS_A : msrp::SR_CLASS_B);
    fv.sr_class_priority = static_cast<uint8_t>((class_index == 0 ? 3 : 2) + (variant == 2 ? 1 : 0));
    fv.sr_class_vid = static_cast<uint16_t>(variant == 1 ? 3 : 2);
    return fv;
}

}  // namespace detail_msrp_drive

/// MSRP: Talker Advertise, Talker Failed, Listener of each Declaration Type
/// and Domain, declared and withdrawn, and the participant's options.
struct MsrpKind
{
    using Participant = msrp::MsrpParticipant;
    using MsrpLan = Lan<MsrpKind>;
    using Op = void (*)(MsrpLan&, OpReader&);

    static constexpr uint8_t protocol_version = msrp::PROTOCOL_VERSION;
    static constexpr size_t op_count = 11;
    /// One of the variants for every value of a run, or the last: a variant each.
    static constexpr size_t talker_variants_per_run = detail_msrp_drive::talker_variants.size() + 1;

    /// Even: tables smaller than the pool, so they fill. Odd: the default
    /// tables and a pool large enough to fill a PDU.
    [[nodiscard]] static auto config(uint8_t const choice) -> msrp::MsrpConfig
    {
        if ((choice & 1U) != 0) {
            return msrp::MsrpConfig{};
        }
        return msrp::MsrpConfig{
            .max_talker_advertise = 4,
            .max_talker_failed = 3,
            .max_listeners = 4,
            .max_domains = 2,
            .max_observers = 4,
            .max_interesting_stream_ids = 4,
        };
    }

    [[nodiscard]] static auto pool_size(uint8_t const choice) noexcept -> size_t { return (choice & 1U) != 0 ? 64 : 6; }

    static void run_op(MsrpLan& lan, size_t const op, OpReader& in)
    {
        static constexpr std::array<Op, op_count> ops{
            &declare_talker_advertise,
            &declare_talker_run,
            &declare_talker_failed,
            &withdraw_talker,
            &declare_listener,
            &declare_listener_run,
            &withdraw_listener,
            &declare_domain,
            &withdraw_domain,
            &hold_talker_value,
            &set_option,
        };
        ops[op](lan, in);
    }

    static void declare_talker_advertise(MsrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        auto const fv = detail_msrp_drive::talker_advertise(in.pick(lan.pool()), in.pick(4));
        lan.count(p.declare_talker_advertise(fv, lan.now()));
    }

    /// Consecutive StreamIDs of one variant, which the encoder joins in one
    /// vector (35.1.11), or of a variant each, which it cannot: enough of
    /// them fill the PDU.
    static void declare_talker_run(MsrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        size_t const first = in.pick(lan.pool());
        size_t const last = std::min(lan.pool(), first + 1 + in.pick(32));
        size_t const variant = in.pick(talker_variants_per_run);
        for (size_t i = first; i < last; ++i) {
            lan.count(p.declare_talker_advertise(
                detail_msrp_drive::talker_advertise(i, variant == talker_variants_per_run - 1 ? i : variant), lan.now()));
        }
    }

    static void declare_talker_failed(MsrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        msrp::TalkerFailedFirstValue fv{};
        fv.advertise = detail_msrp_drive::talker_advertise(in.pick(lan.pool()), in.pick(4));
        fv.failure_bridge_id.from_uint64(0x0200'5eff'fe10'0001ULL + in.pick(2));
        fv.failure_code = static_cast<uint8_t>(1 + in.pick(19));
        lan.count(p.declare_talker_failed(fv, lan.now()));
    }

    static void withdraw_talker(MsrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        p.withdraw_talker(detail_msrp_drive::stream_id(in.pick(lan.pool())), lan.now());
    }

    static void declare_listener(MsrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        auto const id = detail_msrp_drive::stream_id(in.pick(lan.pool()));
        lan.count(p.declare_listener(id, static_cast<msrp::ListenerDeclaration>(in.pick(4)), lan.now()));
    }

    static void declare_listener_run(MsrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        size_t const first = in.pick(lan.pool());
        size_t const last = std::min(lan.pool(), first + 1 + in.pick(32));
        auto const decl = static_cast<msrp::ListenerDeclaration>(in.pick(4));
        for (size_t i = first; i < last; ++i) {
            lan.count(p.declare_listener(detail_msrp_drive::stream_id(i), decl, lan.now()));
        }
    }

    static void withdraw_listener(MsrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        p.withdraw_listener(detail_msrp_drive::stream_id(in.pick(lan.pool())), lan.now());
    }

    static void declare_domain(MsrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        auto const fv = detail_msrp_drive::domain(in.pick(2), in.pick(3));
        lan.count(p.declare_domain(fv, lan.now()));
    }

    static void withdraw_domain(MsrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        p.withdraw_domain(detail_msrp_drive::domain(in.pick(2), 0).sr_class_id.get(), lan.now());
    }

    /// The Talker Advertise a previous run declared, told after a restart.
    static void hold_talker_value(MsrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        auto const fv = detail_msrp_drive::talker_advertise(in.pick(lan.pool()), in.pick(4));
        lan.count(p.hold_talker_value_after_restart(fv, lan.now()));
    }

    /// Instant leave, re-declared registered Listeners, or a suppressed
    /// LeaveAll, turned on or off.
    static void set_option(MsrpLan& lan, OpReader& in)
    {
        using Setter = void (Participant::*)(bool) noexcept;
        static constexpr std::array<Setter, 3> setters{
            &Participant::set_instant_leave,
            &Participant::set_redeclare_registered_listeners,
            &Participant::set_suppress_leaveall,
        };
        auto& p = lan.side(in.pick(2));
        auto const setter = setters[in.pick(setters.size())];
        (p.*setter)(in.pick(2) != 0);
    }
};

// ------------------------------------------------------------ MVRP

/// MVRP: VLANs declared and withdrawn, VIDs 0 and 4095 among them (which
/// the participant refuses), and the records kept for its own VLANs.
struct MvrpKind
{
    using Participant = mvrp::MvrpParticipant;
    using MvrpLan = Lan<MvrpKind>;
    using Op = void (*)(MvrpLan&, OpReader&);

    static constexpr uint8_t protocol_version = mvrp::PROTOCOL_VERSION;
    static constexpr size_t op_count = 4;
    static constexpr std::array<uint16_t, 9> vids{0, 1, 2, 3, 4, 100, 101, 4094, 4095};

    /// Even: a table smaller than the pool, so it fills. Odd: the default.
    [[nodiscard]] static auto config(uint8_t const choice) -> mvrp::MvrpConfig
    {
        mvrp::MvrpConfig config{};
        if ((choice & 1U) == 0) {
            config.max_vlans = 5;
        }
        return config;
    }

    [[nodiscard]] static auto pool_size(uint8_t const /*choice*/) noexcept -> size_t { return vids.size(); }

    static void run_op(MvrpLan& lan, size_t const op, OpReader& in)
    {
        static constexpr std::array<Op, op_count> ops{
            &declare_vlan,
            &declare_vlan_run,
            &withdraw_vlan,
            &set_own_vlan_records,
        };
        ops[op](lan, in);
    }

    static void declare_vlan(MvrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        lan.count(p.declare_vlan(vids[in.pick(vids.size())], lan.now()));
    }

    static void declare_vlan_run(MvrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        size_t const first = in.pick(vids.size());
        size_t const last = std::min(vids.size(), first + 1 + in.pick(vids.size()));
        for (size_t i = first; i < last; ++i) {
            lan.count(p.declare_vlan(vids[i], lan.now()));
        }
    }

    static void withdraw_vlan(MvrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        p.withdraw_vlan(vids[in.pick(vids.size())], lan.now());
    }

    static void set_own_vlan_records(MvrpLan& lan, OpReader& in)
    {
        auto& p = lan.side(in.pick(2));
        p.set_own_vlan_records(in.pick(4));
    }
};

[[nodiscard]] inline auto drive_msrp(std::span<uint8_t const> const bytes) -> DriveResult
{
    return drive<MsrpKind>(bytes);
}

[[nodiscard]] inline auto drive_mvrp(std::span<uint8_t const> const bytes) -> DriveResult
{
    return drive<MvrpKind>(bytes);
}

}  // namespace statusbar::srp::api_drive
