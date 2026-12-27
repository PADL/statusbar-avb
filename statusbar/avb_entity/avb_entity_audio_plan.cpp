// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_audio_plan.hpp"

#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/avtp/avtp.hpp"

#include <algorithm>
#include <limits>
#include <optional>
#include <ranges>
#include <system_error>

namespace statusbar::avb_entity {

using atdecc::aem::DescriptorStorage;

static_assert(
    MAX_CRF_TIMESTAMPS_PER_PACKET == TalkerStreams::MAX_CRF_TIMESTAMPS_PER_PDU,
    "the configuration's limit is the talker's: what create() lets through, open_stream() takes");

namespace {

/// The format this entity gives a stream of @p kind, its audio at @p sample_rate_hz.
[[nodiscard]] auto fixed_stream_format(
    AvbEntityAudioIOConfig const& config, size_t channels, StreamKind kind, uint32_t const sample_rate_hz) -> StreamFormatFields
{
    StreamFormatFields format{
        .kind = kind,
        .sample_rate_hz = sample_rate_hz,
        // In range: plan_of() refuses a count 16 bits do not hold (plan_refusal).
        .channels = static_cast<uint16_t>(channels),
        .bit_depth = kind == StreamKind::aaf ? ClassA96k::AAF_BIT_DEPTH : uint8_t{24},
        .aaf_format = ClassA96k::AAF_FORMAT};
    if (kind == StreamKind::crf) {
        // Milan 48 kHz audio-sample reference, pull x1.0: both 48 kHz and
        // 96 kHz clients lock to it; 96 kHz audio rides as a 2x multiple.
        format.crf_type = static_cast<uint8_t>(avtp::CrfType::audio_sample);
        format.crf_base_frequency_hz = AUDIO_CRF_BASE_FREQUENCY;
        format.crf_timestamp_interval = config.crf_timestamp_interval;
        // In range: create() refuses a cadence that is not (crf_cadence_fits).
        format.crf_timestamps_per_pdu = static_cast<uint8_t>(config.crf_timestamps_per_packet);
    }
    return format;
}

/// This entity's streams of one direction as a StreamSpec table for the
/// kit: each stream of @p model, at the model's index, in this entity's own
/// format for the stream's kind. The entity runs AM824, AAF and CRF streams,
/// and its model says which of them it has and where (the code is a menu,
/// the model is the selection): AM824@0, AAF@1, CRF@2 each way in the model
/// it ships with, AAF@0 and CRF@1 in one with no AM824. A stream of a kind
/// this entity does not run is left out.
[[nodiscard]] auto stream_specs_of(
    AvbEntityAudioIOConfig const& config, size_t const channels, StreamSpecs const& model, uint32_t const sample_rate_hz)
    -> StreamSpecs
{
    StreamSpecs specs{};
    for (auto const& stream : model) {
        if (stream.format.kind != StreamKind::other) {
            (void)specs.try_push_back(StreamSpec{
                .index = stream.index, .format = fixed_stream_format(config, channels, stream.format.kind, sample_rate_hz)});
        }
    }
    return specs;
}

[[nodiscard]] auto is_audio(StreamSpec const& stream) noexcept -> bool
{
    return (stream.format.kind == StreamKind::aaf) || (stream.format.kind == StreamKind::am824);
}

/// The one sample rate of every AAF and AM824 stream in @p talkers and @p listeners: nullopt when two
/// differ or one is not a rate this kind runs, ClassA96k::SAMPLE_RATE when there is none.
[[nodiscard]] auto model_sample_rate(StreamSpecs const& talkers, StreamSpecs const& listeners) -> std::optional<uint32_t>
{
    std::optional<uint32_t> rate;
    for (auto const* const specs : {&talkers, &listeners}) {
        for (auto const& stream : *specs | std::views::filter(is_audio)) {
            if ((!is_class_a_audio_rate(stream.format.sample_rate_hz)) || (rate && (*rate != stream.format.sample_rate_hz))) {
                return std::nullopt;
            }
            rate = stream.format.sample_rate_hz;
        }
    }
    return rate.value_or(ClassA96k::SAMPLE_RATE);
}

/// The clock source behind the CRF stream input of @p listener_specs (kit
/// phase 3c: the INPUT_STREAM source located at that STREAM_INPUT), where
/// the model has both.
[[nodiscard]] auto crf_input_clock_source(DescriptorStorage const& storage, StreamSpecs const& listener_specs)
    -> std::optional<uint16_t>
{
    auto const* const crf = std::ranges::find(listener_specs, StreamKind::crf, [](StreamSpec const& s) { return s.format.kind; });
    return crf != listener_specs.end() ? find_input_stream_clock_source(storage, crf->index) : std::nullopt;
}

/// The model's streams each way and their one sample rate.
struct ModelStreams
{
    StreamSpecs const& talkers;
    StreamSpecs const& listeners;
    uint32_t sample_rate_hz;
};

/// Why no entity is planned from @p config for a model of @p channels channels at @p sample_rate_hz:
/// the channels are more than the 16 bits a stream's format holds them in, the tunnel asked for
/// cannot carry them, or its redundant copy cannot be sent. Nothing when it can be planned.
[[nodiscard]] auto plan_refusal(AvbEntityAudioIOConfig const& config, size_t const channels, uint32_t const sample_rate_hz) noexcept
    -> std::optional<std::errc>
{
    if (channels > std::numeric_limits<uint16_t>::max()) {
        return std::errc::invalid_argument;
    }
    if (!udptun_packets_fit(config, channels, sample_rate_hz)) {
        return std::errc::message_size;
    }
    return udptun_redundancy_fits(config) ? std::nullopt : std::optional{std::errc::invalid_argument};
}

/// Every stream of @p specs is in a format a stream can be made in.
[[nodiscard]] auto formats_fit(StreamSpecs const& specs) noexcept -> bool
{
    return std::ranges::all_of(specs, [](StreamSpec const& spec) { return stream_frame_fits(spec.format); });
}

/// Every stream input of @p specs is in a format it can be opened in.
[[nodiscard]] auto inputs_fit(StreamSpecs const& specs) noexcept -> bool
{
    return std::ranges::all_of(specs, [](StreamSpec const& spec) { return stream_input_fits(spec.format); });
}

[[nodiscard]] auto plan_of(
    AvbEntityAudioIOConfig const& config,
    DescriptorStorage const& storage,
    std::pmr::memory_resource* const resource,
    ModelStreams const& model) -> StatusValue<AudioIoPlan>
{
    size_t const channels = channels_from_storage(storage, 2);
    if (auto const refusal = plan_refusal(config, channels, model.sample_rate_hz)) {
        return failure(std::make_error_code(*refusal));
    }
    auto const listener_specs = stream_specs_of(config, channels, model.listeners, model.sample_rate_hz);
    auto const talker_specs = stream_specs_of(config, channels, model.talkers, model.sample_rate_hz);
    // The model's channel count is refused here when a stream of it cannot be made
    // (stream_frame_fits, stream_input_fits). Past this, the count fits the 16 bits a format holds
    // it in, the octet an AM824 stream sends it in and the ten bits of an AAF one, each frame's
    // size fits 16 bits, and each channel of a stream input has a lane.
    if ((!inputs_fit(listener_specs)) || (!formats_fit(talker_specs))) {
        return failure(std::make_error_code(std::errc::invalid_argument));
    }
    // The CLOCK_DOMAIN's authored default selection, and the source its CRF input stands behind.
    return AudioIoPlan{
        .handler = identity_handler(config, storage, resource),
        .talker_specs = talker_specs,
        .listener_specs = listener_specs,
        .initial_clock_source = authored_clock_source(storage),
        .crf_clock_source = crf_input_clock_source(storage, listener_specs),
        .channels = channels,
        .sample_rate_hz = model.sample_rate_hz};
}

}  // namespace

auto checked_audio_storage(AvbEntityAudioIOConfig const& config) -> StatusValue<DescriptorStorage>
{
    if (!crf_cadence_fits(config)) {
        return failure(std::make_error_code(std::errc::invalid_argument));
    }
    return DescriptorStorage::create(model_blob(config));
}

auto plan_audio_io(
    AvbEntityAudioIOConfig const& config, DescriptorStorage const& storage, std::pmr::memory_resource* const resource)
    -> StatusValue<AudioIoPlan>
{
    auto const talkers = talker_stream_specs(storage, 0);
    auto const listeners = listener_stream_specs(storage, 0);
    if ((!talkers) || (!listeners)) {
        return failure(!talkers ? talkers.error() : listeners.error());
    }
    auto const rate = model_sample_rate(*talkers, *listeners);
    if (!rate) {
        return failure(std::make_error_code(std::errc::invalid_argument));
    }
    return plan_of(config, storage, resource, ModelStreams{.talkers = *talkers, .listeners = *listeners, .sample_rate_hz = *rate});
}

}  // namespace statusbar::avb_entity
