#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The grandmaster ptp4l follows, for an entity's ADP and GET_AVB_INFO: ptp4l's management client
/// on the reactor, its state turned into the nanoavb::FollowedGrandmaster the gPTP handler takes.

#include "statusbar/nanoavb/nanoavb_components.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/ptpclient/ptpclient_management.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/status/status.hpp"

#include <cstdint>
#include <memory>
#include <optional>

namespace statusbar::avb_entity {

/// Whether @p state names a grandmaster in force: ptp4l follows another clock, or it is the
/// grandmaster itself with a port in MASTER. Its own clock while no port is MASTER (listening,
/// after a link change or at start) is none, as is everything while ptp4l is unreachable. With a
/// followed port (PtpManagementConfig::port_interface) that port alone decides, for its own link:
/// MASTER for its own clock; SLAVE, UNCALIBRATED, MASTER, PRE_MASTER or PASSIVE for another.
[[nodiscard]] auto ptp4l_has_grandmaster(ptpclient::PtpManagementState const& state) noexcept -> bool;

/// Whether ptp4l's @p state names a grandmaster an entity reports: another clock it follows, or its own while it
/// is grandmaster (ptp4l_has_grandmaster) and may be one, priority1 and clockClass below 255 (IEEE 802.1AS-2020
/// Clauses 8.6.2.1, 8.6.2.2; a clientOnly ptp4l keeps clockClass 255).
[[nodiscard]] auto ptp4l_names_grandmaster(ptpclient::PtpManagementState const& state) noexcept -> bool;

/// Whether ptp4l's @p state says what it has chosen: it answers, and has said every one of its ports' states
/// (DEFAULT_DATA_SET's numberPorts). Not settled (unreachable, or a fetch whose PORT_DATA_SETs are still
/// arriving one by one), a host keeps what it had.
[[nodiscard]] auto ptp4l_report_settled(ptpclient::PtpManagementState const& state) noexcept -> bool;

/// The gPTP state an AVB interface reports for ptp4l's @p state in @p domain, on the port the client follows
/// (none while ptp4l has no such port): the grandmaster ptp4l_names_grandmaster() gives, its own when ptp4l follows none, and its PATH_TRACE_LIST when that starts at the grandmaster, the last one
/// while a new grandmaster's is awaited, else the grandmaster then ptp4l's clock; no grandmaster otherwise. Its
/// clock_identity is ptp4l's (DEFAULT_DATA_SET), for AVB_INTERFACE, the clock a path ends at, and its instance_params
/// DEFAULT_DATA_SET's priorities and clockQuality (GRANDMASTER_SETTINGS_NP's once answered) with the followed port's
/// intervals, once both are known. For a host's nanoavb::SuppliedGptpState.
[[nodiscard]] auto gptp_state_for_ptp4l(ptpclient::PtpManagementState const& state, uint8_t domain) -> nanoavb::GptpState;

/// The grandmaster an entity reports for ptp4l's @p state in @p domain (IEEE 1722.1-2021 6.2.2.16:
/// the primary PTP instance's): the PARENT_DATA_SET's grandmaster, priorities and quality, and
/// CURRENT_DATA_SET's steps removed, while ptp4l_has_grandmaster(); none (an unset identity) otherwise.
[[nodiscard]] auto followed_grandmaster(ptpclient::PtpManagementState const& state, uint8_t domain) noexcept
    -> nanoavb::FollowedGrandmaster;

/// What one AVB interface's ptp4l says of its link, for GET_AVB_INFO (IEEE 1722.1-2021 7.4.40.2): the
/// peerMeanPathDelay and asCapable of the port it follows (PtpManagementConfig::port_interface). Each is
/// unknown while ptp4l is unreachable or has not told it; a ptp4l before 4.3 never tells asCapable.
struct Ptp4lLink
{
    std::optional<uint32_t> propagation_delay_ns{};
    std::optional<bool> as_capable{};
};

/// The link ptp4l's @p state describes: a delay below zero reads 0, one past 32 bits reads the most they hold.
[[nodiscard]] auto followed_link(ptpclient::PtpManagementState const& state) noexcept -> Ptp4lLink;

/// What one AVB interface's ptp4l says of its own PTP instance and of the port it follows, for the
/// AVB_INTERFACE descriptor (IEEE 1722.1-2021 7.2.8): the instance's clockIdentity, priorities, clockQuality
/// and domain from its DEFAULT_DATA_SET, and the port's number and message intervals. The descriptor then
/// agrees with what ptp4l sends in its Announce, whatever its configuration says, and with the identity at
/// the end of GET_AS_PATH where one ptp4l serves an interface whose MAC is not the one its identity is from.
struct Ptp4lInstance
{
    ieee::Eui64 clock_identity{};
    uint16_t port_number{1};  ///< the followed port's; 1 until ptp4l has named it
    uint8_t priority1{0};
    uint8_t clock_class{0};
    uint8_t clock_accuracy{0};
    uint16_t offset_scaled_log_variance{0};
    uint8_t priority2{0};
    uint8_t domain_number{0};
    std::optional<ptpclient::PortIntervals> intervals{};  ///< the followed port's, once ptp4l has told them

    auto operator==(Ptp4lInstance const&) const noexcept -> bool = default;
};

/// The default message intervals of IEEE 802.1AS-2020 (Sync 11.5.2.3, Announce 10.7.2.2, Pdelay_Req
/// 11.5.2.2), which stand for a port ptp4l has not described: 125 ms, 1 s and 1 s.
inline constexpr ptpclient::PortIntervals GPTP_DEFAULT_INTERVALS{
    .log_sync_interval = -3, .log_announce_interval = 0, .log_min_pdelay_req_interval = 0};

/// The instance ptp4l's @p state describes. None while ptp4l is unreachable or has not answered with its
/// DEFAULT_DATA_SET.
[[nodiscard]] auto followed_instance(ptpclient::PtpManagementState const& state) noexcept -> std::optional<Ptp4lInstance>;

/// The runtime fields of an AVB_INTERFACE on the NIC @p nic describes, with @p instance's in place of what
/// the NIC alone suggests: the clock identity, the port number and every gPTP field. The address stays
/// the NIC's, unset where the NIC's is not known. @p nic as it is with no instance.
[[nodiscard]] auto interface_runtime_with(
    nanoavb::AvbInterfaceRuntime const& nic, std::optional<Ptp4lInstance> const& instance) noexcept -> nanoavb::AvbInterfaceRuntime;

/// A measured link delay wanders a nanosecond or two from one reading to the next. Controllers hear of
/// it again once it has moved this far from what they last heard.
inline constexpr uint32_t LINK_DELAY_NOTIFY_NS = 50;

/// Whether controllers that last heard @p told are owed a GET_AVB_INFO notification for @p now (Milan
/// v1.3 Table 5.20: sent when the gPTP propagation delay or asCapable changes): asCapable differs, the
/// delay became known or unknown, or it moved LINK_DELAY_NOTIFY_NS or more.
[[nodiscard]] auto link_change_is_notified(Ptp4lLink const& told, Ptp4lLink const& now) noexcept -> bool;

/// A ptpclient::PtpManagementClient on the reactor that tells its owner each state it publishes,
/// with the instant of the reactor cycle that learnt it. The owner keeps a pointer to it: it stays
/// on the reactor until detach() (a client whose socket failed only stops polling), so the pointer
/// is good until then.
class Ptp4lGrandmasterPort final : public net::Pollable
{
  public:
    /// Called on the reactor thread with the cycle's instant and the client's state.
    using Target = sg14::inplace_function<void(int64_t now_ns, ptpclient::PtpManagementState const& state), 32>;

    /// The client for @p config (PtpManagementClient::create's errors: not_supported off Linux).
    [[nodiscard]] static auto create(ptpclient::PtpManagementConfig config, Target target)
        -> StatusValue<std::unique_ptr<Ptp4lGrandmasterPort>>;

    [[nodiscard]] auto state() const noexcept -> ptpclient::PtpManagementState const& { return client_->state(); }

    /// Tell nothing more; the reactor drops the port on its next cycle.
    void detach() noexcept;

    // -- Pollable --
    [[nodiscard]] auto fd() const noexcept -> int override;
    void on_ready(int64_t now_ns) override;
    void tick(int64_t now_ns) override;
    [[nodiscard]] auto finished() const noexcept -> bool override { return detached_; }

  private:
    explicit Ptp4lGrandmasterPort(Target target) noexcept;
    void tell(ptpclient::PtpManagementState const& state);

    std::unique_ptr<ptpclient::PtpManagementClient> client_;
    Target target_;
    int64_t now_ns_{0};
    bool detached_{false};
};

}  // namespace statusbar::avb_entity
