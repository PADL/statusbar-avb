// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AvbEntityAm824AafBridge: the model check, the two lanes and the media tick. See the header.

#include "statusbar/avb_entity/avb_entity_am824_aaf_bridge.hpp"

#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/logging/logging.hpp"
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

/// The index of the one stream of @p kind in @p specs; nullopt for none or more than one.
[[nodiscard]] auto only_of(StreamSpecs const& specs, StreamKind const kind) -> std::optional<uint16_t>
{
    auto const count = std::ranges::count(specs, kind, [](StreamSpec const& spec) { return spec.format.kind; });
    auto const* const found = std::ranges::find(specs, kind, [](StreamSpec const& spec) { return spec.format.kind; });
    return count == 1 ? std::optional{found->index} : std::nullopt;
}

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

/// Whether a model of these streams is one the bridge runs: one AM824 and one AAF input and output
/// each, the audio at SAMPLE_RATE, the outputs with CHANNELS channels.
[[nodiscard]] auto is_bridge_shaped(StreamSpecs const& talker, StreamSpecs const& listener) -> bool
{
    bool const inputs = only_of(listener, StreamKind::am824).has_value() && only_of(listener, StreamKind::aaf).has_value();
    bool const outputs = only_of(talker, StreamKind::am824).has_value() && only_of(talker, StreamKind::aaf).has_value();
    return inputs && outputs && audio_agrees(talker, true) && audio_agrees(listener, false);
}

/// The stream indices of a model the bridge runs (is_bridge_shaped()), and at most one CRF input.
[[nodiscard]] auto bridge_streams(StreamSpecs const& talker, StreamSpecs const& listener)
    -> StatusValue<AvbEntityAm824AafBridge::Streams>
{
    if (!is_bridge_shaped(talker, listener)) {
        return failure(std::errc::invalid_argument);
    }
    return AvbEntityAm824AafBridge::Streams{
        .am824_in = *only_of(listener, StreamKind::am824),
        .aaf_in = *only_of(listener, StreamKind::aaf),
        .crf_in = only_of(listener, StreamKind::crf),
        .am824_out = *only_of(talker, StreamKind::am824),
        .aaf_out = *only_of(talker, StreamKind::aaf)};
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
    (void)statusbar::catch_or_status(
        [&]() -> statusbar::Status {
            if (is_running()) {
                (void)stop();
            }
            return {};
        },
        std::errc::io_error);
}

void AvbEntityAm824AafBridge::connect_lanes()
{
    auto* const listener = kit_.listener();
    listener->set_consume_timed(
        streams_.am824_in, [this](uint8_t ch, std::span<float const> s, avtp::Nanoseconds pts, avtp::Nanoseconds) {
            am824_to_aaf_.on_channel(ch, s, pts.count());
        });
    listener->set_consume_timed(
        streams_.aaf_in, [this](uint8_t ch, std::span<float const> s, avtp::Nanoseconds pts, avtp::Nanoseconds) {
            aaf_to_am824_.on_channel(ch, s, pts.count());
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
        std::span<float const> const src = spec.index == streams_.am824_out ? std::span<float const>{am824_out_}
            : spec.index == streams_.aaf_out                                ? std::span<float const>{aaf_out_}
                                                                            : std::span<float const>{};
        if (slot != nullptr) {
            kit_.talker().transmit_if_due(
                *slot,
                tick,
                kit_.talker_should_transmit(spec.index, raw_now),
                frames,
                src.first(std::min(src.size(), frames * CHANNELS)));
        }
    }
    (void)kit_.talker().flush_tx();
}

}  // namespace statusbar::avb_entity
