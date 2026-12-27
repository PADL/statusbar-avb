// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

#include "statusbar/gptp/gptp_linux_socket.hpp"

#if defined(__linux__)

#    include "statusbar/buffer/span_utils.hpp"
#    include "statusbar/gptp/gptp_base.hpp"
#    include "statusbar/gptp/gptp_time_util.hpp"
#    include "statusbar/ieee/ieee.hpp"
#    include "statusbar/logging/logging.hpp"
#    include "statusbar/net/net_posix_util.hpp"
#    include "statusbar/net/net_rawnet.hpp"

#    include <fcntl.h>
#    include <unistd.h>

#    include <algorithm>
#    include <array>
#    include <cerrno>
#    include <chrono>
#    include <cstdio>
#    include <cstring>
#    include <ctime>

#    include <arpa/inet.h>
#    include <linux/ethtool.h>
#    include <linux/if_ether.h>
#    include <linux/if_packet.h>
#    include <linux/net_tstamp.h>
#    include <linux/sockios.h>
#    include <net/if.h>
#    include <sys/ioctl.h>
#    include <sys/socket.h>

namespace statusbar::gptp {

namespace {
auto read_interface_hwaddr(int sock_fd, struct ifreq& ifr, GptpInterfaceInfo info) -> GptpInterfaceInfo;
auto join_gptp_multicast(int sock_fd, int if_index) -> bool;
auto add_gptp_membership(int sock_fd, struct packet_mreq const& mr) -> bool;
auto set_hw_timestamping(int sock_fd, char const* ifname, struct hwtstamp_config& hwcfg) -> bool;
auto open_phc_from_ts_info(int sock_fd, char const* ifname, struct ifreq& ifr, struct ethtool_ts_info const& ts_info) -> int;
auto open_phc_device(int phc_index) -> int;
}  // namespace

auto get_interface_info(int sock_fd, char const* ifname) -> GptpInterfaceInfo
{
    GptpInterfaceInfo info{};

    struct ifreq ifr{};
    std::strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);

    if (::ioctl(sock_fd, SIOCGIFINDEX, &ifr) < 0) {
        logging::console().error("SIOCGIFINDEX failed: {} ({})", logging::embed<48>(std::strerror(errno)), errno);
        return info;
    }
    info.if_index = ifr.ifr_ifindex;
    return read_interface_hwaddr(sock_fd, ifr, info);
}

namespace {

/// get_interface_info() once the index is known: the MAC address.
auto read_interface_hwaddr(int sock_fd, struct ifreq& ifr, GptpInterfaceInfo info) -> GptpInterfaceInfo
{
    if (::ioctl(sock_fd, SIOCGIFHWADDR, &ifr) < 0) {
        logging::console().error("SIOCGIFHWADDR failed: {} ({})", logging::embed<48>(std::strerror(errno)), errno);
        info.if_index = -1;
        return info;
    }
    for (int i = 0; i < 6; ++i) {
        info.mac.value[i] = static_cast<uint8_t>(ifr.ifr_hwaddr.sa_data[i]);
    }

    return info;
}

}  // namespace

auto open_raw_gptp_socket() -> int
{
    int const fd = ::socket(AF_PACKET, SOCK_RAW, htons(GPTP_ETHERTYPE));
    if (fd < 0) {
        logging::console().error("socket(AF_PACKET) failed: {} ({})", logging::embed<48>(std::strerror(errno)), errno);
        logging::console().status("Hint: grant CAP_NET_RAW with ./scripts/device/setcaps.sh");
    }
    return fd;
}

auto bind_gptp_socket(int sock_fd, int if_index) -> bool
{
    struct sockaddr_ll bind_addr{};
    bind_addr.sll_family = AF_PACKET;
    bind_addr.sll_protocol = htons(GPTP_ETHERTYPE);
    bind_addr.sll_ifindex = if_index;
    if (::bind(sock_fd, net::sockaddr_cast(bind_addr), sizeof(bind_addr)) < 0) {
        logging::console().error("bind failed: {} ({})", logging::embed<48>(std::strerror(errno)), errno);
        return false;
    }
    return join_gptp_multicast(sock_fd, if_index);
}

namespace {

/// bind_gptp_socket() once bound: join the gPTP multicast group.
auto join_gptp_multicast(int sock_fd, int if_index) -> bool
{
    struct packet_mreq mr{};
    mr.mr_ifindex = if_index;
    mr.mr_type = PACKET_MR_MULTICAST;
    mr.mr_alen = 6;
    std::memcpy(mr.mr_address, GPTP_MULTICAST_MAC.value.data(), 6);
    return add_gptp_membership(sock_fd, mr);
}

/// join_gptp_multicast()'s membership request.
auto add_gptp_membership(int sock_fd, struct packet_mreq const& mr) -> bool
{
    if (::setsockopt(sock_fd, SOL_PACKET, PACKET_ADD_MEMBERSHIP, &mr, sizeof(mr)) < 0) {
        logging::console().error("PACKET_ADD_MEMBERSHIP failed: {} ({})", logging::embed<48>(std::strerror(errno)), errno);
        return false;
    }

    return true;
}

}  // namespace

auto enable_hw_timestamping(int sock_fd, char const* ifname) -> bool
{
    struct hwtstamp_config hwcfg{};
    hwcfg.tx_type = HWTSTAMP_TX_ON;
    hwcfg.rx_filter = HWTSTAMP_FILTER_PTP_V2_EVENT;
    return set_hw_timestamping(sock_fd, ifname, hwcfg);
}

namespace {

/// enable_hw_timestamping()'s request to the driver.
auto set_hw_timestamping(int sock_fd, char const* ifname, struct hwtstamp_config& hwcfg) -> bool
{
    struct ifreq ifr{};
    std::strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
    net::set_ifr_data(ifr, &hwcfg);

    if (::ioctl(sock_fd, SIOCSHWTSTAMP, &ifr) < 0) {
        logging::console().error("SIOCSHWTSTAMP failed: {} ({})", logging::embed<48>(std::strerror(errno)), errno);
        return false;
    }
    return true;
}

}  // namespace

auto enable_so_timestamping_hw(int sock_fd) -> bool
{
    int const flags = SOF_TIMESTAMPING_TX_HARDWARE | SOF_TIMESTAMPING_RX_HARDWARE | SOF_TIMESTAMPING_RAW_HARDWARE;
    if (::setsockopt(sock_fd, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof(flags)) < 0) {
        logging::console().error("SO_TIMESTAMPING (HW) failed: {} ({})", logging::embed<48>(std::strerror(errno)), errno);
        return false;
    }
    return true;
}

auto enable_so_timestamping_sw(int sock_fd) -> bool
{
    int const flags = SOF_TIMESTAMPING_TX_SOFTWARE | SOF_TIMESTAMPING_RX_SOFTWARE | SOF_TIMESTAMPING_SOFTWARE;
    if (::setsockopt(sock_fd, SOL_SOCKET, SO_TIMESTAMPING, &flags, sizeof(flags)) < 0) {
        logging::console().error("SO_TIMESTAMPING (SW) failed: {} ({})", logging::embed<48>(std::strerror(errno)), errno);
        return false;
    }
    return true;
}

auto open_phc_for_interface(int sock_fd, char const* ifname) -> int
{
    struct ethtool_ts_info ts_info{};
    ts_info.cmd = ETHTOOL_GET_TS_INFO;

    struct ifreq ifr{};
    std::strncpy(ifr.ifr_name, ifname, IFNAMSIZ - 1);
    net::set_ifr_data(ifr, &ts_info);
    return open_phc_from_ts_info(sock_fd, ifname, ifr, ts_info);
}

namespace {

/// open_phc_for_interface()'s ethtool request, then the PHC it names.
auto open_phc_from_ts_info(int sock_fd, char const* ifname, struct ifreq& ifr, struct ethtool_ts_info const& ts_info) -> int
{
    if (::ioctl(sock_fd, SIOCETHTOOL, &ifr) < 0) {
        logging::console().error("ETHTOOL_GET_TS_INFO failed: {} ({})", logging::embed<48>(std::strerror(errno)), errno);
        return -1;
    }

    int const phc_index = ts_info.phc_index;
    if (phc_index < 0) {
        logging::console().warning("No PHC associated with {}", logging::embed<16>(ifname));
        return -1;
    }
    return open_phc_device(phc_index);
}

/// Open /dev/ptp<phc_index>.
auto open_phc_device(int const phc_index) -> int
{
    char phc_path[32];
    std::snprintf(phc_path, sizeof(phc_path), "/dev/ptp%d", phc_index);

    int const phc_fd = ::open(phc_path, O_RDWR);
    if (phc_fd < 0) {
        logging::console().error(
            "Failed to open {}: {} ({})",
            logging::embed<16>(static_cast<char const*>(phc_path)),
            logging::embed<40>(std::strerror(errno)),
            errno);
        return -1;
    }

    logging::console().status("PHC: {} (index {})", logging::embed<16>(static_cast<char const*>(phc_path)), phc_index);
    return phc_fd;
}

}  // namespace

auto extract_so_timestamping_ns(struct msghdr const& msg, bool prefer_hw) -> int64_t
{
    for (auto* cmsg = CMSG_FIRSTHDR(&msg); cmsg != nullptr; cmsg = CMSG_NXTHDR(const_cast<struct msghdr*>(&msg), cmsg)) {
        if ((cmsg->cmsg_level == SOL_SOCKET) && (cmsg->cmsg_type == SO_TIMESTAMPING)) {
            // A message too short to hold the three stamps carries no timestamp.
            if (cmsg->cmsg_len < CMSG_LEN(3 * sizeof(struct timespec))) {
                return 0;
            }
            auto const* ts = net::cmsg_data_as<struct timespec>(cmsg);
            // ts[0] = software (CLOCK_REALTIME), ts[1] = deprecated, ts[2] = raw hardware
            int const slot = prefer_hw ? 2 : 0;
            // A stamp that is no time (kernel_time_ns()) is no timestamp.
            return kernel_time_ns(ts[slot].tv_sec, ts[slot].tv_nsec).value_or(0);
        }
    }
    return 0;
}

namespace {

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

/// recvmsg() of one frame, again after each EINTR. Returns the frame's
/// length, or -1 when recvmsg() fails or the frame is shorter than an
/// Ethernet header.
[[nodiscard]] auto recv_ethernet_frame(int const sock_fd, struct msghdr& msg) -> ssize_t
{
    ssize_t n = 0;
    do {
        n = ::recvmsg(sock_fd, &msg, 0);
    } while ((n < 0) && (errno == EINTR));
    if (n < 0) {
        return -1;
    }
    if (static_cast<size_t>(n) < ieee::protocols::ETHERNET_HEADER_SIZE) {
        return -1;
    }
    return n;
}

/// Receive one frame into @p frame_buf. Returns its length and leaves its
/// timestamp in @p rx_ns_out, the raw hardware one when @p prefer_hw and the
/// software one otherwise. Returns -1 and leaves @p rx_ns_out as it was when
/// no whole Ethernet header arrived.
[[nodiscard]] auto recv_stamped_frame(int const sock_fd, std::span<uint8_t> frame_buf, int64_t& rx_ns_out, bool const prefer_hw)
    -> ssize_t
{
    uint8_t ctrl_buf[256]{};
    struct iovec iov{.iov_base = frame_buf.data(), .iov_len = frame_buf.size()};
    struct msghdr msg = msghdr_over(iov, ctrl_buf);
    ssize_t const n = recv_ethernet_frame(sock_fd, msg);
    if (n >= 0) {
        rx_ns_out = extract_so_timestamping_ns(msg, prefer_hw);
    }
    return n;
}

/// Copy the payload of the @p frame_len octet Ethernet frame in @p frame_buf
/// to @p payload_out, as much of it as fits. Returns the octets copied.
[[nodiscard]] auto copy_frame_payload(
    std::array<uint8_t, net::MAX_ETHERNET_FRAME_SIZE> const& frame_buf, size_t const frame_len, std::span<uint8_t> payload_out)
    -> ssize_t
{
    size_t const payload_len = frame_len - ieee::protocols::ETHERNET_HEADER_SIZE;
    auto const payload_in = make_const_span(frame_buf, {.start = ieee::protocols::ETHERNET_HEADER_SIZE, .length = payload_len});
    span_copy(payload_out, payload_in);
    size_t const copy_len = std::min(payload_len, payload_out.size());
    return static_cast<ssize_t>(copy_len);
}

}  // namespace

auto recv_gptp_frame(int sock_fd, std::span<uint8_t> payload_out, int64_t& rx_ns_out, bool prefer_hw) -> ssize_t
{
    std::array<uint8_t, net::MAX_ETHERNET_FRAME_SIZE> frame_buf{};
    ssize_t const n = recv_stamped_frame(sock_fd, frame_buf, rx_ns_out, prefer_hw);
    if (n < 0) {
        return -1;
    }
    return copy_frame_payload(frame_buf, static_cast<size_t>(n), payload_out);
}

auto clock_realtime_ns() -> int64_t
{
    struct timespec ts{};
    clock_gettime(CLOCK_REALTIME, &ts);
    return kernel_time_ns(ts.tv_sec, ts.tv_nsec).value_or(0);
}

auto compute_poll_timeout_ms(sm::TimePoint deadline, sm::TimePoint now, int cap_ms) -> int
{
    if (deadline == sm::TimePoint::max()) {
        return cap_ms;
    }
    auto const remaining = std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now);
    return static_cast<int>(std::max<int64_t>(0, std::min<int64_t>(remaining.count(), cap_ms)));
}

}  // namespace statusbar::gptp

#endif  // __linux__
