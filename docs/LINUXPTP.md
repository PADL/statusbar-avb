<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->

# linuxptp: the gPTP profile and the ptpclient library

On the Linux nodes ptp4l from linuxptp is the 802.1AS port, and statusbar
reads its state. This page has
two parts. The first is the ptp4l profile the nodes run, which the
linuxptp4avb package ships. The rest describes `statusbar/ptpclient`, the
library that asks ptp4l for grandmaster and port state and reads and steers
PHCs.

## The ptp4l profile (linuxptp4avb)

The linuxptp4avb Debian package installs the profile as
`/etc/linuxptp/gPTP-AVB.cfg` and runs it from `gptp.service`:

    ptp4l -f /etc/linuxptp/gPTP-AVB.cfg --step_threshold ${STEP_THRESHOLD} -i ${PTP_INTERFACE}

`PTP_INTERFACE` (default `eth0`) and `STEP_THRESHOLD` (default `1.0` s) come
from `/etc/default/gptp`. Both files are conffiles, so local edits survive an
upgrade. To run it by hand while the service is stopped:

    sudo systemctl stop gptp
    sudo ptp4l -f /etc/linuxptp/gPTP-AVB.cfg -i eth0 -m

The profile lists only what differs from ptp4l's defaults:

    [global]
    gmCapable               1
    priority1               248
    priority2               254
    logAnnounceInterval     0
    logSyncInterval         -3
    syncReceiptTimeout      3
    neighborPropDelayThresh 900
    min_neighbor_prop_delay -20000000
    assume_two_step         1
    path_trace_enabled      1
    follow_up_info          1
    transportSpecific       0x1
    ptp_dst_mac             01:80:C2:00:00:0E
    network_transport       L2
    delay_mechanism         P2P

- **Grandmaster capable at a low priority.** `gmCapable 1` with priority1 248,
  the default Milan v1.3 (4.2.6.2.1) gives a grandmaster-capable device. Any
  switch or device with a better priority1 wins the BMCA; the node serves time
  only when it hears nothing better. Sending Sync as grandmaster on a
  Raspberry Pi 5 needs the macb TX-timestamp patch carried by the
  `6.12.90-nohzfull-rt+` rtkernel variant; on an unpatched kernel ptp4l faults
  with "send sync failed".
- **neighborPropDelayThresh 900 ns.** Milan sets 800 ns on copper; 900 ns is a
  chosen margin. The Pi 5 links measure 242 to 326 ns.
- **Only the PHC.** ptp4l disciplines the NIC's PHC and nothing else. No
  phc2sys runs; chrony owns `CLOCK_REALTIME`. See
  [GPS_MEDIA_CLOCK.md](GPS_MEDIA_CLOCK.md) for why the two clocks are kept
  apart.

The file in the linuxptp4avb repository (`src/gPTP-AVB.cfg`) is the source of
truth and carries a comment on each choice.

A 2026-06 lab note on grandmaster sync quality with a GPS grandmaster clock is
kept in [history/LINUXPTP_LAB_NOTE_2026-06.md](history/LINUXPTP_LAB_NOTE_2026-06.md).


## ptpclient: grandmaster status from ptp4l

`ptpclient::PtpManagementClient` asks ptp4l which grandmaster the local clock
follows, as `pmc -u` does. ptp4l answers IEEE 1588 management messages on a
datagram socket (`uds_address`, `/var/run/ptp4l` by default), and only in its
own domain: a message whose domainNumber differs is ignored, so
`PtpManagementConfig::domain` must be ptp4l's (pmc `-d` semantics), else the
client sees no answer and reports unreachable.

The client is a `net::Pollable` for the reactor thread. On its first tick, and
every `period_ns` after, it sends GET PARENT_DATA_SET, GET CURRENT_DATA_SET and
GET TIME_PROPERTIES_DATA_SET, parses the responses as they arrive, and calls
its listener when the status or grandmaster changes. With `port_interface` set
it also sends linuxptp's GET PORT_PROPERTIES_NP (each port's interface name, so
the port identity is learnt, not configured) and GET PORT_DATA_SET (15.5.3.6.1),
and reports that port's `peerMeanPathDelay` in ns: on a gPTP port it is
802.1AS-2020's neighborPropDelay, measured whatever the port's role (11.2.2), the
`propagation_delay` of IEEE 1722.1-2021 Clause 7.4.40. Its own socket is a path
beside ptp4l's, as pmc's is (`dirname(uds_address)/statusbar-ptpmgmt.<pid>`),
removed on destruction.

The message layout is IEEE 1588-2019 Clause 15: the common header (13.3, as
`gptp::MessageHeader`), the management header (15.4.1), the MANAGEMENT TLV
(15.5.2) and the data sets (15.5.3). `build_management_get()` and
`parse_management_message()` are pure and portable, so the wire format is unit
tested without a ptp4l.

ptp4l's own DEFAULT_DATA_SET (15.5.3.1.1) is kept in `state().default_data_set`:
its clockIdentity, priorities, clockQuality and domain, as it sends them in its
Announce, whatever its configuration file gave it. ptp4l notifies no change of
it (a SET PRIORITY1 moves it), so it is polled with TIME_PROPERTIES_DATA_SET.
Two answers carry values it has too, and one that says other values than the
data set held fetches it at once, ahead of the poll: the answer to a
GRANDMASTER_SETTINGS_NP, whose clockQuality is ptp4l's own, and the
PARENT_DATA_SET of a ptp4l that is the grandmaster itself, whose grandmaster
priorities and clockQuality are its own (ptp4l notifies a change of that one).
The followed port's message intervals are kept in `state().port_intervals`, from
the same PORT_DATA_SET as its delay. An entity's AVB_INTERFACE descriptor reads
with both (IEEE 1722.1-2021 7.2.8: the fields are the PTP instance's and its
port's), so the descriptor agrees with the wire and with the clock identity at
the end of GET_AS_PATH, also where one ptp4l serves an interface whose address
is not the one its identity is made from.

## ptpclient: waking on a PTP deadline

`PtpTimeBridge::sleep_until_ptp` converts the PTP deadline to CLOCK_MONOTONIC,
sleeps with `clock_nanosleep` to `wake_refine_spin_ns` (plus a slew term)
before it, then busy-waits on CLOCK_MONOTONIC_RAW (a vDSO read, no syscall)
with a CPU pause hint to the deadline itself. The spin calls `sched_yield` only
every 20 us and not in the last 10 us: a yield lets an equal-priority
SCHED_FIFO thread sharing the core run during a long spin, but a yield per
iteration costs a syscall round trip each (about 1 us) and coarsens where the
wake lands.

`wake_refine_spin_ns` must cover the worst OS wake latency on the timer's core.
The default 50 us absorbs stray kernel work on a shared core; on an isolated
core (isolcpus/nohz_full, IRQs and kworkers moved off, deep C-states held off)
15-20 us is enough and halves the spin's CPU.

The optional `spin_headroom_ns` result is how far before the deadline the sleep
returned, less the slew term: what was left of the spin window, so the OS wake
latency is the window minus it. It is negative when the sleep overran the
deadline, and set only on success when the call slept (not when the deadline was
already inside the window). `PtpTimer::wake_headroom()` aggregates it; its
`min_ns` is the closest call, and a negative minimum shows up as a late wake in
`stats()`.

## The media timer's busy-spin window

`ptp.spin_ns` is how long before each wake the timer stops sleeping and busy-polls. The
default 50 µs covers kernel work stalling a shared core; with the timer's core isolated
(isolcpus/nohz_full, IRQs and kworkers off it, deep C-states disabled) 15000-20000 ns is enough.
