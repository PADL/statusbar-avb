#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Two things a capture-reading tool needs before it can look at an AVTPDU: which
/// container the file is (classic pcap or pcapng, from its first four octets), and the
/// frame's inner ethertype and payload when the capture kept the 802.1Q tag that every
/// SR-class stream frame carries on the wire.

#include "statusbar/buffer/span_utils.hpp"
#include "statusbar/ieee/ieee_ethernet.hpp"
#include "statusbar/safe_arith/safe_arith.hpp"

#include <array>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <span>

namespace statusbar::avtp {

/// The container a capture file is in, by its first four octets.
enum class CaptureFormat : uint8_t
{
    unknown,
    pcap,    ///< classic libpcap: a1b2c3d4 (microsecond) or a1b23c4d (nanosecond), either byte order
    pcapng,  ///< pcapng: a Section Header Block, type 0a0d0d0a, palindromic by design
};

/// Classify a capture by its first four octets, as they lie in the file.
[[nodiscard]] inline auto capture_format_of(std::span<uint8_t const, 4> magic) noexcept -> CaptureFormat
{
    ieee::quadlet_t q{};
    span_load(q, magic);
    uint32_t const as_big_endian = q;
    switch (as_big_endian) {
        case 0x0A0D0D0AU:
            return CaptureFormat::pcapng;
        case 0xA1B2C3D4U:
        case 0xD4C3B2A1U:
        case 0xA1B23C4DU:
        case 0x4D3CB2A1U:
            return CaptureFormat::pcap;
        default:
            return CaptureFormat::unknown;
    }
}

/// An Ethernet payload after its 802.1Q tag, if it had one: the ethertype of the
/// protocol inside and the bytes after it, plus the tag for whoever wants the VID
/// or priority (not set when the frame was untagged).
struct InnerEthernetPayload
{
    uint16_t ethertype{};
    std::span<uint8_t const> payload;
    ieee::VlanTag vlan_tag{};
};

/// The tag a reader split off: the TPID it reported as the ethertype, the TCI it left
/// at the head of the payload.
[[nodiscard]] inline auto vlan_tag_from(uint16_t tpid, std::span<uint8_t const, 2> tci) noexcept -> ieee::VlanTag
{
    ieee::VlanTag tag{};
    tag.tpid = tpid;
    span_load(tag.tci, tci);
    return tag;
}

/// Look through an 802.1Q tag. A capture reader that splits the frame at the 14-octet
/// header reports a tagged frame's ethertype as the TPID (0x8100) and its payload as
/// TCI || inner ethertype || data; this hands back the inner pair, and an untagged
/// frame unchanged. A payload too short to hold a tag is also handed back unchanged.
[[nodiscard]] inline auto strip_vlan_tag(uint16_t ethertype, std::span<uint8_t const> payload) noexcept -> InnerEthernetPayload
{
    if ((ethertype != ieee::VlanTag::ETHERTYPE) || (payload.size() < ieee::VlanTag::LENGTH)) {
        return InnerEthernetPayload{.ethertype = ethertype, .payload = payload};
    }
    ieee::doublet_t inner{};
    span_load(inner, payload.subspan(2, 2));
    return InnerEthernetPayload{
        .ethertype = inner,
        .payload = payload.subspan(ieee::VlanTag::LENGTH),
        .vlan_tag = vlan_tag_from(ethertype, payload.first<2>())};
}

/// The latest capture timestamp a tool takes, in nanoseconds: 2^62, 146 years of the capture's
/// clock. A time up to it is a signed 64-bit count of nanoseconds with as much room again above
/// it for the intervals a tool adds to it.
inline constexpr int64_t CAPTURE_TIME_NS_MAX = int64_t{1} << 62;

/// The same limit in the microseconds a capture reader hands out.
inline constexpr uint64_t CAPTURE_TIME_US_MAX = static_cast<uint64_t>(CAPTURE_TIME_NS_MAX) / 1000;

/// A capture record's microsecond timestamp in nanoseconds. A pcapng record carries a 64-bit
/// timestamp, so the file can hold any number: nothing when it is past CAPTURE_TIME_US_MAX, and
/// the tool leaves that record out.
[[nodiscard]] constexpr auto capture_time_ns(uint64_t const timestamp_us) noexcept -> std::optional<int64_t>
{
    if (timestamp_us > CAPTURE_TIME_US_MAX) {
        return std::nullopt;
    }
    return static_cast<int64_t>(timestamp_us * 1000);
}

/// A gPTP timestamp's seconds and nanoseconds fields as one count of nanoseconds, or nothing when
/// the count is past what a signed 64 bits holds.
[[nodiscard]] constexpr auto gptp_fields_ns(uint64_t const seconds, uint32_t const nanoseconds) noexcept -> std::optional<int64_t>
{
    constexpr uint64_t NS_PER_SECOND = 1'000'000'000ULL;
    constexpr uint64_t MOST = static_cast<uint64_t>(std::numeric_limits<int64_t>::max());
    if ((!can_multiply(seconds, NS_PER_SECOND)) || (!can_add(seconds * NS_PER_SECOND, uint64_t{nanoseconds}))) {
        return std::nullopt;
    }
    uint64_t const ns = (seconds * NS_PER_SECOND) + nanoseconds;
    return (ns <= MOST) ? std::optional{static_cast<int64_t>(ns)} : std::nullopt;
}

/// What is added to a capture time to give the gPTP time: the time of a captured Follow_Up's
/// preciseOriginTimestamp less the capture time of its Sync.
/// @param gptp_seconds The timestamp's 48-bit seconds field, as captured.
/// @param gptp_nanoseconds The timestamp's 32-bit nanoseconds field, as captured.
/// @param sync_capture_us The capture time of the Sync, in microseconds.
/// @return Nothing when the capture time is past CAPTURE_TIME_US_MAX or the gPTP time is past
///         what a signed 64-bit count of nanoseconds holds: that Follow_Up sets no offset.
[[nodiscard]] constexpr auto capture_clock_offset_ns(
    uint64_t const gptp_seconds, uint32_t const gptp_nanoseconds, uint64_t const sync_capture_us) noexcept -> std::optional<int64_t>
{
    auto const gptp_ns = gptp_fields_ns(gptp_seconds, gptp_nanoseconds);
    auto const capture_ns = capture_time_ns(sync_capture_us);
    if ((!gptp_ns) || (!capture_ns)) {
        return std::nullopt;
    }
    // Neither time is below zero, so their difference is inside 64 bits.
    return *gptp_ns - *capture_ns;
}

/// A capture time moved by a clock offset (capture_clock_offset_ns()), in nanoseconds.
/// @return Nothing when the capture time is past CAPTURE_TIME_US_MAX, or the moved time is
///         before zero or past 64 bits: the tool leaves that record out.
[[nodiscard]] constexpr auto capture_time_with_offset_ns(uint64_t const capture_us, int64_t const offset_ns) noexcept
    -> std::optional<uint64_t>
{
    auto const capture_ns = capture_time_ns(capture_us);
    if ((!capture_ns) || (!can_add(*capture_ns, offset_ns)) || ((*capture_ns + offset_ns) < 0)) {
        return std::nullopt;
    }
    return static_cast<uint64_t>(*capture_ns + offset_ns);
}

}  // namespace statusbar::avtp
