<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->

# Talker traffic shaping: mqprio, cbs, launch time

A Talker shapes each stream and its SR class (IEEE 802.1Q 34.6.1, Milan v1.3
4.3.4). This page covers the two ways the kit does it on Linux hardware:

- a credit-based shaper on each SR class's TX queue, `avb_entity::PortShaper`
  for one port and `avb_entity::EntityShaper` for an entity's AVB interfaces
  (`statusbar/avb_entity/avb_entity_shaper.hpp`);
- launch times, the departure each frame carries on an AF_XDP socket with TX
  metadata (`StreamPort`, `TalkerStreams`).

They work alone or together. Spreading without either (`stream.shaping`,
`TalkerStreams::set_tx_spreading`) is in `ENTITY_CONSTRUCTION_KIT.md`.

## The shaper

`PortShaper` is one interface, its driver and link speed, and the class A and
class B TSpecs its user gives with `program()`; a class given none keeps a
placeholder. It knows no entity. It needs CAP_NET_ADMIN, Linux and a NIC with
at least 3 TX queues. The rtnetlink requests go through `net::tc::TcControl`
(`TcClient`, core's `net_tc_qdisc.hpp`).

`EntityShaper` is the kit's adapter: one `PortShaper` for each of the kit's
AVB interfaces, on that interface's network interface, each given the TSpecs
of the admitted talker streams on its interface
(`StreamSpec::avb_interface_index`; see "Admission"), with the interface's
stream PCP as class A's priority. A talker without the kit drives a
`PortShaper` directly.

### Why mqprio and SO_PRIORITY steer the streams

The stream port's frames carry `skb->priority` = the stream PCP
(`StreamPortConfig::stream_pcp`). The rawnet backend sends them on a
`PACKET_QDISC_BYPASS` socket and the xdp backend from an AF_XDP socket; both
skip every software qdisc. A bypass frame goes to the TX queue that
`netdev_pick_tx` maps its priority to, through the priority-to-traffic-class
map an mqprio root installs even in software mode (`hw 0`); an AF_XDP frame
goes out on the queue its socket is bound to. The shaper therefore:

1. lays an mqprio root with 3 traffic classes, TC0 legacy, TC1 class B, TC2
   class A: class A's PCP (3) to TC2, class B's (2) to TC1 where the port runs
   class B, every other priority to TC0; one TX queue per SR class, the rest
   to TC0. With two legacy queues or more, TC3 carries PTP event traffic on a
   queue of its own ("PTP event traffic's queue");
2. keys class A on the same PCP the stream port sends with, and refuses a PCP
   of 8 or more, or one PCP for both classes (`ShaperError::bad_priority`);
3. keeps an offloaded cbs on each SR-class queue in use from install on (class
   A's alone on a class-A-only port): class A's idleSlope is the sum of the
   admitted streams' reservations, and a class with none admitted holds a
   placeholder ("Adapter resets"). Admission only changes the parameters in
   place. Each cbs has a handle of its own, chosen once per install: on a kept
   root the cbs already there keeps its handle; otherwise
   `<major> + 1 + <queue>` (9001: and 9002: under 9000:).

A software cbs does nothing here, since bypass and AF_XDP frames never enter
it. Only an offloaded cbs (`offload 1`), the NIC's own shaper on the queue,
shapes them.

`install()` reads the root first. A root that already is our mqprio, with our
handle and exactly our layout (one a run left at shutdown, or a crash), is kept
with its cbs children. Anything else is replaced; EINVAL, which mqprio answers
for a "change" of a root under our handle with another layout, deletes the
root with our handle and tries once more. An mqprio or taprio root under
another handle (`net::tc::settle_launch_time_queue()`'s, say) is deleted
first: replaced in place, its destroy would clear the traffic classes the new
root just set (`mqprio_destroy` calls `netdev_set_num_tc(dev, 0)`). Nothing of
ours is left installed when `install()` fails.

`uninstall()` grafts pfifo_fast on class B's queue, then class A's, rather
than deleting the children (deleting an mqprio child leaves `noop_qdisc`,
which drops every frame steered there; igc refuses to drop class A's cbs
while class B's is on), then deletes the root.

### Adapter resets (igb, igc)

igb (i210) switches its transmit mode to Qav when the first offloaded cbs or
etf is added and back when the last is removed, and each switch resets the
adapter: the link goes down for about 4 s, gPTP lock is lost. igc does the same
(`igc_tsn_offload_apply`). A cbs replacing a cbs is a change in place, and
mqprio is never offloaded (`hw 0`), so only the first cbs and the last cost a
reset.

`ShaperQdiscs::program()` therefore always sends a cbs replace, never a
removal, class A's first (igc refuses class B's before it), and keeps a cbs on
each SR-class queue from install on. A class with no admitted stream holds a
placeholder: the two classes share what the admitted streams leave of the SR
budget, 75% of the link (IEEE 802.1Q-2022 34.3.1's default deltaBandwidth),
and never less than 1% of the link each. A port that runs class A only (Milan,
`SrClasses::a`, the default) maps class B's PCP to legacy and holds class A's
placeholder at 10% of the link until a stream is admitted; `SrClasses::b`
mirrors it for class B.

| Event | Requests | Resets (igb) |
| --- | --- | --- |
| first start (default root) | mqprio; cbs A, cbs B (placeholders) | 1 |
| a stream admitted or withdrawn, a link speed change | cbs changed in place | 0 |
| shutdown, `restore_qdisc = false` (default) | each cbs set to its placeholder; root left | 0 |
| restart onto that root | the root kept; each cbs changed in place | 0 |
| shutdown, `restore_qdisc = true` | pfifo_fast on B, on A; root deleted | 1 |
| our handle with another layout | root deleted and replaced, cbs added | 1 or 2 |

A driver without cbs offload (EOPNOTSUPP) is logged once and asked no more;
the mqprio map, which is what steers the frames, stays. Other errors leave the
class unprogrammed: `tick()` retries after 1 s, doubling to 32 s.

### Threading

Each shaper is a tick-only `net::Pollable` on the reactor.
`EntityShaper::install()` registers the kit's admission hook
(`set_on_admission_changed`), which records the admitted set and hands each
port its TSpecs; no netlink request runs inside the kit's ACMP or MSRP
callbacks. `tick()` re-reads the link speed at most once a second and
reprograms when the admitted set or the speed changed, and gives a port new
TSpecs when an admitted stream changed format. `shutdown()` unregisters the
hook and parks each cbs at its placeholder (or uninstalls with
`restore_qdisc`). The kit must outlive the shaper.

While a cbs shapes class A the kit's stream outputs declare the class's queue
draining over its measurement interval in their AccumulatedLatency
(`AvbEntityKit::tell_class_a_shaped`, `TalkerPortLatency::cbs`): at idleSlope
the frames of one interval leave over the interval, not at the link speed.

`netdev_set_num_tc` resets any XPS maps; do not configure XPS on an AVB port
afterwards.

### Queue order per driver

| Driver | Class A | Class B | PTP (TC3) | Legacy (TC0) | Why |
| --- | --- | --- | --- | --- | --- |
| `igb` (i210), `igc` (i225/i226) | queue 0 | queue 1 | queue 2 | [3, N) | Qav mode: the lowest queue has the highest priority, and cbs offload is honoured only on queues 0 and 1 |
| anything else | N-1 | N-2 | N-3 | [0, N-3) | the highest queue has the highest priority |

On igb and igc a port that runs class B alone puts it on queue 0. With 3 TX
queues there is no PTP queue. `ShaperConfig::queues` overrides either queue;
fewer than 3 TX queues is refused (`ShaperError::not_avb_capable`). The igb
layout maps TCs to queues out of order, which mqprio accepts since Linux 6.5.

### PTP event traffic's queue

PTP event messages carry their transmit time in a hardware timestamp: queued
behind a full legacy ring they leave late. The layout gives them the legacy
queue next to the SR classes, keyed on skb priority 7 (`net::tc::PTP_PRIORITY`,
`ShaperConfig::ptp_priority`), which ptp4l sets with `socket_priority 7`. On
the i210 queue 2 is served after both SR classes and before legacy's queue 3
(Intel Ethernet Controller I210 Datasheet, Sections 7.2.7.4 and 7.2.7.5).

### The cbs parameters - IEEE 802.1Q-2022 Annex L

Per admitted talker stream, from the TSpec it declares
(`AvbEntityKit::talker_tspec`, MaxIntervalFrames 1):

```
wire frame    = max(MaxFrameSize + 4 (VLAN) + 18 (L2), 68) + drift + 20 (L1)
bandwidth     = ceil(wire frame * 8 * MaxIntervalFrames * intervals/s / 1000)   kbit/s
                intervals/s: 8000 for class A (125 us), 4000 for class B (250 us)
idleSlope     = sum of the class's bandwidths                                  kbit/s
sendSlope     = idleSlope - link speed                                         kbit/s
hiCredit (A)  = ceil(idleSlope * maxInterferingFrame / link)                   (L-10)
loCredit      = ceil(sendSlope * maxFrameSize / link)                          (L-12)
hiCredit (B)  = ceil(idleSlopeB * (maxInterferingFrame / (link - idleSlopeA)
                                   + maxFrameSizeA / link))                    (L-11)
```

The frame follows Milan v1.3 Table 4.4: F = MaxFrameSize + 22, at least 68,
plus the clock-drift byte under the Milan profile (`TSpec::clock_drift_bytes`,
step 3), and 20 more for the preamble and gap. maxFrameSize is the class's
largest wire frame, maxInterferingFrame an MTU frame's (1542 octets at MTU
1500). The link speed is `/sys/class/net/<if>/speed`, re-read once a second;
the last known speed is kept while the kernel reports none, and 1 Gbit/s is
assumed before any.

### Worked examples

The unit tests (`avb_entity_shaper_test.cpp`) check these.

One 8-channel 48 kHz INT_32 AAF stream (6 frames a packet) admitted on a
class-A-and-B port, 1 Gbit/s, MTU 1500:

```
MaxFrameSize = 24 + 6 x 8 x 4                 = 216 octets
wire frame   = 216 + 22 + 1 + 20              = 259 octets
idleSlope    = 259 x 8 x 8000 / 1000          = 16576 kbit/s
sendSlope    = 16576 - 1000000                = -983424 kbit/s
hiCredit     = ceil(16576 x 1542 / 1000000)   = 26
loCredit     = ceil(-983424 x 259 / 1000000)  = -254
class B (placeholder, the rest of the 75% budget, wire frame 1542):
idleSlope    = 750000 - 16576                 = 733424 kbit/s
hiCredit     = ceil(733424 x 1542 / 1000000)  = 1131
loCredit     = ceil(-266576 x 1542 / 1000000) = -411
```

Sixteen 32-channel 48 kHz INT_24 AAF talkers and four CRF talkers, gigabit:
idleSlope 16 x 41152 + 4 x 5632 = 680960 kbit/s, 68.1% of the link, within the
75% default; the same at INT_32 (877568 kbit/s) is not.

The placeholder at half the 75% budget, 1 Gbit/s, MTU 1500: idleSlope 375000,
sendSlope -625000, hiCredit 579, loCredit -963.

### Admission

`EntityShaper` sizes each port's class A by the kit's admitted set
(`AvbEntityKit::admitted_talker_streams()`, reported through
`set_on_admission_changed`): a talker stream for which a Listener Ready or
Listener Ready Failed is registered, or was within the transmit gate's grace.
The set is split by AVB interface, so each port reserves what its own network
carries (Milan v1.3 8.3.4). With `gate_talker_on_listener = false` every
talker stream is admitted. Every kit talker stream is class A.

## Launch time

A NIC in launch-time mode holds each frame until the time it carries. On an
AF_XDP socket registered with TX metadata (`XdpConfig::tx_launch_time`) the
time is per frame and "in the NIC's PHC time" (the kernel's
`xsk-tx-metadata.rst`). The queue is still a FIFO: a frame with a time before
the one ahead of it stalls the queue rather than leaving early, so the times
must never go back (`net::LaunchOrder`).

### The port

- `StreamPortConfig::tx_launch_time` opens the xdp socket with TX metadata.
  `open_resolved()` opens it untimed when the driver or kernel refuses and
  keeps why (`launch_time_error()`); a backend without launch times (rawnet,
  mmap) is `NetError::not_supported` there.
- `set_phc_clock()` gives the port the sending NIC's PHC.
- `launch_time(departure)` turns a departure on CLOCK_MONOTONIC_RAW into the
  PHC's time by the PHC's offset from RAW, then orders it: never before the
  last time given (clamps, steps and late frames counted in
  `launch_order()`). `launch_time_on_phc()` is the same for a time already
  on the PHC. `withdraw_launch_time()` withdraws the time of a frame that
  was never committed.
- `tx_flush()` is the kick. A frame committed before its time but kicked
  after it leaves untimed; after each kick that handed frames over the port
  reads the PHC once and counts those (`kick_check()`, `net::LaunchKickCheck`).
  A kick another thread makes is not checked (`kicked_elsewhere()`).

The port reads the clocks in one place, `read_phc()`: the PHC through the
clock it was given and CLOCK_MONOTONIC_RAW, once a frame, and keeps the last
offset when the PHC gives no reading. A host that measures the PHC against
RAW once a cycle can tell the port that offset there instead, and the media
thread then reads no clock.

### The talker

With spreading on (`stream.shaping = spread`) each frame has a departure,
`TalkerStreams::next_departure()`. On a port with launch times the frame is
not held for the kick: it is committed at once with its departure plus the
lead (`set_launch_lead`, `stream.launch_lead_ns`, 125 µs by default) as its
launch time, and the NIC holds it instead. The lead is the time the commit and
the kick need to hand the frame over before it is due. Unspread, a frame on
such a port is timed now. Held frames stay for ports without launch times.

The kit opens each AVB interface's port with launch times on request
(`stream_launch_time`, `stream.launch_time`) and warns of a port left
untimed. When every open port carries launch times, spreading needs no kick
off the media tick. The tools give the ports the media clock's PHC
(`AvbEntityKit::set_media_phc_clock`): interface 0's port times its frames on
it, a further interface's on it plus that interface's gPTP offset, which is
its own NIC's PHC where ptp4l steers each to its network's time.

### etf

An offloaded etf on the socket's queue puts it in launch-time mode. With
`ShaperConfig::launch_time = LaunchTimeMode::on` the shaper lays one
(`etf clockid CLOCK_TAI delta <ns> offload skip_sock_check`) on class A's
queue: under class A's cbs (`<cbs major>:1`), or on the mqprio class itself
where the driver has no cbs offload. AF_XDP frames bypass the qdisc, so the
offload flag is etf's only job; an etf already there is kept, as
`settle_launch_time_queue()` keeps one. `off` removes a leftover etf;
`unsupported` asks nothing. Only class A's queue gets one, since an etf would
drop class B's untimed AF_PACKET frames. The outcome is told after it settles
(`set_on_etf_settled`); a refused etf is not asked for again until the next
`install()`. Under a cbs that stays, an etf added or removed costs no reset.

A host without the shaper lays the queue for its AF_XDP socket with core's
`net::tc::settle_launch_time_queue()`, which installs no cbs.

## Verifying on a target

```
tc qdisc show dev <if>           # the mqprio root, a cbs per SR class, the etf under class A's
ethtool -S <if> | grep tx_queue  # per-queue packet counters, bypass and AF_XDP frames included
```

Bypass and AF_XDP frames do not appear in `tc -s`. The entity's control log
records each install, cbs change and refusal with the values or the kernel's
extended-ack text. The request sequences are checked against a recording
`TcControl`; the offloaded cbs, the etf and the launch times themselves are
checked on hardware.

## See also

- [`ENTITY_CONSTRUCTION_KIT.md`](ENTITY_CONSTRUCTION_KIT.md): spreading, the
  talker gate and the AccumulatedLatency an output declares
- [`TOOLS.md`](TOOLS.md): `stream.launch_time`, `net.backend=auto` and the xdp
  options
