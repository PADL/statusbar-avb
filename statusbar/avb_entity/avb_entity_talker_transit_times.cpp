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
    if (payload.size() < atdecc::AemDu::LENGTH) {
        return false;
    }
    atdecc::AemDu header{};
    span_load(header, payload);
    bool const response = header.message_type() == atdecc::AECP_MESSAGE_TYPE_AEM_RESPONSE && !header.is_unsolicited();
    auto const index = response && header.controller_entity_id == ctx_.my_id ? ctx_.find_inflight(header)
                                                                             : atdecc::AemControllerContext::MAX_INFLIGHT;
    if (index >= atdecc::AemControllerContext::MAX_INFLIGHT) {
        return false;  // not one of the reads: the AEM handler's
    }
    ctx_.rcvd_header = header;
    ctx_.rcvd_response_data = payload.subspan(atdecc::AemDu::LENGTH);
    ctx_.current_inflight_index = index;
    sm_.handle_event(ctx_, atdecc::AemControllerEvent::RcvdResponse, now);
    return true;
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
    atdecc::aem::AemGetMaxTransitTimeResponsePayload answer{};
    bool const good = result.delivery == atdecc::AemCommandDelivery::Responded && result.status == atdecc::AEM_STATUS_SUCCESS &&
        result.response.size() >= answer.LENGTH;
    if (good) {
        span_load(answer, result.response.first(answer.LENGTH));
    }
    bool const ours = good && answer.descriptor_index.get() == sink->talker_unique_id;
    report_(stream_index, ours ? std::optional{answer.max_transit_time.get()} : std::nullopt);  // else: unknown
}

}  // namespace statusbar::avb_entity
