#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// @file avb_entity_stream_port.hpp
/// @brief StreamPort: the one Ethernet port an entity's AVTP streams go
/// through, with the backend chosen at runtime.
///
/// The entity's talker sends from the media-timer thread and its listener
/// receives on the reactor or an RT RX timer: two threads on one port.
/// AnyEthernetPort says whether the backend it opened can take that
/// (rawnet: two sockets, yes) or not (the ring backends share state
/// between the two sides). This class carries that answer as a lock that
/// is taken only when it is needed, so the rawnet path - the default, and
/// what the entities have always run on - pays nothing for the ring
/// backends' constraint, and the ring backends are correct. The lock is a
/// plain spin: it assumes the two sides run on different cores, as the
/// media timer and the RX drain do on the rigs this is for. A holder that
/// shares a core with a SCHED_FIFO waiter would be spun against until the
/// kernel's RT throttling let it run.
///
/// Guard holds that lock for the shortest stretch that is still right: a
/// tx_start/tx_commit pair, or an rx_start/copy/rx_release triple. The
/// listener copies each frame out under the guard and decodes it outside,
/// so the media timer never waits on a decode.
///
/// The XDP backend is opened with the AVTP stream rules from
/// net_xdp_avtp_rules.hpp: only the three stream subtypes are steered into
/// the socket, so ADP, AECP and ACMP - the same ethertype - keep reaching
/// the kernel and the control plane's own raw socket.
///
/// An xdp port opened with TX metadata gives each frame a launch time on the
/// sending NIC's PHC, turned from a departure on CLOCK_MONOTONIC_RAW, in
/// commit order (launch_time(); docs/SHAPER.md, "Launch time").

#include "statusbar/avtp/avtp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_spin_lock.hpp"
#include "statusbar/net/net_any_ethernet_port.hpp"
#include "statusbar/net/net_error.hpp"
#include "statusbar/net/net_launch_order.hpp"
#include "statusbar/net/net_linux_xdp.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_test_port.hpp"
#include "statusbar/net/net_xdp_avtp_rules.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/status/status.hpp"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>

namespace statusbar::avb_entity {

/// The backend name that opens xdp, else rawnet (StreamPort::open_resolved()).
inline constexpr std::string_view STREAM_BACKEND_AUTO{"auto"};

struct StreamPortConfig
{
    /// One of net::ETHERNET_BACKEND_CHOICES, or STREAM_BACKEND_AUTO. Not a backend name: refused.
    std::string_view backend{"rawnet"};
    std::string_view interface_name;
    /// skb->priority for the stream frames, where the backend takes one.
    uint8_t stream_pcp{3};
    /// The NIC queue the xdp backend binds to.
    uint32_t xdp_queue{0};
    /// The xdp backend's bind and attach modes (net::XdpConfig).
    net::XdpBindMode xdp_bind_mode{net::XdpBindMode::auto_};
    net::XdpAttachMode xdp_attach_mode{net::XdpAttachMode::native};
    /// The xdp backend's frames carry launch times (AF_XDP TX metadata, the kernel's
    /// xsk-tx-metadata.rst); the driver must honour them (net::probe_tx_launch_time()).
    bool tx_launch_time{false};
};

/// The 802.1Q-tagged AVTP header of a stream frame.
[[nodiscard]] inline auto stream_frame_header(
    ieee::Eui48 const& dest_mac, ieee::Eui48 const& src_mac, uint16_t vlan_id, uint8_t pcp) noexcept -> ieee::EthernetFrame
{
    ieee::EthernetFrame header{};
    header.dest_mac = dest_mac;
    header.src_mac = src_mac;
    header.vlan_tag = ieee::VlanTag{vlan_id, false, pcp};
    header.ethertype = avtp::AVTP_ETHERTYPE;
    return header;
}

/// Write an 802.1Q-tagged AVTP frame header and @p payload into @p buffer:
/// the frame length, or 0 when the buffer cannot hold them.
[[nodiscard]] inline auto build_stream_frame(
    std::span<uint8_t> buffer,
    ieee::Eui48 const& dest_mac,
    ieee::Eui48 const& src_mac,
    uint16_t vlan_id,
    uint8_t pcp,
    std::span<uint8_t const> payload) noexcept -> size_t
{
    auto const header = stream_frame_header(dest_mac, src_mac, vlan_id, pcp);
    size_t const header_length = ieee::wire_size(header);
    if (buffer.size() < header_length + payload.size()) {
        return 0;
    }
    (void)ieee::store_unchecked(buffer, header);
    span_copy(buffer.subspan(header_length, payload.size()), payload);
    return header_length + payload.size();
}

class StreamPort
{
  public:
    StreamPort() noexcept = default;
    StreamPort(StreamPort const&) = delete;
    auto operator=(StreamPort const&) -> StreamPort& = delete;

    /// Serialises TX against RX when the backend needs it; free otherwise.
    class Guard
    {
      public:
        explicit Guard(StreamPort& port) noexcept
            : lock_{port.serialize_ ? &port.lock_ : nullptr}
        {
            if (lock_ != nullptr) {
                lock_->lock();
            }
        }
        ~Guard()
        {
            if (lock_ != nullptr) {
                lock_->unlock();
            }
        }
        Guard(Guard const&) = delete;
        auto operator=(Guard const&) -> Guard& = delete;

      private:
        itc::SpinLock* lock_;
    };

    /// Open the port on @p config's backend; STREAM_BACKEND_AUTO is open_resolved()'s.
    [[nodiscard]] auto open(StreamPortConfig const& config) -> Status
    {
        if (config.backend == STREAM_BACKEND_AUTO) {
            return open_resolved(config);
        }
        auto const backend = net::parse_ethernet_backend(config.backend);
        if (!backend) {
            return failure(net::NetError::invalid_argument);
        }
        auto status = port_.open(
            *backend,
            net::AnyEthernetPortConfig{
                .interface_name = config.interface_name,
                .ethertype = avtp::AVTP_ETHERTYPE,
                .priority = config.stream_pcp,
                .xdp_queue_id = config.xdp_queue,
                .xdp_filter_rules = rules_,
                .xdp_attach_mode = config.xdp_attach_mode,
                .xdp_bind_mode = config.xdp_bind_mode,
                .xdp_tx_launch_time = config.tx_launch_time,
            });
        adopt_open(status.has_value());
        return status;
    }
    /// open() on @p config's backend, STREAM_BACKEND_AUTO being xdp, else rawnet when xdp does not open
    /// (xdp_error() keeps why). A launch time the xdp socket refuses is dropped and the port opened
    /// untimed (launch_time_error() keeps why). Errors: the last open's.
    [[nodiscard]] auto open_resolved(StreamPortConfig const& config) -> Status
    {
        xdp_error_ = launch_time_error_ = std::error_code{};
        if (config.backend != STREAM_BACKEND_AUTO) {
            return open_timed(config);
        }
        auto opened = open_timed(config_for_backend(config, "xdp"));
        if (!opened) {
            xdp_error_ = opened.error();
            opened = open_timed(config_for_backend(config, "rawnet"));
        }
        return opened;
    }
    /// Why the last open_resolved()'s auto backend did not open xdp; empty when it did or was not asked.
    [[nodiscard]] auto xdp_error() const noexcept -> std::error_code { return xdp_error_; }
    /// Why the last open_resolved() opened the port untimed although asked for launch times; empty otherwise.
    [[nodiscard]] auto launch_time_error() const noexcept -> std::error_code { return launch_time_error_; }
    /// Open an in-process test port (net::AnyEthernetPort::open_test) in place of a backend, for a
    /// unit test of what sends and receives through this port; test_port() captures and injects. Its
    /// frames carry launch times when @p launch_time, as an xdp socket with TX metadata would.
    [[nodiscard]] auto open_test(net::TestPortConfig const& config, bool const launch_time = false) -> Status
    {
        auto status = port_.open_test(config);
        adopt_open(status.has_value(), launch_time);
        return status;
    }
    /// The test port open_test() opened, nullptr on any other port or none.
    [[nodiscard]] auto test_port() noexcept -> net::TestPortContext* { return port_.as<net::TestPortContext>(); }
    void close() noexcept
    {
        port_.close();
        test_launch_time_ = false;
        serialize_ = false;
    }

    [[nodiscard]] auto valid() const noexcept -> bool { return port_.valid(); }

    /// Which open this is: 0 before the first, one more on each open that
    /// succeeded. A holder that attached to the port remembers the value and
    /// knows, when it differs, that the port it attached to was closed and
    /// another opened in its place - a close followed by a reopen between
    /// two of its looks would otherwise pass for the port it knew.
    [[nodiscard]] auto generation() const noexcept -> uint32_t { return generation_; }
    /// The fd a reactor polls for receive readiness.
    [[nodiscard]] auto fd() const noexcept -> int { return port_.fd(); }
    [[nodiscard]] auto describe() const -> std::string { return port_.describe(); }
    /// Whether TX and RX go through Guard's lock.
    [[nodiscard]] auto serialized() const noexcept -> bool { return serialize_; }

    /// The port. Take a Guard around any use from a thread that is not the
    /// only one using it.
    [[nodiscard]] auto port() noexcept -> net::AnyEthernetPort& { return port_; }

    /// The xdp backend's socket, for what only it offers (counters, busy poll); nullptr on another backend.
    [[nodiscard]] auto xdp() noexcept -> net::XdpContext* { return port_.as<net::XdpContext>(); }
    [[nodiscard]] auto xdp() const noexcept -> net::XdpContext const* { return port_.as<net::XdpContext>(); }

    /// Whether this port's frames carry launch times: an xdp socket opened with TX metadata, or a
    /// test port opened with launch times. Any thread.
    [[nodiscard]] auto tx_launch_time() const noexcept -> bool
    {
        auto const* const xdp_socket = xdp();
        return xdp_socket != nullptr ? xdp_socket->tx_launch_time() : test_launch_time_;
    }

    //
    // Launch times - the kernel's xsk-tx-metadata.rst: "in the NIC's PHC time"
    //

    /// The clock departures are told on (CLOCK_MONOTONIC_RAW), as a media wake is.
    using RawTimePoint = realtime::MonotonicRawClock::time_point;

    /// The sending NIC's PHC, which an AF_XDP launch time is in, read once a frame. Set before
    /// the media thread runs; without it the port's frames are untimed.
    void set_phc_clock(net::ClockFn clock) noexcept { phc_ = std::move(clock); }

    /// The launch time, on the PHC, of a frame wanted on the wire at @p departure (RawTimePoint{}:
    /// now), never before the last one given (net::LaunchOrder). 0, untimed, on a port without
    /// launch times or a PHC clock. Media thread, once per frame, before its tx_start().
    [[nodiscard]] auto launch_time(RawTimePoint const departure) noexcept -> int64_t
    {
        if (!tx_launch_time() || !phc_) {
            return 0;
        }
        auto const phc = read_phc();
        return ordered_launch_time(departure_on_phc(departure, phc), phc.now_ns);
    }
    /// launch_time() for a frame wanted at @p phc_ns, a time already on the PHC (0: now).
    [[nodiscard]] auto launch_time_on_phc(uint64_t const phc_ns) noexcept -> int64_t
    {
        if (!tx_launch_time() || !phc_) {
            return 0;
        }
        return ordered_launch_time(phc_ns, read_phc().now_ns);
    }
    /// The frame last given a launch time was never committed (no slot, or the ring refused it):
    /// its time holds back no later frame and is not checked at the kick. Media thread, before the
    /// next launch_time(); safe to call twice.
    void withdraw_launch_time() noexcept
    {
        if (tx_launch_time()) {  // nothing to withdraw on an untimed port, from any thread
            launch_order_.withdraw();
            kick_check_.withdraw();
        }
    }

    /// The launch-time ordering's counters (clamps, steps, late frames). Any thread.
    [[nodiscard]] auto launch_order() const noexcept -> net::LaunchOrder const& { return launch_order_; }
    /// The frames committed before their launch time but kicked after it, which leave untimed. Any thread.
    [[nodiscard]] auto kick_check() const noexcept -> net::LaunchKickCheck const& { return kick_check_; }

    /// The TX kick (net::AnyEthernetPort::tx_flush). After a kick that handed over timed frames,
    /// the PHC is read once and each frame kicked after its launch time counts in kick_check(); a
    /// refused kick's frames wait for the next, a busy-polled zero-copy queue's are forgotten (its
    /// NAPI thread sends them). Media thread, under the guard. Errors: the kick's.
    [[nodiscard]] auto tx_flush() -> Status
    {
        uint64_t const kicks = kicks_made();
        auto flushed = port_.tx_flush();
        check_kick(kicks_made() != kicks);
        return flushed;
    }
    /// The frames committed since the last kick were kicked by another thread
    /// (TalkerStreams::set_external_kick): there is no kick here to check them at, so they are
    /// forgotten. Media thread.
    void kicked_elsewhere() noexcept { kick_check_.forget(); }

  private:
    /// The PHC's time now and how far it is ahead of CLOCK_MONOTONIC_RAW: what turns a departure
    /// into a launch time. now_ns is 0 when the PHC gave no reading; the offset is then the last one
    /// read, nullopt before any.
    struct PhcReading
    {
        uint64_t now_ns{0};
        std::optional<int64_t> ahead_of_raw_ns{};
    };
    /// The port's one look at the clocks for a frame.
    [[nodiscard]] auto read_phc() noexcept -> PhcReading
    {
        int64_t const raw_ns = realtime::read_monotonic_raw_ns();
        uint64_t const now_ns = net::phc_now_ns(phc_);
        if (now_ns != 0) {
            ahead_of_raw_ns_ = static_cast<int64_t>(now_ns) - raw_ns;
        }
        return {.now_ns = now_ns, .ahead_of_raw_ns = ahead_of_raw_ns_};
    }
    /// @p departure on the PHC by @p phc's offset; 0 (now) for RawTimePoint{} or with no offset read.
    [[nodiscard]] static auto departure_on_phc(RawTimePoint const departure, PhcReading const& phc) noexcept -> uint64_t
    {
        int64_t const raw_ns = RawTimePoint::clock::to_ns(departure);
        bool const known = raw_ns != 0 && phc.ahead_of_raw_ns && raw_ns + *phc.ahead_of_raw_ns > 0;
        return known ? static_cast<uint64_t>(raw_ns + *phc.ahead_of_raw_ns) : 0;
    }
    /// The launch time of a frame wanted at @p wanted_ns, the PHC reading @p now_ns, held for the kick check.
    [[nodiscard]] auto ordered_launch_time(uint64_t const wanted_ns, uint64_t const now_ns) noexcept -> int64_t
    {
        uint64_t const given = launch_order_.next(wanted_ns, now_ns);
        kick_check_.record(given, wanted_ns, now_ns);
        return static_cast<int64_t>(given);
    }
    /// Kicks that handed the frames over: the xdp socket's accepted kicks, a test port's flushes.
    [[nodiscard]] auto kicks_made() const noexcept -> uint64_t
    {
        if (auto const* const xdp_socket = xdp(); xdp_socket != nullptr) {
            return xdp_socket->stats().tx_kicks();
        }
        auto const* const test = port_.as<net::TestPortContext>();
        return test != nullptr ? test->tx_flushes() : 0;
    }
    /// tx_flush()'s check, @p kicked when the kick handed the frames over.
    void check_kick(bool const kicked) noexcept
    {
        if (auto const* const xdp_socket = xdp();
            xdp_socket != nullptr && xdp_socket->zero_copy() && xdp_socket->napi_busy_poll()) {
            kick_check_.forget();
            return;
        }
        if (kicked && kick_check_.holding()) {
            kick_check_.kicked(read_phc().now_ns);
        }
    }

    /// open(), and once more untimed when a timed open is refused, the refusal kept; a backend that
    /// opened without launch times (rawnet, mmap) is NetError::not_supported.
    [[nodiscard]] auto open_timed(StreamPortConfig config) -> Status
    {
        auto opened = open(config);
        if (!config.tx_launch_time || (opened && tx_launch_time())) {
            return opened;
        }
        if (opened) {
            launch_time_error_ = make_error_code(net::NetError::not_supported);
            return opened;
        }
        config.tx_launch_time = false;
        return open(config).transform([&] { launch_time_error_ = opened.error(); });
    }
    /// The port an open left (none when @p opened is false): its serialisation, a new generation, and
    /// for a test port whether its frames carry launch times (@p test_launch_time).
    void adopt_open(bool const opened, bool const test_launch_time = false) noexcept
    {
        test_launch_time_ = opened && test_launch_time;
        serialize_ = opened && !port_.tx_rx_independent();
        generation_ += opened ? 1U : 0U;
        kick_check_.forget();
    }
    /// @p config on @p backend.
    [[nodiscard]] static auto config_for_backend(StreamPortConfig config, std::string_view const backend) noexcept
        -> StreamPortConfig
    {
        config.backend = backend;
        return config;
    }

    net::AnyEthernetPort port_{};
    net::AvtpStreamRules rules_{net::avtp_stream_rules()};
    itc::SpinLock lock_{};
    bool serialize_{false};
    uint32_t generation_{0};
    bool test_launch_time_{false};         ///< open_test()'s launch times
    std::error_code xdp_error_{};          ///< open_resolved()'s
    std::error_code launch_time_error_{};  ///< open_resolved()'s
    net::ClockFn phc_{};
    net::LaunchOrder launch_order_{};           ///< media thread; its counters any thread
    net::LaunchKickCheck kick_check_{};         ///< media thread; its counters any thread
    std::optional<int64_t> ahead_of_raw_ns_{};  ///< read_phc()'s last offset; media thread
};

}  // namespace statusbar::avb_entity
