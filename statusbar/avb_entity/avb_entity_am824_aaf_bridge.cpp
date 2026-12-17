// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// AvbEntityAm824AafBridge: the model check, the lanes and the media tick. See the header.

#include "statusbar/avb_entity/avb_entity_am824_aaf_bridge.hpp"

#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/status/catch_or_status.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <optional>
#include <span>
#include <utility>

namespace statusbar::avb_entity {

using atdecc::aem::DescriptorStorage;

namespace {

[[nodiscard]] auto is_audio(StreamSpec const& spec) -> bool
{
    return spec.format.kind == StreamKind::am824 || spec.format.kind == StreamKind::aaf;
}

/// Whether a lane carries @p rate: a whole number of samples a Class A packet, and no more than a block holds.
[[nodiscard]] auto lane_carries(uint32_t const rate) -> bool
{
    uint32_t const samples = rate / AvbEntityAm824AafBridge::CLASS_A_PACKETS_PER_SEC;
    return samples > 0 && samples <= BridgeLane::MAX_BLOCK_FRAMES && rate % AvbEntityAm824AafBridge::CLASS_A_PACKETS_PER_SEC == 0;
}

/// Whether every audio stream of @p specs runs at @p rate, the outputs with the bridge's channels.
[[nodiscard]] auto audio_agrees(StreamSpecs const& specs, uint32_t const rate, bool const outputs) -> bool
{
    return std::ranges::all_of(specs, [rate, outputs](StreamSpec const& spec) {
        bool const channels = !outputs || spec.format.channels == AvbEntityAm824AafBridge::CHANNELS;
        return !is_audio(spec) || (spec.format.sample_rate_hz == rate && channels);
    });
}

/// The rate the audio streams of @p listener run at: the first one's. 0 for none.
[[nodiscard]] auto audio_rate(StreamSpecs const& listener) -> uint32_t
{
    auto const audio = std::ranges::find_if(listener, is_audio);
    return audio != listener.end() ? audio->format.sample_rate_hz : 0;
}

/// A stream of the model, input or output: one stream, or the primary of a redundant pair (Milan v1.3
/// 8.2) and its secondary. The primary is the stream on AVB_INTERFACE 0, else the first.
struct BridgeStream
{
    uint16_t primary;
    std::optional<uint16_t> secondary{};
};
using BridgeStreams = sg14::inplace_vector<BridgeStream, MAX_ENTITY_STREAMS>;

/// The secondary of @p spec's redundant pair in @p specs when @p spec is its primary; nullptr when it has
/// no peer. talker_stream_specs() and listener_stream_specs() have checked that a stream's redundant peer
/// names it back (check_redundant_pairs).
[[nodiscard]] auto peer_of(StreamSpecs const& specs, StreamSpec const& spec) -> StreamSpec const*
{
    auto const peer = std::ranges::find_if(specs, [&spec](StreamSpec const& other) {
        return spec.redundant_peer == other.index && other.format.kind == spec.format.kind;
    });
    return peer != specs.end() ? &*peer : nullptr;
}

/// Whether @p spec is the primary of the pair it makes with @p peer.
[[nodiscard]] auto is_primary(StreamSpec const& spec, StreamSpec const& peer) -> bool
{
    if ((spec.avb_interface_index == 0) == (peer.avb_interface_index == 0)) {
        return spec.index < peer.index;
    }
    return spec.avb_interface_index == 0;
}

/// The streams of @p kind in @p specs, in the order of their indices, a redundant pair as one.
[[nodiscard]] auto streams_of(StreamSpecs const& specs, StreamKind const kind) -> BridgeStreams
{
    BridgeStreams found{};
    for (auto const& spec : specs) {
        auto const* const peer = spec.format.kind == kind ? peer_of(specs, spec) : nullptr;
        if (spec.format.kind != kind || (peer != nullptr && !is_primary(spec, *peer))) {
            continue;
        }
        found.push_back({.primary = spec.index, .secondary = peer != nullptr ? std::optional{peer->index} : std::nullopt});
    }
    return found;
}

/// The routes from @p inputs of format @p from to @p outputs, the first to the first, added to @p routes:
/// false, and the routes not all there, when their numbers differ or there is no room.
[[nodiscard]] auto add_routes(
    AvbEntityAm824AafBridge::Routes& routes, StreamKind const from, BridgeStreams const& inputs, BridgeStreams const& outputs)
    -> bool
{
    if (inputs.size() != outputs.size() || routes.size() + inputs.size() > routes.capacity()) {
        return false;
    }
    for (size_t i = 0; i < inputs.size(); ++i) {
        routes.push_back(
            {.from = from,
             .input = inputs[i].primary,
             .output = outputs[i].primary,
             .input_secondary = inputs[i].secondary,
             .output_secondary = outputs[i].secondary});
    }
    return true;
}

/// The routes of a model of these streams; none for a model the bridge does not run (create()).
[[nodiscard]] auto routes_of(StreamSpecs const& talker, StreamSpecs const& listener) -> AvbEntityAm824AafBridge::Routes
{
    AvbEntityAm824AafBridge::Routes routes{};
    uint32_t const rate = audio_rate(listener);
    bool const all =
        add_routes(routes, StreamKind::am824, streams_of(listener, StreamKind::am824), streams_of(talker, StreamKind::aaf)) &&
        add_routes(routes, StreamKind::aaf, streams_of(listener, StreamKind::aaf), streams_of(talker, StreamKind::am824));
    if (!all || !lane_carries(rate) || !audio_agrees(talker, rate, true) || !audio_agrees(listener, rate, false)) {
        routes.clear();
    }
    return routes;
}

/// The first route of @p routes from @p from; one of NO_STREAM to NO_STREAM when there is none.
[[nodiscard]] auto first_from(AvbEntityAm824AafBridge::Routes const& routes, StreamKind const from)
    -> AvbEntityAm824AafBridge::Route
{
    constexpr uint16_t NONE = AvbEntityAm824AafBridge::NO_STREAM;
    auto const found = std::ranges::find(routes, from, &AvbEntityAm824AafBridge::Route::from);
    return found != routes.end() ? *found : AvbEntityAm824AafBridge::Route{.from = from, .input = NONE, .output = NONE};
}

/// The CRF input of @p listener: one stream or a redundant pair; nullopt for a model with none or with several.
[[nodiscard]] auto crf_input(StreamSpecs const& listener) -> std::optional<BridgeStream>
{
    auto const crf = streams_of(listener, StreamKind::crf);
    return crf.size() == 1 ? std::optional{crf[0]} : std::nullopt;
}

/// The first route of @p routes from each format, and the CRF input.
[[nodiscard]] auto first_streams(AvbEntityAm824AafBridge::Routes const& routes, StreamSpecs const& listener)
    -> AvbEntityAm824AafBridge::Streams
{
    auto const am824 = first_from(routes, StreamKind::am824);
    auto const aaf = first_from(routes, StreamKind::aaf);
    auto const crf = crf_input(listener);
    return {
        .am824_in = am824.input,
        .aaf_in = aaf.input,
        .crf_in = crf ? std::optional{crf->primary} : std::nullopt,
        .am824_out = aaf.output,
        .aaf_out = am824.output,
        .am824_out_secondary = aaf.output_secondary,
        .aaf_out_secondary = am824.output_secondary,
        .am824_in_secondary = am824.input_secondary,
        .aaf_in_secondary = aaf.input_secondary,
        .crf_in_secondary = crf ? crf->secondary : std::nullopt};
}

/// The clock source located at the CRF input of @p listener; nullopt for none.
[[nodiscard]] auto crf_clock_source(DescriptorStorage const& storage, StreamSpecs const& listener) -> std::optional<uint16_t>
{
    auto const crf = crf_input(listener);
    return crf ? find_input_stream_clock_source(storage, crf->primary) : std::nullopt;
}

/// Everything the entity is made of that the blob decides.
struct BridgePlan
{
    EntityIdentityDescriptorHandler handler;
    StreamSpecs talker;
    StreamSpecs listener;
    AvbEntityAm824AafBridge::Routes routes;
    AvbEntityAm824AafBridge::Streams streams;
    uint32_t sample_rate;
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
    auto const routes = routes_of(*talker, *listener);
    if (routes.empty()) {
        return failure(std::errc::invalid_argument);
    }
    return BridgePlan{
        .handler = identity_handler(config, storage),
        .talker = *talker,
        .listener = *listener,
        .routes = routes,
        .streams = first_streams(routes, *listener),
        .sample_rate = audio_rate(*listener),
        .initial_clock_source = authored_clock_source(storage),
        .crf_clock_source = crf_clock_source(storage, *listener)};
}

}  // namespace

auto AvbEntityAm824AafBridge::create(AvbEntityAudioIOConfig config, std::pmr::memory_resource* memory_resource)
    -> StatusValue<std::unique_ptr<AvbEntityAm824AafBridge>>
{
    auto storage = DescriptorStorage::create(model_blob(config));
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
        plan->routes,
        plan->streams,
        plan->sample_rate,
        plan->initial_clock_source,
        plan->crf_clock_source,
        memory_resource != nullptr ? memory_resource : std::pmr::get_default_resource()));
}

AvbEntityAm824AafBridge::RouteLane::RouteLane(
    Route const& of, uint32_t const samples_per_packet, std::pmr::memory_resource* const memory)
    : route{of}  // Two packets may wait after a tick, at any rate.
    , lane{BridgeLane::Config{.max_fill_frames = 2 * static_cast<size_t>(samples_per_packet)}}
    , out((static_cast<size_t>(samples_per_packet) + 1) * CHANNELS, 0.0F, memory)
{}

AvbEntityAm824AafBridge::AvbEntityAm824AafBridge(
    CreateKey,
    AvbEntityAudioIOConfig config,
    EntityIdentityDescriptorHandler handler,
    StreamSpecs talker_specs,
    StreamSpecs listener_specs,
    Routes routes,
    Streams streams,
    uint32_t const sample_rate,
    uint16_t const initial_clock_source,
    std::optional<uint16_t> const crf_clock_source_index,
    std::pmr::memory_resource* memory_resource)
    : config_{std::move(config)}
    , routes_{routes}
    , streams_{streams}
    , sample_rate_{sample_rate}
    , mem_resource_{memory_resource}
    , lanes_{memory_resource}
    , handler_{std::move(handler)}
    , kit_{AvbEntityKit::Params{
          .config = config_,
          .handler = handler_,
          .talker_specs = talker_specs,
          .listener_specs = listener_specs,
          .sample_rate = sample_rate,
          .initial_clock_source = initial_clock_source,
          .crf_clock_source_index = crf_clock_source_index,
          .media_clock = media_clock_,
          .audio_sink = nullptr,
          .memory_resource = mem_resource_,
      }}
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
                // Nobody tells a destructor the time: the latest the control plane was told serves.
                (void)stop(kit_.host().last_told());  // running (the line above): not running is all stop() refuses
            }
            return {};
        },
        std::errc::io_error);
}

void AvbEntityAm824AafBridge::connect_lanes()
{
    for (auto const& route : routes_) {
        auto& lane = lanes_.emplace_back(route, samples_per_packet_, mem_resource_).lane;
        kit_.listener()->set_consume(
            route.input, [&lane](uint8_t const ch, std::span<float const> const s, uint64_t const pts_ns, uint64_t) {
                lane.on_channel(ch, s, static_cast<int64_t>(pts_ns));
            });
    }
}

auto AvbEntityAm824AafBridge::first_route(StreamKind const from) const noexcept -> size_t
{
    return static_cast<size_t>(std::ranges::distance(routes_.begin(), std::ranges::find(routes_, from, &Route::from)));
}

auto AvbEntityAm824AafBridge::lane(size_t const i) const noexcept -> BridgeLane const*
{
    return i < lanes_.size() ? &std::next(lanes_.begin(), static_cast<std::ptrdiff_t>(i))->lane : nullptr;
}

auto AvbEntityAm824AafBridge::out_frames(size_t const i) const noexcept -> std::span<float const>
{
    if (i >= lanes_.size()) {
        return {};
    }
    auto const& out = std::next(lanes_.begin(), static_cast<std::ptrdiff_t>(i))->out;
    return {out.data(), last_frames_ * CHANNELS};
}

auto AvbEntityAm824AafBridge::start(net::MessageReactor& reactor, TimePoint const now) -> Status
{
    // The media clock owns the presentation offset; assigned before the kit opens the TX slots
    // (its talker holds a reference to it).
    media_clock_ = ptpclient::MediaClockGenerator{ptpclient::MediaClockGenerator::Config{
        .sample_rate_hz = static_cast<double>(sample_rate_), .presentation_offset_ns = effective_presentation_offset_ns(config_)}};
    return kit_.start(reactor, now);
}

void AvbEntityAm824AafBridge::print_state() const
{
    logging::console().status(
        "State: supervisor={} gptp={} clock_source={}",
        logging::static_str(state_string()),
        logging::static_str(kit_.host().gptp_locked() ? "Locked" : "Unlocked"),
        kit_.active_clock_source());
    for (auto const& r : lanes_) {
        logging::console().status(
            "  {} input {} -> output {}: under={} over={}",
            logging::static_str(r.route.from == StreamKind::am824 ? "am824" : "aaf"),
            r.route.input,
            r.route.output,
            r.lane.underruns(),
            r.lane.overruns());
    }
    log_port_refusals(logging::console(), PORT_REFUSALS_IN_STATE, port_refusals());
}

void AvbEntityAm824AafBridge::process_audio(TimePoint const time, realtime::MonotonicRawClock::time_point const raw_now)
{
    auto const base_now_ns = static_cast<uint64_t>(time.time_since_epoch().count());
    uint64_t const packet_interval_ns = (static_cast<uint64_t>(samples_per_packet_) * 1'000'000'000ULL) / sample_rate_;
    for (size_t p = 0; p < config_.packets_per_wake; ++p) {
        uint64_t const wake_ns = base_now_ns + (static_cast<uint64_t>(p) * packet_interval_ns);
        tick(realtime::GptpClock0::from_ns(static_cast<int64_t>(wake_ns)), raw_now);
    }
}

void AvbEntityAm824AafBridge::tick(
    realtime::GptpClock0::time_point const wake, realtime::MonotonicRawClock::time_point const raw_now)
{
    kit_.tell_gptp_wake(wake);
    auto const rate = kit_.media_rate(ptpclient::MediaClockGenerator::Rate{});
    auto const emit = media_clock_.advance(wake, rate, samples_per_packet_);
    last_frames_ = std::min<size_t>(emit.samples, samples_per_packet_ + 1U);  // a buffer holds no more
    pull_lanes(wake);
    transmit(emit, last_frames_, raw_now);
}

void AvbEntityAm824AafBridge::pull_lanes(realtime::GptpClock0::time_point const wake)
{
    auto const wake_ns = static_cast<uint64_t>(realtime::GptpClock0::to_ns(wake));
    for (auto& r : lanes_) {
        r.lane.pull(r.out, last_frames_, wake_ns);
    }
}

void AvbEntityAm824AafBridge::transmit(
    ptpclient::MediaClockGenerator::Emit const& tick, size_t const frames, realtime::MonotonicRawClock::time_point const raw_now)
{
    if (frames == 0) {
        return;
    }
    for (auto const& spec : kit_.talker_specs()) {
        auto* const slot = kit_.talker().slot_for(spec.index);
        auto const src = audio_for(spec.index);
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

auto AvbEntityAm824AafBridge::audio_for(uint16_t const index) const noexcept -> std::span<float const>
{
    for (auto const& r : lanes_) {
        if (r.route.output == index || r.route.output_secondary == index) {
            return r.out;
        }
    }
    return {};
}

}  // namespace statusbar::avb_entity
