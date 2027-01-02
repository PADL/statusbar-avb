<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->

# Talker traffic shaping: mqprio, cbs and SO_PRIORITY

`avb_entity::EntityShaper` (`statusbar/avb_entity/avb_entity_shaper.hpp`) puts
an entity's talker streams on a hardware credit-based shaper. It needs
CAP_NET_ADMIN, Linux and a NIC with at least 3 TX queues. The rtnetlink
requests are `net::tc::TcClient` (`core/statusbar/net/net_tc_qdisc.hpp`).

The shaper itself is `avb_entity::PortShaper`: one interface, its driver and
link speed, and the class A and class B TSpecs its user gives with
`program()` (a class given none keeps its placeholder); it knows no entity. `EntityShaper` is the kit's adapter over it: it programs the TSpecs
of the kit's admitted talker streams (below, "Admission"), uses the kit's
`stream_pcp` as class A's priority, and hands the link speed back for the kit's
class A budget. A talker without the kit (a `nanoavb::SrpPort` user) drives a
`PortShaper` directly with the TSpecs of every stream that may send on its
class's queue.

## Why bypass + mqprio + SO_PRIORITY works

The kit sends stream frames on a `PACKET_QDISC_BYPASS` socket
(`TalkerStreams::open_tx`). Bypass frames skip every software qdisc and go
straight to `dev_direct_xmit` on a TX queue that `packet_pick_tx_queue` picks:
the driver's `ndo_select_queue` if it has one (igb and igc do not), otherwise
`netdev_pick_tx`, which maps `skb->priority` through the netdev's
priority-to-traffic-class map to that class's queue range. An AF_PACKET
socket's `skb->priority` is its `SO_PRIORITY`.

An mqprio root installs that map (`netdev_set_num_tc`, `netdev_set_prio_tc_map`,
`netdev_set_tc_queue`) even in software mode (`hw 0`), so bypass frames follow
it although they never meet mqprio itself. The shaper therefore:

1. replaces the root with mqprio, 3 traffic classes: TC0 legacy, TC1 class B,
   TC2 class A; priority 3 (class A's PCP) maps to TC2, priority 2 (class B's)
   to TC1 where the port runs class B (`PortShaper`, class A only, maps it to
   TC0 and leaves TC1's queue idle), every other priority to TC0; one TX queue per SR class, the rest
   to TC0. With two legacy queues or more a fourth class, TC3, carries PTP event
   traffic on a queue of its own (see "PTP event traffic's queue");
2. relies on the stream TX socket's `SO_PRIORITY` being the class A PCP:
   the stream port sends with the kit's `stream_pcp` as the frames'
   skb->priority, so the steering holds whoever installs the map: an MRP
   daemon, a hand-run `tc`, or this shaper. The shaper keys
   class A on that same PCP (`kit.config().stream_pcp`) and class B on the
   802.1Q default 2, and refuses a PCP of 8 or more or one PCP for both
   (`ShaperError::bad_priority`);
3. keeps an offloaded cbs on each SR-class queue in use (`parent <major>:<queue + 1>`;
   class A's alone on a class-A-only port) from install on: class A's idleSlope is the sum of the admitted streams'
   reservations, and a class with none admitted holds a placeholder (see
   "Adapter resets" below). Admission only changes the parameters in place.
   Each cbs has a handle of its own, chosen once per install: on a kept root
   the cbs already on the class keeps its handle (changed in place, no
   reset); otherwise `<major> + 1 + <queue>` (9001: and 9002: under 9000:).

A software cbs would do nothing here: bypass frames never enter it. Only the
offloaded cbs (`offload 1`), which programs the NIC's own shaper on the queue,
shapes them. Without a shaper, `SO_PRIORITY` alone still lands the streams on
the SR-class queue once some mqprio map is in place.

`uninstall()` grafts pfifo_fast on class B's queue, then class A's (both,
whatever this run recorded: a kept root may carry a cbs it never programmed),
rather than deleting the children (deleting an mqprio child leaves `noop_qdisc` on
the queue, which drops every non-bypass frame steered there; and igc refuses
to drop class A's cbs while class B's is on), then deletes the mqprio root and
the kernel restores the default root.

`install()` first reads the root (`TcClient::get`: an `RTM_GETQDISC` dump,
filtered to the interface's root; a single get would also notify every
`tc monitor`). A root
that already is our mqprio, with our handle and exactly our layout (a run that
left it at shutdown, or crashed), is kept with its cbs children, whose
parameters the first reprogramming changes in place. Only the cbs of a class the
port no longer runs goes, as with `steer_class_priorities` false the layout is the
same whatever the classes: pfifo_fast is grafted on its queue. Anything else is
replaced; if that fails with EINVAL, which is what mqprio answers when the
root is already an mqprio with our handle (a "change", which it refuses: our
handle with another layout), it deletes the root with our handle and tries
once more. So a foreign mqprio that happens to hold our handle
(`ShaperConfig::qdisc_major`, default 0x9000) is replaced. An mqprio or
taprio root under another handle (an AF_XDP socket's launch-time root, say) is
deleted first (`net::tc::remove_other_tc_root`): replaced in place, the new
root's init would set its traffic classes and the old root's destroy then clear
them (`mqprio_destroy` calls `netdev_set_num_tc(dev, 0)`, `taprio_destroy`
`netdev_reset_tc`), leaving every queue to the kernel's hash for the run. Nothing of ours is left installed when `install()`
fails.

## Adapter resets (igb, igc)

igb (i210) switches its transmit mode to FQTSS (Qav) when the first offloaded
cbs or etf is added and back when the last is removed (`igb_offload_apply` ->
`enable_fqtss`), and each switch schedules `reset_task`: "Reset adapter", the
link down for about 4 s, gPTP lost, and the PHC's SDP pin functions cleared
(ts2phc's EXTTS input on the port stops). igc on an i225 does the same
(`igc_tsn_offload_apply`). A cbs replacing a cbs is a change (`cbs_change`:
the driver reprograms the queue's idleSlope and credits only), and mqprio is
never offloaded on igb (`hw 0`: installing or deleting it touches no
hardware); only the first cbs and the last one cost a reset.

`ShaperQdiscs::program()` therefore always sends a cbs replace, never a
removal: on a queue that already has a cbs it is a change in place (the
driver's offload is reprogrammed, its transmit mode untouched); on the default
qdisc it grafts the cbs, which enables the transmit mode only when no other
cbs is there yet. Class A's goes first, since igc refuses a class B cbs before
class A's.

So the shaper keeps a cbs on an SR-class queue from install on and never removes
the last one while running; one is enough to hold the transmit mode. A
port that runs class A only (Milan; `PortShaper`) maps class B's PCP to the
legacy TC (`mqprio_for(..., class_b = false)`), so class B's queue carries
nothing and gets no cbs; class A's holds a placeholder at 10% of the link
until streams are admitted (`class_a_targets`, `CLASS_A_PLACEHOLDER_PERCENT`):
room for several streams in the moment before admission resizes it. A root laid by a
two-class run has another map and is replaced with its cbs, as a changed
layout is (the last row: one or two resets, once).
`ShaperConfig::classes` (`SrClasses`) says which classes a port runs: `a` (the
default, Milan), `b` or `both`. A class not run has its PCP on the legacy TC and
no cbs. A port running class B alone mirrors the class-A-only port: class B's
cbs from its streams (Annex L, L-11, no class A interfering), or a placeholder
at 10% (`class_b_targets`, `CLASS_B_PLACEHOLDER_PERCENT`); on igb/igc class B
uses queue 0 (`make_queue_layout(..., SrClasses::b)`), as igc accepts queue 1's
cbs only after queue 0's. `both` keeps `cbs_targets()`' shared placeholders.
`ShaperConfig::steer_class_priorities` (true by default) is what maps each class's
PCP to its queue. A port whose streams go out on an AF_XDP socket bound to class A's
queue needs no priority there: with it false every PCP is on the legacy TC, the class
queues keep their TCs, cbs and etf, and only the frames bound to them reach them. Other
software's frames sent at priority 3 (an AF_PACKET tool with SO_PRIORITY 3) then go to
the legacy queues instead of queueing untimed behind the socket's launch times.
The table is for a port that shapes both classes:

| Event | Requests | Resets (igb) |
| --- | --- | --- |
| first start (default root) | mqprio; cbs A, cbs B (placeholders) | 1 (the first cbs; the second finds FQTSS on) |
| a stream admitted, withdrawn, link speed change | cbs A and/or B changed in place | 0 |
| shutdown, `restore_qdisc = false` (default) | both cbs set to their placeholders; root left | 0 |
| restart onto that root | the root kept; both cbs changed in place | 0 |
| shutdown, `restore_qdisc = true` | pfifo_fast on B, on A; root deleted; the root install() replaced laid again | 1 (the last cbs) |
| start after that, or after a reboot | as a first start | 1 |
| our handle with another layout (a changed queue override) | root deleted and replaced, cbs added | 1 or 2 (the driver's reset work may coalesce the off and on switches) |

The placeholder (`placeholder_cbs`) must keep the queue shaped without
throttling what still reaches it. On class A's queue that is only the gated
stream frames, which can run for the moment between the talker gate opening
and the next tick, before the cbs follows the admitted set. On class B's queue
(skb priority 2 on our map, `map 0 0 1 2 0 ...`) it is any AF_PACKET socket
with SO_PRIORITY 2 and any IPv4 socket whose IP_TOS the kernel maps to
TC_PRIO_BULK (`rt_tos2priority`: the AFx1 DSCPs, e.g. OpenSSH's default AF21
for interactive sessions) when the AVB port carries IP. The kit sets
no priority but the stream socket's, ptp4l's default `socket_priority` is 0,
and an AVB port with no address carries no such IP traffic, so usually
nothing reaches class B. A small idleSlope would cap that traffic at a trickle; instead the
placeholders share what the admitted streams leave of the SR budget, 75% of
the link (802.1Q 34.3.1's default deltaBandwidth): all of it for the one
empty class, half each when both are empty (a class-A-only port instead
holds class A's at 10%, see above), with Annex L credits for an MTU
frame (1 Gbit/s, MTU 1500, nothing admitted: each idleslope 375000, sendslope
-625000, hicredit 579, locredit -963). So the two SR queues together never
claim more than 75% and legacy traffic keeps a quarter of the link even with
both busy (on igb, SP_WAIT_SR holds the strict-priority queues while an SR
queue has credit). A placeholder never falls under 1% of the link; only when
admitted streams leave less than that does the total pass the budget.
The shaper also hands the kit the link speed (`set_link_mbps`), whose budget
refuses a talker format or rate change that would oversubscribe class A; an
unshaped kit has the speed its loop tells at each Link Up (`tell_link_speed`).

A driver without cbs offload (EOPNOTSUPP: igb on anything but an i210, a
driver with no cbs `ndo_setup_tc`) is logged once and the shaper sends no
further cbs request; the mqprio map, which is what steers the
bypass frames, stays. Other errors (EINVAL for an igb queue above 1, EBUSY)
leave the class unprogrammed and the shaper dirty: `tick()` retries after
1 s, doubling to 32 s, each attempt logged, and a new admitted set goes out
at once. On igb/igc an override putting class A on queue 1 and class B on
queue 0 is refused (`bad_queue_override`): queue 0 outranks queue 1, and igc
accepts queue 1's cbs only after queue 0's.

## Launch time (etf)

With `ShaperConfig::launch_time` set to `LaunchTimeMode::on` the shaper puts
an offloaded etf (tc-etf(8): `etf clockid CLOCK_TAI delta <ns> offload
skip_sock_check`, no deadline mode) on class A's cbs class (`<cbs major>:1`;
sch_cbs.c has one class). The offload puts the TX queue in the NIC's
launch-time mode, and the driver then sends each AF_XDP frame at the launch
time in its TX metadata (STREAM_PORTS.md, "Launch time"). AF_XDP frames bypass
the qdisc (copy mode through `__dev_direct_xmit`, zero copy in the driver), so
the offload flag is etf's only job here.

Launch time does not depend on cbs: on a NIC with launch time and no cbs
offload (the cbs request answered EOPNOTSUPP) the etf goes on class A's mqprio
class itself (`<major>:<queue + 1>`), once, and the class's pfifo_fast graft at
`uninstall()` removes it. Off, a leftover etf there gives way to pfifo_fast:
deleting an mqprio class's child grafts noop_qdisc, which drops everything.
Each graft on the class deactivates and reactivates the device's queues
(`mqprio_graft`), which an etf under a cbs avoids, so the etf is placed once.
igc offloads cbs on queues 0 and 1 only and launch time on any queue.

Only class A's queue gets one: it is the queue the AF_XDP socket transmits on
(the host makes class A the socket's queue), and every frame on it is timed.
Class B carries AF_PACKET traffic, which an etf would drop (its own path
drops a frame whose txtime is missing or past), and frames of no timed
source.

The host asks the driver once (`net::netdev::launch_time_supported()`) and
gives the mode with `launch_time_mode(wanted, answer)` (core's
`net::tc::LaunchTimeMode`, which an unshaped port's queue uses too), `wanted` meaning the
streams' AF_XDP socket carries launch times:

| Mode | When | etf requests |
| --- | --- | --- |
| `unsupported` | launch time is wanted and the driver lacks it (igb), or the query failed | none, and none looked for: the requests are the cbs alone |
| `off` | launch time is not wanted, whatever the driver said | an etf an earlier run left under class A's cbs is deleted |
| `on` | the driver has it and the stream socket carries launch times | ours under class A's cbs |

So a leftover etf does not survive into an AF_PACKET or untimed run, even when
the capability query fails, except when launch time was wanted and the query
failed (`unsupported`, which asks nothing). In `off` a failed removal is logged
once, and nothing more is requested. A host that turns launch time on or
off at run time (`EntityShaper::set_launch_time`) has the etf put or removed
at the next `tick()`, under the cbs that stays; a host that only pauses launch
time sends untimed frames and keeps the etf. `skip_sock_check` costs nothing
and lets frames of sockets without SO_TXTIME through when they carry a txtime.

`etf_delta_ns` (default 150 µs) is how long before its txtime etf hands a
queued frame to the driver (sch_etf.c's watchdog); it bounds only frames that
pass through the qdisc, so it does not touch the AF_XDP streams.

Resets: the transmit mode follows only whether any queue is shaped
(`igc_tsn_offload_apply` resets on a legacy/TSN switch; igb's `enable_fqtss`
likewise), so an etf added, replaced or removed under a cbs that stays costs
no reset. The shaper settles the etf once per `install()`, after both cbs
(`program()`), and leaves it across restarts under the parked cbs. etf has no
change operation (the kernel answers EINVAL): an identical etf is kept, one
of another delta deleted and laid down again. `uninstall()`'s pfifo_fast
graft removes the cbs and its etf together.

A refused etf (EOPNOTSUPP: no etf offload, e.g. igc on a MAC other than
i225/i226) is logged with the kernel's text and told to
`set_on_etf_settled` (which is told of an etf placed too); no further etf is asked for until the next `install()`, the cbs stay, and frames
on the queue go out at once. Stock igc places the launch time in a 1 s cycle
it estimates from the system's CLOCK_TAI (`igc_tx_launchtime`); a PHC on
another timescale needs an igc that estimates it from SYSTIM. It runs on an
i226 (igc), the etf alone and under class A's cbs; the requests are checked by
`shaper_launch_time.*` against a recording `TcControl` and the etf bytes by
`tc_qdisc.etf`.

### Launch time and cbs together

The shaper runs both on one port: the etf under class A's cbs, or on class A's
mqprio class when its cbs is refused. Where the etf goes follows the cbs state
(`settle_etf`, `etf_slot`), not a configured mode. Should a NIC not honour
launch times under a cbs, the two become per-port alternatives: an explicit
`ShaperConfig` mode {cbs, launch_time, both} that `program_classes` and
`etf_slot` key on, a refusal demoting `both` to the one that works, and a host
that asks for both on such a port refused with the reason.

## Threading

The shaper is a tick-only `net::Pollable` on the reactor. `install()` registers
the kit's admission hook, which only records the new admitted set and marks the
shaper dirty: no netlink request runs inside the kit's ACMP/MSRP callbacks.
`tick()` re-reads the link speed at most once a second and calls `reprogram()`
when the admitted set or the link speed changed, so a burst of admission
changes costs one reprogramming and a renegotiated link is corrected within a
second. `EntityShaper::tick()` also recomputes the admitted streams' TSpecs and
gives them to the `PortShaper` when they changed: with the gate off a stopped,
still admitted output may change format. `shutdown()` unregisters the hook and, when `restore_qdisc` is set,
uninstalls and, once our root is removed, lays again the root `install()` replaced (a root of ours that
cannot be removed stays, and so does one someone else has put there since): another's mqprio with the layout read, another kind by
name with its default options (`net::tc::lay_foreign_root()`); a taprio, whose schedule is not read, is left at
the kernel's default and logged, and a root of ours an earlier run parked has nothing behind it; otherwise (the default) it parks the cbs at their placeholders
and leaves the qdiscs for the next start. The destructor unregisters too. The
kit must outlive the shaper. The requests themselves are `ShaperQdiscs`, over
`net::tc::TcControl`; its tests record them, and a `PortShaper` built over a
recorder and installed on a given `ShaperPort` runs whole in the tests.

`netdev_set_num_tc` resets any XPS maps; do not configure XPS on the AVB port
afterwards (XPS is consulted before the TC hash in `netdev_pick_tx`).

## Queue order per driver

| Driver | Class A | Class B | PTP (TC3) | Legacy (TC0) | Why |
| --- | --- | --- | --- | --- | --- |
| `igb` (i210), `igc` (i225/i226) | queue 0 | queue 1 | queue 2 | [3, N) | Qav mode: the lowest queue has the highest priority, and cbs offload is honoured only on queues 0 and 1 (`igb_offload_cbs` refuses others) |
| anything else (e.g. mv88e6xxx switch ports) | N-1 | N-2 | N-3 | [0, N-3) | the highest queue has the highest priority |

With 3 TX queues there is no PTP queue: PTP stays legacy traffic and mqprio
has 3 classes.

`ShaperConfig::queues` overrides either queue; the queues left must form one range, and fewer than 3
TX queues is refused (`ShaperError::not_avb_capable`): an AVB port must keep
its queues (no `ethtool -L <if> combined 1`).

The igb layout maps TCs to queues out of order (TC0 on 3, TC2 on 0, TC3 on 2);
mqprio accepts that since Linux 6.5 ("allow reverse TC:TXQ mappings"); older
kernels refuse it with EINVAL.

## PTP event traffic's queue

PTP event messages (Sync, Delay_Req, Pdelay_Req and _Resp) carry their transmit
time in a hardware timestamp: queued behind a full legacy ring, they leave late
and their TX timestamp comes late too. The layout therefore gives them the
legacy queue next to the SR classes, keyed on skb priority 7
(`net::tc::PTP_PRIORITY`, `ShaperConfig::ptp_priority`): ptp4l sets it with
`socket_priority 7`. The kernel gives the same priority (TC_PRIO_CONTROL) to
IGMP and MLD reports, which share the queue.

On the i210 the order is the datasheet's: "the queue priority is pre-assigned
such that queue0 has the highest priority and priorities decrease through
queue1, queue2 and queue3 has the lowest priority" (Intel Ethernet Controller
I210 Datasheet, Section 7.2.7.4), and in Qav mode transmission arbitration
"starts from the highest priority queue (index 0) and up to the lowest priority
queue (index 3)", the SR queues under their credit shapers (Section 7.2.7.5,
Table 7-46). Queue 2 is thus served before legacy's queue 3 and after both SR
classes. On igc the TSN mode's TXARB register holds the same order unless the
`reverse-tsn-txq-prio` private flag is set or mqprio is offloaded on an i225
(`igc_tsn_tx_arb`: "Priority 0 has the highest priority and is assigned to
queue 0"); the shaper's mqprio is never offloaded.

Outside Qav mode (no cbs or launch time on the port: the i210's legacy mode,
Section 7.2.7.2) every queue feeds one packet buffer in fetch order: the
queue then only keeps PTP clear of the legacy ring's backlog.

## The cbs parameters - IEEE 802.1Q-2022 Annex L

Per admitted talker stream, from the TSpec the kit advertises
(`srp_max_frame_size(format)`, MaxIntervalFrames 1):

```
wire frame    = max(MaxFrameSize + 4 (VLAN) + 18 (L2), 68) + 20 (L1)
bandwidth     = ceil(wire frame * 8 * MaxIntervalFrames * intervals/s / 1000)   kbit/s
                intervals/s: 8000 for class A (125 us), 4000 for class B (250 us)
idleSlope     = sum of the class's bandwidths                                  kbit/s
sendSlope     = idleSlope - link speed                                         kbit/s
hiCredit (A)  = ceil(idleSlope * maxInterferingFrame / link)                   (L-10)
loCredit      = ceil(sendSlope * maxFrameSize / link)                          (L-12)
hiCredit (B)  = ceil(idleSlopeB * (maxInterferingFrame / (link - idleSlopeA)
                                   + maxFrameSizeA / link))                    (L-11)
```

maxFrameSize is the class's largest wire frame; maxInterferingFrame is an
MTU frame's wire frame (1542 octets at MTU 1500), counted the same way, so both
credits are in octets on the wire. The link speed comes from
`/sys/class/net/<if>/speed`, re-read once a second. When the kernel has no
speed (EINVAL or -1: link down, or a NIC that never reports one) the last
known speed is kept, so a flap does not churn the shaper; before any is known,
1 Gbit/s is assumed. That is the only speed assumed: idleSlope is the streams'
bandwidth at any speed, and sendSlope and the credits follow the speed read.
igb and igc compute their own credits from idleSlope; ice offloads no cbs, and
the software cbs reads the port rate itself; the others matter to drivers that
use them.

Example (one admitted 8-channel 48 kHz INT_32 AAF talker, 6 frames a packet,
1 Gbit/s, MTU 1500, as captured on an i210 below): MaxFrameSize 24 + 6 x 8 x 4
= 216, wire 259, 16576 kbit/s; idleSlope 16576, sendSlope -983424,
hiCredit 26, loCredit -254.

The frame size follows the rules under Milan v1.3 Table 4.4: F = MaxFrameSize
+ 22 (Ethernet header with the VLAN tag, and the FCS), at least 68, plus the
clock-drift byte (`TSpec::clock_drift_bytes`; none for AM824, whose
MaxFrameSize reserves a spare sample); W = F + 20 (preamble and inter-packet
gap).

## Worked examples

The unit tests (`avb_entity_shaper_test.cpp`) check these by hand.

One 8-channel 48 kHz INT_32 AAF stream (6 frames a packet) admitted, the CRF
talker gated for want of a listener, 1 Gbit/s, MTU 1500; the i210 capture
under "Verifying on a target":

```
MaxFrameSize = 24 + 6 x 8 x 4                 = 216 octets (srp_max_frame_size)
wire frame   = 216 + 22 + 1 + 20              = 259 octets
idleSlope    = 259 x 8 x 8000 / 1000          = 16576 kbit/s
sendSlope    = 16576 - 1000000                = -983424 kbit/s
hiCredit     = ceil(16576 x 1542 / 1000000)   = ceil(25.560)    = 26
loCredit     = ceil(-983424 x 259 / 1000000)  = ceil(-254.707)  = -254
class B (placeholder, the rest of the 75% budget, wire frame 1542):
idleSlope    = 750000 - 16576                 = 733424 kbit/s
sendSlope    = 733424 - 1000000               = -266576 kbit/s
hiCredit     = ceil(733424 x 1542 / 1000000)  = ceil(1130.940)  = 1131
loCredit     = ceil(-266576 x 1542 / 1000000) = ceil(-411.060)  = -411
```

The examples below put the clock-drift byte in MaxFrameSize, as Milan v1.2's Table 4.4 did.
The entity declares one octet less and adds it after the 68-octet rule (Milan v1.3 Table 4.4
step 3): the AAF bandwidths are the same, a CRF reserves 5696 kbit/s instead of 5632.

One 8-channel 48 kHz INT_24 AAF stream and the CRF, 1 Gbit/s (1,000,000
kbit/s), an MTU 1500 frame (1542 octets on the wire) as the largest interfering one:

```
idleSlope = 13504 + 5632                     = 19136 kbit/s
sendSlope = 19136 - 1000000                  = -980864 kbit/s
hiCredit  = ceil(19136 x 1542 / 1000000)     = ceil(29.508)    = 30
loCredit  = ceil(-980864 x 211 / 1000000)    = ceil(-206.962)  = -206
            (maxFrameSizeA = the larger wire frame, 211)
```

The AAF alone at 100 Mbit/s (100,000 kbit/s): idleSlope 13504, sendSlope
-86496, hiCredit ceil(13504 x 1542 / 100000) = ceil(208.232) = 209, loCredit
ceil(-86496 x 211 / 100000) = ceil(-182.507) = -182.

One AAF stream in class B (6752 kbit/s), class A as above:

```
sendSlopeB = 6752 - 1000000 = -993248
hiCreditB  = ceil(6752 x (1542 / (1000000 - 19136) + 211 / 1000000))
           = ceil(6752 x (0.00157208 + 0.000211)) = ceil(12.039) = 13   (L-11)
loCreditB  = ceil(-993248 x 211 / 1000000) = ceil(-209.575) = -209
```

The kit's bound: MAX_ENTITY_AUDIO_STREAMS 32-channel 48 kHz INT_24 AAF talkers
and MAX_ENTITY_CRF_STREAMS CRF talkers, on a gigabit link:

```
AAF TSpec  = 18 x 32 + 24 + 1                 = 601 octets (srp_max_frame_size)
wire frame = 601 + 22 + 20                    = 643 octets
bandwidth  = 643 x 8 x 8000                   = 41152 kbit/s a stream
idleSlope  = 16 x 41152 + 4 x 5632 (the CRFs) = 680960 kbit/s (68.1% of the link)
sendSlope  = 680960 - 1000000                 = -319040
hiCredit   = ceil(680960 x 1542 / 1000000)    = ceil(1050.040)  = 1051
loCredit   = ceil(-319040 x 643 / 1000000)    = ceil(-205.143)  = -205
```

That is within 802.1Q's default 75% for SR classes (IEEE 802.1Q-2022 Clause
34.3, deltaBandwidth). The same at INT_32 (793-octet TSpec, 53440 kbit/s a
stream, 877568 in all) is not.

The placeholder, 1 Gbit/s, MTU 1500 (wire frame 1542), at half the 75% budget
as each class gets with nothing admitted:

```
idleSlope = 750000 / 2                      = 375000 kbit/s
sendSlope = 375000 - 1000000                = -625000
hiCredit  = ceil(375000 x 1542 / 1000000)   = ceil(578.25)  = 579    (L-10)
loCredit  = ceil(-625000 x 1542 / 1000000)  = ceil(-963.75) = -963   (L-12)
```

With the AAF and the CRF admitted (19136 kbit/s), class A is shaped for them and
class B's placeholder receives the rest of the budget: idleSlope 750000 - 19136 =
730864, sendSlope -269136, hiCredit ceil(730864 x 1542 / 1000000) =
ceil(1126.992) = 1127, loCredit ceil(-269136 x 1542 / 1000000) =
ceil(-415.008) = -415.

## Admission

The shaper sizes class A by the kit's admitted set
(`AvbEntityKit::admitted_talker_streams()`, reported through
`set_on_admission_changed`): a Started talker stream for which an MSRP
Listener Ready or Listener Ready Failed is registered, or was within the
transmit gate's grace window (`TalkerGate::admitted`; 5 s for a classic entity,
none for a Milan one, whose registrar holds a LeaveAll for LeaveTime). That is the
Milan 1.2 5.3.7.3 streaming condition; Listener Asking Failed does not
admit, and ACMP connections play no part (a Milan listener binds with
PROBE_TX and makes none). The grace window runs from the last moment the
declaration was known registered, so the LeaveAll re-registration blip
never withdraws bandwidth from a stream still on the wire, and a listener that
really leaves gives its bandwidth back when the grace runs out. The kit re-evaluates the
set on every MSRP listener event and on every `EntityUpkeep` tick, which is
what notices a grace expiry. The transmit gate is the same predicate (the
kit's MAAP and STOP_STREAMING checks only narrow it), and the reactor
evaluates it later than the media thread does, so the admitted set never
drops a stream before it stops transmitting. Withdrawing our Talker
Advertise closes every stream at once. With
`gate_talker_on_listener = false` every talker stream is admitted. Every kit talker stream is class A today (the kit
declares only the class A SR domain); class B is laid out but stays empty.

## Listener VLAN (the NIC's receive VLAN filter)

Not shaping, but the same kind of NIC setup, on the listener side. A NIC
with `rx-vlan-filter` on drops VLAN-tagged frames on a VID nobody
registered before any socket sees them; on igb (i210) the filter is
`on [fixed]`, so the listener's VID 2 stream frames never reached the stream
RX socket although its multicast join was in place. The kernel registers a
VID with the NIC (`ndo_vlan_rx_add_vid`) while a VLAN link on it exists,
up or not. So when the blob declares stream inputs, `AvbEntityKit::start()`
creates `<if>.<vid>` (`ip link add link <if> name <if>.<vid> type vlan id
<vid>`, left down; the interface part is cut short past 15 characters) for
the Class A VID in use, through `avb_entity::ListenerVlan`
(`statusbar/avb_entity/avb_entity_listener_vlan.hpp`) over
`net::vlan::VlanLinkClient` (`core/statusbar/net/net_vlan_link.hpp`), one
per VID in the kit's `VlanFilterTable`. An adopted MSRP Domain VID moves it
(the new VID held first, then the old one dropped), and
the return to the configured VID on link up moves it back; `stop()` (and the
kit's destructor) deletes it, only if the kit created it. A link already
there (EEXIST: an operator's `ip link add ...`, or one a crashed run left)
is used and never deleted; it is not checked, so a link of that name on
another VID or parent leaves the VID unregistered (the kit logs a warning
naming it). A failed create changes nothing and is tried again at the next
VID change or `start()`. A down VLAN link accepts no addresses, and the
stream RX socket (bound to the real device for all protocols) still sees the
frames. Without CAP_NET_ADMIN (or 8021q) the kit logs a warning and goes on;
on a filtering NIC the listener's streams then stay dropped. A talker-only
entity creates nothing: transmitting tagged frames needs no filter entry.

A Milan input settles on the VID its talker's probe answer names (Milan v1.3
Section 5.5.3.6), which need not be the Class A VID; an answer naming none
(0) uses the VID of the matched Talker Advertise once it is registered, and
keeps it until the input unsettles, even if the talker later moves its VLAN. The
table refcounts each VID: the Class A VID is one holder and each settled
input another, so a link is created at the first hold and deleted with the
last, and a Domain move that lands on a VID an input uses, or leaves one,
neither deletes nor re-creates that link. A link whose create was refused
stays held and is tried again at the next hold of its VID. `stop()` deletes
them all. A talker whose stream frames carry another VID than the probe
answer's is not covered, and its Talker Advertise is not followed.

A listener of IP streams on the SR class VLAN (AES67-2018 Annex C.1.1.2)
constructs its `ListenerVlan` with `ListenerLinkUse::ip_multicast`: the link
it creates is brought up with no address (`addrgenmode none`, then up), so a
socket can join a group on it and the kernel reports the membership tagged
with the VID, which an IGMP-snooping switch on that VLAN needs before it
forwards the group (RFC 4541). IGMPv3 reports from an address-less link
carry source 0.0.0.0 (RFC 3376 Section 4.2.13). A link already there (a
crashed run's) is adopted: brought up the same way, and deleted at the end
as if created. Up, the link sees the tagged frames an AF_XDP program passes
to the stack (IGMP queries among them); frames redirected to a socket never
reach it. A group left on the link is reported on a timer two jiffies on,
which deleting the link cancels: leave before the link goes.

```
ip -d link show type vlan     # <if>.2@<if>: ... state DOWN ... vlan protocol 802.1Q id 2
```

## Verifying on a target

On an i210 (igb, 4 TX queues, 1 Gbit/s) with one admitted 8-channel INT_32
class A talker and the CRF talker gated (the first worked example above):

```
tc qdisc show dev <if>
#  qdisc mqprio 9000: root tc 4 map 0 0 1 2 0 0 0 3 0 0 0 0 0 0 0 0
#               queues:(3:3) (1:1) (0:0) (2:2)
#               mode:dcb
#               shaper:dcb
#  qdisc pfifo 0: parent 9002: limit 1000p
#  qdisc cbs 9001: parent 9000:1 hicredit 26 locredit -254 sendslope -983424 idleslope 16576 offload 1
#  qdisc pfifo 0: parent 9001: limit 1000p
#  qdisc fq_codel 0: parent 9000:4 limit 10240p flows 1024 quantum 1514 target 5ms interval 100ms memory_limit 32Mb ecn drop_batch 64
#  qdisc fq_codel 0: parent 9000:3 limit 10240p flows 1024 quantum 1514 target 5ms interval 100ms memory_limit 32Mb ecn drop_batch 64
#  qdisc cbs 9002: parent 9000:2 hicredit 1131 locredit -411 sendslope -266576 idleslope 733424 offload 1
tc -s class show dev <if>        # per-queue counters (non-bypass traffic only)
tc -s qdisc show dev <if> parent 9000:3   # PTP's queue 2: ptp4l's frames (socket_priority 7) alone
ethtool -S <if> | grep tx_queue  # per-queue packet counters, bypass frames included
```

Bypass frames do not appear in `tc -s` (they skip the qdiscs); the driver's
per-queue counters (`tx_queue_0_packets` on igb) show the streams on class A's
queue. The entity's ctl log records each install, cbs change and removal with
the values programmed, or the errno and the kernel's extended-ack text.

What has been verified without hardware: the request bytes (unit tests,
hand-checked against `linux/rtnetlink.h` and `linux/pkt_sched.h`), and, in an
unprivileged user and network namespace on Linux 7.0 with a 4-queue dummy
interface, that the kernel accepts the mqprio layout, refuses a same-handle
replace with EINVAL (the delete-and-replace path), accepts a software cbs and its
in-place change, the pfifo_fast graft and the root delete, refuses `offload 1`
on a device without it (EOPNOTSUPP), and steers SO_PRIORITY 3 onto class A's
queue. In the same setup `ShaperQdiscs` over a real `TcClient` read back an
mqprio and a cbs laid down by `tc`, kept the identical root, stopped asking
after EOPNOTSUPP, uninstalled, and replaced our handle holding another
layout (EINVAL, delete, replace). The offloaded cbs on an i210 has not been
exercised by these tests; the reset behaviour above is from the driver source
and the kernel log. The i210 output above is from a bench entity, and
`shaper_cbs.one_int32_talker_as_captured_on_an_i210` checks its numbers.

## See also

- [`AVB_ENTITY_KIT.md`](AVB_ENTITY_KIT.md) - talker admission
- [`MILAN_TALKER.md`](MILAN_TALKER.md) - the transmit gate
- [`STREAM_PORTS.md`](STREAM_PORTS.md) - the stream sockets
