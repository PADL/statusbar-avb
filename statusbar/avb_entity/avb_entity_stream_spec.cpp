// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"

#include "statusbar/avb_entity/avb_entity_descriptor_helpers.hpp"
#include "statusbar/avtp/avtp_am824.hpp"
#include "statusbar/avtp/avtp_crf.hpp"
#include "statusbar/avtp/avtp_stream_format.hpp"

#include <algorithm>
#include <bit>
#include <limits>
#include <system_error>

namespace statusbar::avb_entity {

namespace {

using atdecc::aem::DescriptorStream;

/// The nsr bits of an AAF format word's second octet (IEEE 1722-2016 Clause 7.3.4).
constexpr uint8_t AAF_NSR_MASK = 0x0F;

/// The StreamSpec of descriptor @p index, @p desc.
auto spec_of(uint16_t const index, DescriptorStream const& desc) -> StreamSpec
{
    auto const format_word = desc.current_format.to_uint64();
    auto const peers = desc.used_redundant_streams();
    return StreamSpec{
        .index = index,
        .format_word = format_word,
        .format = decode_stream_format(format_word),
        .clock_domain_index = desc.clock_domain_index,
        .avb_interface_index = desc.avb_interface_index,
        .redundant_peer = peers.empty() ? std::nullopt : std::optional<uint16_t>{peers.front()}};
}

/// The AVB_INTERFACE descriptors of configuration @p config_idx: their indices are dense from 0.
auto avb_interface_count(atdecc::aem::DescriptorStorage const& storage, uint16_t const config_idx) -> size_t
{
    uint16_t count = 0;
    while (storage.get_descriptor(config_idx, atdecc::aem::DESCRIPTOR_AVB_INTERFACE, count).has_value()) {
        ++count;
    }
    return count;
}

/// Every stream of @p specs is on one of the @p interfaces AVB_INTERFACEs; a configuration with none (a model
/// that declares no AVB_INTERFACE) is not held to it.
auto streams_on_known_interfaces(StreamSpecs const& specs, size_t const interfaces) -> bool
{
    return (interfaces == 0) ||
        std::ranges::all_of(specs, [interfaces](StreamSpec const& s) { return s.avb_interface_index < interfaces; });
}

/// The format @p desc is in is one its stream is opened in: for a stream input, one whose channels
/// each have a lane.
auto current_format_fits(DescriptorStream const& desc, uint16_t const descriptor_type) -> bool
{
    auto const current = decode_stream_format(desc.current_format.to_uint64());
    return (descriptor_type == atdecc::aem::DESCRIPTOR_STREAM_INPUT) ? stream_input_fits(current) : stream_frame_fits(current);
}

/// Every format of @p desc, its current one and each it lists, is one a stream can be made in, and
/// the current one is one a stream of @p descriptor_type is opened in.
auto formats_fit(DescriptorStream const& desc, uint16_t const descriptor_type) -> bool
{
    bool fits = current_format_fits(desc, descriptor_type);
    for (size_t f = 0; fits && (f < desc.held_format_count()); ++f) {
        fits = stream_frame_fits(decode_stream_format(desc.stream_formats.at(f).to_uint64()));
    }
    return fits;
}

auto stream_table(atdecc::aem::DescriptorStorage const& storage, uint16_t const config_idx, uint16_t const descriptor_type)
    -> StatusValue<StreamSpecs>
{
    StreamSpecs specs{};
    for (uint16_t index = 0;; ++index) {
        auto const desc = load_descriptor<DescriptorStream>(storage, config_idx, descriptor_type, index);
        if (!desc) {
            break;  // first missing index terminates the table (blob indices are dense)
        }
        if (specs.size() == MAX_ENTITY_STREAMS) {
            // More streams than the data plane composes: refuse loudly rather
            // than silently shaping the entity smaller than its model claims.
            return failure(std::errc::result_out_of_range);
        }
        if (!formats_fit(*desc, descriptor_type)) {
            // A format whose frame is larger than 16 bits say is refused here, so that a frame size
            // made from any format of the table (tspec_frame_size) is the frame's own. So is a
            // stream input in a format of more channels than there are lanes.
            return failure(std::errc::invalid_argument);
        }
        specs.push_back(spec_of(index, *desc));
    }
    return success(specs);
}

auto stream_specs(atdecc::aem::DescriptorStorage const& storage, uint16_t const config_idx, uint16_t const descriptor_type)
    -> StatusValue<StreamSpecs>
{
    auto specs = stream_table(storage, config_idx, descriptor_type);
    if (!specs) {
        return specs;
    }
    if (!streams_on_known_interfaces(*specs, avb_interface_count(storage, config_idx))) {
        return failure(std::errc::invalid_argument);
    }
    if (auto const paired = check_redundant_pairs(*specs); !paired) {
        return failure(paired.error());
    }
    return specs;
}

/// The stream of @p specs whose index is @p index, or null.
auto find_spec(StreamSpecs const& specs, uint16_t const index) -> StreamSpec const*
{
    auto const found = std::ranges::find(specs, index, &StreamSpec::index);
    return found == specs.end() ? nullptr : &*found;
}

/// @p spec and its redundant_peer are a pair: the peer names it back, on another interface, in the same format.
auto pairs_with_its_peer(StreamSpecs const& specs, StreamSpec const& spec) -> bool
{
    auto const* const peer = find_spec(specs, *spec.redundant_peer);
    return (peer != nullptr) && (peer->redundant_peer == spec.index) && (peer->avb_interface_index != spec.avb_interface_index) &&
        (peer->format_word == spec.format_word);
}

}  // namespace

auto check_redundant_pairs(StreamSpecs const& specs) -> Status
{
    bool const paired = std::ranges::all_of(
        specs, [&specs](StreamSpec const& spec) { return (!spec.redundant_peer) || pairs_with_its_peer(specs, spec); });
    return paired ? success() : failure(std::errc::invalid_argument);
}

auto talker_stream_specs(atdecc::aem::DescriptorStorage const& storage, uint16_t const config_idx) -> StatusValue<StreamSpecs>
{
    return stream_specs(storage, config_idx, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT);
}

auto listener_stream_specs(atdecc::aem::DescriptorStorage const& storage, uint16_t const config_idx) -> StatusValue<StreamSpecs>
{
    return stream_specs(storage, config_idx, atdecc::aem::DESCRIPTOR_STREAM_INPUT);
}

namespace {

/// The TSpec frame of @p format at the Class A cadence with @p extra_samples
/// per channel over the nominal count: the classic headroom is one, Milan's
/// Table 4.4 is none.
auto tspec_frame_size(StreamFormatFields const& format, uint32_t const extra_samples) noexcept -> uint16_t
{
    switch (format.kind) {
        case StreamKind::aaf: {
            auto const per_pdu = aaf_samples_per_pdu(format);
            if (per_pdu == 0) {
                return 0;
            }
            auto const samples = per_pdu + extra_samples;
            return static_cast<uint16_t>(avtp::aaf_packet_size(format.aaf_format, format.channels, static_cast<uint16_t>(samples)));
        }
        case StreamKind::am824: {
            if (format.sample_rate_hz == 0) {
                return 0;
            }
            auto const samples = class_a_samples_per_packet(format.sample_rate_hz) + extra_samples;
            return static_cast<uint16_t>(
                avtp::am824_packet_size(static_cast<uint8_t>(format.channels), static_cast<uint8_t>(samples)));
        }
        case StreamKind::crf:
            return static_cast<uint16_t>(
                avtp::CrfPdu::HEADER_LENGTH + (static_cast<size_t>(format.crf_timestamps_per_pdu) * avtp::CrfPdu::TIMESTAMP_SIZE));
        case StreamKind::other:
        default:
            return 0;
    }
}

}  // namespace

auto stream_frame_fits(StreamFormatFields const& format) noexcept -> bool
{
    if (format.kind == StreamKind::am824) {
        // With no more channels than an octet holds, the largest AM824 frame is far below 16 bits.
        return format.channels <= std::numeric_limits<uint8_t>::max();
    }
    if (format.kind != StreamKind::aaf) {
        return true;
    }
    // At most 1023 samples a frame and one of headroom: the count fits 16 bits.
    auto const samples = static_cast<uint16_t>(aaf_samples_per_pdu(format) + 1);
    size_t const frame = avtp::aaf_packet_size(format.aaf_format, format.channels, samples);
    return (format.channels <= avtp::AafPdu::MAX_CHANNELS) && (frame <= std::numeric_limits<uint16_t>::max());
}

auto stream_input_fits(StreamFormatFields const& format) noexcept -> bool
{
    return stream_frame_fits(format) && (format.channels <= MAX_STREAM_INPUT_CHANNELS);
}

auto srp_max_frame_size(StreamFormatFields const& format) noexcept -> uint16_t
{
    return tspec_frame_size(format, 1);
}

auto milan_srp_max_frame_size(StreamFormatFields const& format) noexcept -> uint16_t
{
    return tspec_frame_size(format, 0);
}

namespace {

/// The largest srp_max_frame_size() of @p spec's current format and of each format its
/// STREAM_OUTPUT descriptor in configuration @p config_idx of @p storage lists.
auto largest_listed_frame(atdecc::aem::DescriptorStorage const& storage, uint16_t const config_idx, StreamSpec const& spec)
    -> uint16_t
{
    auto const desc = load_descriptor<DescriptorStream>(storage, config_idx, atdecc::aem::DESCRIPTOR_STREAM_OUTPUT, spec.index);
    size_t const listed = desc ? desc->held_format_count() : 0;
    uint16_t largest = srp_max_frame_size(spec.format);
    for (size_t f = 0; f < listed; ++f) {
        largest = std::max(largest, srp_max_frame_size(decode_stream_format(desc->stream_formats.at(f).to_uint64())));
    }
    return largest;
}

}  // namespace

auto largest_talker_frames(StreamSpecs const& specs, atdecc::aem::DescriptorStorage const& storage, uint16_t const config_idx)
    -> std::array<uint16_t, nanoavb::MAX_AVB_INTERFACES>
{
    std::array<uint16_t, nanoavb::MAX_AVB_INTERFACES> largest{};
    for (auto const& spec : specs) {
        auto& room = largest.at(std::min<size_t>(spec.avb_interface_index, largest.size() - 1U));
        room = std::max(room, largest_listed_frame(storage, config_idx, spec));
    }
    return largest;
}

auto common_audio_sample_rate(StreamSpecs const& specs, uint32_t const fallback_hz) -> StatusValue<uint32_t>
{
    uint32_t rate = 0;
    for (auto const& spec : specs) {
        if ((spec.format.kind != StreamKind::am824) && (spec.format.kind != StreamKind::aaf)) {
            continue;
        }
        if (spec.format.sample_rate_hz == 0) {
            return failure(std::errc::invalid_argument);  // unknown rate code in an audio format
        }
        if (rate == 0) {
            rate = spec.format.sample_rate_hz;
        } else if (rate != spec.format.sample_rate_hz) {
            // The data plane runs ONE media clock; mixed audio rates need
            // per-clock-domain timers (kit phase 3) before they can compose.
            return failure(std::errc::invalid_argument);
        }
    }
    if (rate == 0) {
        rate = fallback_hz;
    }
    if (rate == 0) {
        return failure(std::errc::no_message);  // no audio stream and no fallback
    }
    return success(rate);
}

auto aaf_format_at_rate(uint64_t const word, uint32_t const rate_hz) noexcept -> std::optional<uint64_t>
{
    auto const nsr = avtp::aaf_sample_rate_from_hz(rate_hz);
    if ((decode_stream_format(word).kind != StreamKind::aaf) || (!nsr)) {
        return std::nullopt;
    }
    auto fields = avtp::AafStreamFormat::from_u64(word);
    fields.nsr_field.set_bits(AAF_NSR_MASK, 0, static_cast<uint8_t>(*nsr));
    if (fields.samples_per_frame() != 0) {
        fields.packing.set_bits(
            avtp::AafStreamFormat::SAMPLES_MASK, avtp::AafStreamFormat::SAMPLES_SHIFT, aaf_table_samples_per_pdu(rate_hz));
    }
    return std::bit_cast<ieee::octlet_t>(fields).get();
}

auto with_format(StreamSpec const& spec, uint64_t const word) noexcept -> StreamSpec
{
    StreamSpec out = spec;
    out.format_word = word;
    out.format = decode_stream_format(word);
    return out;
}

auto find_stream(StreamSpecs const& specs, StreamKind const kind) noexcept -> std::optional<uint16_t>
{
    for (auto const& spec : specs) {
        if (spec.format.kind == kind) {
            return spec.index;
        }
    }
    return std::nullopt;
}

}  // namespace statusbar::avb_entity
