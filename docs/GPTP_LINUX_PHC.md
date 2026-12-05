<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->

# gPTP Linux PHC Factory

How statusbar's own gPTP slave (`GptpSlavePort`) is bound to a Linux PTP
hardware clock (PHC) and a raw socket. The core gPTP code (port, servo,
state machines) is platform-agnostic and reaches the hardware only through
the five `GptpClockOps` lambdas; `statusbar/gptp/gptp_clock_ops_linux.hpp`
has the Linux factories that fill them in. Unit tests drive the same port
with a software mock on any host.

Production Linux nodes run ptp4l as their gPTP port (see
[LINUXPTP.md](LINUXPTP.md)). The built-in slave is used by
`statusbar-gptp-slave` and by `statusbar-owlm-tool --time-source=gptp-slave`.
Never run either on an interface ptp4l already uses.

## Overview

Three factories, one per timestamping mode. Each takes an already-open raw
socket plus the interface name, index and MAC (for the link-speed query
and the Ethernet header of outgoing frames):

```cpp
// Hardware timestamps; the servo steers the PHC itself.
auto ops = make_linux_phc_clock_ops(raw_fd, phc_fd, ifname, if_index, mac);

// Hardware timestamps; the PHC is only read, and the servo's corrections
// accumulate in a SoftClock (the PHC is never written).
auto ops = make_linux_phc_passthrough_ops(raw_fd, phc_fd, soft_clock, ifname, if_index, mac);

// Software timestamps for a NIC without a PHC; the servo steers a SoftClock.
auto ops = make_linux_sw_clock_ops(raw_fd, soft_clock, ifname, if_index, mac);
```

With the two SoftClock factories the event loop must pass every RX (and,
for software stamps, TX) timestamp through `soft_clock.correct_timestamp()`
before handing it to the port.

The privileged setup (socket creation, NIC timestamping, PHC open) stays
with the caller because it needs `CAP_NET_RAW` and differs per deployment.
`gptp_linux_socket.hpp` has helpers for each step, and `SlaveSession` does
all of it.

## File layout

```
statusbar/gptp/
├── gptp_clock_ops_linux.{hpp,cpp}   the three factories
├── gptp_linux_socket.{hpp,cpp}      socket, timestamping and PHC setup helpers
├── gptp_slave_session.{hpp,cpp}     SlaveSession: the whole slave for a poll() loop
├── gptp_slave_linux_tool.cpp        statusbar-gptp-slave
└── gptp_read_ntpshm_tool.cpp        statusbar-gptp-ntpshm (reads an NTP SHM segment)
```

## The five GptpClockOps lambdas

### 1. `get_local_time_ns` → `clock_gettime(phc_clock_id)`

The PHC device (`/dev/ptp0`, `/dev/ptp1`, etc.) exposes a kernel
`clockid_t` via the `FD_TO_CLOCKID` macro:

```cpp
// ((~(clockid_t)(fd) << 3) | 3)
clockid_t const phc_clock_id = ((~static_cast<clockid_t>(phc_fd)) << 3) | 3;
```

The same conversion is in `statusbar/ptpclient/ptpclient_linuxptp.cpp`.

```cpp
ops.get_local_time_ns = [phc_clock_id]() -> int64_t {
    struct timespec ts{};
    clock_gettime(phc_clock_id, &ts);
    return ts.tv_sec * 1'000'000'000LL + ts.tv_nsec;
};
```

This reads the **hardware clock on the NIC** — the same clock that
stamps incoming/outgoing PTP frames. It is the clock being disciplined
by the servo.

### 2. `send_frame` → `sendto()` + `recvmsg(MSG_ERRQUEUE)`

When a gPTP event message is transmitted, the NIC captures the precise
TX timestamp in hardware. The kernel delivers it back to userspace
asynchronously via the socket's **error queue**.

```cpp
ops.send_frame = [raw_sock_fd, dst_addr](std::span<uint8_t const> payload) -> TxResult {
    // 1. Send the frame
    sendto(raw_sock_fd, payload.data(), payload.size(), 0,
           (struct sockaddr*)&dst_addr, sizeof(dst_addr));

    // 2. Poll the error queue for the TX timestamp
    //    (up to 10 tries, each a poll() of at most 1 ms)
    struct msghdr msg{};
    struct iovec iov{};
    uint8_t ctrl_buf[256]{};
    uint8_t dummy_buf[256]{};
    iov.iov_base = dummy_buf;
    iov.iov_len = sizeof(dummy_buf);
    msg.msg_iov = &iov;
    msg.msg_iovlen = 1;
    msg.msg_control = ctrl_buf;
    msg.msg_controllen = sizeof(ctrl_buf);

    struct pollfd pfd{.fd = raw_sock_fd, .events = POLLERR};
    for (int retry = 0; retry < 10; ++retry) {
        if (poll(&pfd, 1, 1) <= 0) {
            continue;
        }
        ssize_t n = recvmsg(raw_sock_fd, &msg, MSG_ERRQUEUE);
        if (n < 0) {
            continue;
        }
        // 3. Extract the HW timestamp from the cmsg
        for (auto* cmsg = CMSG_FIRSTHDR(&msg); cmsg;
             cmsg = CMSG_NXTHDR(&msg, cmsg)) {
            if (cmsg->cmsg_level == SOL_SOCKET
                && cmsg->cmsg_type == SO_TIMESTAMPING) {
                auto* ts = (struct timespec*)CMSG_DATA(cmsg);
                // ts[0] = software, ts[1] = deprecated,
                // ts[2] = hardware (RAW)
                int64_t hw_ns = ts[2].tv_sec * 1'000'000'000LL
                              + ts[2].tv_nsec;
                return TxResult{.ok = true, .tx_timestamp_ns = hw_ns};
            }
        }
    }
    return TxResult{.ok = false, .tx_timestamp_ns = 0};
};
```

The `ts[2]` slot is the `SOF_TIMESTAMPING_RAW_HARDWARE` timestamp —
the PHC's reading at the instant the frame hit the wire. This is
`t1` in the Pdelay exchange.

**Reference**: OpenAvnu `linux_hal_generic.cpp:283-369`
(`HWTimestamper_txtimestamp`).

### 3. `adjust_frequency_ppb` → `clock_adjtime(ADJ_FREQUENCY)`

The kernel's `clock_adjtime` system call steers the PHC's frequency
synthesizer. The `struct timex` field `freq` is in units of
**ppb × 65536** (shifted fixed-point), not plain ppb:

```cpp
ops.adjust_frequency_ppb = [phc_clock_id](double ppb) {
    struct timex tmx{};
    tmx.modes = ADJ_FREQUENCY;
    // kernel freq units: ppb × 65.536 (i.e. ppb << 16 / 1000)
    tmx.freq = static_cast<long>(ppb * 65.536);
    clock_adjtime(phc_clock_id, &tmx);
};
```

This is the steady-state servo output — called every sync interval
(125 ms standard, 31.25 ms automotive) to slew the hardware clock
toward the grandmaster rate.

**Reference**: OpenAvnu `linux_hal_generic.cpp:216-222` (`Adjust()`
method).

### 4. `adjust_phase_ns` → `clock_adjtime(ADJ_SETOFFSET)`

For large phase corrections (when the servo's phase error exceeds
`servo_phase_jump_threshold_ns` for
`servo_phase_jump_consecutive_samples` consecutive syncs), we step
the PHC clock:

```cpp
ops.adjust_phase_ns = [phc_clock_id](int64_t phase_ns) {
    struct timex tmx{};
    tmx.modes = ADJ_SETOFFSET | ADJ_NANO;
    tmx.time.tv_sec = phase_ns / 1'000'000'000LL;
    // The usec field carries nanoseconds when ADJ_NANO is set.
    tmx.time.tv_usec = phase_ns % 1'000'000'000LL;
    clock_adjtime(phc_clock_id, &tmx);
};
```

The real code (`step_phc_phase()`) also keeps `tv_usec` in [0, 1e9) for a
negative step, since some drivers reject a negative field, and falls back
to `clock_settime` with the absolute target when the driver refuses a large
ADJ_SETOFFSET (a first sync to a grandmaster on another epoch).

### 5. `get_link_speed` → `ioctl(SIOCETHTOOL)`

```cpp
ops.get_link_speed = [raw_sock_fd, ifname]() -> LinkSpeedMbps {
    struct ifreq ifr{};
    struct ethtool_cmd ecmd{};
    strncpy(ifr.ifr_name, ifname.c_str(), IFNAMSIZ);
    ecmd.cmd = ETHTOOL_GSET;
    ifr.ifr_data = (char*)&ecmd;
    if (ioctl(raw_sock_fd, SIOCETHTOOL, &ifr) < 0) {
        return LinkSpeedMbps::Unknown;
    }
    switch (ethtool_cmd_speed(&ecmd)) {
        case 10:    return LinkSpeedMbps::Mbps10;
        case 100:   return LinkSpeedMbps::Mbps100;
        case 1000:  return LinkSpeedMbps::Mbps1000;
        case 10000: return LinkSpeedMbps::Mbps10000;
        default:    return LinkSpeedMbps::Unknown;
    }
};
```

Used by the port to look up PHY delay compensation values
(`GptpConfig::phy_delay_1g`, etc.).

## Caller setup (before calling the factory)

The steps, with the `gptp_linux_socket.hpp` helper for each:

| Step | Helper | What it does |
|------|--------|--------------|
| 1 | `open_raw_gptp_socket()` | `socket(AF_PACKET, SOCK_RAW, htons(0x88F7))` |
| 2 | `get_interface_info(fd, ifname)` | ifindex and MAC (SIOCGIFINDEX, SIOCGIFHWADDR) |
| 3 | `bind_gptp_socket(fd, if_index)` | bind to the interface and join 01:80:C2:00:00:0E (PACKET_ADD_MEMBERSHIP) |
| 4 | `enable_hw_timestamping(fd, ifname)` | SIOCSHWTSTAMP with HWTSTAMP_TX_ON and HWTSTAMP_FILTER_PTP_V2_EVENT |
| 5 | `enable_so_timestamping_hw(fd)` or `enable_so_timestamping_sw(fd)` | SO_TIMESTAMPING, RAW_HARDWARE or SOFTWARE flags |
| 6 | `open_phc_for_interface(fd, ifname)` | ETHTOOL_GET_TS_INFO for the PHC index, then open `/dev/ptpN` |
| 7 | one of the three factories | build the `GptpClockOps` |

Then build the port:

```cpp
auto cfg = GptpConfig::avnu_automotive_slave_defaults();  // or standard_defaults()
GptpSlavePort port{cfg, std::move(ops)};
port.start(now, /*link_up=*/true);
```

`SlaveSession` (`gptp_slave_session.hpp`) runs these steps from a
`SlaveSessionConfig` (interface, profile, software or hardware
timestamping, PHC passthrough, servo and holdover settings), owns the
socket, PHC, port and `GptpTimeBridge`, and exposes `poll_fds()`,
`dispatch(fd, now)` and `tick(now)` for the caller's own `poll()` loop.

## RX timestamp flow

When the event loop calls `recvmsg()` on the raw socket to receive
a gPTP frame, the kernel attaches the HW RX timestamp as a
`SO_TIMESTAMPING` cmsg — same cmsg parsing logic as the TX error
queue path but from the regular receive instead of `MSG_ERRQUEUE`.

The event loop extracts the timestamp and passes it to:

```cpp
port.receive_frame(gptp_payload, rx_hw_timestamp_ns, now);
```

The port applies PHY delay compensation internally
(`rx_adjusted = rx_hw_timestamp_ns - phy_delay_rx`).

**Reference**: OpenAvnu `linux_hal_generic.cpp:134-151` (RX timestamp
extraction from cmsg in the regular receive path).

## Cross-timestamp support (optional)

For applications that need to correlate PHC time with
`CLOCK_REALTIME` or `CLOCK_MONOTONIC` (e.g., for NTP SHM output),
the Linux PHC driver may support precise cross-timestamping:

```cpp
struct ptp_sys_offset_precise offset{};
ioctl(phc_fd, PTP_SYS_OFFSET_PRECISE, &offset);
// offset.device = PHC time
// offset.sys_realtime = CLOCK_REALTIME at the same instant
```

Or the multi-sample fallback:

```cpp
struct ptp_sys_offset offset{};
offset.n_samples = 5;
ioctl(phc_fd, PTP_SYS_OFFSET, &offset);
// Pick the sample pair with the smallest bracketing interval.
```

This is not part of the core `GptpClockOps` interface. The reader that
does it is `ptpclient::PhcDevice` (PRECISE, then EXTENDED against
CLOCK_MONOTONIC_RAW, then a software bracket); see
[LINUXPTP.md](LINUXPTP.md), "ptpclient: PHC cross-timestamps".

**Reference**: OpenAvnu `linux_hal_generic.cpp:450-501`
(`HWTimestamper_gettime`).

## Required Linux headers

```cpp
#include <linux/net_tstamp.h>     // SOF_TIMESTAMPING_*, hwtstamp_config
#include <linux/sockios.h>        // SIOCSHWTSTAMP, SIOCETHTOOL
#include <linux/ethtool.h>        // ethtool_ts_info, ETHTOOL_GET_TS_INFO
#include <linux/ptp_clock.h>      // PTP_SYS_OFFSET, PTP_CLOCK_GETCAPS
#include <sys/timex.h>            // struct timex, ADJ_FREQUENCY, ADJ_SETOFFSET
#include <sys/socket.h>           // AF_PACKET, SOL_SOCKET, SO_TIMESTAMPING
#include <linux/if_packet.h>      // sockaddr_ll, PACKET_ADD_MEMBERSHIP
```

These exist only on Linux, so the factories, the socket helpers,
`SlaveSession` and the tools build only there (`#if defined(__linux__)`).

## Related code

| What | Where | Notes |
|------|-------|-------|
| Socket, timestamping and PHC setup | `statusbar/gptp/gptp_linux_socket.{hpp,cpp}` | The helpers in the table above |
| FD_TO_CLOCKID | `statusbar/gptp/gptp_clock_ops_linux.cpp`, `statusbar/ptpclient/ptpclient_linuxptp.cpp` | The same macro in both |
| NTP SHM reader | `statusbar/gptp/gptp_ntpshm.{hpp,cpp}` | Reader only, for interop with ptp4l/chrony |
| Raw packet I/O for the other protocols | `statusbar/net/net_rawnet.{hpp,cpp}` in statusbar-core | `RawnetContext`; gPTP uses its own socket |
| OpenAvnu gPTP daemon | upstream `daemons/gptp/linux/src/linux_hal_generic.cpp` | The original reference for the PHC calls cited above |

## The slave daemon (`statusbar-gptp-slave`)

`statusbar/gptp/gptp_slave_linux_tool.cpp` parses its options into a
`SlaveSessionConfig`, starts a `SlaveSession`, and loops on `poll()` (100 ms
cap) calling `dispatch()` on a readable socket and `tick()` every pass,
until SIGINT or SIGTERM. Options:

| Option | Default | Meaning |
|--------|---------|---------|
| `--interface NAME` | `eth0` | Interface to run gPTP on |
| `--profile {standard,automotive}` | `standard` | 802.1AS or the AVnu Automotive profile |
| `--manual-peer-delay NS` | `-1` (measure) | Fixed peer delay; disables the Pdelay exchange |
| `--phase-jump-threshold NS` | from the profile | Phase error past which the PHC is stepped |
| `--servo-kp K`, `--servo-ki K` | 1.0, 0.0003 | Servo PI gains |
| `--software` | off | Software timestamps, no PHC |
| `--no-bridge` | off | Do not keep the gPTP to CLOCK_MONOTONIC_RAW bridge |
| `--holdover-drift-ppb N` | `15000` | How fast the bridge's worst-case error grows without Sync |
| `--fixed-error-ns NS` | `0` | Hardware error no measurement shows, added to the bridge's bound |
| `--verbose` | off | Print every sync update |

```
sudo statusbar-gptp-slave --interface=eth0 --profile=automotive --verbose
```

## Tests

1. **Unit tests** (any host): `gptp_slave_port_test.cpp` drives
   `GptpSlavePort` through Sync, Follow_Up and Pdelay with a software mock
   of `GptpClockOps` and checks the observer callbacks, servo convergence
   and state transitions. `gptp_servo_test`, `gptp_time_bridge_test` and
   `gptp_slave_session_test` cover the servo, the bridge and the session
   logic.
2. **Functional test** (Linux, label `functional`):
   `gptp_slave_session_functional_test.cpp` checks that a `SlaveSession`
   on a missing interface, or without `CAP_NET_RAW`, fails `start()`
   cleanly.
3. **On hardware**: run `statusbar-gptp-slave` on a NIC with a PHC against a
   grandmaster and check that the offset converges to within about a
   microsecond and the frequency correction settles, that the automotive
   profile with a manual peer delay syncs, and that a link down and up
   re-acquires sync. Use an interface no ptp4l runs on.
