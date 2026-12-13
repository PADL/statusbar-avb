#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The gPTP facts an entity reports for an AVB interface, whatever tells them: ptp4l's management
/// socket (avb_entity_ptp4l_grandmaster.hpp) or the gPTP stack the entity runs beside, which tells
/// the host (AvbEntityHost::tell_gptp). Nothing here depends on a platform.

#include "statusbar/ieee/ieee.hpp"
#include "statusbar/nanoavb/nanoavb_aem_entity_handler.hpp"

#include <cstdint>
#include <optional>

namespace statusbar::avb_entity {

/// A gPTP port's message intervals, as logarithms of seconds (IEEE 802.1AS-2020 10.7.2).
struct GptpPortIntervals
{
    int8_t log_sync_interval{0};
    int8_t log_announce_interval{0};
    int8_t log_min_pdelay_req_interval{0};

    auto operator==(GptpPortIntervals const&) const noexcept -> bool = default;
};

/// The default message intervals of IEEE 802.1AS-2020 (Sync 11.5.2.3, Announce 10.7.2.2, Pdelay_Req
/// 11.5.2.2), which stand for a port the source has not described: 125 ms, 1 s and 1 s.
inline constexpr GptpPortIntervals GPTP_DEFAULT_INTERVALS{
    .log_sync_interval = -3, .log_announce_interval = 0, .log_min_pdelay_req_interval = 0};

/// What one AVB interface's gPTP says of its link, for GET_AVB_INFO (IEEE 1722.1-2021 7.4.40.2): the
/// path delay and asCapable of its port. Each is unknown until the source has told it: ptp4l's port
/// (a ptp4l before 4.3 never tells asCapable), or the stack the entity is told by.
struct GptpLink
{
    std::optional<uint32_t> propagation_delay_ns{};
    std::optional<bool> as_capable{};
};

/// What one AVB interface's gPTP says of its own PTP instance and of its port, for the
/// AVB_INTERFACE descriptor (IEEE 1722.1-2021 7.2.8): the instance's clockIdentity, priorities, clockQuality
/// and domain from its DEFAULT_DATA_SET, and the port's number and message intervals. The descriptor then
/// agrees with what ptp4l sends in its Announce, whatever its configuration says, and with the identity at
/// the end of GET_AS_PATH where one ptp4l serves an interface whose MAC is not the one its identity is from.
struct GptpInstance
{
    ieee::Eui64 clock_identity{};
    uint16_t port_number{1};  ///< its port's; 1 until the source has named it
    uint8_t priority1{0};
    uint8_t clock_class{0};
    uint8_t clock_accuracy{0};
    uint16_t offset_scaled_log_variance{0};
    uint8_t priority2{0};
    uint8_t domain_number{0};
    std::optional<GptpPortIntervals> intervals{};  ///< its port's, once the source has told them

    auto operator==(GptpInstance const&) const noexcept -> bool = default;
};

/// The runtime fields of an AVB_INTERFACE on the NIC @p nic describes, with @p instance's in place of what
/// the NIC alone suggests: the clock identity, the port number and every gPTP field. The address stays
/// the NIC's, unset where the NIC's is not known. @p nic as it is with no instance.
[[nodiscard]] auto interface_runtime_with(
    nanoavb::AvbInterfaceRuntime const& nic, std::optional<GptpInstance> const& instance) noexcept -> nanoavb::AvbInterfaceRuntime;

/// A measured link delay wanders a nanosecond or two from one reading to the next. Controllers hear of
/// it again once it has moved this far from what they last heard.
inline constexpr uint32_t LINK_DELAY_NOTIFY_NS = 50;

/// Whether controllers that last heard @p told are owed a GET_AVB_INFO notification for @p now (Milan
/// v1.3 Table 5.20: sent when the gPTP propagation delay or asCapable changes): asCapable differs, the
/// delay became known or unknown, or it moved LINK_DELAY_NOTIFY_NS or more.
[[nodiscard]] auto link_change_is_notified(GptpLink const& told, GptpLink const& now) noexcept -> bool;

}  // namespace statusbar::avb_entity
