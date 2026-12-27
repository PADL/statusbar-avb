// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/gptp/gptp_clock_ops_linux.hpp"

#if defined(__linux__)

#    include "statusbar/buffer/span_utils.hpp"
#    include "statusbar/gptp/gptp_base.hpp"
#    include "statusbar/gptp/gptp_linux_socket.hpp"
#    include "statusbar/gptp/gptp_time_util.hpp"
#    include "statusbar/ieee/ieee.hpp"
#    include "statusbar/logging/logging.hpp"
#    include "statusbar/net/net_posix_util.hpp"
#    include "statusbar/net/net_rawnet.hpp"

#    include <poll.h>
#    include <unistd.h>

#    include <cerrno>
#    include <cstdio>
#    include <cstring>
#    include <ctime>
#    include <utility>

#    include <arpa/inet.h>
#    include <linux/ethtool.h>
#    include <linux/if_ether.h>
#    include <linux/if_packet.h>
#    include <linux/net_tstamp.h>
#    include <linux/sockios.h>
#    include <net/if.h>
#    include <sys/ioctl.h>
#    include <sys/socket.h>
#    include <sys/timex.h>

namespace statusbar::gptp {

namespace {

/// Convert an open PHC fd to a clockid_t that clock_gettime / clock_adjtime accept.
/// Equivalent to the kernel's FD_TO_CLOCKID macro:
///   #define FD_TO_CLOCKID(fd) ((~(clockid_t)(fd) << 3) | 3)
auto fd_to_clockid(int fd) -> clockid_t
{
    return ((~static_cast<clockid_t>(fd)) << 3) | 3;
}

/// The reading of clock @p clock_id in nanoseconds; 0 when the clock cannot
/// be read or its reading is no time (kernel_time_ns()).
[[nodiscard]] auto clock_time_ns(clockid_t const clock_id) -> int64_t
{
    struct timespec ts{};
    if (clock_gettime(clock_id, &ts) != 0) {
        return 0;
    }
    return kernel_time_ns(ts.tv_sec, ts.tv_nsec).value_or(0);
}

/// adjust_phase_ns's step as (sec, nsec) with nsec in [0, 1e9): a naive split
/// of a negative step gives a negative tv_usec, which some PHC drivers reject.
[[nodiscard]] auto split_phase_step(int64_t const phase_ns) -> std::pair<int64_t, int64_t>
{
    int64_t sec = phase_ns / 1'000'000'000LL;
    int64_t nsec = phase_ns % 1'000'000'000LL;
    if (nsec < 0) {
        nsec += 1'000'000'000LL;
        sec -= 1;
    }
    return {sec, nsec};
}

/// A nanosecond count as a timespec, tv_nsec in [0, 1e9).
[[nodiscard]] auto timespec_of(int64_t const target_ns) -> struct timespec
{
    struct timespec target{};
    target.tv_sec = static_cast<__time_t>(target_ns / 1'000'000'000LL);
    target.tv_nsec = static_cast<long>(target_ns % 1'000'000'000LL);
    if (target.tv_nsec < 0) {
        target.tv_nsec += 1'000'000'000L;
        target.tv_sec -= 1;
    }
    return target;
}

/// adjust_phase_ns's fallback, clock_settime() with the absolute target time,
/// for an offset the driver would not accept as a delta (@p adj_errno says why).
void set_phc_to_target(clockid_t const phc_clock_id, int64_t const phase_ns, int const adj_errno)
{
    struct timespec cur{};
    if (clock_gettime(phc_clock_id, &cur) != 0) {
        logging::console().error(
            "[gptp] adjust_phase_ns({} ns) failed: clock_adjtime errno={} ({}); clock_gettime also failed",
            static_cast<long long>(phase_ns),
            adj_errno,
            logging::embed<40>(std::strerror(adj_errno)));
        return;
    }
    // A reading that is no time, or a target that is none, leaves the clock as it is.
    auto const target_ns = stepped_time_ns(kernel_time_ns(cur.tv_sec, cur.tv_nsec), phase_ns);
    if (!target_ns.has_value()) {
        return;
    }
    struct timespec const target = timespec_of(*target_ns);
    if (clock_settime(phc_clock_id, &target) != 0) {
        logging::console().error(
            "[gptp] adjust_phase_ns({} ns) fallback clock_settime failed: errno={} ({})",
            static_cast<long long>(phase_ns),
            errno,
            logging::embed<40>(std::strerror(errno)));
    }
}

/// adjust_phase_ns: step the PHC by @p phase_ns with ADJ_SETOFFSET, or, when
/// the driver refuses the delta, set it to the absolute target time.
void step_phc_phase(clockid_t const phc_clock_id, int64_t const phase_ns)
{
    struct timex tmx{};
    tmx.modes = ADJ_SETOFFSET | ADJ_NANO;
    auto const [sec, nsec] = split_phase_step(phase_ns);
    tmx.time.tv_sec = static_cast<__time_t>(sec);
    // tv_usec carries nanoseconds when ADJ_NANO is set.
    tmx.time.tv_usec = static_cast<__suseconds_t>(nsec);
    if (clock_adjtime(phc_clock_id, &tmx) != 0) {
        set_phc_to_target(phc_clock_id, phase_ns, errno);
    }
}

/// A link-layer address for gPTP frames on interface @p if_index.
[[nodiscard]] auto gptp_sockaddr(int const if_index) -> sockaddr_ll
{
    struct sockaddr_ll addr{};
    addr.sll_family = AF_PACKET;
    addr.sll_protocol = htons(GPTP_ETHERTYPE);
    addr.sll_ifindex = if_index;
    return addr;
}

/// The link-layer address of the gPTP multicast group on interface @p if_index.
[[nodiscard]] auto gptp_multicast_sockaddr(int const if_index) -> sockaddr_ll
{
    struct sockaddr_ll dst_addr = gptp_sockaddr(if_index);
    dst_addr.sll_halen = ETH_ALEN;
    std::memcpy(dst_addr.sll_addr, GPTP_MULTICAST_MAC.value.data(), 6);
    return dst_addr;
}

/// Write a gPTP frame's Ethernet header at the start of @p frame: the gPTP
/// multicast destination, @p src_mac as the source and EtherType 0x88F7.
void write_gptp_ethernet_header(std::array<uint8_t, net::MAX_ETHERNET_FRAME_SIZE>& frame, ieee::Eui48 const& src_mac)
{
    span_copy(make_span(frame, {.length = 6}), make_const_span(GPTP_MULTICAST_MAC.value));
    span_copy(make_span(frame, {.start = 6, .length = 6}), make_const_span(src_mac.value));
    frame[12] = static_cast<uint8_t>(GPTP_ETHERTYPE >> 8);
    frame[13] = static_cast<uint8_t>(GPTP_ETHERTYPE & 0xFF);
}

/// Lay @p gptp_payload out in @p frame behind its Ethernet header. Returns
/// the frame's length, or 0 when the payload does not fit.
[[nodiscard]] auto build_gptp_frame(
    std::array<uint8_t, net::MAX_ETHERNET_FRAME_SIZE>& frame, ieee::Eui48 const& src_mac, std::span<uint8_t const> gptp_payload)
    -> size_t
{
    size_t const frame_len = ieee::protocols::ETHERNET_HEADER_SIZE + gptp_payload.size();
    if (frame_len > frame.size()) {
        return 0;
    }
    write_gptp_ethernet_header(frame, src_mac);
    span_copy(make_span(frame, {.start = ieee::protocols::ETHERNET_HEADER_SIZE}), gptp_payload);
    return frame_len;
}

/// sendto() of @p frame to @p dst_addr, again after each EINTR. Returns the
/// last call's result.
[[nodiscard]] auto sendto_past_eintr(int const raw_sock_fd, std::span<uint8_t const> frame, struct sockaddr_ll const& dst_addr)
    -> ssize_t
{
    ssize_t sent = 0;
    do {
        sent = ::sendto(raw_sock_fd, frame.data(), frame.size(), 0, net::sockaddr_cast(dst_addr), sizeof(dst_addr));
    } while ((sent < 0) && (errno == EINTR));
    return sent;
}

/// Send @p gptp_payload to the gPTP multicast group as one Ethernet frame
/// from @p src_mac: dst + src + ethertype + payload. False when the payload
/// does not fit a frame or sendto() fails.
[[nodiscard]] auto send_gptp_payload(
    int const raw_sock_fd, int const if_index, ieee::Eui48 const& src_mac, std::span<uint8_t const> gptp_payload) -> bool
{
    std::array<uint8_t, net::MAX_ETHERNET_FRAME_SIZE> frame{};
    size_t const frame_len = build_gptp_frame(frame, src_mac, gptp_payload);
    if (frame_len == 0) {
        return false;
    }
    struct sockaddr_ll const dst_addr = gptp_multicast_sockaddr(if_index);
    return sendto_past_eintr(raw_sock_fd, make_const_span(frame, {.length = frame_len}), dst_addr) >= 0;
}

/// A msghdr that reads into @p iov and gathers control messages in @p control.
[[nodiscard]] auto msghdr_over(struct iovec& iov, std::span<uint8_t> control) -> msghdr
{
    struct msghdr msg{};
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = control.data();
    msg.msg_controllen = control.size();
    return msg;
}

/// One read of the socket's error queue, where the kernel leaves the
/// timestamp of a sent frame: the raw hardware one when @p prefer_hw, else
/// the software one, in nanoseconds. 0 when the read fails or the message
/// carries no timestamp.
[[nodiscard]] auto read_tx_timestamp_ns(int const raw_sock_fd, bool const prefer_hw) -> int64_t
{
    uint8_t ctrl_buf[256]{};
    uint8_t dummy_buf[256]{};
    struct iovec iov{.iov_base = dummy_buf, .iov_len = sizeof(dummy_buf)};
    struct msghdr msg = msghdr_over(iov, ctrl_buf);
    if (::recvmsg(raw_sock_fd, &msg, MSG_ERRQUEUE) < 0) {
        return 0;
    }
    return extract_so_timestamping_ns(msg, prefer_hw);
}

/// Harvest the timestamp of the frame just sent from the socket's error
/// queue. The kernel delivers it asynchronously via MSG_ERRQUEUE, so this
/// polls for it up to ten times, 1 ms each. Returns the timestamp in
/// nanoseconds, or 0 when none came.
[[nodiscard]] auto harvest_tx_timestamp_ns(int const raw_sock_fd, bool const prefer_hw) -> int64_t
{
    struct pollfd pfd{};
    pfd.fd = raw_sock_fd;
    pfd.events = POLLERR;
    for (int retry = 0; retry < 10; ++retry) {
        int const ready = ::poll(&pfd, 1, 1);  // 1 ms timeout
        if (ready <= 0) {
            continue;
        }
        int64_t const ns = read_tx_timestamp_ns(raw_sock_fd, prefer_hw);
        if (ns != 0) {
            return ns;
        }
    }
    return 0;
}

/// An ethtool link speed in Mb/s as a LinkSpeedMbps; Unknown for a speed
/// gPTP has no name for.
[[nodiscard]] auto link_speed_of(uint32_t const speed_mbps) -> LinkSpeedMbps
{
    switch (speed_mbps) {
        case 10:
            return LinkSpeedMbps::Mbps10;
        case 100:
            return LinkSpeedMbps::Mbps100;
        case 1000:
            return LinkSpeedMbps::Mbps1000;
        case 10000:
            return LinkSpeedMbps::Mbps10000;
        default:
            return LinkSpeedMbps::Unknown;
    }
}

/// Ask the driver of @p ifname for its ethtool settings (ETHTOOL_GSET)
/// through @p raw_sock_fd. False when the ioctl fails.
[[nodiscard]] auto ethtool_get_settings(int const raw_sock_fd, char const* ifname, struct ethtool_cmd& ecmd) -> bool
{
    struct ifreq ifr{};
    std::strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
    ecmd.cmd = ETHTOOL_GSET;
    net::set_ifr_data(ifr, &ecmd);
    return ::ioctl(raw_sock_fd, SIOCETHTOOL, &ifr) >= 0;
}

/// The link speed ethtool reports for the NIC @p ifname; Unknown when the
/// query fails.
[[nodiscard]] auto query_link_speed(int const raw_sock_fd, char const* ifname) -> LinkSpeedMbps
{
    struct ethtool_cmd ecmd{};
    if (!ethtool_get_settings(raw_sock_fd, ifname, ecmd)) {
        return LinkSpeedMbps::Unknown;
    }
    return link_speed_of(ethtool_cmd_speed(&ecmd));
}

auto with_phc_adjust_ops(GptpClockOps ops, clockid_t phc_clock_id, int raw_sock_fd, std::string ifname) -> GptpClockOps;
auto with_passthrough_adjust_ops(GptpClockOps ops, clockid_t phc_clock_id, SoftClock& soft_clock) -> GptpClockOps;
auto with_soft_adjust_ops(GptpClockOps ops, SoftClock& soft_clock) -> GptpClockOps;

}  // namespace

auto make_linux_phc_clock_ops(int raw_sock_fd, int phc_fd, std::string ifname, int if_index, ieee::Eui48 src_mac) -> GptpClockOps
{
    clockid_t const phc_clock_id = fd_to_clockid(phc_fd);

    GptpClockOps ops{};

    // ---------------------------------------------------------------
    // 1. get_local_time_ns — read the NIC's PTP hardware clock
    // ---------------------------------------------------------------
    ops.get_local_time_ns = [phc_clock_id]() -> int64_t { return clock_time_ns(phc_clock_id); };

    // ---------------------------------------------------------------
    // 2. send_frame — transmit gPTP payload, harvest HW TX timestamp
    // ---------------------------------------------------------------
    ops.send_frame = [raw_sock_fd, if_index, src_mac](std::span<uint8_t const> gptp_payload) -> TxResult {
        if (!send_gptp_payload(raw_sock_fd, if_index, src_mac, gptp_payload)) {
            return TxResult{.ok = false, .tx_timestamp_ns = 0};
        }
        int64_t const hw_ns = harvest_tx_timestamp_ns(raw_sock_fd, /*prefer_hw=*/true);
        if (hw_ns != 0) {
            return TxResult{.ok = true, .tx_timestamp_ns = hw_ns};
        }
        // Frame was sent but we couldn't get a HW timestamp
        return TxResult{.ok = false, .tx_timestamp_ns = 0};
    };
    return with_phc_adjust_ops(std::move(ops), phc_clock_id, raw_sock_fd, std::move(ifname));
}

namespace {

/// make_linux_phc_clock_ops()'s phase step, frequency slew and link speed.
auto with_phc_adjust_ops(GptpClockOps ops, clockid_t const phc_clock_id, int const raw_sock_fd, std::string ifname) -> GptpClockOps
{
    // ---------------------------------------------------------------
    // 3. adjust_phase_ns — step the PHC clock
    //
    // Most PHC drivers will accept ADJ_SETOFFSET for "small" deltas
    // (typically up to a second or two), but reject large deltas
    // silently — `clock_adjtime` returns -1/EINVAL/EOVERFLOW. For
    // huge first-sync corrections (e.g. when GM time and PHC time
    // are in different epochs) we therefore fall back to
    // `clock_settime` with the absolute target time.
    //
    // Two-step normalization: when phase_ns is negative, naive
    // tv_sec / tv_usec computation produces a negative tv_usec which
    // some PHC drivers reject. Force tv_usec into [0, 1e9) by
    // borrowing from tv_sec.
    // ---------------------------------------------------------------
    ops.adjust_phase_ns = [phc_clock_id](int64_t phase_ns) { step_phc_phase(phc_clock_id, phase_ns); };

    // ---------------------------------------------------------------
    // 4. adjust_frequency_ppb — slew the PHC oscillator
    // ---------------------------------------------------------------
    ops.adjust_frequency_ppb = [phc_clock_id](double ppb) {
        struct timex tmx{};
        tmx.modes = ADJ_FREQUENCY;
        // kernel freq units: ppb × 65.536 (i.e. ppb shifted into
        // the 16-bit fractional fixed-point the kernel expects)
        tmx.freq = static_cast<long>(ppb * 65.536);
        if (clock_adjtime(phc_clock_id, &tmx) != 0) {
            logging::console().error(
                "[gptp] adjust_frequency_ppb({:.3f}) failed: errno={} ({})", ppb, errno, logging::embed<40>(std::strerror(errno)));
        }
    };

    // ---------------------------------------------------------------
    // 5. get_link_speed — query ethtool for NIC speed
    // ---------------------------------------------------------------
    ops.get_link_speed = [raw_sock_fd, ifname = std::move(ifname)]() -> LinkSpeedMbps {
        return query_link_speed(raw_sock_fd, ifname.c_str());
    };

    return ops;
}

}  // namespace

// =================================================================
// Hardware-timestamping factory in passthrough mode (no PHC discipline)
// =================================================================
//
// Same hardware timestamping path as make_linux_phc_clock_ops, but the
// PHC is never written to. Phase / frequency corrections accumulate in
// the supplied SoftClock; reads return raw_PHC + virtual offset; wire
// timestamps are corrected before being returned to the protocol stack
// (the slave session still must call soft_clock.correct_timestamp on
// RX timestamps before feeding them to receive_frame, mirroring the
// SW factory's contract).

auto make_linux_phc_passthrough_ops(
    int raw_sock_fd, int phc_fd, SoftClock& soft_clock, std::string ifname, int if_index, ieee::Eui48 src_mac) -> GptpClockOps
{
    clockid_t const phc_clock_id = fd_to_clockid(phc_fd);
    GptpClockOps ops{};

    // 1. get_local_time_ns — raw PHC + SoftClock virtual offset.
    ops.get_local_time_ns = [phc_clock_id, &soft_clock]() -> int64_t {
        return soft_clock.correct_timestamp(clock_time_ns(phc_clock_id));
    };

    // 2. send_frame — same as the disciplined HW path, but the
    // returned TX timestamp is corrected via the SoftClock so it lands
    // in the same domain the servo's offset math expects.
    ops.send_frame = [raw_sock_fd, if_index, src_mac, &soft_clock](std::span<uint8_t const> gptp_payload) -> TxResult {
        if (!send_gptp_payload(raw_sock_fd, if_index, src_mac, gptp_payload)) {
            return TxResult{.ok = false, .tx_timestamp_ns = 0};
        }
        int64_t const hw_ns = harvest_tx_timestamp_ns(raw_sock_fd, /*prefer_hw=*/true);
        if (hw_ns != 0) {
            return TxResult{.ok = true, .tx_timestamp_ns = soft_clock.correct_timestamp(hw_ns)};
        }
        return TxResult{.ok = false, .tx_timestamp_ns = 0};
    };

    // 5. get_link_speed — same ethtool query.
    ops.get_link_speed = [raw_sock_fd, ifname = std::move(ifname)]() -> LinkSpeedMbps {
        return query_link_speed(raw_sock_fd, ifname.c_str());
    };

    return with_passthrough_adjust_ops(std::move(ops), phc_clock_id, soft_clock);
}

namespace {

/// make_linux_phc_passthrough_ops()'s phase step and frequency slew.
auto with_passthrough_adjust_ops(GptpClockOps ops, clockid_t const phc_clock_id, SoftClock& soft_clock) -> GptpClockOps
{
    // 3. adjust_phase_ns — virtual offset, no PHC modification.
    ops.adjust_phase_ns = [phc_clock_id, &soft_clock](int64_t phase_ns) {
        soft_clock.adjust_phase(phase_ns, clock_time_ns(phc_clock_id));
    };

    // 4. adjust_frequency_ppb — virtual rate, no clock_adjtime.
    ops.adjust_frequency_ppb = [phc_clock_id, &soft_clock](double ppb) {
        soft_clock.adjust_frequency(ppb, clock_time_ns(phc_clock_id));
    };

    return ops;
}

}  // namespace

// =================================================================
// Software-only timestamping factory (no PHC)
// =================================================================

auto make_linux_sw_clock_ops(int raw_sock_fd, SoftClock& soft_clock, std::string ifname, int if_index, ieee::Eui48 src_mac)
    -> GptpClockOps
{
    GptpClockOps ops{};

    // ---------------------------------------------------------------
    // 1. get_local_time_ns — read CLOCK_REALTIME with virtual corrections
    // ---------------------------------------------------------------
    ops.get_local_time_ns = [&soft_clock]() -> int64_t { return soft_clock.get_ptp_time_ns(clock_realtime_ns()); };

    // ---------------------------------------------------------------
    // 2. send_frame — transmit gPTP payload, harvest SOFTWARE TX timestamp
    // ---------------------------------------------------------------
    ops.send_frame = [raw_sock_fd, if_index, src_mac, &soft_clock](std::span<uint8_t const> gptp_payload) -> TxResult {
        if (!send_gptp_payload(raw_sock_fd, if_index, src_mac, gptp_payload)) {
            return TxResult{.ok = false, .tx_timestamp_ns = 0};
        }
        int64_t const sw_ns = harvest_tx_timestamp_ns(raw_sock_fd, /*prefer_hw=*/false);
        if (sw_ns != 0) {
            // Apply virtual clock corrections to the raw SW timestamp
            // so the servo sees it in the corrected domain.
            return TxResult{.ok = true, .tx_timestamp_ns = soft_clock.correct_timestamp(sw_ns)};
        }
        // Fallback: if we couldn't get a SW timestamp from the error queue,
        // use the current corrected time as an approximation.
        return TxResult{.ok = true, .tx_timestamp_ns = soft_clock.get_ptp_time_ns(clock_realtime_ns())};
    };

    // ---------------------------------------------------------------
    // 5. get_link_speed — same ethtool query as the PHC factory
    // ---------------------------------------------------------------
    ops.get_link_speed = [raw_sock_fd, ifname = std::move(ifname)]() -> LinkSpeedMbps {
        return query_link_speed(raw_sock_fd, ifname.c_str());
    };

    return with_soft_adjust_ops(std::move(ops), soft_clock);
}

namespace {

/// make_linux_sw_clock_ops()'s phase step and frequency slew.
auto with_soft_adjust_ops(GptpClockOps ops, SoftClock& soft_clock) -> GptpClockOps
{
    // ---------------------------------------------------------------
    // 3. adjust_phase_ns — update the SoftClock virtual offset
    // ---------------------------------------------------------------
    ops.adjust_phase_ns = [&soft_clock](int64_t phase_ns) { soft_clock.adjust_phase(phase_ns, clock_realtime_ns()); };

    // ---------------------------------------------------------------
    // 4. adjust_frequency_ppb — update the SoftClock virtual rate
    // ---------------------------------------------------------------
    ops.adjust_frequency_ppb = [&soft_clock](double ppb) { soft_clock.adjust_frequency(ppb, clock_realtime_ns()); };

    return ops;
}

}  // namespace

}  // namespace statusbar::gptp

#endif  // __linux__
