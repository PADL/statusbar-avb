// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_audio_plan.hpp"

#include "statusbar/avb_entity/avb_entity_identity.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/avtp/avtp.hpp"

#include <algorithm>
#include <system_error>

namespace statusbar::avb_entity {

using atdecc::aem::DescriptorStorage;

static_assert(
    MAX_CRF_TIMESTAMPS_PER_PACKET == TalkerStreams::MAX_CRF_TIMESTAMPS_PER_PDU,
    "the configuration's limit is the talker's: what create() lets through, open_stream() takes");

namespace {

/// The format this entity gives a stream of @p kind.
[[nodiscard]] auto fixed_stream_format(AvbEntityAudioIOConfig const& config, size_t channels, StreamKind kind) -> StreamFormatFields
{
    StreamFormatFields format{
        .kind = kind,
        .sample_rate_hz = ClassA96k::SAMPLE_RATE,
        .channels = static_cast<uint16_t>(channels),
        .bit_depth = kind == StreamKind::aaf ? ClassA96k::AAF_BIT_DEPTH : uint8_t{24},
        .aaf_format = ClassA96k::AAF_FORMAT};
    if (kind == StreamKind::crf) {
        // Milan 48 kHz audio-sample reference, pull x1.0: both 48 kHz and
        // 96 kHz clients lock to it; our 96 kHz audio rides as a 2x multiple.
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
[[nodiscard]] auto stream_specs_of(AvbEntityAudioIOConfig const& config, size_t const channels, StreamSpecs const& model)
    -> StreamSpecs
{
    StreamSpecs specs{};
    for (auto const& stream : model) {
        if (stream.format.kind != StreamKind::other) {
            (void)specs.try_push_back(
                StreamSpec{.index = stream.index, .format = fixed_stream_format(config, channels, stream.format.kind)});
        }
    }
    return specs;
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
    if (!talkers || !listeners) {
        return failure(!talkers ? talkers.error() : listeners.error());
    }
    size_t const channels = channels_from_storage(storage, 2);
    auto const listener_specs = stream_specs_of(config, channels, *listeners);
    // The CLOCK_DOMAIN's authored default selection, and the source its CRF input stands behind.
    return AudioIoPlan{
        .handler = identity_handler(config, storage, resource),
        .talker_specs = stream_specs_of(config, channels, *talkers),
        .listener_specs = listener_specs,
        .initial_clock_source = authored_clock_source(storage),
        .crf_clock_source = crf_input_clock_source(storage, listener_specs),
        .channels = channels};
}

}  // namespace statusbar::avb_entity
