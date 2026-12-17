#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// The talker destination addresses of an entity built on AvbEntityHost
/// outside the kit (AvbEntityAm824IO, AvbEntityStereoIO), taken from MAAP as
/// the kit takes them.
///
/// Under "maap" (the default, an empty mode) the addresses come from the
/// IEEE 1722-2025 Annex B dynamic pool: MaapAddressAcquirer sets up at
/// start(), the Link Up begins the probing, and until the block is defended
/// the entity's first ENTITY_AVAILABLE is held (AvbEntityHost::hold_adp), its
/// talker streams send nothing (TalkerGate::note_address_pending), its Talker
/// Advertise waits (ready()) and a CONNECT_TX_COMMAND waits for the address
/// (NanoAvbAcmpTalker::set_address_ready; IEEE 1722.1-2021 8.2.2). Once the
/// block is defended the addresses are published to ACMP and the streams,
/// the ENTITY_AVAILABLE goes out and the Talker Advertise is declared.
/// Under "static" the configured addresses stand and nothing waits. Under
/// "maap" a MAAP socket that will not open fails start().

#include "statusbar/avb_entity/avb_entity_host.hpp"
#include "statusbar/avb_entity/avb_entity_maap.hpp"
#include "statusbar/avb_entity/avb_entity_reactor_time.hpp"
#include "statusbar/avb_entity/avb_entity_stream_spec.hpp"
#include "statusbar/avb_entity/avb_entity_talker_gate.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/avtp/avtp_maap_handler.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sg14/inplace_vector.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/status/status.hpp"

#include <cstdint>
#include <optional>
#include <span>
#include <string_view>
#include <system_error>
#include <utility>

namespace statusbar::avb_entity {

/// The address mode @p configured names: "maap" when it names none.
[[nodiscard]] inline auto effective_address_mode(std::string_view const configured) noexcept -> std::string_view
{
    return configured.empty() ? std::string_view{"maap"} : configured;
}

/// What HostTalkerAddresses::start() sets MAAP up with.
struct HostTalkerAddressesStart
{
    net::MessageReactor& reactor;
    std::string_view interface_name;
    ieee::Eui48 our_mac;    ///< the tie-break and half the seed (B.3.6.1)
    TalkerStreams& talker;  ///< the streams the addresses are published to
    std::span<uint16_t const> stream_indices;
    std::optional<int64_t> realtime_ns;  ///< the other half of the seed; none: the MAC alone
    sm::TimePoint now;
};

class HostTalkerAddresses
{
  public:
    /// Declare the Talker Advertise of the entity's streams, at the time given.
    using AdvertiseFn = sg14::inplace_function<void(sm::TimePoint), 32>;

    /// @p host and @p gate outlive this object.
    HostTalkerAddresses(AvbEntityHost& host, TalkerGate& gate) noexcept
        : host_{host}
        , gate_{gate}
    {}

    /// Take the addresses as @p mode says ("maap" or empty, or "static"),
    /// for the streams in @p setup, re-declaring through @p advertise each
    /// time a MAAP block is defended. Once per entity start(), after the
    /// control plane is up. Errors: invalid_argument for another mode; the
    /// MAAP set-up's.
    [[nodiscard]] auto start(std::string_view const mode, HostTalkerAddressesStart const& setup, AdvertiseFn advertise) -> Status
    {
        auto const effective = effective_address_mode(mode);
        if ((effective != "maap") && (effective != "static")) {
            host_.ctl_log().error("stream.address_mode: {} is neither maap nor static", logging::embed<16>(effective));
            return failure(std::make_error_code(std::errc::invalid_argument));
        }
        advertise_ = std::move(advertise);
        static_ = effective == "static";
        wire(setup.stream_indices);
        return effective == "maap" ? set_up_maap(setup) : success();
    }

    /// B.3.5.9 PortOperational!: before the host's Link Up. The first Link Up
    /// after a start, or after a Link Down, begins (again) the probing; a
    /// repeat while the link is up is not told to MAAP. While the addresses
    /// are not defended the host holds its first ENTITY_AVAILABLE.
    void on_link_up(sm::TimePoint const now)
    {
        if (!link_up_) {
            maap_.port_operational(now);
        }
        link_up_ = true;
        host_.hold_adp(!maap_.ready());
    }

    void on_link_down() noexcept { link_up_ = false; }

    /// Table B.7 Release!: the block is no longer defended and the streams
    /// wait for an address again. Once per entity stop(), after the data plane
    /// has stopped.
    void stop(sm::TimePoint const now)
    {
        maap_.stop(now);
        link_up_ = false;
    }

    /// The addresses are the streams' own: static, or a MAAP block defended.
    [[nodiscard]] auto ready() const noexcept -> bool { return maap_.ready(); }

    /// ready(), with no conflict reported to SRP since (Milan v1.3 4.3.3.1):
    /// what a CONNECT_TX waits for.
    [[nodiscard]] auto valid() const noexcept -> bool
    {
        return maap_.ready() && host_.components().msrp_handler.talker_addresses_valid();
    }

    /// The longest the loop may sleep at @p now_ns (reactor timebase) and
    /// still send the next MAAP probe or announce on time, at most @p max_ms.
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, int64_t const now_ns) const noexcept -> int
    {
        return avtp::MaapHandler::poll_timeout_ms(maap_.next_deadline_ns(), now_ns, max_ms);
    }
    /// poll_timeout_ms(max_ms, now_ns) told the reactor's clock as the time point @p now.
    [[nodiscard]] auto poll_timeout_ms(int const max_ms, sm::TimePoint const now) const noexcept -> int
    {
        return poll_timeout_ms(max_ms, reactor_ns(now));
    }

    /// The multicast groups the entity's RX joins at start: @p configured under
    /// "static" (entities that share the configured address hear each other with
    /// no controller), none under MAAP, whose address is nobody else's: what
    /// ACMP connects joins. After start().
    [[nodiscard]] auto groups_joined_at_start(std::span<ieee::Eui48 const> const configured) const noexcept
        -> std::span<ieee::Eui48 const>
    {
        return static_ ? configured : std::span<ieee::Eui48 const>{};
    }

    /// Whether a Link Up has been seen since start(), stop() or the last Link Down.
    [[nodiscard]] auto link_up() const noexcept -> bool { return link_up_; }

    /// The acquirer, for a test that drives its handler (wire_handler).
    [[nodiscard]] auto maap() noexcept -> MaapAddressAcquirer& { return maap_; }

  private:
    /// What waits for the addresses: the streams' transmit and a CONNECT_TX.
    void wire(std::span<uint16_t const> const stream_indices)
    {
        indices_.clear();
        for (auto const idx : stream_indices) {
            (void)indices_.try_push_back(idx);
        }
        host_.components().msrp_handler.set_talker_addresses_valid(true);  // a stop left them given up
        host_.components().acmp_talker.set_address_ready([this](uint16_t /*stream_index*/) { return valid(); });
        maap_.set_on_ready_changed([this](bool const ready) { note_pending(!ready); });
    }

    [[nodiscard]] auto set_up_maap(HostTalkerAddressesStart const& setup) -> Status
    {
        return maap_.setup(
            setup.reactor,
            setup.interface_name,
            setup.our_mac,
            host_.components(),
            setup.talker,
            indices_,
            host_.ctl_log(),
            [this](sm::TimePoint const time) { on_defended(time); },
            {},
            setup.now,
            {},
            setup.realtime_ns);
    }

    /// The block is defended and published: the ENTITY_AVAILABLE the Link Up
    /// held goes out, and the Talker Advertise names the MAAP addresses.
    void on_defended(sm::TimePoint const time)
    {
        host_.release_adp(time);
        if (host_.streams_up() && advertise_) {
            advertise_(time);
        }
    }

    void note_pending(bool const pending) noexcept
    {
        for (auto const idx : indices_) {
            gate_.note_address_pending(idx, pending);
        }
    }

    AvbEntityHost& host_;
    TalkerGate& gate_;
    MaapAddressAcquirer maap_{};
    AdvertiseFn advertise_{};
    sg14::inplace_vector<uint16_t, MAX_ENTITY_STREAMS> indices_{};
    bool link_up_{false};  ///< a Link Up seen since start(), stop() or the last Link Down
    bool static_{false};   ///< the mode start() was given is "static"
};

}  // namespace statusbar::avb_entity
