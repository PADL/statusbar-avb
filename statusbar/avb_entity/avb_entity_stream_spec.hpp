#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_stream_spec.hpp
/// @brief StreamSpec — the entity's stream topology derived from its blob
/// (Entity Construction Kit phase 1; see docs/ENTITY_CONSTRUCTION_KIT.md).
///
/// The declarative entity model already carries everything the data plane
/// needs to shape itself: each STREAM_INPUT/OUTPUT descriptor's
/// current_format word encodes the stream kind (AM824 / AAF / CRF), sample
/// rate, channel count, and CRF timing. Until now every entity re-typed that
/// information as C++ constants (stream index enums, per-class sample rates,
/// per-entity MSRP frame-size math) that had to agree with the blob by hand.
///
/// This header derives it instead:
///   - decode_stream_format()      — structured (not string) decode of one
///                                   IEEE 1722 stream-format word
///   - talker/listener_stream_specs() — the entity's stream table, one
///                                   StreamSpec per STREAM_OUTPUT/INPUT
///                                   descriptor in the blob
///   - srp_max_frame_size()        — the MSRP TSpec frame size implied by a
///                                   format at the Class A cadence
///   - common_audio_sample_rate()  — the single audio rate the data plane's
///                                   one media clock must run at, validated
///                                   across every audio stream in the table

#include "statusbar/atdecc/atdecc_descriptor_storage.hpp"
#include "statusbar/avtp/avtp_aaf.hpp"
#include "statusbar/avtp/avtp_am824.hpp"
#include "statusbar/avtp/avtp_am824_v1.hpp"
#include "statusbar/avtp/avtp_stream_common.hpp"
#include "statusbar/avtp/avtp_stream_format.hpp"
#include "statusbar/avtp/avtp_types.hpp"
#include "statusbar/nanoavb/nanoavb_base.hpp"
#include "statusbar/net/net_interface_info.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/srp/srp_capacity.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>
#include <string_view>

namespace statusbar::avb_entity {

/// The latest gPTP time a stream timestamp is made from or read as: just under 2^62 ns, in the
/// year 2116.
inline constexpr realtime::Nanoseconds MAX_STREAM_TIME{(int64_t{1} << 62U) - 1};
/// The most a stream's presentation shift may be, either way: 2^33 ns, 8.6 s.
inline constexpr realtime::Nanoseconds MAX_PRESENTATION_SHIFT{int64_t{1} << 33U};
/// The most an AVB interface's time offset may be, either way. Any two gPTP times up to
/// MAX_STREAM_TIME are less than this apart, bar the last 8.6 s.
inline constexpr realtime::Nanoseconds MAX_INTERFACE_TIME_OFFSET{(int64_t{1} << 62U) - MAX_PRESENTATION_SHIFT.count()};
// A time moved by the most of both still fits, so the sum made for each AVTPDU is not checked.
static_assert(
    (MAX_STREAM_TIME.count() + MAX_INTERFACE_TIME_OFFSET.count() + MAX_PRESENTATION_SHIFT.count()) ==
    std::numeric_limits<int64_t>::max());

/// Whether @p value is no further than @p most from zero, either way.
[[nodiscard]] constexpr auto is_within(realtime::Nanoseconds const value, realtime::Nanoseconds const most) noexcept -> bool
{
    return (value >= -most) && (value <= most);
}

/// Stream kind decoded from the format word's AVTP subtype byte.
enum class StreamKind : uint8_t
{
    am824,  ///< IEC 61883-6 AM824 (MBLA audio)
    aaf,    ///< AVTP Audio Format
    crf,    ///< Clock Reference Format (media clock, no audio payload)
    other,  ///< unrecognized subtype, or a 61883 format the kit does not carry (am824_format_supported)
};

[[nodiscard]] constexpr auto stream_kind_name(StreamKind kind) noexcept -> std::string_view
{
    switch (kind) {
        case StreamKind::am824:
            return "AM824";
        case StreamKind::aaf:
            return "AAF";
        case StreamKind::crf:
            return "CRF";
        case StreamKind::other:
        default:
            return "other";
    }
}

/// Whether @p kind carries audio (AAF or AM824): an audio stream may change between the two.
[[nodiscard]] constexpr auto is_audio_kind(StreamKind const kind) noexcept -> bool
{
    return kind == StreamKind::aaf || kind == StreamKind::am824;
}

/// Whether a stream of kind @p from may adopt a format of kind @p to: its own kind, or AAF and AM824
/// either way. CRF never changes kind.
[[nodiscard]] constexpr auto kind_change_allowed(StreamKind const from, StreamKind const to) noexcept -> bool
{
    return from == to || (is_audio_kind(from) && is_audio_kind(to));
}

/// Structured decode of one 8-byte IEEE 1722 stream-format word (the field
/// counterpart of avtp::stream_format_to_string). Audio kinds fill
/// sample_rate_hz/channels; AAF additionally fills aaf_format/bit_depth/
/// aaf_samples_per_frame; CRF fills the crf_* block.
struct StreamFormatFields
{
    StreamKind kind{StreamKind::other};
    uint32_t sample_rate_hz{0};  ///< audio kinds; 0 = unknown rate code
    uint16_t channels{0};        ///< audio kinds
    uint8_t bit_depth{0};        ///< AAF bit_depth byte; AM824 is fixed 24-in-32

    avtp::AafFormat aaf_format{avtp::AafFormat::user_specified};
    uint16_t aaf_samples_per_frame{0};  ///< 0 = unspecified by the format word

    uint8_t crf_type{0};
    uint16_t crf_timestamp_interval{0};
    uint8_t crf_timestamps_per_pdu{0};
    uint8_t crf_pull{0};
    uint32_t crf_base_frequency_hz{0};
};

/// An Ethernet frame's largest payload, its MAC client data (IEEE 802.3-2022 Clause 3.2.7).
inline constexpr size_t ETHERNET_PAYLOAD_MAX = 1500;

/// Whether an AM824 frame of @p channels at @p rate_hz fits the MTU: a class A packet's samples
/// and one more, as the talker may send (srp_max_frame_size).
[[nodiscard]] constexpr auto am824_frame_fits(uint32_t const channels, uint32_t const rate_hz) noexcept -> bool
{
    auto const samples = static_cast<uint8_t>((rate_hz / 8000U) + 1U);
    return avtp::am824_packet_size(static_cast<uint8_t>(channels), samples) <= ETHERNET_PAYLOAD_MAX;
}

/// Whether the kit carries @p format (IEEE 1722-2016 Annex I): IEC 61883-6 AM824 data, non-blocking,
/// MBLA only (DBS = MBLA count, no IEC 60958/MIDI/SMPTE), 32-192 kHz, 1 to Am824Pdu::MAX_CHANNELS in the MTU.
[[nodiscard]] constexpr auto am824_format_supported(avtp::Am824StreamFormat const& format) noexcept -> bool
{
    return format.is_61883_6() && format.evt() == 0 && avtp::am824_sfc_to_hz(format.sfc()) != 0 && format.non_blocking() &&
        !format.blocking() && format.label_iec_60958_cnt.get() == 0 && format.label_midi_cnt() == 0 &&
        format.label_smpte_cnt() == 0 && format.label_mbla_cnt.get() == format.dbs.get() && format.dbs.get() >= 1 &&
        format.dbs.get() <= avtp::Am824Pdu::MAX_CHANNELS && am824_frame_fits(format.dbs.get(), avtp::am824_sfc_to_hz(format.sfc()));
}

[[nodiscard]] constexpr auto decode_stream_format(uint64_t fmt) noexcept -> StreamFormatFields
{
    StreamFormatFields f{};
    auto const b = avtp::stream_format_bytes(fmt);
    switch (b[0]) {
        case avtp::AvtpSubtype::aaf: {
            auto const aaf = avtp::AafStreamFormat::from_u64(fmt);
            f.kind = StreamKind::aaf;
            f.sample_rate_hz = avtp::aaf_nsr_to_hz(aaf.nsr());
            f.aaf_format = static_cast<avtp::AafFormat>(aaf.format.get());
            f.bit_depth = aaf.bit_depth.get();
            f.channels = aaf.channels_per_frame();
            f.aaf_samples_per_frame = aaf.samples_per_frame();
            break;
        }
        case avtp::AvtpSubtype::iec_61883_iidc: {  // NOLINT(statusbar-block-statements) one AM824 header field per statement
            auto const am824 = avtp::Am824StreamFormat::from_u64(fmt);
            if (!am824_format_supported(am824)) {
                break;
            }
            f.kind = StreamKind::am824;
            f.sample_rate_hz = avtp::am824_sfc_to_hz(am824.sfc());
            f.channels = am824.dbs.get();
            f.bit_depth = 24;
            break;
        }
        case avtp::AvtpSubtype::crf: {
            f.kind = StreamKind::crf;
            f.crf_type = static_cast<uint8_t>((fmt >> 52) & 0x0FU);
            f.crf_timestamp_interval = static_cast<uint16_t>((fmt >> 40) & 0xFFFU);
            f.crf_timestamps_per_pdu = static_cast<uint8_t>((fmt >> 32) & 0xFFU);
            f.crf_pull = static_cast<uint8_t>((fmt >> 29) & 0x07U);
            f.crf_base_frequency_hz = static_cast<uint32_t>(fmt & 0x1FFFFFFFU);
            break;
        }
        default:
            break;
    }
    return f;
}

/// One stream endpoint of the entity, derived from a STREAM_INPUT/OUTPUT
/// descriptor. `index` is the descriptor index — identical to the ACMP
/// talker/listener unique id and to the entity's stream-index convention.
struct StreamSpec
{
    uint16_t index{0};
    uint64_t format_word{0};    ///< the descriptor's current_format, verbatim
    StreamFormatFields format;  ///< decoded current_format
    uint16_t clock_domain_index{0};
    uint16_t avb_interface_index{0};
    /// The other stream of the redundant pair this stream is one of (Milan
    /// v1.3 8.2): the descriptor's first redundant_streams entry, a stream of
    /// the same direction on the other AVB_INTERFACE. None for a stream with
    /// no redundant copy.
    std::optional<uint16_t> redundant_peer{};
};

/// Audio (AM824/AAF) streams per direction the data plane is sized for: 16
/// talker and 16 listener streams.
inline constexpr size_t MAX_ENTITY_AUDIO_STREAMS = 16;

/// Clock-reference (CRF) streams per direction beside the audio: one media
/// clock output (Milan v1.2 Section 7.3) and one media clock input per
/// CLOCK_DOMAIN, up to AvbEntityHost::MAX_CLOCK_DOMAINS domains.
inline constexpr size_t MAX_ENTITY_CRF_STREAMS = 4;

/// Upper bound on streams per direction the data plane composes. The blob may
/// declare more (the spec allows 65535); deriving specs from such a blob is an
/// error rather than a silent truncation. The build sets it (see
/// srp_capacity.hpp). What it sizes: docs/AVB_ENTITY_KIT.md.
inline constexpr size_t MAX_ENTITY_STREAMS = srp::MAX_ENTITY_STREAMS;

using StreamSpecs = sg14::inplace_vector<StreamSpec, MAX_ENTITY_STREAMS>;

/// The entity's talker (STREAM_OUTPUT) stream table for one configuration.
/// One StreamSpec per descriptor, in index order. Empty result = no talker
/// streams declared. Errors: result_out_of_range for more than
/// MAX_ENTITY_STREAMS streams; invalid_argument for a stream on an
/// AVB_INTERFACE the configuration does not have, or a redundant pair that is
/// not one (check_redundant_pairs()).
[[nodiscard]] auto talker_stream_specs(atdecc::aem::DescriptorStorage const& storage, uint16_t config_idx)
    -> StatusValue<StreamSpecs>;

/// Milan v1.3 8.2, IEEE 1722.1-2021 Table 7-8: each stream of @p specs with a
/// redundant_peer names a stream of @p specs that names it back, on another
/// AVB_INTERFACE, with the same current format (a SET_STREAM_FORMAT goes to
/// both, Milan v1.3 8.3.2.3.1). Errors: invalid_argument otherwise.
[[nodiscard]] auto check_redundant_pairs(StreamSpecs const& specs) -> Status;

/// The entity's listener (STREAM_INPUT) stream table for one configuration.
[[nodiscard]] auto listener_stream_specs(atdecc::aem::DescriptorStorage const& storage, uint16_t config_idx)
    -> StatusValue<StreamSpecs>;

/// AVB Class A wire cadence (packets per second per stream).
inline constexpr uint32_t CLASS_A_PACKETS_PER_SEC = 8000;

/// Audio samples per Class A packet at @p sample_rate_hz (12 @ 96k, 6 @ 48k):
/// the AM824 cadence, one packet per 125 us observation interval. AAF is not
/// sized this way, see aaf_samples_per_pdu.
[[nodiscard]] constexpr auto class_a_samples_per_packet(uint32_t sample_rate_hz) noexcept -> uint32_t
{
    return sample_rate_hz / CLASS_A_PACKETS_PER_SEC;
}

/// Audio sample frames per AAF AVTPDU at @p sample_rate_hz when the format
/// word does not say: IEEE 1722-2025 Table 18 (1722-2016 Table 17), the
/// recommended transmit intervals for a 125 us observation interval. The
/// 44.1 kHz family carries the 48 kHz family's count, 6/12/24, one AVTPDU
/// every ~136 us, not floor(rate/8000) = 5/11/22; every other rate is one
/// AVTPDU per observation interval. 0 for a rate the table does not have.
[[nodiscard]] constexpr auto aaf_table_samples_per_pdu(uint32_t sample_rate_hz) noexcept -> uint32_t
{
    switch (sample_rate_hz) {
        case 44'100:
            return 6;
        case 88'200:
            return 12;
        case 176'400:
            return 24;
        default:
            return sample_rate_hz / CLASS_A_PACKETS_PER_SEC;
    }
}

/// Audio sample frames per AAF AVTPDU for @p format: what its format word
/// names (1722-2025 I.2.4 samples_per_frame) when it names one, else the
/// Table 18 count for its rate. AAF frames are constant-size (1722-2025
/// 7.7), so this is both the talker's block and the TSpec's frame. 0 when
/// neither the word nor the table gives a count.
[[nodiscard]] constexpr auto aaf_samples_per_pdu(StreamFormatFields const& format) noexcept -> uint32_t
{
    return format.aaf_samples_per_frame != 0 ? format.aaf_samples_per_frame : aaf_table_samples_per_pdu(format.sample_rate_hz);
}

/// The byte Milan v1.3 Table 4.4 adds for a sampling clock a little faster than nominal, to the
/// frame after the minimum-size rule (step 3).
inline constexpr uint16_t MILAN_TSPEC_SPARE_BYTES = 1;
/// The most channels an AAF stream input decodes.
inline constexpr uint16_t MAX_AAF_INPUT_CHANNELS = 64;

/// Whether an AAF stream input opened as @p opened can be brought to the
/// format @p word: an AAF format with its "up to" bit clear that differs
/// from the opened one in channels_per_frame alone, and has from one channel
/// to MAX_AAF_INPUT_CHANNELS. The sample rate is the media clock's, and the
/// sample format, bit depth and samples per AVTPDU stay as the input was
/// opened; a format that changes one of them is not one this input takes.
/// The samples per AVTPDU are compared as aaf_samples_per_pdu() gives them:
/// an input opened from fields alone names no count, and its count is the
/// table's for its rate, which is the count a Milan Base format names.
[[nodiscard]] constexpr auto aaf_input_can_take(StreamFormatFields const& opened, uint64_t const word) noexcept -> bool
{
    auto const wanted = decode_stream_format(word);
    bool const both_aaf = (opened.kind == StreamKind::aaf) && (wanted.kind == StreamKind::aaf);
    bool const same_but_channels = (wanted.sample_rate_hz == opened.sample_rate_hz) && (wanted.aaf_format == opened.aaf_format) &&
        (wanted.bit_depth == opened.bit_depth) && (aaf_samples_per_pdu(wanted) == aaf_samples_per_pdu(opened));
    bool const channels_ok = (wanted.channels >= 1) && (wanted.channels <= MAX_AAF_INPUT_CHANNELS);
    return both_aaf && same_but_channels && channels_ok && (!avtp::AafStreamFormat::from_u64(word).ut());
}

/// Whether a stream can be made in @p format: its channels are a count its kind's packets hold (ten
/// bits in an AAF AVTPDU, the octet of an AM824 one), and its largest frame, with the one sample of
/// headroom srp_max_frame_size() adds, is a size 16 bits hold. A CRF format, and one of no kind this
/// entity runs, always is. For a format that is, srp_max_frame_size() and milan_srp_max_frame_size()
/// give the frame's own size and a stream is opened with the format's own channel count.
[[nodiscard]] auto stream_frame_fits(StreamFormatFields const& format) noexcept -> bool;

/// The most channels a stream input is opened with. A consumer is told which channel it is given by an
/// octet, the lane, so a channel past the 256th is one no consumer can be given.
inline constexpr uint16_t MAX_STREAM_INPUT_CHANNELS = 256;

/// Whether a stream input can be opened in @p format: a stream can be made in it (stream_frame_fits())
/// and each of its channels has a lane.
[[nodiscard]] auto stream_input_fits(StreamFormatFields const& format) noexcept -> bool;

/// The MSRP TSpec max_frame_size implied by @p format at the Class A cadence:
/// L2 payload bytes of the largest AVTP frame the stream can emit. Audio
/// kinds reserve one extra sample per channel over the nominal cadence — the
/// gPTP-paced media clock may emit nominal+1 samples on a wake. CRF is sized
/// exactly from its timestamps-per-PDU. Returns 0 for StreamKind::other or a
/// format with an unknown rate.
[[nodiscard]] auto srp_max_frame_size(StreamFormatFields const& format) noexcept -> uint16_t;

/// The largest AVTPDU a talker of @p specs on each AVB interface sends, under
/// any format its STREAM_OUTPUT lists in configuration @p config_idx of
/// @p storage (srp_max_frame_size: one sample of headroom): the room a frame
/// held for its departure needs. 0 for an interface with no talker. A stream
/// on an interface past nanoavb::MAX_AVB_INTERFACES counts for the last.
[[nodiscard]] auto largest_talker_frames(
    StreamSpecs const& specs, atdecc::aem::DescriptorStorage const& storage, uint16_t config_idx)
    -> std::array<uint16_t, nanoavb::MAX_AVB_INTERFACES>;

/// The MSRP TSpec max_frame_size for @p format under Milan v1.3: Table 4.4
/// sizes the frame exactly, AVTPDU header plus the nominal payload (AAF
/// PCM32 at 48 kHz is 24N + 24 for N channels, at 96 kHz 48N + 24, CRF with
/// one timestamp 28), with no extra sample; a +1 sample TSpec keeps some
/// 96 kHz and high-channel formats from fitting a Class A reservation. AM824
/// is not a Milan format (Table 6.3 lists AAF and CRF alone) and is sized
/// the same exact way. Returns 0 for StreamKind::other or an unknown rate.
[[nodiscard]] auto milan_srp_max_frame_size(StreamFormatFields const& format) noexcept -> uint16_t;

/// One stream's MSRP TSpec (IEEE 802.1Q 35.2.2.8.4).
struct TSpec
{
    uint16_t max_frame_size{0};       ///< L2 payload octets (MaxFrameSize)
    uint16_t max_interval_frames{1};  ///< frames per class measurement interval (MaxIntervalFrames)
    /// Octets the shaper adds to each frame after the minimum-size rule, not declared (Milan
    /// v1.3 Table 4.4 step 3: MILAN_TSPEC_SPARE_BYTES).
    uint16_t clock_drift_bytes{0};

    auto operator==(TSpec const&) const noexcept -> bool = default;
};

//
// A Talker's frames on the wire and its port's latency - IEEE 802.1Q-2022 Clause 35.2.2.8.6
//

/// Per-frame media overhead on an 802.3 port (802.1Q 35.2.2.8.3: 42 octets).
inline constexpr uint32_t VLAN_OVERHEAD = 4;  ///< the 802.1Q tag
inline constexpr uint32_t L2_OVERHEAD = 18;   ///< Ethernet header + FCS
inline constexpr uint32_t L1_OVERHEAD = 20;   ///< preamble + SFD + inter-packet gap
/// Avnu ProAV Bridge 9.1: count at least a 68-octet frame (before L1).
inline constexpr uint32_t MIN_L2_FRAME = 68;
/// Class measurement intervals as frames per second (125 us, 250 us).
inline constexpr uint32_t CLASS_A_INTERVALS_PER_SEC = 8000;
inline constexpr uint32_t CLASS_B_INTERVALS_PER_SEC = 4000;

/// The octets a stream frame occupies on the wire (Milan v1.3 Table 4.4): F = MaxFrameSize + 22,
/// at least 68, plus @p clock_drift_bytes (v1.3's step 3; v1.2 has it in MaxFrameSize), plus 20.
[[nodiscard]] constexpr auto wire_frame_size(uint16_t const max_frame_size, uint16_t const clock_drift_bytes = 0) noexcept
    -> uint32_t
{
    uint32_t frame = uint32_t{max_frame_size} + VLAN_OVERHEAD + L2_OVERHEAD;
    if (frame < MIN_L2_FRAME) {
        frame = MIN_L2_FRAME;
    }
    return frame + clock_drift_bytes + L1_OVERHEAD;
}

/// The MTU assumed for the interfering frame when the port's is unknown: a full-size 802.3 frame's MSDU.
inline constexpr uint32_t FALLBACK_MTU = 1500;

/// The octets @p tspec's frames of one class measurement interval occupy on the wire (wire_frame_size).
[[nodiscard]] constexpr auto interval_wire_octets(TSpec const& tspec) noexcept -> uint64_t
{
    return uint64_t{wire_frame_size(tspec.max_frame_size, tspec.clock_drift_bytes)} * tspec.max_interval_frames;
}

/// The wire propagation time a Talker counts, ns (IEEE 802.1Q-2022 Clause 35.2.2.8.6 item d).
inline constexpr uint32_t PROPAGATION_DELAY_NS = 500;

/// The egress port a Talker's AccumulatedLatency is for. 0 is unknown: 1000 Mbit/s, FALLBACK_MTU.
struct TalkerPort
{
    uint32_t link_mbps{0};
    uint32_t mtu{0};
    /// The SR class's measurement intervals a second (CLASS_A_INTERVALS_PER_SEC, CLASS_B_INTERVALS_PER_SEC).
    uint32_t intervals_per_sec{CLASS_A_INTERVALS_PER_SEC};
    /// A cbs shapes the class's queue at an idleSlope of its streams' bandwidth (IEEE 802.1Q-2022 Annex L).
    bool cbs{false};
};

/// @p octets' transmission time at @p link_mbps (0: 1000), ns, rounded up.
[[nodiscard]] constexpr auto wire_time_ns(uint64_t const octets, uint32_t const link_mbps) noexcept -> uint64_t
{
    uint64_t const mbps = link_mbps == 0 ? 1000 : link_mbps;
    return ((octets * 8000U) + mbps - 1) / mbps;
}

/// The time a cbs whose idleSlope is @p class_octets an interval needs to send @p queued of them, ns,
/// rounded up: their share of the interval.
[[nodiscard]] constexpr auto cbs_drain_ns(
    uint64_t const queued, uint64_t const class_octets, uint32_t const intervals_per_sec) noexcept -> uint64_t
{
    uint64_t const per_sec = class_octets * intervals_per_sec;
    return per_sec == 0 ? 0 : ((queued * 1'000'000'000U) + per_sec - 1) / per_sec;
}

/// A talker port's portTcMaxLatency for @p own_octets among its class's @p class_octets, ns, rounded up (IEEE 802.1Q-2022
/// Clause 35.2.2.8.6): a) the others at the link speed or a cbs's idleSlope; b) an MTU frame, then its own; d) propagation.
/// A class B stream on a port also running class A would add class A's queue to a), which is not counted.
[[nodiscard]] constexpr auto talker_port_latency_ns(
    TalkerPort const& port, uint64_t const class_octets, uint64_t const own_octets) noexcept -> uint32_t
{
    auto const interfering = static_cast<uint16_t>(std::min<uint32_t>(port.mtu == 0 ? FALLBACK_MTU : port.mtu, UINT16_MAX));
    uint64_t const others = class_octets - std::min(own_octets, class_octets);
    uint64_t const at_link = wire_frame_size(interfering) + own_octets + (port.cbs ? 0 : others);
    uint64_t const queue_ns = port.cbs ? cbs_drain_ns(others, class_octets, port.intervals_per_sec) : 0;
    return static_cast<uint32_t>(
        std::min<uint64_t>(wire_time_ns(at_link, port.link_mbps) + queue_ns + PROPAGATION_DELAY_NS, UINT32_MAX));
}

/// talker_port_latency_ns for a lone, unshaped stream of @p octets on @p interface_name: @p port's link speed
/// and MTU where nonzero, else the interface's as read now (Linux; elsewhere, and unknown, the fallbacks).
[[nodiscard]] inline auto interface_talker_latency_ns(std::string_view const interface_name, TalkerPort port, uint64_t const octets)
    -> uint32_t
{
#if defined(__linux__)
    port.link_mbps = port.link_mbps != 0 ? port.link_mbps : net::link_speed_mbps(interface_name).value_or(0);
    port.mtu = port.mtu != 0 ? port.mtu : net::interface_mtu(interface_name).value_or(0);
#else
    (void)interface_name;
#endif
    return talker_port_latency_ns(port, octets, octets);
}

/// The single audio sample rate shared by every AM824/AAF stream in @p specs
/// — the rate the entity's one media clock must run at. CRF streams don't
/// constrain it (a 48 kHz CRF base is routinely advertised under 96 kHz
/// audio). Errors when audio streams disagree or when no audio stream (and
/// no fallback) exists; @p fallback_hz is returned for CRF-only/empty tables
/// when nonzero.
[[nodiscard]] auto common_audio_sample_rate(StreamSpecs const& specs, uint32_t fallback_hz = 0) -> StatusValue<uint32_t>;

/// The AAF format word @p word at @p rate_hz: its nsr, and a samples_per_frame it names set to
/// the rate's aaf_table_samples_per_pdu(); sample format, depth and channels kept. nullopt for a
/// word that is not AAF or a rate with no nsr code (IEEE 1722-2016 Table 11).
[[nodiscard]] auto aaf_format_at_rate(uint64_t word, uint32_t rate_hz) noexcept -> std::optional<uint64_t>;

/// The StreamSpec @p spec with the format word @p word (decoded into its
/// fields); the index, clock domain and interface are kept.
[[nodiscard]] auto with_format(StreamSpec const& spec, uint64_t word) noexcept -> StreamSpec;

/// First stream of @p kind in the table, or nullopt. Replaces the per-entity
/// hardcoded index constants (AM824=0 / AAF=1 / CRF=2 style).
[[nodiscard]] auto find_stream(StreamSpecs const& specs, StreamKind kind) noexcept -> std::optional<uint16_t>;

/// The 32-bit symbol code of an authored symbol name — zlib/IEEE 802.3 CRC-32,
/// bit-identical to the blob generator (python/aemxml/flatten.py
/// symbol_to_code). Constexpr so `set_render("aux_out", ...)`-style
/// registrations hash at compile time.
[[nodiscard]] constexpr auto symbol_code(std::string_view name) noexcept -> uint32_t
{
    uint32_t crc = 0xFFFFFFFFU;
    for (char const c : name) {
        crc ^= static_cast<uint8_t>(c);
        for (int k = 0; k < 8; ++k) {
            crc = (crc >> 1U) ^ (0xEDB88320U & (0U - (crc & 1U)));
        }
    }
    return crc ^ 0xFFFFFFFFU;
}
// Golden vector: the committed tone blobs' "identify" CONTROL symbol.
static_assert(symbol_code("identify") == 0x12619917U);

/// Per-stream TX audio source: fill @p audio (interleaved, frames x channels
/// floats) for this media-clock tick. @p first_index is the media-clock
/// sample index of the first frame; @p pts_ns its presentation time.
/// Runs on the SCHED_FIFO media-timer thread: no allocation, no blocking.
/// Registered by blob symbol or stream index (the code is a menu, the model
/// is the selection: bindings for symbols the model omits stay inert).
using StreamRenderFn =
    sg14::inplace_function<void(std::span<float> audio, uint32_t frames, uint64_t first_index, uint64_t pts_ns), 64>;

/// Per-stream raw TX render: fill @p payload with exactly @p frames frames in the stream's wire layout
/// (AAF samples, or AM824 quadlets) for the packet at sample index @p first_index, time @p pts_ns.
/// Return false to send nothing. Same thread as StreamRenderFn.
using StreamRawRenderFn =
    sg14::inplace_function<bool(std::span<uint8_t> payload, uint32_t frames, uint64_t first_index, uint64_t pts_ns), 64>;

/// Per-stream RX audio consumer: one decoded channel of @p samples floats
/// with its reconstructed 64-bit presentation time. Runs on the reactor/RX
/// thread: keep it cheap and non-blocking.
using StreamConsumeFn =
    sg14::inplace_function<void(uint8_t channel, std::span<float const> samples, uint64_t pts_ns, uint64_t period_ns), 64>;

/// StreamConsumeFn with its times as avtp::Nanoseconds, the signed count the
/// stream contexts hand out: the presentation time of the channel's first
/// sample and the time between two samples, on the stream's timeline (gPTP
/// time on an AVB network). A stream may have a consumer of either form, or
/// one of each; both are handed every channel. Same thread and same rules as
/// StreamConsumeFn.
using StreamTimedConsumeFn = sg14::
    inplace_function<void(uint8_t channel, std::span<float const> samples, avtp::Nanoseconds pts, avtp::Nanoseconds period), 64>;

/// Per-stream CRF ingest: one received CRF timestamp (a gPTP media clock event time), its index in the
/// PDU, the local gPTP receive time, the PDU's mr bit (IEEE 1722-2016 Clause 10.4.3) and its source
/// generation (ListenerStreams::crf_source_for). Runs on the reactor/RX thread.
using StreamCrfFn = sg14::
    inplace_function<void(uint64_t crf_timestamp_ns, uint16_t index_in_pdu, int64_t rx_gptp_ns, bool mr, uint32_t source), 64>;

/// Per-stream media clock timestamps of an audio stream that counts its own samples: an AM824
/// input's valid avtp_timestamp (tv set), the gPTP time it gives @p sample_index, a free-running
/// count of the stream's samples that wraps at 2^32 (the SYT sample's data block count, IEEE
/// 1722-2016 Equation (7)). With the local gPTP receive time, the PDU's mr bit and the source
/// generation (ListenerStreams::set_media_timestamps). Runs on the reactor/RX thread.
using StreamMediaTimestampFn =
    sg14::inplace_function<void(uint64_t timestamp_ns, uint32_t sample_index, int64_t rx_gptp_ns, bool mr, uint32_t source), 64>;

/// One timestamp of a stream's media clock: of a CRF stream, or of an audio stream that counts its own
/// samples (AM824). Both times are gPTP time of the input's own AVB interface; those of a redundant pair,
/// which its primary's consumer is handed, are interface 0's.
struct StreamClockTimestamp
{
    realtime::GptpClock0::time_point event{};     ///< when the event it is of happens
    realtime::GptpClock0::time_point received{};  ///< when its AVTPDU was received
    uint32_t index{0};                            ///< CRF: its place in the AVTPDU; AM824: the sample's count, which wraps at 2^32
    bool mr{false};                               ///< the AVTPDU's mr bit (IEEE 1722-2016 Clause 10.4.3)
    uint32_t source{0};                           ///< the source generation (ListenerStreams::crf_source_for), never 0
};

/// Per-stream media clock timestamps, of a CRF or an AM824 input
/// (ListenerStreams::set_clock_timestamps). Runs on the reactor/RX thread.
using StreamClockFn = sg14::inplace_function<void(StreamClockTimestamp const&), 64>;

/// Told when a stream's timestamps are being kept from its media clock recovery because they are
/// uncertain: the stream's AVTPDUs carry tu, or it is the free-wheel time after the last that did
/// (Milan v1.3 4.4.2.3). The recovery holds the rate it has (CrfClockRecovery::hold). Runs on the
/// reactor/RX thread, once for each AVTPDU kept back.
using StreamHoldFn = sg14::inplace_function<void(), 64>;

}  // namespace statusbar::avb_entity
