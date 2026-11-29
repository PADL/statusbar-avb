// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT
#pragma once

/// TalkerTransitTimes: the presentation time offset of the talker each settled stream input listens to, read with
/// GET_MAX_TRANSIT_TIME (IEEE 1722.1-2021 Clause 7.4.77; Milan v1.3 Section 5.4.2.31) on its STREAM_OUTPUT, so an
/// owner can set the AccumulatedLatency the input registers (Milan v1.3 Section 5.4.2.10.1) against it.
///
/// AEM commands as the entity itself (atdecc::AemControllerStateMachine: sequence ids, the timeout, the retry): the
/// owner asks for a sink as it settles and again when its talker is discovered afresh (the sink's own 5.6.4.5.2), and
/// the reads go out from tick() as the in-flight table has room. An answer is reported; a refusal or no answer is
/// reported unknown (nullopt), and so is a sink forgotten or bound elsewhere. Only settle and rediscovery are
/// followed: a SET_MAX_TRANSIT_TIME another controller makes on a running binding is not seen. Reactor thread.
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

    /// Stream input @p stream_index's talker's offset, ns (nullopt: unknown).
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

  private:
    struct Sink
    {
        ieee::Eui64 talker{};
        uint16_t talker_unique_id{0};
        bool due{true};          ///< to be read at the next tick
        bool in_flight{false};   ///< a read sent and not concluded: one at a time to a talker
        uint32_t generation{0};  ///< raised by each ask() and read(): a conclusion of another is stale
    };

    void time_out(TimePoint now);
    void send_due(TimePoint now);
    void read(uint16_t stream_index, Sink& sink, TimePoint now);
    void answered(uint16_t stream_index, uint32_t generation, atdecc::AemCommandResult const& result);
    [[nodiscard]] auto reading(ieee::Eui64 const& talker) const -> bool;
    /// The in-flight read that AEM response @p header answers; MAX_INFLIGHT when it answers none of them.
    [[nodiscard]] auto read_answered_by(atdecc::AemDu const& header) const -> size_t;
    /// In-flight read @p index concluded by the response @p header, its data @p data.
    void conclude(size_t index, atdecc::AemDu const& header, std::span<uint8_t const> data, TimePoint now);

    MacForFn mac_for_;
    SendFn send_;
    ReportFn report_;
    atdecc::AemControllerContext ctx_{};
    atdecc::AemControllerStateMachine<> sm_{};
    std::array<std::optional<Sink>, MAX_SINKS> sinks_{};
    uint32_t generations_{0};
};

}  // namespace statusbar::avb_entity
