// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_talker_transit_times.hpp"

#include "statusbar/atdecc/atdecc_aecp.hpp"
#include "statusbar/atdecc/atdecc_aecp_aem.hpp"
#include "statusbar/atdecc/atdecc_aem_command.hpp"
#include "statusbar/atdecc/atdecc_aem_descriptor.hpp"
#include "statusbar/buffer/span_utils.hpp"

#include <algorithm>
#include <utility>

namespace statusbar::avb_entity {

TalkerTransitTimes::TalkerTransitTimes(ieee::Eui64 const entity_id, MacForFn mac_for, SendFn send, ReportFn report)
    : mac_for_{std::move(mac_for)}
    , send_{std::move(send)}
    , report_{std::move(report)}
{
    ctx_.my_id = entity_id;
    ctx_.tx_command = [this](std::span<uint8_t const> const packet) {
        atdecc::AemDu header{};
        span_load(header, packet);
        auto const mac = mac_for_ ? mac_for_(header.target_entity_id) : std::nullopt;
        return mac.has_value() && send_ && send_(*mac, packet);
    };
}

void TalkerTransitTimes::ask(uint16_t const stream_index, ieee::Eui64 const& talker, uint16_t const talker_unique_id)
{
    if (stream_index >= MAX_SINKS) {
        return;
    }
    auto& sink = sinks_.at(stream_index);
    bool const same = sink && sink->talker == talker && sink->talker_unique_id == talker_unique_id;
    if (sink && !same && report_) {
        report(stream_index, std::nullopt, Source::max_transit_time);  // the last binding's offset is not this one's
    }
    sink = Sink{.talker = talker, .talker_unique_id = talker_unique_id, .generation = ++generations_};
}

void TalkerTransitTimes::forget(uint16_t const stream_index)
{
    if (stream_index >= MAX_SINKS || !sinks_.at(stream_index)) {
        return;
    }
    sinks_.at(stream_index).reset();
    if (report_) {
        report_(stream_index, std::nullopt);
    }
}

auto TalkerTransitTimes::receive_aecp(std::span<uint8_t const> const payload, TimePoint const now) -> bool
{
    auto const read = read_answered_by(payload);
    if (!read) {
        return false;  // not one of the reads: the AEM handler's
    }
    deliver(*read, payload, now);
    return true;
}

void TalkerTransitTimes::deliver(Answer const& read, std::span<uint8_t const> const payload, TimePoint const now)
{
    ctx_.rcvd_header = read.header;
    ctx_.rcvd_response_data = response_data_for(read.header, payload);
    ctx_.current_inflight_index = read.index;
    sm_.handle_event(ctx_, atdecc::AemControllerEvent::RcvdResponse, now);
}

auto TalkerTransitTimes::read_answered_by(std::span<uint8_t const> const payload) const -> std::optional<Answer>
{
    if (payload.size() < atdecc::AemDu::LENGTH) {
        return std::nullopt;
    }
    atdecc::AemDu header{};
    span_load(header, payload);
    bool const response = header.message_type() == atdecc::AECP_MESSAGE_TYPE_AEM_RESPONSE && !header.is_unsolicited();
    auto const index = response && header.controller_entity_id == ctx_.my_id ? ctx_.find_inflight(header)
                                                                             : atdecc::AemControllerContext::MAX_INFLIGHT;
    return index < atdecc::AemControllerContext::MAX_INFLIGHT ? std::optional{Answer{.header = header, .index = index}}
                                                              : std::nullopt;
}

auto TalkerTransitTimes::response_data_for(atdecc::AemDu const& header, std::span<uint8_t const> const payload)
    -> std::span<uint8_t const>
{
    // The response's own length (control_data_length), not the frame's: a GET_STREAM_INFO's layout is told by it.
    size_t const length = std::max<size_t>(header.control_data_length(), atdecc::AemDu::AEM_DATA_LENGTH);
    size_t const data = std::min(payload.size() - atdecc::AemDu::LENGTH, length - atdecc::AemDu::AEM_DATA_LENGTH);
    return payload.subspan(atdecc::AemDu::LENGTH, data);
}

void TalkerTransitTimes::tick(TimePoint const now)
{
    time_out(now);
    send_due(now);
}

void TalkerTransitTimes::time_out(TimePoint const now)
{
    for (auto index = ctx_.find_timed_out(now); index < atdecc::AemControllerContext::MAX_INFLIGHT;
         index = ctx_.find_timed_out(now)) {
        ctx_.current_inflight_index = index;
        sm_.handle_event(ctx_, atdecc::AemControllerEvent::Timeout, now);
    }
}

void TalkerTransitTimes::send_due(TimePoint const now)
{
    for (size_t k = 0; k < sinks_.size() && ctx_.inflight_count() < atdecc::AemControllerContext::MAX_INFLIGHT; ++k) {
        auto& sink = sinks_.at(k);
        bool const reachable = sink && sink->due && mac_for_ && mac_for_(sink->talker).has_value();
        if (reachable && !reading(sink->talker)) {
            read(static_cast<uint16_t>(k), *sink, now);  // one read to a talker at a time; an undiscovered one waits
        }
    }
}

auto TalkerTransitTimes::reading(ieee::Eui64 const& talker) const -> bool
{
    return std::ranges::any_of(sinks_, [&talker](auto const& sink) { return sink && sink->in_flight && sink->talker == talker; });
}

void TalkerTransitTimes::read(uint16_t const stream_index, Sink& sink, TimePoint const now)
{
    sink.due = false;
    sink.in_flight = true;
    sink.generation = ++generations_;
    send_read(
        stream_index, sink, sink.stream_info ? atdecc::AEM_COMMAND_GET_STREAM_INFO : atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME, now);
}

void TalkerTransitTimes::send_read(uint16_t const stream_index, Sink& sink, uint16_t const command_code, TimePoint const now)
{
    // GET_MAX_TRANSIT_TIME's and GET_STREAM_INFO's commands are the same 4 octets: the descriptor's type and index.
    atdecc::aem::AemGetStreamInfoCommandPayload const asked{
        .descriptor_type = ieee::doublet_t{atdecc::aem::DESCRIPTOR_STREAM_OUTPUT},
        .descriptor_index = ieee::doublet_t{sink.talker_unique_id}};
    ctx_.command_params = {
        .target_entity_id = sink.talker,
        .command_code = command_code,
        .command_data = make_const_span(asked),
        .completion = [this, stream_index, generation = sink.generation](atdecc::AemCommandResult const& result) {
            answered(stream_index, generation, result);
        }};
    sm_.handle_event(ctx_, atdecc::AemControllerEvent::DoCommand, now);
}

void TalkerTransitTimes::answered(uint16_t const stream_index, uint32_t const generation, atdecc::AemCommandResult const& result)
{
    auto& sink = sinks_.at(stream_index);
    if (!sink || sink->generation != generation || !report_) {
        return;  // asked again, bound elsewhere or forgotten since (and reported so): stale
    }
    sink->in_flight = false;
    if (sink->stream_info) {
        answered_stream_info(stream_index, *sink, result);
    } else {
        answered_transit(stream_index, *sink, result);
    }
}

void TalkerTransitTimes::answered_transit(uint16_t const stream_index, Sink& sink, atdecc::AemCommandResult const& result)
{
    atdecc::aem::AemGetMaxTransitTimeResponsePayload answer{};
    bool const responded = result.delivery == atdecc::AemCommandDelivery::Responded;
    bool const good = responded && result.status == atdecc::AEM_STATUS_SUCCESS && result.response.size() >= answer.LENGTH;
    if (good) {
        span_load(answer, result.response.first(answer.LENGTH));
        bool const ours = answer.descriptor_index.get() == sink.talker_unique_id;
        report(stream_index, ours ? std::optional{answer.max_transit_time.get()} : std::nullopt, Source::max_transit_time);
        return;
    }
    fall_back(stream_index, sink, responded || result.delivery == atdecc::AemCommandDelivery::TimedOut);
}

void TalkerTransitTimes::fall_back(uint16_t const stream_index, Sink& sink, bool const refused)
{
    // Refused or unanswered: a pre-1.3 Milan talker's GET_STREAM_INFO has it, read at the next tick.
    sink.stream_info = refused;
    sink.due = refused;
    if (!refused) {
        report(stream_index, std::nullopt, Source::max_transit_time);  // never sent: unknown
    }
}

void TalkerTransitTimes::answered_stream_info(uint16_t const stream_index, Sink& sink, atdecc::AemCommandResult const& result)
{
    // Milan v1.3 Section 5.4.2.10.2's note: the PDU length tells a pre-1.3 talker, whose field is its offset.
    atdecc::aem::AemStreamInfoPayload info{};
    bool const pre_1_3 = result.delivery == atdecc::AemCommandDelivery::Responded && result.status == atdecc::AEM_STATUS_SUCCESS &&
        result.response.size() == PRE_1_3_MILAN_STREAM_INFO_LENGTH;
    if (pre_1_3) {
        span_load(info, result.response.first(info.LENGTH));
    }
    bool const ours = pre_1_3 && info.descriptor_type.get() == atdecc::aem::DESCRIPTOR_STREAM_OUTPUT &&
        info.descriptor_index.get() == sink.talker_unique_id;
    report(stream_index, ours ? std::optional{uint64_t{info.msrp_accumulated_latency.get()}} : std::nullopt, Source::stream_info);
}

void TalkerTransitTimes::report(uint16_t const stream_index, std::optional<uint64_t> const ns, Source const source)
{
    auto& sink = sinks_.at(stream_index);
    if (sink) {
        sink->source = ns ? std::optional{source} : std::nullopt;
    }
    report_(stream_index, ns);
}

auto TalkerTransitTimes::source_for(uint16_t const stream_index) const -> std::optional<Source>
{
    if (stream_index >= MAX_SINKS || !sinks_.at(stream_index)) {
        return std::nullopt;
    }
    return sinks_.at(stream_index)->source;
}

}  // namespace statusbar::avb_entity
