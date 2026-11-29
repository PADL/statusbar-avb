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

namespace {

/// The AEM header at the front of @p payload; nullopt for one cut short of it.
auto aem_header_of(std::span<uint8_t const> const payload) -> std::optional<atdecc::AemDu>
{
    atdecc::AemDu header{};
    if (payload.size() < atdecc::AemDu::LENGTH) {
        return std::nullopt;
    }
    span_load(header, payload);
    return header;
}

/// The offset a GET_MAX_TRANSIT_TIME concluded with for STREAM_OUTPUT @p unique_id; nullopt for a refusal, for no
/// answer, and for an answer that is of another descriptor.
auto offset_answered(atdecc::AemCommandResult const& result, uint16_t const unique_id) -> std::optional<uint64_t>
{
    atdecc::aem::AemGetMaxTransitTimeResponsePayload answer{};
    bool const good = result.delivery == atdecc::AemCommandDelivery::Responded && result.status == atdecc::AEM_STATUS_SUCCESS &&
        result.response.size() >= answer.LENGTH;
    if (!good) {
        return std::nullopt;
    }
    span_load(answer, result.response.first(answer.LENGTH));
    return answer.descriptor_index.get() == unique_id ? std::optional{answer.max_transit_time.get()} : std::nullopt;
}

}  // namespace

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
        report_(stream_index, std::nullopt);  // the last binding's offset is not this one's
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
    auto const header = aem_header_of(payload);
    auto const index = header.has_value() ? read_answered_by(*header) : atdecc::AemControllerContext::MAX_INFLIGHT;
    if (index >= atdecc::AemControllerContext::MAX_INFLIGHT) {
        return false;  // not one of the reads: the AEM handler's
    }
    conclude(index, *header, payload.subspan(atdecc::AemDu::LENGTH), now);
    return true;
}

auto TalkerTransitTimes::read_answered_by(atdecc::AemDu const& header) const -> size_t
{
    bool const response = header.message_type() == atdecc::AECP_MESSAGE_TYPE_AEM_RESPONSE && !header.is_unsolicited();
    return response && header.controller_entity_id == ctx_.my_id ? ctx_.find_inflight(header)
                                                                 : atdecc::AemControllerContext::MAX_INFLIGHT;
}

void TalkerTransitTimes::conclude(
    size_t const index, atdecc::AemDu const& header, std::span<uint8_t const> const data, TimePoint const now)
{
    ctx_.rcvd_header = header;
    ctx_.rcvd_response_data = data;
    ctx_.current_inflight_index = index;
    sm_.handle_event(ctx_, atdecc::AemControllerEvent::RcvdResponse, now);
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
    atdecc::aem::AemGetMaxTransitTimeCommandPayload const asked{
        .descriptor_type = ieee::doublet_t{atdecc::aem::DESCRIPTOR_STREAM_OUTPUT},
        .descriptor_index = ieee::doublet_t{sink.talker_unique_id}};
    ctx_.command_params = {
        .target_entity_id = sink.talker,
        .command_code = atdecc::AEM_COMMAND_GET_MAX_TRANSIT_TIME,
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
    report_(stream_index, offset_answered(result, sink->talker_unique_id));
}

}  // namespace statusbar::avb_entity
