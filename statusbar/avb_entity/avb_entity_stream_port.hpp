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
/// Guard holds that lock for a tx_start/copy/tx_commit or rx_start/copy/rx_release triple; frames are
/// built and decoded outside it. A host that drives both sides from one thread says so (set_single_threaded()):
/// no lock then, the talker renders into the slot and the listener decodes in place.
///
/// The XDP backend is opened with the AVTP stream rules from
/// net_xdp_avtp_rules.hpp: only the three stream subtypes are steered into
/// the socket, so ADP, AECP and ACMP - the same ethertype - keep reaching
/// the kernel and the control plane's own raw socket.

#include "statusbar/avtp/avtp.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_spin_lock.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/nanoavb/nanoavb_memory_map.hpp"
#include "statusbar/net/net_any_ethernet_port.hpp"
#include "statusbar/net/net_error.hpp"
#include "statusbar/net/net_launch_order.hpp"
#include "statusbar/net/net_launch_stamper.hpp"
#include "statusbar/net/net_linux_xdp.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/net/net_tc_launch_time.hpp"
#include "statusbar/net/net_test_port.hpp"
#include "statusbar/net/net_xdp_avtp_rules.hpp"
#include "statusbar/realtime/realtime_clock.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <system_error>

namespace statusbar::avb_entity {

/// The backend name that opens xdp, else rawnet (StreamPort::open_resolved()).
inline constexpr std::string_view STREAM_BACKEND_AUTO{"auto"};

struct StreamPortConfig
{
    /// One of net::ETHERNET_BACKEND_CHOICES. Not a backend name: refused.
    /// Or STREAM_BACKEND_AUTO: xdp, else rawnet (StreamPort::open_resolved()).
    std::string_view backend{"rawnet"};
    std::string_view interface_name;
    /// skb->priority for the stream frames, where the backend takes one.
    uint8_t stream_pcp{3};
    /// The NIC queue the xdp backend binds to.
    uint32_t xdp_queue{0};
    /// The xdp backend's bind and attach modes (net::XdpConfig).
    net::XdpBindMode xdp_bind_mode{net::XdpBindMode::auto_};
    net::XdpAttachMode xdp_attach_mode{net::XdpAttachMode::native};
    /// Where the xdp backend pins its program, to be adopted by the next open; empty for none.
    std::string_view xdp_pin_path{};
    /// The xdp backend's frames carry launch times (AF_XDP TX metadata; the
    /// driver must honour them, net::netdev::launch_time_supported()).
    bool tx_launch_time{false};
    /// With launch times, also count the frames committed before their time but kicked
    /// after it (net::launch::KickCheck, StreamPort::tx_flush()), and withdraw a refused
    /// frame's time; for a talker whose flush_tx kicks once a tick. Off: as before.
    bool late_at_kick{false};
};

/// How the frames of a port opened on @p backend from @p config come to one of the interface's TX
/// queues: the xdp backend's are bound to its queue, every other's go by the stream priority.
[[nodiscard]] inline auto tx_queue_path_of(net::EthernetBackend const backend, StreamPortConfig const& config) noexcept
    -> net::tc::TxQueuePath
{
    if (backend != net::EthernetBackend::xdp) {
        return net::tc::TxQueuePath{.priority = config.stream_pcp};
    }
    // A queue past the last a class can name is no queue of the interface: it reaches none.
    auto const queue = static_cast<uint16_t>(std::min(config.xdp_queue, uint32_t{0xFFFF}));
    return net::tc::TxQueuePath{.bound_queue = queue, .priority = config.stream_pcp};
}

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
    if (buffer.size() < (header_length + payload.size())) {
        return 0;
    }
    (void)ieee::store_unchecked(buffer, header);
    span_copy(buffer.subspan(header_length, payload.size()), payload);
    return header_length + payload.size();
}

class StreamPort
{
  public:
    /// The clock of launch times: the NIC's PHC, which keeps gPTP time (IEEE 802.1AS-2020 domain 0).
    using LaunchClock = realtime::GptpClock0;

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

    [[nodiscard]] auto open(StreamPortConfig const& config) -> Status
    {  // NOLINT(statusbar-block-statements) the port's open steps, in order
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
                .xdp_pin_path = config.xdp_pin_path,
            });
        if (status) {
            ++generation_;
            tx_queue_path_ = tx_queue_path_of(*backend, config);
        }
        test_launch_time_ = false;
        want_late_at_kick_ = config.late_at_kick;
        settle_mode(status.has_value());
        return status;
    }
    /// open() on @p config's backend, STREAM_BACKEND_AUTO being xdp, else rawnet (xdp_error() says why);
    /// a launch time the backend refuses is dropped and the port opened untimed (launch_time_error()).
    [[nodiscard]] auto open_resolved(StreamPortConfig const& config) -> Status
    {
        xdp_error_ = launch_time_error_ = std::error_code{};
        if (config.backend != STREAM_BACKEND_AUTO) {
            return open_timed(config);
        }
        auto opened = open_timed(on_backend(config, "xdp"));
        if (!opened) {
            xdp_error_ = opened.error();
            opened = open_timed(on_backend(config, "rawnet"));
        }
        return opened;
    }
    /// Why the last open_resolved()'s auto backend did not open xdp; empty when it did or was not asked.
    [[nodiscard]] auto xdp_error() const noexcept -> std::error_code { return xdp_error_; }
    /// Why the last open_resolved() opened the port untimed; empty when it did not.
    [[nodiscard]] auto launch_time_error() const noexcept -> std::error_code { return launch_time_error_; }
    /// An in-process test port (net::AnyEthernetPort::open_test), its frames
    /// timed as an xdp socket with TX metadata would be when @p launch_time
    /// (test_launch_time_: the one thing a test port cannot report itself),
    /// and checked at the kick when @p late_at_kick (StreamPortConfig's).
    [[nodiscard]] auto open_test(net::TestPortConfig const& config, bool const launch_time = false, bool const late_at_kick = false)
        -> Status
    {
        auto status = port_.open_test(config);
        if (status) {
            ++generation_;
        }
        test_launch_time_ = launch_time;
        want_late_at_kick_ = late_at_kick;
        settle_mode(status.has_value());
        return status;
    }
    /// The test port's context, nullptr unless open_test() opened one.
    [[nodiscard]] auto test_port() noexcept -> net::TestPortContext* { return port_.as<net::TestPortContext>(); }

    void close() noexcept
    {
        port_.close();
        test_launch_time_ = false;
        settle_mode(false);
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
    /// The host will drive TX and RX from one thread, never both at once: Guard uses no lock, the talker
    /// renders into the slot, the listener decodes in place and RX is never the reactor's. Adopted by the
    /// next open; refused (device_or_resource_busy) while the port is open.
    [[nodiscard]] auto set_single_threaded(bool const single) noexcept -> Status
    {
        if (valid()) {
            return failure(std::errc::device_or_resource_busy);
        }
        want_single_threaded_ = single;
        return success();
    }
    /// Whether the port in force was opened single threaded.
    [[nodiscard]] auto single_threaded() const noexcept -> bool { return single_threaded_; }

    /// The launch-time queue this port's frames reach with no launch time on them, or nullopt
    /// (net::AnyEthernetPort::untimed_frames_reach, asked with the queue or priority this port was
    /// opened to send by). Nullopt without asking for a closed port, a test port, a port that gives
    /// its frames their launch time, and on a platform whose ports pass no queueing discipline.
    /// Where it asks, it reads the interface's qdiscs through a socket of its own: for the thread
    /// that opened the port, not for a real-time one.
    [[nodiscard]] auto untimed_frames_reach() const -> StatusValue<std::optional<net::tc::TimedQueue>>
    {
        return port_.untimed_frames_reach(tx_queue_path_);
    }

    /// The port. Take a Guard around any use from a thread that is not the
    /// only one using it.
    [[nodiscard]] auto port() noexcept -> net::AnyEthernetPort& { return port_; }

    /// The xdp backend's socket, for what only it offers (busy poll, counters,
    /// pinning); nullptr on another backend.
    [[nodiscard]] auto xdp() noexcept -> net::XdpContext* { return port_.as<net::XdpContext>(); }
    [[nodiscard]] auto xdp() const noexcept -> net::XdpContext const* { return port_.as<net::XdpContext>(); }

    /// The sending NIC's PHC, which an AF_XDP launch time is in, read once a frame (a PHC
    /// read is a syscall: a host caches one per tick). Set on the control thread before the
    /// media thread runs; without it frames are untimed.
    void set_phc_clock(net::ClockFn clock) noexcept { phc_ = std::move(clock); }
    /// The clock tx_flush() reads after a kick with late_at_kick, for a host whose PHC clock is a reading cached at the
    /// tick's start; without one (the default), the PHC clock. Control thread, before the media thread runs.
    void set_kick_clock(net::ClockFn clock) noexcept { kick_clock_ = std::move(clock); }

    /// Whether this port's frames carry launch times (an xdp socket opened
    /// with TX metadata).
    [[nodiscard]] auto tx_launch_time() const noexcept -> bool
    {
        auto const* const xdp_socket = xdp();
        return xdp_socket != nullptr ? xdp_socket->tx_launch_time() : test_launch_time_;
    }

    /// launch_time()'s answer for a frame the window (net::launch::Window) refuses on a NIC without send_untimed: past
    /// its horizon, or with no clock reading under restart_unclocked. The frame is dropped.
    static constexpr int64_t LAUNCH_REFUSED = -1;

    /// The NIC's launch-time window (net::launch::Window) from the next frame; a frame past its horizon goes untimed
    /// with send_untimed, else is refused. None by default. False, the window in force kept, where @p window is not
    /// valid(). Control thread, before the media thread runs.
    [[nodiscard]] auto set_launch_window(net::launch::Window const& window) noexcept -> bool { return stamper_.set_window(window); }

    /// The launch time for a frame wanted at @p requested_ns (0: now), in
    /// commit order inside the window (net::launch::Stamper::stamp()); 0, no launch
    /// time, on a port without, with no PHC set, or where the window says untimed;
    /// LAUNCH_REFUSED where the window refuses the frame. Media thread.
    [[nodiscard]] auto launch_time(uint64_t const requested_ns) noexcept -> int64_t
    {
        if (!phc_ || !timed_) {  // timed_: tx_launch_time() as the port opened
            return 0;
        }
        auto const stamp = stamper_.stamp({.wanted = launch_instant(requested_ns), .now = launch_instant(net::phc_now_ns(phc_))});
        if (stamp.outside && !stamper_.window().send_untimed) {
            return LAUNCH_REFUSED;
        }
        return stamp.time ? LaunchClock::to_ns(*stamp.time) : 0;
    }

    /// With late_at_kick, the frame last given a launch time was never committed (no slot, or the
    /// ring refused it): its time holds back no later frame and is not checked at the kick. Without,
    /// nothing. Media thread, before the next launch_time(); safe to call twice.
    void withdraw_launch_time() noexcept
    {
        if (stamper_.late_at_kick() && phc_) {
            stamper_.withdraw();
        }
    }

    /// Whether a talker writes its frames straight into the port's slots: no other thread drives the
    /// port (rawnet, or opened single threaded). A timed frame is then timed after its render.
    [[nodiscard]] auto writes_in_place() const noexcept -> bool { return !serialize_; }

    /// Give frame @p handle, started untimed, the launch time for @p requested_ns (launch_time()), fixed
    /// now, after its render: a render refused holds no place in the order. False when the window
    /// refuses the frame (LAUNCH_REFUSED): the caller drops it. Media thread.
    [[nodiscard]] auto stamp_launch_time(uint64_t const handle, uint64_t const requested_ns) noexcept -> bool
    {
        int64_t const at = launch_time(requested_ns);
        if (at > 0) {
            // A backend without launch time refuses it: the frame then goes untimed.
            (void)port_.tx_set_launch_time(handle, at);
        }
        return at != LAUNCH_REFUSED;
    }

    /// The launch-time ordering's counters (clamps, steps, late frames). Any thread.
    [[nodiscard]] auto launch_order() const noexcept -> net::launch::Order<LaunchClock> const& { return stamper_.order(); }
    /// With late_at_kick, the frames late at the kick though on time at their commit. Any thread.
    [[nodiscard]] auto kick_check() const noexcept -> net::launch::KickCheck<LaunchClock> const& { return stamper_.kick_check(); }
    /// Frames whose time lay past the window's horizon: sent untimed with send_untimed, else dropped. Any thread.
    [[nodiscard]] auto out_of_window() const noexcept -> uint64_t { return stamper_.out_of_window(); }
    /// The launch times' stamper, for its counters (net::launch::Stamper: frames with no clock reading among them). Any
    /// thread.
    [[nodiscard]] auto launch_stamper() const noexcept -> net::launch::Stamper<LaunchClock> const& { return stamper_; }

    /// The TX kick (net::AnyEthernetPort::tx_flush). With late_at_kick, after a kick that handed the
    /// frames over, the kick clock is read once (with a frame held) and each kicked after its time counts in
    /// kick_check(); a refused kick's frames wait for the next, a busy-polled zero-copy queue's are
    /// forgotten (its NAPI thread sends them), and so are any kick's while the port has no carrier
    /// (set_carrier()) and a kick refused with ENETDOWN's (the adapter down, as igc is through a reset).
    /// Media thread, under the guard. Errors: the kick's.
    [[nodiscard]] auto tx_flush() -> Status
    {
        if (!stamper_.late_at_kick()) {
            return port_.tx_flush();
        }
        auto const before = kick_counts();
        auto flushed = port_.tx_flush();
        check_kick(before, kick_counts());
        return flushed;
    }

    /// Whether the interface has a carrier, as its link state says (AvbEntityKit::on_link_down()); true until told.
    /// Without one no frame counts late at the kick: frames wait for the link, not the kick, and a driver may reset
    /// its queue under them. Any thread.
    void set_carrier(bool const up) noexcept { carrier_.store(up, std::memory_order_relaxed); }
    /// The carrier set_carrier() last gave.
    [[nodiscard]] auto carrier() const noexcept -> bool { return carrier_.load(std::memory_order_relaxed); }

    /// The cycle's frames were kicked by another thread (TalkerStreams::set_external_kick): with
    /// late_at_kick there is no kick here to check, so they are forgotten. Media thread.
    void kicked_elsewhere() noexcept { stamper_.forget(); }

    /// Zero the socket's and the ordering's counters at the next end_cycle(),
    /// on the thread that drives the port. Any thread; not with an external
    /// kick, whose thread writes the flush counters (TalkerStreams::set_external_kick).
    void reset_counters() noexcept { reset_pending_.store(true, std::memory_order_relaxed); }

    /// End the port's cycle (net::AnyEthernetPort::end_cycle), and apply a
    /// counter reset asked for since the last. Under the guard.
    [[nodiscard]] auto end_cycle() -> Status
    {
        if (reset_pending_.exchange(false, std::memory_order_relaxed)) {
            reset_now();
        }
        return port_.end_cycle();
    }

    /// What a port holds: its back ends, as the platform builds them (MemoryMap).
    void map_memory(nanoavb::MemoryMap& map, std::string_view const at) const
    {
        map.member(
            at, "Ethernet back ends", sizeof(port_), nanoavb::MemoryKind::platform, "the largest back end the platform builds");
        map.member(at, "XDP receive rules", sizeof(rules_), nanoavb::MemoryKind::platform, "net::AvtpStreamRules");
    }

  private:
    /// The kicks so far: those that handed the frames over, those refused and the last refusal's errno.
    struct KickCounts
    {
        uint64_t accepted{0};
        uint64_t refused{0};
        int refusal_errno{0};
    };
    /// The xdp socket's kicks, a test port's flushes.
    [[nodiscard]] auto kick_counts() const noexcept -> KickCounts
    {
        if (auto const* const xdp_socket = xdp(); xdp_socket != nullptr) {
            auto const& stats = xdp_socket->stats();
            return {
                .accepted = stats.tx_kicks(),
                .refused = stats.tx_flush_transient + stats.tx_flush_failed,
                .refusal_errno = stats.tx_flush_errno};
        }
        auto const* const test = port_.as<net::TestPortContext>();
        if (test == nullptr) {
            return {};
        }
        return {.accepted = test->tx_flushes(), .refused = test->tx_flush_refusals(), .refusal_errno = test->tx_flush_errno()};
    }
    /// The frames tx_flush()'s kick (counts @p before, then @p after) handed over checked at it; forgotten without a
    /// carrier, or when the kick was refused with ENETDOWN: they wait for the adapter, not the kick, and its reset drops them.
    void check_kick(KickCounts const& before, KickCounts const& after) noexcept
    {
        bool const adapter_down = after.refused != before.refused && after.refusal_errno == ENETDOWN;
        if (!carrier() || adapter_down) {
            stamper_.forget();
            return;
        }
        auto const kick = kick_for(after.accepted != before.accepted);
        auto const& clock = kick_clock_ ? kick_clock_ : phc_;
        stamper_.kicked(kick, stamper_.wants_kick_time(kick) ? launch_instant(net::phc_now_ns(clock)) : std::nullopt);
    }
    /// What tx_flush()'s kick did, @p kicked when it handed the frames over: on a busy-polled zero-copy
    /// queue no kick sends them, its NAPI thread does.
    [[nodiscard]] auto kick_for(bool const kicked) const noexcept -> net::launch::Kick
    {
        auto const* const xdp_socket = xdp();
        if (xdp_socket != nullptr && xdp_socket->zero_copy() && xdp_socket->napi_busy_poll()) {
            return net::launch::Kick::busy_polled;
        }
        return kicked ? net::launch::Kick::accepted : net::launch::Kick::refused;
    }
    /// @p ns of the PHC as a time of the launch clock; 0 (no time, or a failed read) none.
    [[nodiscard]] static constexpr auto launch_instant(uint64_t const ns) noexcept -> std::optional<LaunchClock::time_point>
    {
        return ns != 0 ? std::optional{LaunchClock::from_ns(static_cast<int64_t>(ns))} : std::nullopt;
    }

    /// open(), and once more untimed when a timed open is refused, the refusal kept.
    [[nodiscard]] auto open_timed(StreamPortConfig config) -> Status
    {
        auto opened = open(config);
        if (opened || !config.tx_launch_time) {
            return opened;
        }
        config.tx_launch_time = false;
        return open(config).transform([&] { launch_time_error_ = opened.error(); });
    }
    /// @p config on @p backend.
    [[nodiscard]] static auto on_backend(StreamPortConfig config, std::string_view const backend) noexcept -> StreamPortConfig
    {
        config.backend = backend;
        return config;
    }
    /// The mode of the port open() opened (or none, when @p ok is false): its threading and timing.
    void settle_mode(bool const ok) noexcept
    {
        single_threaded_ = ok && want_single_threaded_;
        serialize_ = ok && !port_.tx_rx_independent() && !single_threaded_;
        timed_ = ok && tx_launch_time();
        stamper_.set_late_at_kick(timed_ && want_late_at_kick_);
    }

    void reset_now() noexcept
    {
        if (auto* const xdp_socket = xdp(); xdp_socket != nullptr) {
            xdp_socket->reset_stats();
        }
        stamper_.reset();
    }

    net::AnyEthernetPort port_{};
    net::AvtpStreamRules rules_{net::avtp_stream_rules()};
    itc::SpinLock lock_{};
    bool serialize_{false};
    uint32_t generation_{0};
    bool want_single_threaded_{false};  ///< set_single_threaded()'s, for the next open
    bool single_threaded_{false};       ///< the port in force's: open() adopted it
    bool timed_{false};                 ///< the port in force's frames carry launch times
    bool test_launch_time_{false};
    bool want_late_at_kick_{false};  ///< the last open's StreamPortConfig::late_at_kick
    net::ClockFn phc_{};
    net::ClockFn kick_clock_{};                    ///< set_kick_clock()'s; empty: phc_
    net::launch::Stamper<LaunchClock> stamper_{};  ///< media thread; its counters any thread
    std::atomic<bool> reset_pending_{false};
    std::atomic<bool> carrier_{true};      ///< set_carrier()'s
    std::error_code xdp_error_{};          ///< open_resolved()'s
    std::error_code launch_time_error_{};  ///< open_resolved()'s
    net::tc::TxQueuePath tx_queue_path_{};
};

/// What StreamPort::untimed_frames_reach() found for the port on @p interface_name, on @p log: a
/// warning for a launch-time queue, a debug line for qdiscs that could not be read, and nothing for
/// a port whose frames reach no such queue.
inline void log_untimed_frames_reach(
    logging::Logger log, std::string_view const interface_name, StatusValue<std::optional<net::tc::TimedQueue>> const& reached)
{
    if (!reached) {
        log.debug(
            "stream port on {}: its TX queues were not read, so a launch-time queue would go unnoticed: {}",
            logging::embed<16>(interface_name),
            logging::embed<40>(reached.error().message()));
        return;
    }
    if (reached->has_value()) {
        log.warning(
            "stream port on {}: TX queue {} is in launch-time mode (an offloaded etf, delta {} ns) and this port gives "
            "its frames no launch time: they will leave late and sends will be refused (tx_commit_would_block). Remove "
            "the etf, or send by a queue without one",
            logging::embed<16>(interface_name),
            (*reached)->queue,
            (*reached)->etf_delta_ns);
    }
}

}  // namespace statusbar::avb_entity
