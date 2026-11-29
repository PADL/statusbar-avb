// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

/// TalkerTransitTimes: the presentation time offset of the talker each settled stream input listens to, read with
/// GET_MAX_TRANSIT_TIME (IEEE 1722.1-2021 Clause 7.4.77; Milan v1.3 Section 5.4.2.31) on its STREAM_OUTPUT, so an
/// owner can set the AccumulatedLatency the input registers (Milan v1.3 Section 5.4.2.10.1) against it.
///
/// AEM commands as the entity itself (atdecc::AemControllerStateMachine: sequence ids, the timeout, the retry): the
/// owner asks for a sink as it settles and again when its talker is discovered afresh (the sink's own 5.6.4.5.2), and
/// the reads go out from tick() as the in-flight table has room. An answer is reported. A refusal or no answer is
/// followed by GET_STREAM_INFO on the same STREAM_OUTPUT: a response of the pre-1.3 Milan layout (Milan v1.2 Figure
/// 5.1, 56 octets) carries the talker's offset in msrp_accumulated_latency (Milan v1.2 Section 5.4.2.10.2), which is
/// reported. Milan v1.3 Section 5.4.2.10.2's note tells the layouts apart by the PDU length: IEEE 1722.1-2013's 48
/// octets and 1722.1-2021's 84 (Milan v1.3's) carry the AccumulatedLatency there, never the offset, and are reported
/// unknown (nullopt), as is a second refusal and a sink forgotten or bound elsewhere. A SET_MAX_TRANSIT_TIME another
/// controller makes on a running binding is seen only when the owner asks again. Reactor thread.
#include "statusbar/atdecc/atdecc_aecp_aem_controller.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sm/sm.hpp"

#include <array>
#include <cstdint>
#include <optional>
#include <span>

namespace statusbar::avb_entity {

class TalkerTransitTimes
{
  public:
    using TimePoint = sm::TimePoint;
    /// The stream inputs followed: an index past them is not.
    static constexpr size_t MAX_SINKS = 64;

    /// Where a reported offset came from.
    enum class Source : uint8_t
    {
        max_transit_time,  ///< GET_MAX_TRANSIT_TIME (Milan v1.3 Section 5.4.2.31)
        stream_info,       ///< GET_STREAM_INFO's msrp_accumulated_latency of a pre-1.3 Milan talker
    };
    /// The GET_STREAM_INFO payload of Milan up to v1.2 (Figure 5.1): 1722.1-2013's 48 octets, then flags_ex, pbsta
    /// and acmpsta, and 3 reserved.
    static constexpr size_t PRE_1_3_MILAN_STREAM_INFO_LENGTH = 56;

    /// Stream input @p stream_index's talker's offset, ns (nullopt: unknown); source_for() says where it came from.
    using ReportFn = sg14::inplace_function<void(uint16_t stream_index, std::optional<uint64_t> max_transit_ns), 64>;
    /// The MAC of discovered entity @p entity, if it is.
    using MacForFn = sg14::inplace_function<std::optional<ieee::Eui48>(ieee::Eui64 const& entity), 32>;
    using SendFn = sg14::inplace_function<bool(ieee::Eui48 const& dest, std::span<uint8_t const> packet), 64>;

    TalkerTransitTimes(ieee::Eui64 entity_id, MacForFn mac_for, SendFn send, ReportFn report);

    /// Read stream input @p stream_index's talker's offset (@p talker's STREAM_OUTPUT @p talker_unique_id) at the
    /// next tick. A binding other than the last one asked is reported unknown first.
    void ask(uint16_t stream_index, ieee::Eui64 const& talker, uint16_t talker_unique_id);
    /// Stream input @p stream_index no longer settled: reported unknown, nothing more read for it.
    void forget(uint16_t stream_index);
    /// One received AECP PDU (from the subtype octet on): whether it answered a read (then handled here).
    [[nodiscard]] auto receive_aecp(std::span<uint8_t const> payload, TimePoint now) -> bool;
    /// The reads' timeouts, then the reads asked for, as the in-flight table has room and the talker's MAC is known.
    void tick(TimePoint now);
    /// Where stream input @p stream_index's last reported offset came from; nullopt while it is unknown. Valid in the
    /// report that told it.
    [[nodiscard]] auto source_for(uint16_t stream_index) const -> std::optional<Source>;

  private:
    struct Sink
    {
        ieee::Eui64 talker{};
        uint16_t talker_unique_id{0};
        bool due{true};                  ///< to be read at the next tick
        bool in_flight{false};           ///< a read sent and not concluded: one at a time to a talker
        bool stream_info{false};         ///< GET_MAX_TRANSIT_TIME refused or unanswered: GET_STREAM_INFO is the read due
        uint32_t generation{0};          ///< raised by each ask() and read(): a conclusion of another is stale
        std::optional<Source> source{};  ///< the last reported offset's, none while unknown
    };

    /// A response to one of the reads: its header and its in-flight entry.
    struct Answer
    {
        atdecc::AemDu header{};
        size_t index{0};
    };
    /// The read @p payload (an AECP PDU) answers; none for another PDU (the AEM handler's).
    [[nodiscard]] auto read_answered_by(std::span<uint8_t const> payload) const -> std::optional<Answer>;
    /// @p read's response (@p payload) to the controller state machine: its read concluded (answered()).
    void deliver(Answer const& read, std::span<uint8_t const> payload, TimePoint now);
    /// @p payload's command-specific data (past the AEM header), as long as @p header's control_data_length says.
    [[nodiscard]] static auto response_data_for(atdecc::AemDu const& header, std::span<uint8_t const> payload)
        -> std::span<uint8_t const>;
    void time_out(TimePoint now);
    void send_due(TimePoint now);
    void read(uint16_t stream_index, Sink& sink, TimePoint now);
    /// @p sink's read sent: @p command_code on its talker's STREAM_OUTPUT, its answer to answered().
    void send_read(uint16_t stream_index, Sink& sink, uint16_t command_code, TimePoint now);
    void answered(uint16_t stream_index, uint32_t generation, atdecc::AemCommandResult const& result);
    /// GET_MAX_TRANSIT_TIME's answer: the offset, else GET_STREAM_INFO due (a refusal or none), else unknown.
    void answered_transit(uint16_t stream_index, Sink& sink, atdecc::AemCommandResult const& result);
    /// GET_MAX_TRANSIT_TIME not answered with an offset: GET_STREAM_INFO due when it was @p refused or unanswered,
    /// else (never sent) reported unknown.
    void fall_back(uint16_t stream_index, Sink& sink, bool refused);
    /// GET_STREAM_INFO's answer: a pre-1.3 Milan talker's offset, else unknown.
    void answered_stream_info(uint16_t stream_index, Sink& sink, atdecc::AemCommandResult const& result);
    /// @p ns reported for @p stream_index as from @p source (none: unknown).
    void report(uint16_t stream_index, std::optional<uint64_t> ns, Source source);
    [[nodiscard]] auto reading(ieee::Eui64 const& talker) const -> bool;

    MacForFn mac_for_;
    SendFn send_;
    ReportFn report_;
    atdecc::AemControllerContext ctx_{};
    atdecc::AemControllerStateMachine<> sm_{};
    std::array<std::optional<Sink>, MAX_SINKS> sinks_{};
    uint32_t generations_{0};
};

}  // namespace statusbar::avb_entity
