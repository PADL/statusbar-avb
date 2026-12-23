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

The client is a `net::Pollable` for the reactor thread, event-driven: one fetch
of the data sets it follows, then ptp4l's notifications. While ptp4l is
unreachable it sends GET PARENT_DATA_SET every `retry_period_ns`, once with
transportSpecific 0 and once with 1, since ptp4l drops a request whose
transportSpecific is not its UDS port's (the global `transportSpecific`, 1 in a
gPTP configuration, unless `ignore_transport_specific`). The first answer gives
the UDS port's value, used from then on (a port's notifications carry that port's
own, which is not used), and starts the fetch: GET PARENT_DATA_SET,
CURRENT_DATA_SET, TIME_PROPERTIES_DATA_SET, DEFAULT_DATA_SET and every port's
PORT_DATA_SET (15.5.3.6.1); with `port_interface` set also linuxptp's PORT_PROPERTIES_NP (each
port's interface name, so the port identity is learnt, not configured), before the
PORT_DATA_SET; the grandmaster settings,
if any; and SET SUBSCRIBE_EVENTS_NP. The status stays unreachable until
PARENT_DATA_SET says which grandmaster ptp4l follows. The header's
minorVersionPTP is not checked (linuxptp sends 0x12 by default). The client
reports that port's
`peerMeanPathDelay` in ns: on a gPTP port it is 802.1AS-2020's neighborPropDelay,
measured whatever the port's role (11.2.2), the `propagation_delay` of IEEE
1722.1-2021 Clause 7.4.40.
`state().follows_port` says it was given a port to follow. Its own socket is autobound to an abstract address
(Linux `bind()` with only the address family), unique to each client and gone
with the socket; ptp4l answers to the sender's address (`recvfrom`, then
`sendto`), so nothing is created in the filesystem. Each client has its own source
port identity (the pid and a per-client port number), which ptp4l keys a
subscription by.

The message layout is IEEE 1588-2019 Clause 15: the common header (13.3, as
`gptp::MessageHeader`), the management header (15.4.1), the MANAGEMENT TLV
(15.5.2) and the data sets (15.5.3), as packed structs
(`ptpclient_management_format.hpp`, with linuxptp's implementation-specific data
sets as its `tlv.h` lays them out). `build_management_message()` and
`parse_management_message()` are pure and portable, so the wire format is unit
tested without a ptp4l, and fuzzed.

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

Every port's portState is kept in `state().port_states` (by portNumber, the
first `MAX_PTP4L_PORTS`), from each PORT_DATA_SET answered or notified, and a
change is reported. `clock_synchronized(state)` reads them: ptp4l's clock is
synchronised to its domain while it follows a grandmaster with a port in SLAVE,
or is the grandmaster with a port in MASTER and none UNCALIBRATED (linuxptp
reports its PS_GRAND_MASTER as MASTER). linuxptp moves a port from SLAVE to
UNCALIBRATED when its servo jumps or unlocks, and back once it locks again.
ptp4l steps the clock before it dispatches the fault, so a host learns of a step
just after it happens.
`ptp4l_report_settled(state)` says whether a state says what ptp4l has chosen: it
answers, and every port its DEFAULT_DATA_SET's numberPorts counts has a state.
Mid-fetch, while the PORT_DATA_SETs arrive one by one, it is false, and a consumer
keeps what it had.

### Notifications, polling and grandmaster settings

The client always subscribes to `port_state` and `parent_data_set`, to `cmlds`
when it follows a port (`port_interface`), and to the further events in
`PtpManagementConfig::events` (`time_sync`). ptp4l pushes, to the socket that
last subscribed with the client's source port identity, an unsolicited RESPONSE
carrying the whole data set an event concerns: a port's PORT_DATA_SET on each
state change, PARENT_DATA_SET when it changes (linuxptp 4.2), a port's
CMLDS_INFO_NP on each asCapable change and peer delay measurement (linuxptp 4.3,
named by the header's sourcePortIdentity) and TIME_STATUS_NP on each clock
update. They are parsed as the answers to GETs are. A new parent also fetches
CURRENT_DATA_SET and TIME_PROPERTIES_DATA_SET again; TIME_STATUS_NP is kept in
`state().time_status` and reports nothing by itself. The followed port's
CMLDS_INFO_NP gives `state().as_capable` (as linuxptp reports it: `asCapable
true` is always_capable) and its peer delay; it is fetched once with the rest,
again when the port's state changes, and DISABLED or FAULTY makes it
not_capable once known, since linuxptp keeps asCapable as it was there. A ptp4l
before 4.3 echoes the `cmlds` bit without honouring it: asCapable then stays
unknown, and the followed port's PORT_DATA_SET is polled for its peer delay
until a first CMLDS_INFO_NP comes. ptp4l notifies nothing for
TIME_PROPERTIES_DATA_SET, so it is polled every `poll_period_ns`, with every
port's PORT_DATA_SET, the followed port's CMLDS_INFO_NP and PARENT_DATA_SET too
while ptp4l holds no subscription (it refuses one on the read-only socket; that
refusal is not reported in `state().refused`).

A client given an enabled `servo_stability` (a `ServoStability`: an offset and a
number of updates, linuxptp's `servo_offset_threshold` and
`servo_num_offset_values`, plus an unsettle bound) subscribes to `time_sync` and
reports `state().servo_stable`. It turns true once that many TIME_STATUS_NP in a
row carry a master offset within the offset, and false from one beyond the
unsettle bound (0: the offset, linuxptp's own rule), from a new parent port or
grandmaster (linuxptp resets its servo on a new best master), and from each start
of a reachable spell. The wider unsettle bound keeps a settled servo's outliers
from flapping a consumer; a step-sized offset still unsettles it. ptp4l as its own
grandmaster reads settled, its clock steered by nothing, only until it has
followed another grandmaster in the spell: after that, a re-lock (LISTENING, then
MASTER, then SLAVE) reads unsettled until the servo settles. ptp4l reports a port
SLAVE as soon as its servo first locks, just after its step, while it may still
be pulling the clock's frequency hard and step again; this says when that has
ended. A zero offset, the default, disables the rule as it disables linuxptp's:
nothing is subscribed and `servo_stable` stays unset. A socket that refuses the
subscription (`state().subscribed` false) brings no updates, so a followed
grandmaster's servo never reads settled.

A client given `path_trace_period_ns` also asks for PATH_TRACE_LIST (managementId
0x2015, IEEE 802.1AS-2020 Clause 14.6) once a period and at each
PARENT_DATA_SET: `state().path_trace` is its pathSequence, grandmaster first,
ptp4l's own clock last; empty when ptp4l's parent sends no path trace, and ptp4l
then sends none (IEEE 802.1AS-2020 Clauses 10.3.11.2.1 (d), 10.3.16.2.1 (f)). A new grandmaster's is asked for at once and the last
one's is held until it comes (`state().path_trace_awaited`), so a host sees the
path change once per grandmaster. A ptp4l that refuses it is not asked again
until it is found again (`state().path_trace_refused`), and the held path is
then dropped. The default period, 0, asks nothing.

The subscription lasts `subscription_duration_s` (6 s by default; 65535 would
never expire and is refused) and is renewed three times per duration, as phc2sys
does (pmc_agent.c), so one renewal can be lost before ptp4l prunes it
(clock.c `clock_prune_subscriptions`). A renewal is a GET then a SET of
SUBSCRIBE_EVENTS_NP, with a GET of GRANDMASTER_SETTINGS_NP when the client set
some: an answer to the GET without our events is a restarted ptp4l, a new
instance, so the client forgets every data set the old one gave (the status reads
unreachable until the new one answers PARENT_DATA_SET), fetches everything again
and sends its settings, and settings other than ours are sent again. It is also
the keepalive: two renewals without any answer from ptp4l make the client
unreachable, and so does a send ptp4l's socket refuses (ENOENT,
ECONNREFUSED: it exited or is restarting); everything learnt is then forgotten and
the probes resume. `state().error` then holds that error, also when an earlier
send had left another there (EAGAIN from a send that met ptp4l's full queue). A
client being destroyed unsubscribes (an empty bitmask).

`set_grandmaster_settings()` sends SET GRANDMASTER_SETTINGS_NP: the clockQuality
(clockClass, clockAccuracy, offsetScaledLogVariance), currentUtcOffset, the time
flags and the time source that ptp4l announces while it is grandmaster. This is
linuxptp's external-grandmaster path: a `serverOnly 1`, `free_running 1` ptp4l
timestamps and announces while something else steers its PHC (`PhcServo`
below), and the steering process states its quality, such as clockClass 13 when
locked to an application-specific source and 248 when not (IEEE 1588-2019
Table 4). ptp4l's answer lands in `state().grandmaster_settings`, a
MANAGEMENT_ERROR_STATUS in `state().refused`; an answer with other settings than
ours sends ours again. The settings and the subscription need ptp4l's read-write
socket (`uds_address`, not `uds_ro_address`).

The entity tools follow ptp4l's grandmaster through this client
(`gptp.grandmaster_source=ptp4l`, docs/ENTITY_CONSTRUCTION_KIT.md):
`avb_entity::Ptp4lGrandmasterPort` owns one on the reactor, and
`followed_grandmaster()` turns its state into the grandmaster ADP and
GET_AVB_INFO report.

## ptpclient: PHC cross-timestamps, the PHC servo and the follower

`PhcDevice` opens a `/dev/ptpN` and reads it against CLOCK_MONOTONIC_RAW by the
best method the device and kernel offer: `PTP_SYS_OFFSET_PRECISE` (a hardware
cross-timestamp over PCIe PTM, as on an I226) when the capabilities say so;
`PTP_SYS_OFFSET_EXTENDED` with `clockid` CLOCK_MONOTONIC_RAW (Linux 6.11 and
later; an older kernel refuses the field with EINVAL); else a software bracket of
`clock_gettime` RAW, PHC, RAW. Each read uses `samples` brackets (9 by default)
and keeps the narrowest, its midpoint as the instant. A failed hardware
cross-timestamp (a PTM timeout) falls back to the next method for that read.
`frequency_ppb()` needs a writable device, as the kernel refuses
`clock_adjtime` on a read-only PHC descriptor.

`PhcCrossTimestamp` pairs two PHCs, as phc2sys's `sysoff_measure` does but with
RAW in place of the system clock: read PHC0, PHC_d, PHC0, and interpolate PHC0 at
PHC_d's instant (over tens of microseconds, where the clocks' rate difference
is negligible). A sample's `uncertainty_ns` is half PHC_d's bracket plus half
PHC0's mean bracket. The two may be the same device, which checks the
arithmetic: the pair then agrees to within its brackets.

`PhcServo` steers a PHC to a target given per sample, as `error_ns = t_phc -
t_target`: linuxptp's `pi.c` with its hardware-timestamping constants (kp =
0.7 × interval^-0.3, at most 0.7 / interval; ki = 0.3 × interval^0.4, at most
0.3 / interval; at 16 updates a second kp = 1.61, ki = 0.099), the first
frequency estimate after 0.016 / ki seconds, and an anti-windup clamp at
`max_frequency_ppb` (give the device's `max_frequency_ppb()`). It steps only on
that first estimate and only before its first lock, past
`first_step_threshold_ns` (20 µs, linuxptp's `first_step_threshold`); afterwards
it slews. It is locked after 16 samples under 100 ns and unlocked after 16 over
1 µs. `freeze()` holds the frequency (the PHC free-runs on its last correction)
until `thaw()`; `reset()` starts over from the frequency in force and allows a
step again. A known target rate goes in as `feed_forward_ppb`, so the integrator
learns only the PHC's own oscillator error. The servo is arithmetic only;
`apply()` sets the frequency (ADJ_FREQUENCY) and steps (ADJ_SETOFFSET).

`PhcFollower` is the loop that steers one PHC to follow another, or a line over
it, as phc2sys does between two PHCs but over a `PhcCrossTimestamp` pair. Each
`sample(line)` reads one pair, computes the error `phc_d - line.at(phc0)`, feeds
it to a `PhcServo` at the pair's own CLOCK_MONOTONIC_RAW instant (`raw_ns`) with
the line's rate as its feed-forward, and applies the action: the frequency, then
any step. A `PhcLine` is a target time at a PHC0 anchor and a rate offset in
ppb (finite, else the sample is refused); `PhcLine::offset_from_phc0(offset_ns)`
follows PHC0 itself with a constant calibration. `Phc0ToFollowedPhc` is the
same line as typed values, and `sample()` takes either. Its anchors are time
points of two clock types, `Phc0Clock` and `FollowedPhcClock`, so one is never
passed for the other; its rate is a `realtime::RateOffset` (steps of 2^-41,
within about 976 ppm either way), so a rate the arithmetic cannot hold cannot
be made; and its `at()` returns nothing when a step would not fit, which fails
the sample at the line stage with nothing steered. A caller whose line is not
running passes its rate as 0, or freezes the follower. The servo starts from the
followed PHC's frequency and is clamped to the smaller of its parameters' range
and the device's. `freeze()` steers nothing (the pair is still measured) until
`thaw()`, for a line that stopped running; after `thaw()` the servo estimates
its rate again. An optional restep rule starts the servo over, so it may step
again, after `restep_count` samples past `restep_threshold_ns` once the servo's
rate estimate is done (`PhcServo::estimated()`): a timescale change of PHC0,
before or after a lock, or a line that resumed elsewhere after a freeze. The
samples it counts are held, not fed to the servo, so a glitch does not wind it
up, and the follower reports itself unlocked meanwhile. A sample reports what
failed (`PhcFollowerStage`) and its error, and carries the pair it measured: a
failed measure or a refused frequency leaves the follower as it was, so a step
it wanted is still owed; a refused step after the frequency went through starts
the servo over from that frequency, so device and servo agree and the step is
owed again; refused twice running (a device without ADJ_SETOFFSET), it slews
from then on, and the restep rule stays off until the caller's `reset()`. A
line's rate at or past the servo's clamp (the smaller of its parameters' and the
device's range) is refused: the servo would have no headroom to follow it. The pair is a `PhcFollowerPort` (measure, frequency, step,
range): `open_phc_follower_port(phc0, followed)` is the device pair, one
`PhcCrossTimestamp` opened with PHC_d writable (`PhcCrossAccess::phcd_writable`)
and adjusted through it; a test gives the loop a fake.

The tests that touch real clocks skip unless the devices open. On a box with
PHCs, as root:

```
STATUSBAR_PHC0=/dev/ptp0 STATUSBAR_PHCD=/dev/ptp1 STATUSBAR_PHC_SERVO_DEVICE=/dev/ptp1 \
    ctest --test-dir build -R 'ptpclient_phc' -V
```

`STATUSBAR_PHC_SERVO_DEVICE` names a spare PHC the servo test may steer for ten
seconds onto a line 1 ms ahead of its start at +100 ppm over PHC0. It restores the
frequency afterwards, not the time, so never name a PHC that ptp4l or phc2sys
disciplines.

## ptpclient: pulse lock

`PulseLock` decides whether a PHC is locked to another clock's 1 PPS from the PHC's own
external timestamps of it: the pulses ts2phc steers a sink by, with the source
emitting at its whole seconds. Each event is checked against the whole second nearest
it. An event further than `edge_window_ns` (250 ms) from one is the pulse's other
edge, which ts2phc also stamps (`extts_polarity both`), and is ignored. A pulse is
good when it lies within `max_offset_ns` (25 µs) of its second, and when the
reference clock, read as the event is handled, lies between half a second before
and a second after that second. The second test catches a sink stepped by whole seconds, such as one
an adapter reset set to the system time, which a pulse alone cannot show.

The lock holds after `settle_pulses` (3) good pulses in a row. It goes at one bad
pulse, or, through `expire()`, after `max_silence_ns` (3 s) without one: an adapter
reset that disarms the channel, or ts2phc gone. It is event-driven: `pulse()` per
event and `expire()` when the host's deadline passes.

`ExttsReader` reads one channel's events on a descriptor of its own: a reactor
`Pollable` over the `/dev/ptpN`. Since Linux 6.7 each open file has its own event
queue (`ptp_open()`), and `PTP_MASK_CLEAR_ALL` / `PTP_MASK_EN_SINGLE` keep only the
channel wanted. The channel stays its owner's (ts2phc enables it with
`PTP_EXTTS_REQUEST`); the reader never enables or disables it. On a kernel without
the mask ioctls one queue is shared, and reading it would steal the owner's events,
so `open()` refuses with `not_supported`. One `read()` per readiness:
`ptp_read()` blocks on an empty queue whatever `O_NONBLOCK` says.
