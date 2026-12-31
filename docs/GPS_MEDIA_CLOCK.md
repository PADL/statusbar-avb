<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->


# GPS-frequency-locked distributed media clock (multi-site AVB over WAN)

Design for frequency-locking media clocks across geographically separate AVB
LANs (Site A / Site B / Site C) to a common GPS reference, while keeping
**low-jitter local AVTP timing**, and bridging audio between sites over the public
internet with `UDPTUN` (see [`UDPTUN.md`](UDPTUN.md), owlm).

## Problem

A GPS time server is a ~microsecond-class PTP
grandmaster — **±500 ns jitter** with intermittent ±500–700 ns spikes (its own
datasheet/accuracy report; see the 2026-06 lab note,
[`history/LINUXPTP_LAB_NOTE_2026-06.md`](history/LINUXPTP_LAB_NOTE_2026-06.md)). Relaying it through a switch boundary clock and recovering a **media
clock** from it directly gives ~700–800 ns of wander at endpoints — enough for a
DSP processor to flag "AVB sync" yellow and produce audible 1-sample slips
("snats"). A **free-running AVB switch** as gPTP GM, by contrast, gives ~20–30 ns
locally — but is not frequency-locked to GPS, so two sites' free-running switches
drift relative to each other (±ppm) and can't stay sample-correlated over a WAN.

We need BOTH: low local jitter AND a GPS-common frequency across sites.

## Key idea: separate frequency (syntonization) from phase (synchronization)

The media clock fundamentally needs **frequency** accuracy (so samples don't slip),
not absolute phase. GPS frequency is rock-stable (~1e-12); the ±500 ns is just
timestamp *noise* on top. So:

- **Local phase/timestamps** come from the **free-running switch gPTP GM** — clean
  (~30 ns), per-LAN. This is the AVTP timebase.
- **Frequency** comes from **GPS via a long-time-constant servo** that averages the
  ±500 ns noise down to **sub-ppb** frequency — delivered on a *separate* path that
  never touches the local gPTP.

Result: media-clock **jitter ≈ local gPTP (~30 ns)**, media-clock **frequency =
GPS**. Best of both. This is the classic telecom syntonization-vs-synchronization
split, and how broadcast genlock-over-IP / AES67-over-WAN with a common reference
works.

## Per-Pi5 clock map

Two intentionally-decoupled clocks on each Pi5 (supersedes the old
`REALTIME = gPTP` design):

| Clock | Disciplined by | Equals | Jitter | Used for |
|-------|----------------|--------|--------|----------|
| **PHC** (`/dev/ptp0`) | `ptp4l` (L2 gPTP slave to local switch, HW timestamps) | local switch time (free-runs vs GPS) | ~30 ns | AVTP `avtp_timestamp` (AAF and AM824) |
| **CLOCK_REALTIME** | `chronyd` ← GPS grandmaster NTP (GPS, Stratum-1) | GPS time | ~tens of µs phase, sub-ppb freq | GPS time-of-day for the WAN tunnel; frequency reference |

- **Stop `phc2sys`** (and `systemd-timesyncd`) — it previously forced
  CLOCK_REALTIME to follow the PHC. The two clocks are now different on purpose.
- **`r = switch_rate / GPS_rate`** and the GPS↔switch offset are read with the
  **`PTP_SYS_OFFSET_PRECISE` ioctl** on `/dev/ptp0` (atomically-correlated
  PHC + CLOCK_REALTIME), tracked over time. This needs no extra PTP daemon.

### Why NTP (chronyd) for the GPS path, not a 2nd ptp4l
We need GPS *frequency* (excellent via chronyd) + *coarse* GPS time-of-day (~tens of
µs is fine; the local switch already provides the tight timebase). NTP's larger
per-sample jitter washes out in the long-servo frequency extraction — the ±500 ns
PTP jitter was a *phase* problem, irrelevant to the *frequency* we want here. NTP
also **avoids the PHC-contention trap**: a second HW-timestamping ptp4l would also
reference the PHC, which the gPTP slave already owns; chronyd disciplines
CLOCK_REALTIME with no contention. (If HW-timestamped frequency is ever needed: run
a 2nd ptp4l on UDP in `free_running` measure-only mode and feed its GPS-vs-PHC
offset to a custom servo. More code; overkill for frequency-only.)

### How chronyd polls the GPS server
The per-sample jitter matters more for time-of-day than for frequency. With
chronyd's usual poll of a local server, every 16 to 64 s, the system clock
wandered 15 us rms against the PHC on one node, and two nodes following the
same server disagreed by 26 to 176 us. Polled sixteen times a second with a
median filter over 64 answers (`minpoll -4 maxpoll -4 filter 64`), the same
clock wandered 0.4 us rms and the two nodes agreed within 8 us.
`statusbar-gps-ntp set <server>` writes that line; see
[TOOLS.md](TOOLS.md#the-sites-gps-ntp-server). The fast poll needs the
`filter`: once a second without it is worse than the slow poll.

## Media-clock generation (the marriage)

The Pi5 **produces audio samples at the measured GPS rate** but **stamps
`avtp_timestamp` in PHC (switch) time**. Concretely: sample N is placed at
the PHC time corresponding to `(GPS_time_0 + N/Fs)`, converted through `r`. Because
the avtp_timestamps advance at GPS-rate (expressed in switch ticks) and are placed
smoothly (r from the long servo is smooth), the local receiver:

- recovers the **media clock = GPS frequency** (from the avtp_timestamp deltas), and
- interprets those timestamps via its own clean lock to the **local switch gPTP**,

so the receiver's recovered media clock is **GPS-frequency-locked with ~30 ns
jitter** — exactly the goal. The switch's absolute frequency offset from GPS is
transparent because both the Pi5's stamping and the receiver's recovery use the
same local switch time; the GPS rate lives in the timestamp deltas.

## Inter-site (WAN) via UDPTUN

- The tunnel carries **GPS timestamps** (CLOCK_REALTIME). These need only arrive "in
  time"; they do **not** need low jitter — they establish/maintain the slowly-varying
  GPS↔local mapping, which is heavily averaged.
- Each site maps **GPS time ↔ local switch time** continuously via its tracked `r`.
  Site B plays site A's samples at the correct GPS instant expressed in *current*
  switch_B time.
- A **~25 ms presentation buffer** absorbs internet latency variation. Because the
  media is GPS-frequency-locked, there is no systematic fill/drain; inter-channel
  correlation holds even if absolute offset is off by a few samples.

### Subtlety: the inter-site mapping is *tracked*, not *fixed*
The avtp timebase is the **local switch, which free-runs vs GPS** (only the media
*clock* is GPS-locked, not the switch). So the numeric avtp_timestamp offset between
sites **drifts at the switches' oscillator offset (±ppm)** — a one-time-latched delta
would traverse the 25 ms buffer in **~80 min** at ±5 ppm. The fix (already implied by
"tunnel carries GPS timestamps"): **anchor playout on GPS time and continuously
re-map GPS↔local at each site.** The *media-sample* correlation IS effectively fixed
(media is GPS-locked); only the numeric offset slowly tracks, and the GPS anchoring
follows it. Do not cache the delta and walk away.

## Implementation notes / gotchas

1. **GPS path is passive w.r.t. the PHC.** chronyd owns CLOCK_REALTIME; ptp4l owns
   the PHC. Never let two loops steer the same clock.
2. **Robust long servo.** The GPS grandmaster throws ±500–700 ns spikes — use
   median/Huber/step-rejection so a spike doesn't bias the frequency. chronyd already
   does outlier rejection; a custom servo must too.
3. **Media-clock generator** = produce at GPS rate, stamp `avtp_timestamp` in PHC time. `r`
   (switch/GPS) is the key state; for AM824 this is the avtp_timestamp of the SYT_INTERVAL data block (the CIP SYT field is always FFFF, IEEE 1722-2025 5.4.4.4), for AAF the per-packet avtp_timestamp.
4. **The system clock is followed only while it knows the time.** The media
   thread reads the operating system's worst-case error for CLOCK_REALTIME once
   a second (what chronyd last told the kernel) and coasts it at
   `media.utc_holdover_drift_ppb` (default 15 ppm) through a loss of the time
   server. `media.utc_fixed_error_ns` (default 0) is added to it at every
   update: the error between the time source and this clock that the time
   daemon does not measure, such as a receiver's pulse offset. The entity holds that error against two limits:
   - `media.max_utc_error_us` (default 1 000 000, one second) for following the
     clock's rate. Inside it the ratio filter and the TAI translator are fed;
     outside it `r` holds the last value it trusted, so the media clock coasts
     on the switch's oscillator at the last known ratio. The limit is loose on
     purpose: a rate is as good from a clock tens of milliseconds off, and the
     kernel's own figure climbs by half a millisecond every second between
     chronyd's updates (32 ms over a 64 s poll, 2 ms with an update every 4 s). It tells a disciplined clock
     from one that never synchronized or has had no server for most of a day.
   - `udptun.max_tai_error_us` (default 3 000, three milliseconds) for
     running the tunnel's audio by the time. This limit is held against the
     worst-case error of the tunnel's own time reference, which by default is
     the system clock, so the figure is the same one. Inside it the talker's
     timestamps are steered toward the reference's time and the playout reads
     by it. Outside it the tunnel goes on by the last time the reference
     vouched for, held on `CLOCK_MONOTONIC_RAW`: the audio keeps to that
     clock, every tunnel packet carries the AVTPDU `tu` (timestamp
     uncertain) bit, and a clock that is being corrected moves no audio
     while its error is over the limit. A new timeline of the reference's,
     as after a step of the system clock, is followed only once it has been
     within the limit for 10 s, so a clock that is set wrong and corrected
     within that time moves no audio either (docs/UDPTUN.md). Three
     milliseconds is enough between sites: the relative
     phase across the internet does not need the accuracy a gPTP network
     keeps, only to stay well under the tunnel's worst-case latency, while
     the rate at both ends has to be accurate. chronyd rates a GPS receiver
     on the local network between 1.5 and 2.5 ms, and the figure coasts up by
     about 1 ms over a 64 s poll at the default 15 ppm, so the limit is met
     with little to spare (five polls on a Pi 5 pair peaked at 2.8 ms with no
     excursion). A deployment that knows its oscillator sets
     `media.utc_holdover_drift_ppb` lower: at 2 ppm the same poll adds
     0.13 ms. For up to one poll interval after the entity starts the only
     figure it has is the one the kernel has grown since chronyd's last
     update, so `tu` is set until the next update arrives; a node whose
     chronyd has lost its server passes the limit after a minute or so at
     15 ppm.

   Each limit can be set negative, which takes any bounded clock. Zero is a
   limit no clock meets: `media.max_utc_error_us=0` never follows the system
   clock, and with `udptun.max_tai_error_us=0` the reference's time is never
   vouched for, so nothing is held: the audio runs by the reference's own time
   and every packet carries `tu`.

   The error held against the limit for following the rate is the system
   clock's with the media timer link's added. The gPTP time of each pair comes
   through that link (the PHC bridge, PHC against `CLOCK_MONOTONIC_RAW`). The
   link's share is a few microseconds while the PHC is
   being read, with `ptp.fixed_error_ns` (this machine's hardware figure,
   default 0) on top, and grows at `ptp.holdover_drift_ppb` when it is not; a link
   that claims no bound (before its first healthy fit, after a step of the
   PHC, or with the PHC slewed past the bridge's rate window) leaves none, so
   `r` holds until it is fitted again. No gPTP time is in the tunnel's
   timestamps or its playout time, so the link has no share in the tunnel's
   limit, and a change of grandmaster does not move the tunnel's audio.

   A step of the system clock restarts the filters and keeps `r` until they
   have a new estimate, and so does a new timeline of the link (the PHC was
   stepped). The receiver counts packets that arrive with `tu` set
   and plays them as any other. The entity's state shows the figures in two
   lines: `tunnel-clock[utc_error_ns=… excursions=… tu_tx=… tu_rx=…
   wakes_with_no_time=… wakes_uncertain=…]` and `tunnel-audio[wakes_held=…
   egress_locks=… egress_silent_frames=… ingest_away_ns=…
   ingest_far_steers=…]`.
   `utc_error_ns` and `excursions` are the system clock's with the link's
   share, against the tunnel's limit. `wakes_with_no_time` counts the wakes
   in which the tunnel had no time at all: its reference was not ready yet,
   and had vouched for none before. `wakes_uncertain` counts the wakes whose
   time was not vouched for, and `wakes_held` those of them that went by the
   held time. `egress_locks` counts
   the times the playout found its place in the received audio, and
   `egress_silent_frames` the frames of silence played while it had one.
   `ingest_away_ns` is how far the tunnel's time was ahead of the talker's
   timestamps at the last steer, and `ingest_far_steers` counts the steers
   that found them more than 1 ms apart, which no drift of a source's media
   clock explains: the tunnel's time moved, or wakes were missed. The media log
   has one `tunnel-clock:` line for the first wake's verdict and one for each
   change of it, between a time that is vouched for, held, given and not
   vouched for, and none (at the most one a second),
   and the periodic `media-clock` line ends with the current `utc_error` and
   `self_corrections`, the times either filter found its samples persistently
   outside its gate and widened itself to follow them. A count that climbs
   means one of the two clocks keeps moving in a way the filters do not
   allow for.
5. **Verify** the Pi5 NIC HW-timestamps the L2 gPTP fine (it does, ~30 ns); the GPS
   path via chronyd doesn't need NIC HW timestamps.

## Refinements

- **CRF media clock (done).** The entity talks and listens IEEE 1722 Clock
  Reference Format. A CRF output's timestamps come from the same
  `MediaClockGenerator` as the audio streams, so a receiver can take the
  GPS-rate media clock from a dedicated CRF stream, apart from the AAF
  audio (`examples/crf-generator.json` and `examples/tone-aaf-crf.json` are
  models with one). A CRF stream input can be the clock source in force:
  `CrfClockRecovery` recovers the remote clock's rate with a
  `KalmanRatioTracker` and `CrfPhaseFollower` brings the local events onto
  the remote clock's. See [ENTITY_CONSTRUCTION_KIT.md](ENTITY_CONSTRUCTION_KIT.md),
  "Clock sources" and "Frequency and phase from the CRF stream".
- **The node as gPTP grandmaster (done, free-running).** The ptp4l profile the
  linuxptp4avb package ships makes every node grandmaster capable
  (`gmCapable 1`, priority1 248; see [LINUXPTP.md](LINUXPTP.md)). A switch or
  device with a better priority1 wins the BMCA, so a node serves time only
  when it hears nothing better, and its PHC then runs on its own oscillator.
  Steering that PHC to GPS while it is grandmaster would make the AVTP
  timebase itself GPS-locked and the inter-site mapping fixed. The
  `statusbar/ptpclient` pieces for it exist (`PhcServo`, `PhcFollower`,
  `PulseLock`, and `set_grandmaster_settings()` for a `serverOnly`,
  `free_running` ptp4l; see LINUXPTP.md); no shipped tool wires them into a
  GPS-disciplined grandmaster.
- **1PPS hardware frequency reference.** The GPS module's **1PPS is ±20 ns** (25×
  cleaner than its ±500 ns PTP). Feeding 1PPS to a Pi5 GPIO (Linux PPS API), or using
  a dedicated 10 MHz / 1PPS GPS reference, gives a far better frequency input and
  converges in seconds. Costs a wire; the UDP/NTP path works without it.

## Frequency-ratio estimators (`statusbar/ptpclient`)

`r = switch/GPS` and the PHC-GPS offset are tracked by
`ptpclient/ptpclient_freq_ratio.hpp` — two portable, unit-tested estimators
(`ptpclient_freq_ratio_test.cpp`) — driven by the `gps_ratio_tracker` tool
(`statusbar-gps-ratio-tracker`; Linux: reads `/dev/ptp0` vs `CLOCK_REALTIME`,
bracketed). Both consume `(offset, elapsed-GPS-seconds)` — `d(offset)/d(gps) = r−1`
by definition — and emit `r`, offset, `freq_uncertainty_ppb`, and (Kalman) drift.

| | `OlsRatioTracker` | `KalmanRatioTracker` (3-state: phase, freq, drift) |
|---|---|---|
| method | sliding-window OLS slope | recursive clock filter |
| thermal-ramp lag | window/2 (~7.5 min @ 15 min) | **zero** (drift state absorbs it) |
| acquisition | needs the full window | **~5 s** (seeded from the first pair) |
| outlier rejection | none | innovation gate (drops GPS grandmaster ±500 ns spikes) |
| uncertainty out | slope variance | covariance (both fill `freq_uncertainty_ppb`) |
| GPS holdover | freezes last window avg | **coasts on freq + drift** |
| code | ~80 lines | ~120 lines; scalar measurement ⇒ no matrix inversion |

Both validated on hardware and against each other: Site A switch **+42 ppm**,
Site B **+45.7 ppm** vs GPS (OLS and Kalman agree). For the 25 ms buffer the OLS
ramp-lag is harmless, so OLS is a fine v1; the Kalman earns its keep for
**GPS-holdover coasting** and tighter buffers.

**Tuning the Kalman** (`--meas-noise-ns` = √R, `--jerk-psd` = q): R is the
per-sample read jitter (~50–100 ns idle, ~1 µs under load — estimate from the
bracket spread). q sets the bandwidth; tune it by **whitening the innovations**
(the printed `innov/σ` should look unit-variance and white). These are the only
soak-tuning knobs; the algebra is fixed. Startup is hardened — the frequency is
**seeded from the first two samples** with a conservative covariance and the
update uses the **Joseph form** — so it can't run away the way an `f=0` +
huge-initial-P start could (which diverged on a loaded box at R=400). Covered by
the `robust_noisy_startup` regression test.

### When the ratio filter disagrees with the clocks

`KalmanRatioTracker` drops a sample that falls more than `gate_sigmas` from
its prediction, so one bad read does not move the estimate, and re-acquires
on a jump of a millisecond or more, which is a step. Between those two lies
the case that used to trap it: a run of samples that all disagree with the
prediction by more than the gate and less than a step. That is the clocks
being right and the filter wrong. It happens when the frequency was seeded
from a first pair that held a read error of a microsecond or two (the seed
is then several ppm off, and each later sample lands further outside the
gate than the last), and when the time daemon slews its clock by tens of
microseconds. The filter then coasted on its stale state: across two sites
this showed as their timelines ramping apart at 8.7 ppm for two minutes,
until the error passed a millisecond and the step detector re-acquired.

After `persistent_outliers` samples in a row outside the gate (default 8,
two seconds at four samples a second) the filter takes itself to be the one
that is wrong. On the next sample it widens its phase uncertainty by the miss
and its frequency uncertainty by the miss over the time the run lasted, keeps
its state, and takes that sample. The same bad seed now costs 20 us for two seconds, and a
33 us slew is followed within two seconds where it used to leave the filter
33 us behind for two minutes. `self_corrections()` counts the times it did
so.

## Status

**All four nodes across three sites are converged on the decoupled design** —
`phc2sys` removed, PHC on a clean free-running local switch GM, CLOCK_REALTIME
GPS-disciplined by chrony, with linuxptp4avb (no phc2sys) on each node:

| Node | Site | PHC (local gPTP GM) | CLOCK_REALTIME (chrony ← GPS grandmaster NTP) |
|------|------|---------------------|----------------------------------------|
| node-a | Site A | AVB switch, ~20–30 ns | `192.0.2.90` |
| node-d | Site A | AVB switch, ~20–30 ns | `192.0.2.90` |
| node-b | Site B | AVB switch, ~30 ns | `192.0.2.20` |
| node-e | Site C | AVB switch, ~18 ns | `192.0.2.20` (see note) |

- Per-site GPS grandmaster reconfigured off L2 802.1AS (UDP 1588 / NTP), so the local
  switch free-runs as gPTP GM and ptp4l slaves the PHC to it (clean ~20–30 ns).
- **Site C note:** that GPS grandmaster refused to leave its static `192.0.2.20` (DHCP and a
  `198.51.100.x` static both failed to apply), so node-e reaches it **cross-subnet
  over the shared L2** via a persistent secondary address `192.0.2.250/24`
  (systemd unit `avb-site-c-secondary-ip.service`). Functional and reboot-persistent;
  collapses to the clean same-subnet form if that unit ever accepts a `.4.x` IP.
- Ratio estimators + tool implemented and validated on hardware
  (`statusbar/ptpclient`; Site A +42 ppm, Site B +45.7 ppm vs GPS).

### the DSP processor listener: GET_STREAM_INFO compliance fix

While running the node-e → the DSP processor 440 Hz AAF talker test, the DSP processor would
ACMP-connect (FAST_CONNECT, a saved connection) and then immediately self-
disconnect. A `pcap` of the AECP exchange showed the DSP processor querying
`GET_STREAM_INFO (0x000f)` on our talker's `STREAM_OUTPUT` right before the
`Disconnect TX` — and our entity answering `status=1 (NOT_IMPLEMENTED)`. A Milan
listener queries `GET_STREAM_INFO` to verify the talker's stream identity/format
after connecting and tears the connection down when the talker can't answer.

`GET_STREAM_INFO` is now implemented (IEEE 1722.1 Clause 7.4.16):
`nanoavb::AemCommandHandler` gained a `get_stream_info` callback (mirroring
`get_counters`), and `AvbEntityAudioIO` serves it from the live ACMP stream
identity (`stream_id`, `stream_dest_mac`, `stream_vlan_id`), the `STREAM_OUTPUT`
descriptor's `current_format`, and the live connection state (`CONNECTED` flag).
Unit-tested in `nanoavb_entity_test`; deployed to node-e (transient unit
`avb440-site-c.service` via `systemd-run`, logs in `journalctl -u avb440-site-c`).

### the DSP processor talker -> node-e listener: ACMP connect + the multicast-join gap

Connecting node-e's AAF *listener* sink to the DSP processor's *talker* (the direction
that streams cleanly) is a controller-issued CONNECT_RX:

```
statusbar-acmp-controller --interface=eth0 --action=CONNECT \
  --talker-entity-id=00:11:22:ff:fe:33:44:55 --talker-uid=0 \
  --listener-entity-id=70:b3:d5:ed:cf:00:00:02 --listener-uid=1
```

node-e's listener then sends CONNECT_TX to the DSP processor, declares MSRP Listener
Ready, and the DSP processor streams. node-e's AAF sink (`STREAM_INPUT[1]`, format
`02 07 02 20 02 00 c0 00`) is byte-identical to the DSP processor's talker outputs
[0,1,2,3,7,8,9,10]. **Verified glitchless: AAF `rx_bad=0` over 2.6M packets /
31.6M samples.**

**Resolved — the entity now auto-joins the talker's multicast group.** The
listener data plane previously joined only its own *talker* groups
(`fe:00`/`fe:01`) at startup and never the remote talker's stream group, so the
NIC filtered the frames out and a manual `ip maddr add 91:e0:f0:00:9a:6X dev eth0`
was needed. **The the DSP processor allocates a NEW dest MAC on every connection** (`9a:60`,
then `9a:61` on reconnect), so it can't be preconfigured. The listener
connect/disconnect callback (`avb_entity_audio_io.cpp`, `set_connection_callbacks`)
now `join_multicast(dest_mac)`s on the StreamRxHandler socket at connect and
`leave_multicast`es at disconnect (the latter via the new
`RawnetContext::leave_multicast`, core). Connecting a listener is now nothing but
*start the entity + send the ACMP CONNECT_RX* — no `ip maddr` step. The connect
log line reports `mcast join ok`.

### GPS-rate media-clock generator (DONE)

The talker now generates `avtp_timestamp` deterministically from a free-running
sample counter pinned to the GPS frequency ratio `r`, instead of basing it on the
media timer's (jittery) wake time. `ptpclient::MediaClockGenerator` is a phase
accumulator: presentation time advances by exactly one `nominal_period_ns * r`
sample period; the wake time only paces the integer sample count (nominal ±1,
GPS-rate), never the timestamp. `r = switch/GPS` comes from the ratio Kalman,
sampled in-entity from `CLOCK_REALTIME`(GPS) vs gPTP (`AvbEntityAudioIO::
update_gps_ratio`). The presentation offset is `presentation_offset_ns`: 1 ms by
default, 2 ms under the Milan profile (Milan v1.3 5.3.7.6), or what the
configuration gives. It is also all the room a late media-timer wake has. A
wake later than the offset puts frames on the wire past their presentation
time, and the generator then makes up the lag one sample a packet, so they
stay late for several times the length of the stall; a listener that takes
its media clock from the stream may stop its own talker to lock again
(measured against an AVB interface clocked from our stream: no effect from
stalls shorter than the offset, a pause of 5 ms to over a second from longer
ones).

Why it mattered — diagnosed on a Pi → the audio interface → Pi loopback. The the audio interface recovers its
entire media clock from `avtp_timestamp` (its CIP SYT is a constant placeholder),
so the talker's ~±20–80 ns wake jitter became audible warble. With the deterministic generator,
node-a's outgoing `avtp_timestamp` deltas are exactly **166669 ns (±1 ns)** (vs
±20–40 ns before), with GPS-rate pacing visible as a DBC histogram of mostly 12
with some 11/13. Through the audio interface **digital** passthrough the round-trip is
**+51.8 dB SNR** — pristine to the 24-bit floor, no drops, no wander. (The earlier
**analog** loopback wander was the audio interface's own D/A→A/D converter clock, not our
timestamps.) Decoders for these captures live in
[`pcap-analysis/`](pcap-analysis/).

Sequencing the clean GM also matters: lock every endpoint to the local gPTP
grandmaster (a switch free-running as GM is clean ~4–20 ns; a GPS unit relayed
*through* a boundary-clock switch injects ~650–800 ns of correction jitter — take
the GPS grandmaster off 802.1AS, domain≠0 / priority 255, so the switch is GM).

- Next: GPS-anchored UDPTUN inter-site playout (consume the same `r`).
