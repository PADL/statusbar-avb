#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// What an entity of the Class A audio kind is built from that its model decides: the stream tables,
/// each stream in the format this kind gives its kind of stream at the model's sample rate, the clock
/// sources, the channel count and the sample rate. The audio entity and the tones entity both plan
/// from it, so the same model makes the same streams in both.

#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_egress.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_format.hpp"
#include "statusbar/avb_entity/avb_entity_udptun_ingest.hpp"
#include "statusbar/status/status.hpp"

#include <cstddef>
#include <cstdint>
#include <memory_resource>
#include <optional>

namespace statusbar::avb_entity {

/// CRF (media-clock reference) base frequency. Milan mandates a 48 kHz CRF media clock; 48 kHz and
/// 96 kHz clients both lock to it. Each CRF timestamp covers the audio's sample rate /
/// AUDIO_CRF_BASE_FREQUENCY audio samples: 1 at 48 kHz, 2 at 96 kHz.
inline constexpr uint32_t AUDIO_CRF_BASE_FREQUENCY = 48000;
static_assert((ClassA96k::SAMPLE_RATE % AUDIO_CRF_BASE_FREQUENCY) == 0, "CRF base must divide the audio sample rate");

/// Whether @p rate_hz is a sample rate this kind runs: a whole number of samples in each Class A
/// packet (8,000 a second) and in each CRF timestamp's period.
[[nodiscard]] constexpr auto is_class_a_audio_rate(uint32_t const rate_hz) noexcept -> bool
{
    return (rate_hz != 0) && ((rate_hz % ClassA96k::CLASS_A_PACKETS_PER_SEC) == 0) && ((rate_hz % AUDIO_CRF_BASE_FREQUENCY) == 0);
}

/// Everything the entity is built from that the descriptor blob decides.
struct AudioIoPlan
{
    EntityIdentityDescriptorHandler handler;
    StreamSpecs talker_specs;
    StreamSpecs listener_specs;
    uint16_t initial_clock_source;
    std::optional<uint16_t> crf_clock_source;
    size_t channels;
    /// The model's audio sample rate: every AAF and AM824 stream it declares, each way, runs at it.
    uint32_t sample_rate_hz;
};

/// The descriptor storage of a configuration an entity can be made from: its CRF cadence is one a
/// stream can have (crf_cadence_fits; invalid_argument otherwise, before the value is cut to the
/// stream format's narrower field) and its blob parses.
[[nodiscard]] auto checked_audio_storage(AvbEntityAudioIOConfig const& config) -> StatusValue<atdecc::aem::DescriptorStorage>;

/// Whether the tunnel @p config asks for can carry an entity of @p channels channels at
/// @p sample_rate_hz: the packets its ingest makes fit the ingest's buffer when the ingest is asked for
/// (udptun_enable, udptun_ingest_config()), and the packets its egress looks for fit a slot when the
/// egress is (udptun_egress, udptun_egress_config()). A tunnel that is not asked for fits any entity.
[[nodiscard]] inline auto udptun_packets_fit(
    AvbEntityAudioIOConfig const& config, size_t const channels, uint32_t const sample_rate_hz) noexcept -> bool
{
    auto const ingest = udptun_ingest_config(channels, udptun_ingest_frames(config.udptun_frames_per_packet), sample_rate_hz);
    auto const egress = udptun_egress_config(
        {.channels = channels,
         .frames = udptun_egress_frames(config.udptun_frames_per_packet),
         .sample_rate_hz = sample_rate_hz,
         .wcl_ns = config.udptun_wcl_ns});
    bool const ingest_fits = (!config.udptun_enable) || ingest.has_value();
    bool const egress_fits = (!config.udptun_egress) || egress.has_value();
    return ingest_fits && egress_fits;
}

/// Whether the redundant copy @p config asks of the tunnel's ingest can be sent: none is asked for, or
/// udptun_temporal_shift_ms is a time a copy can be held back by (udptun_redundant_depth()).
[[nodiscard]] inline auto udptun_redundancy_fits(AvbEntityAudioIOConfig const& config) noexcept -> bool
{
    bool const asked_for = config.udptun_enable && config.udptun_redundant;
    return (!asked_for) || udptun_redundant_depth(config.udptun_temporal_shift_ms, 1).has_value();
}

/// The plan of @p config's entity from @p storage: each stream of the model, at the model's index, in
/// this kind's own format for the stream's kind (AM824, AAF or CRF; a stream of another kind is left
/// out) at the model's sample rate, the CLOCK_DOMAIN's authored clock source, the one its CRF input
/// stands behind, the channel count and the sample rate. invalid_argument when the model's audio
/// streams differ in rate or declare one this kind does not run (is_class_a_audio_rate); a model with
/// no audio stream runs at ClassA96k::SAMPLE_RATE. message_size when @p config asks for a tunnel whose
/// packets, udptun_frames_per_packet frames of the model's channels, do not fit (udptun_packets_fit),
/// and invalid_argument when its redundant copy cannot be sent (udptun_redundancy_fits) or the model's
/// stream port has more channels than a stream of one of its kinds can be made with (stream_frame_fits).
/// The descriptor handler's run-time tables take their room from @p resource.
[[nodiscard]] auto plan_audio_io(
    AvbEntityAudioIOConfig const& config,
    atdecc::aem::DescriptorStorage const& storage,
    std::pmr::memory_resource* resource = std::pmr::get_default_resource()) -> StatusValue<AudioIoPlan>;

}  // namespace statusbar::avb_entity
