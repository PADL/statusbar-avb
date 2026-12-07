#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_talker_latency.hpp
/// @brief The AccumulatedLatency a stream output starts its Talker attribute with.
///
/// IEEE 802.1Q-2022 35.2.2.8.6: "The initial value sent by the Talker is set to
/// portTcMaxLatency", the port's worst-case latency for the stream's traffic class, and "its
/// value is increased by each Bridge as the Talker Declaration propagates through the network".
/// The portTcMaxLatency of a hop "is equal to the sum of the following":
///   a) "the time required to empty the queue in which frames of that priority are placed, if
///      that queue and all higher priority queues are full": for a talker, every frame its
///      stream outputs of the class send in one class measurement interval, the stream's own
///      among them;
///   b) "the time required to transfer one lower priority frame of maximum size that could have
///      just started transmitting";
///   c) "the worst-case time required" inside the device to bring a frame to the output queue;
///   d) "the time required for the first bit of the frame to propagate from the output port to
///      the receiving device";
///   e) "the time required to wait for the media to become available", none on a full duplex
///      link.
/// A controller compares the value a listener registers with the stream's Max Transit Time
/// (Milan v1.3 5.4.2.10.2), so a talker that declares 0 leaves its own share out of that sum.
///
/// Pure arithmetic: the entity is told the link's speed (AvbEntityKit::tell_link_speed) and
/// configures its own share c).

#include <algorithm>
#include <cstdint>
#include <limits>

namespace statusbar::avb_entity {

/// What a TSpec's MaxFrameSize leaves out (IEEE 802.1Q-2022 35.2.2.8.4) and the wire carries
/// with each frame: preamble and start delimiter (8 octets), MAC header (14), VLAN tag (4),
/// frame check sequence (4) and interframe gap (12).
inline constexpr uint32_t SRP_PER_FRAME_OVERHEAD_OCTETS = 42;

/// A VLAN-tagged frame of maximum size (1522 octets) with its preamble, start delimiter and
/// interframe gap: share b).
inline constexpr uint32_t MAX_INTERFERING_FRAME_OCTETS = 1542;

/// The slowest link a Milan stream runs on (a design goal of Milan v1.3 is "operation on links
/// with speeds at or above 100 Mbps"): the speed taken while the entity has been told none, so that the latency
/// is never declared too small.
inline constexpr uint32_t SLOWEST_STREAM_LINK_MBPS = 100;

/// The SR class A measurement interval (IEEE 802.1Q-2022 34.4). Under a cbs at the class's reservation
/// (Annex L) the frames the class queues in one interval leave over that interval, not at the link speed.
inline constexpr uint32_t CLASS_A_MEASUREMENT_INTERVAL_NS = 125'000;

/// Share d) on a copper link: over 800 ns of propagation delay the link is not asCapable
/// (Milan v1.3 4.2.6.1.1, neighborPropDelayThresh) and carries no stream.
inline constexpr uint32_t MAX_LINK_PROPAGATION_NS = 800;

/// The default of share c): one Class A measurement interval. A frame the talker hands over in
/// one 125 us interval is queued before the next interval's, or the stream would not keep its
/// class. It is a bound taken, not one measured; an entity that knows its own sets it.
inline constexpr uint32_t DEFAULT_TALKER_INTERNAL_LATENCY_NS = 125'000;

/// The time @p octets take on a link of @p link_mbps, in nanoseconds, rounded up. A speed of 0
/// is taken as SLOWEST_STREAM_LINK_MBPS.
[[nodiscard]] constexpr auto link_time_ns(uint64_t const octets, uint32_t const link_mbps) noexcept -> uint64_t
{
    uint64_t const mbps = link_mbps != 0 ? link_mbps : SLOWEST_STREAM_LINK_MBPS;
    return ((octets * 8'000U) + mbps - 1U) / mbps;
}

/// The octets one stream puts on the wire in a class measurement interval: @p max_interval_frames
/// frames of @p max_frame_size, each with what MaxFrameSize leaves out.
[[nodiscard]] constexpr auto stream_interval_octets(uint16_t const max_frame_size, uint16_t const max_interval_frames) noexcept
    -> uint32_t
{
    return (uint32_t{max_frame_size} + SRP_PER_FRAME_OVERHEAD_OCTETS) * max_interval_frames;
}

/// A talker's port as 35.2.2.8.6 sums it.
struct TalkerPortLatency
{
    /// The link's speed in Mbit/s; 0 for one not known (SLOWEST_STREAM_LINK_MBPS is taken).
    uint32_t link_mbps{0};
    /// Share a): stream_interval_octets() of every stream output of the class on the port.
    uint32_t class_interval_octets{0};
    /// Share c).
    uint32_t internal_ns{DEFAULT_TALKER_INTERNAL_LATENCY_NS};
    /// Share d).
    uint32_t propagation_ns{MAX_LINK_PROPAGATION_NS};
    /// A cbs shapes the class's queue at its reservation: share a) is the class measurement
    /// interval the queue drains over, or the link time where that is longer.
    bool cbs{false};
};

/// portTcMaxLatency of @p port in nanoseconds: what each of its stream outputs declares as
/// AccumulatedLatency. A sum past 32 bits is declared as the largest value the field holds.
[[nodiscard]] constexpr auto port_tc_max_latency_ns(TalkerPortLatency const& port) noexcept -> uint32_t
{
    uint64_t const at_link = link_time_ns(port.class_interval_octets, port.link_mbps);
    uint64_t const queued = port.cbs ? std::max<uint64_t>(at_link, CLASS_A_MEASUREMENT_INTERVAL_NS) : at_link;
    uint64_t const interfering = link_time_ns(MAX_INTERFERING_FRAME_OCTETS, port.link_mbps);
    uint64_t const sum = queued + interfering + port.internal_ns + port.propagation_ns;
    return static_cast<uint32_t>(std::min<uint64_t>(sum, std::numeric_limits<uint32_t>::max()));
}

}  // namespace statusbar::avb_entity
