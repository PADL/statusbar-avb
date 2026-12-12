// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AvbEntityAm824AafBridge: the model check, the two lanes and the media tick. See the header.

#include "statusbar/avb_entity/avb_entity_am824_aaf_bridge.hpp"

#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/status/catch_or_status.hpp"

#include <algorithm>
#include <cstdint>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace statusbar::avb_entity {

using atdecc::aem::DescriptorStorage;

namespace {

/// Whether every audio stream of @p specs runs at the bridge's rate, the outputs with its channels.
[[nodiscard]] auto audio_agrees(StreamSpecs const& specs, bool const outputs) -> bool
{
    return std::ranges::all_of(specs, [outputs](StreamSpec const& spec) {
        bool const audio = spec.format.kind == StreamKind::am824 || spec.format.kind == StreamKind::aaf;
        bool const rate = spec.format.sample_rate_hz == AvbEntityAm824AafBridge::SAMPLE_RATE;
        bool const channels = !outputs || spec.format.channels == AvbEntityAm824AafBridge::CHANNELS;
        return !audio || (rate && channels);
    });
}

/// The stream of @p kind in @p specs, input or output: its one stream, or the primary of a redundant
/// pair (Milan v1.3 8.2) and its secondary. The primary is the stream on AVB_INTERFACE 0, else the first. nullopt for
/// none, for more than two, and for two that are not each other's pair.
struct BridgeOutput
{
    uint16_t primary;
    std::optional<uint16_t> secondary;
};
/// The output that the streams of one kind @p found make: one stream, or a redundant pair.
[[nodiscard]] auto output_from(std::span<StreamSpec const> const found) -> std::optional<BridgeOutput>
{
    if (found.size() == 1) {
        return BridgeOutput{.primary = found[0].index, .secondary = std::nullopt};
    }
    // talker_stream_specs() has checked that a stream's redundant peer names it back (check_redundant_pairs).
    if (found.size() != 2 || found[0].redundant_peer != found[1].index) {
        return std::nullopt;
    }
    bool const first_primary = found[0].avb_interface_index == 0 || found[1].avb_interface_index != 0;
    return BridgeOutput{.primary = found[first_primary ? 0 : 1].index, .secondary = found[first_primary ? 1 : 0].index};
}

[[nodiscard]] auto output_of(StreamSpecs const& specs, StreamKind const kind) -> std::optional<BridgeOutput>;

/// The primary of @p output; nullopt for none.
[[nodiscard]] auto primary_of(std::optional<BridgeOutput> const& output) -> std::optional<uint16_t>
{
    return output ? std::optional{output->primary} : std::nullopt;
}

[[nodiscard]] auto output_of(StreamSpecs const& specs, StreamKind const kind) -> std::optional<BridgeOutput>
{
    sg14::inplace_vector<StreamSpec, 2> found{};
    for (auto const& spec : specs) {
        if (spec.format.kind == kind && !found.try_push_back(spec)) {
            return std::nullopt;  // a third
        }
    }
    return output_from(found);
}

/// Whether a model of these streams is one the bridge runs: an AM824 and an AAF input and output
/// each (one stream or a redundant pair), the audio at SAMPLE_RATE, the outputs with CHANNELS
/// channels.
[[nodiscard]] auto is_bridge_shaped(StreamSpecs const& talker, StreamSpecs const& listener) -> bool
{
    bool const inputs = output_of(listener, StreamKind::am824).has_value() && output_of(listener, StreamKind::aaf).has_value();
    bool const outputs = output_of(talker, StreamKind::am824).has_value() && output_of(talker, StreamKind::aaf).has_value();
    return inputs && outputs && audio_agrees(talker, true) && audio_agrees(listener, false);
}

/// The stream indices of a model the bridge runs (is_bridge_shaped()), and at most one CRF input (one
/// stream or a redundant pair).
[[nodiscard]] auto bridge_streams(StreamSpecs const& talker, StreamSpecs const& listener)
    -> StatusValue<AvbEntityAm824AafBridge::Streams>
{
    if (!is_bridge_shaped(talker, listener)) {
        return failure(std::errc::invalid_argument);
    }
    auto const am824 = *output_of(talker, StreamKind::am824);
    auto const aaf = *output_of(talker, StreamKind::aaf);
    auto const am824_in = *output_of(listener, StreamKind::am824);
    auto const aaf_in = *output_of(listener, StreamKind::aaf);
    return AvbEntityAm824AafBridge::Streams{
        .am824_in = am824_in.primary,
        .aaf_in = aaf_in.primary,
        .crf_in = primary_of(output_of(listener, StreamKind::crf)),
        .am824_out = am824.primary,
        .aaf_out = aaf.primary,
        .am824_out_secondary = am824.secondary,
        .aaf_out_secondary = aaf.secondary,
        .am824_in_secondary = am824_in.secondary,
        .aaf_in_secondary = aaf_in.secondary,
        .crf_in_secondary = output_of(listener, StreamKind::crf).value_or(BridgeOutput{}).secondary};
}

/// Everything the entity is made of that the blob decides.
struct BridgePlan
{
    EntityIdentityDescriptorHandler handler;
    StreamSpecs talker;
    StreamSpecs listener;
    AvbEntityAm824AafBridge::Streams streams;
    uint16_t initial_clock_source;
    std::optional<uint16_t> crf_clock_source;
};

[[nodiscard]] auto plan_bridge(AvbEntityAudioIOConfig const& config, DescriptorStorage const& storage) -> StatusValue<BridgePlan>
{
    auto talker = talker_stream_specs(storage, 0);
    auto listener = listener_stream_specs(storage, 0);
    if (!talker || !listener) {
        return failure(!talker ? talker.error() : listener.error());
    }
    auto const streams = bridge_streams(*talker, *listener);
    if (!streams) {
        return failure(streams.error());
    }
    return BridgePlan{
        .handler = identity_handler(config, storage),
        .talker = *talker,
        .listener = *listener,
        .streams = *streams,
        .initial_clock_source = authored_clock_source(storage),
        .crf_clock_source = streams->crf_in ? find_input_stream_clock_source(storage, *streams->crf_in) : std::nullopt};
}

}  // namespace

auto AvbEntityAm824AafBridge::create(AvbEntityAudioIOConfig config, std::pmr::memory_resource* memory_resource)
    -> StatusValue<std::unique_ptr<AvbEntityAm824AafBridge>>
{
    auto storage = DescriptorStorage::create(std::span<uint8_t const>{config.descriptor_storage_blob});
    if (!storage) {
        return failure(storage.error());
    }
    auto plan = plan_bridge(config, *storage);
    if (!plan) {
        return failure(plan.error());
    }
    return success(std::make_unique<AvbEntityAm824AafBridge>(
        CreateKey{},
        std::move(config),
        std::move(plan->handler),
        plan->talker,
        plan->listener,
        plan->streams,
        plan->initial_clock_source,
        plan->crf_clock_source,
        memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource()));
}

AvbEntityAm824AafBridge::AvbEntityAm824AafBridge(
    CreateKey,
    AvbEntityAudioIOConfig config,
    EntityIdentityDescriptorHandler handler,
    StreamSpecs talker_specs,
    StreamSpecs listener_specs,
    Streams streams,
    uint16_t const initial_clock_source,
    std::optional<uint16_t> const crf_clock_source_index,
    std::pmr::memory_resource* memory_resource)
    : config_{std::move(config)}
    , streams_{streams}
    , mem_resource_{memory_resource}
    , aaf_out_((static_cast<size_t>(samples_per_packet_) + 1) * CHANNELS, 0.0F, mem_resource_)
    , am824_out_((static_cast<size_t>(samples_per_packet_) + 1) * CHANNELS, 0.0F, mem_resource_)
    , handler_{std::move(handler)}
    , kit_{
          config_,
          handler_,
          talker_specs,
          listener_specs,
          SAMPLE_RATE,
          initial_clock_source,
          crf_clock_source_index,
          media_clock_,
          last_gptp_ns_,
          /*audio_sink=*/nullptr,
          mem_resource_}
{
    connect_lanes();
}

AvbEntityAm824AafBridge::~AvbEntityAm824AafBridge()
{
    // Destructors must not throw; catch_or_status contains any exception from
    // stop() (and compiles to a plain call under -fno-exceptions). There is
    // nobody to hand the result to.
    (void)statusbar::catch_or_status(
        [&]() -> statusbar::Status {
            if (is_running()) {
                (void)stop();  // running (the line above): not running is all stop() refuses
            }
            return {};
        },
        std::errc::io_error);
}

void AvbEntityAm824AafBridge::connect_lanes()
{
    auto* const listener = kit_.listener();
    listener->set_consume(streams_.am824_in, [this](uint8_t ch, std::span<float const> s, uint64_t pts_ns, uint64_t) {
        am824_to_aaf_.on_channel(ch, s, static_cast<int64_t>(pts_ns));
    });
    listener->set_consume(streams_.aaf_in, [this](uint8_t ch, std::span<float const> s, uint64_t pts_ns, uint64_t) {
        aaf_to_am824_.on_channel(ch, s, static_cast<int64_t>(pts_ns));
    });
}

auto AvbEntityAm824AafBridge::start(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    // The media clock owns the presentation offset; assigned before the kit opens the TX slots
    // (its talker holds a reference to it).
    media_clock_ = ptpclient::MediaClockGenerator{ptpclient::MediaClockGenerator::Config{
        .sample_rate_hz = static_cast<double>(SAMPLE_RATE), .presentation_offset_ns = effective_presentation_offset_ns(config_)}};
    return kit_.start(reactor, now);
}

void AvbEntityAm824AafBridge::print_state() const
{
    logging::console().status(
        "State: supervisor={} gptp={} clock_source={} am824->aaf under={} over={} | aaf->am824 under={} over={}",
        logging::static_str(state_string()),
        logging::static_str(kit_.host().gptp_locked() ? "Locked" : "Unlocked"),
        kit_.active_clock_source(),
        am824_to_aaf_.underruns(),
        am824_to_aaf_.overruns(),
        aaf_to_am824_.underruns(),
        aaf_to_am824_.overruns());
    log_port_refusals(logging::console(), PORT_REFUSALS_IN_STATE, port_refusals());
}

void AvbEntityAm824AafBridge::process_audio(TimePoint const time, realtime::MonotonicRawClock::time_point const raw_now)
{
    auto const base_now_ns = static_cast<uint64_t>(time.time_since_epoch().count());
    uint64_t const packet_interval_ns = (static_cast<uint64_t>(samples_per_packet_) * 1'000'000'000ULL) / SAMPLE_RATE;
    for (size_t p = 0; p < config_.packets_per_wake; ++p) {
        tick(base_now_ns + (static_cast<uint64_t>(p) * packet_interval_ns), raw_now);
    }
}

void AvbEntityAm824AafBridge::tick(uint64_t const wake_ns, realtime::MonotonicRawClock::time_point const raw_now)
{
    last_gptp_ns_.store(static_cast<int64_t>(wake_ns), std::memory_order_relaxed);
    last_media_rate_ = kit_.media_rate(1.0);
    auto const emit = media_clock_.advance(wake_ns, last_media_rate_, samples_per_packet_);
    last_frames_ = std::min(static_cast<size_t>(emit.samples), aaf_out_.size() / CHANNELS);
    pull_lanes(wake_ns);
    transmit(emit, last_frames_, raw_now);
}

void AvbEntityAm824AafBridge::pull_lanes(uint64_t const wake_ns)
{
    am824_to_aaf_.pull(aaf_out_, last_frames_, wake_ns);    // the AM824 input's audio, for the AAF output
    aaf_to_am824_.pull(am824_out_, last_frames_, wake_ns);  // and the AAF input's, for the AM824 output
}

void AvbEntityAm824AafBridge::transmit(
    ptpclient::MediaClockGenerator::Emit const& tick, size_t const frames, realtime::MonotonicRawClock::time_point const raw_now)
{
    if (frames == 0) {
        return;
    }
    for (auto const& spec : kit_.talker_specs()) {
        auto* const slot = kit_.talker().slot_for(spec.index);
        auto const src = audio_for(spec.format.kind);
        if (slot != nullptr) {
            kit_.talker().transmit_if_due(
                *slot,
                tick,
                kit_.talker_should_transmit(spec.index, raw_now),
                frames,
                src.first(std::min(src.size(), frames * CHANNELS)));
        }
    }
    // The media thread logs nothing: what the port did not send goes with the next flush.
    (void)kit_.talker().flush_tx();
}

auto AvbEntityAm824AafBridge::audio_for(StreamKind const kind) const noexcept -> std::span<float const>
{
    switch (kind) {
        case StreamKind::am824:
            return am824_out_;
        case StreamKind::aaf:
            return aaf_out_;
        default:
            return {};
    }
}

}  // namespace statusbar::avb_entity
