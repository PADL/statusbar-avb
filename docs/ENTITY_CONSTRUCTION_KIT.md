# AVB Entity Construction Kit

The entity kit turns a JSON entity model and a few hooks into a working
IEEE 1722.1 talker or listener, under either IEEE 1722.1-2021 or Milan v1.3.
This page is the reference for what the kit does and the choices it makes.
How it came to be is in the July 2026 survey,
[history/ENTITY_CONSTRUCTION_KIT_SURVEY_2026-07.md](history/ENTITY_CONSTRUCTION_KIT_SURVEY_2026-07.md).

## Overview

**TL;DR.** Write the model in JSON (`examples/*.json`, see
[`../examples/README.md`](../examples/README.md)), compile it with
`statusbar-aemxml json2bin`, and build an entity class around
`AvbEntityKit` (`statusbar/avb_entity/avb_entity_kit.hpp`). The entity
keeps its configuration, its audio source or sink, its media clock and
`process_audio()`. The kit does the rest.

What the kit owns:

- the control plane: `AvbEntityHost`, which runs ADP, ACMP, AECP, MSRP,
  MVRP and the gPTP Announce handling of `nanoavb` against the blob, and
  answers GET_AVB_INFO, GET_AS_PATH and GET_COUNTERS;
- the stream paths, built from the blob's STREAM descriptors (`StreamSpecs`):
  `TalkerStreams` for the outputs and `ListenerStreams` for the inputs,
  AAF, AM824 and CRF each, through one `StreamPort` whose backend is
  `net.backend` (raw socket, `PACKET_MMAP` or XDP);
- the talker's transmit gate, MAAP address acquisition, the stream
  counters, and the AccumulatedLatency each output declares;
- the media clock's sources: the local clock, gPTP, a CRF input or an AM824
  input, picked with SET_CLOCK_SOURCE (below);
- the CONTROL registry (`on_control_symbol()`), with a generic store and
  serve for controls nobody registered;
- the state saved across a restart: listener bindings, the clock source,
  the sampling rate, names, the MAAP range and the talker's Advertise
  values.

The entities built on the kit:

| Class | Tool | What it is |
|---|---|---|
| `AvbEntityAudioIO` | `statusbar-avb-audio-io` | AM824 and AAF in and out, a CRF output, a test tone when nothing feeds it |
| `AvbEntityToneGenerator` | `statusbar-avb-tone-generator` | a talker of eight sine tones as AAF (and AM824), with CRF |
| `AvbEntityAm824AafBridge` | `statusbar-avb-am824-aaf-bridge` | each AM824 input out on an AAF output and each AAF input out on an AM824 output, eight channels a stream, at the model's rate (below) |

`AvbEntityAm824IO` and `AvbEntityStereoIO` are older entities that use
`AvbEntityHost` directly. Each tool runs its entity through the shared main
loop of `avb_entity_runner.hpp` (`run_entity_main_loop()`), which gives it
its arguments, TOML configuration, PTP setup, real-time timers and
telemetry. [`TOOLS.md`](TOOLS.md) lists the tools and their options.

Threads: construction, `start()`, `stop()` and the `on_*()` calls run on
the main (reactor) thread; `media_rate()`, `talker_should_transmit()` and
the entity's `process_audio()` on the SCHED_FIFO media thread; the stream
inputs are drained by a SCHED_FIFO RX timer (`stream_rx.rt_timer`) or by
the reactor. Hooks that run on the media or RX thread are
`inplace_function`s and must not allocate.

## Design principle: the code is a menu, the model is the selection

Symbol-keyed and index-keyed registrations (controls, stream consumers,
clock sources) are **legal and inert when the blob does not declare the
symbol or the index**. One binary can then register every capability it
implements, and each deployment ships a JSON model that turns on only the
part it wants. In the code:

- `AvbEntityKit::on_control_symbol(code, fn)` for a CONTROL symbol the
  loaded blob lacks is not an error: the handler is recorded and never
  fires. `ListenerStreams::set_consume()`, `set_consume_timed()`,
  `set_clock_timestamps()`, `set_crf()` and `set_media_timestamps()` for a
  stream input index the model never declares stay pending and inert;
  `run_clock_source(symbol)` for a clock source the model lacks binds nothing. Binding happens at
  start or at dispatch, keyed by the blob's symbol table, never as a
  rejection at create time.
- The other direction is tolerant too: a CONTROL with no registered
  handler gets the generic built-in handling (serve, store and clamp from
  the blob's own value_details), so a minimal program still enumerates and
  answers correctly.
- Symbols are CRC32 codes of authored names (`flatten.py symbol_to_code`),
  and `DescriptorId.symbol` is attached at dispatch time from the blob's
  symbol table, so callbacks registered for absent symbols never match. Do
  not add symbol validation that would reject a registration because the
  current model leaves it out.
- The audio entity's tones are an instance. `AvbEntityAudioIO` binds
  `tone_<n>_frequency_hz`, `tone_<n>_gain_dbfs` and `tone_<n>_mute` for each
  of its first eight tones (`avb_entity_tone_controls.hpp`): with a model that
  has them (`examples/audio-tones-aaf.json`) a controller sets each tone's
  frequency and level and mutes it while it plays, and with a model that has
  none every tone plays `tone.freq_hz` at `tone.amplitude`. See "Tone controls" in
  `examples/README.md`.

Validation stays loud where it protects correctness (stream format vs
cluster mismatch, unknown format words, over-capacity tables) — the
menu and selection tolerance covers *optional capability bindings* only,
never a model that contradicts itself.

## Profiles: classic and milan13

IEEE 1722.1-2021 and Milan v1.3 disagree in a few places, so the entity kit
answers to one of them at a time: `atdecc.profile = "classic"` (1722.1 as
written) or `"milan13"`. Left empty, the default, the model decides: a Milan
model (`entity.milan = true`) answers to Milan v1.3, any other to 1722.1 as
written; an explicit value wins either way. A third value,
`"milan13-shared-acquire"`, is `"milan13"` in every row of the table but the
first: it grants an ACQUIRE_ENTITY, to every controller that asks (see "The
variant that grants an acquisition" below). The AEM handler
(`AemCommandHandler::set_profile`), the MSRP handler and connection
management take the choice from the kit (`AvbEntityKit::milan_profile`).
Everything not listed here is the same under both.

| Point | classic (1722.1-2021) | milan13 (Milan v1.3) |
|---|---|---|
| ACQUIRE_ENTITY | granted for the ENTITY descriptor (7.4.1); while another controller holds it, the holder is sent CONTROLLER_AVAILABLE and the contender granted the entity only if no answer with that sequence id comes | NOT_SUPPORTED, never granted (5.4.2.1) |
| A SET to the value already in force | applied and notified: 7.5.2 notifies every SET answered SUCCESS | answered SUCCESS, not applied, not notified (5.4.5.3) |
| A registered controller that falls silent | kept until it deregisters or departs (ADP) | sent CONTROLLER_AVAILABLE 30 to 60 s after its last AECP command, AEM or MVU; when neither that nor its one retry (9.3.6) is answered, deregistered and told so alone (5.4.5.4). Its ADP departure or age-out removes nothing: the monitor finds it gone |
| A controller's DEREGISTER_UNSOLICITED_NOTIFICATION | the remaining registered controllers are notified (7.5.2 lists the command) | nobody is told: each copy would carry the recipient's own controller_entity_id (5.4.5.1) and read as its own deregistration; Table 5.20 sends one only to the controller removed |
| Changes by non-ATDECC means while locked (front panel, `set_local_identify`, `apply_local_descriptor_value`) | allowed | refused ENTITY_LOCKED (5.3.4.1, 5.4.2.17); `AemCommandHandler::local_change_refusal()` states the rule, for a host to ask before a change of its own |
| MSRP Registrar receiving Lv in IN | starts the leavetimer (802.1Q Table 10-4) | goes straight to MT (4.2.7.2.2) |
| MRP timers (MSRP and MVRP) | 802.1Q Table 10-7: JoinTime 200 ms, LeaveTime 1000 ms, LeaveAll 10 to 15 s, periodic 1 s | Milan Table 4.3: the same with LeaveTime 5000 ms (4.2.7.1.1) |
| Connection management | IEEE 1722.1-2021 clause 8: the listener relays a controller's connect to the talker, the talker keeps a list of its listeners. `NanoAvbAcmpListener`, `NanoAvbAcmpTalker` | Milan v1.3 section 5.5, a separate implementation (`MILAN_ACMP.md`): a bind is saved and answered at once, the listener then probes its talker and follows the talker's SRP attribute by itself; the talker answers probes and keeps nothing. `NanoAvbMilanAcmpListener`, `NanoAvbMilanAcmpTalker`, chosen at start-up by `NanoAvbComponents::use_milan_acmp` |
| A bind or connect from a controller other than the one holding the lock | accepted: ACMP does not ask | refused CONTROLLER_NOT_AUTHORIZED (5.5.2.4, 5.5.2.5) |
| SET_STREAM_FORMAT on a stream input in use | STREAM_IS_RUNNING while the input is connected (7.4.9.2) | STREAM_IS_RUNNING while the input's sink is bound, settled or not (5.4.2.7) |
| SET_STREAM_FORMAT or SET_MAX_TRANSIT_TIME naming the value in force, on a stream that runs | STREAM_IS_RUNNING, as for any other value | the same: the stream is asked about (`AemCommandHandler::set_stream_running`) before the mappings are looked at and before the value in force is answered SUCCESS (5.4.2.7, 5.4.2.30) |
| START_STREAMING and STOP_STREAMING on a stream input | the input takes or discards its frames (7.4.35, 7.4.36); the state is not saved | the started/stopped state of the input's sink (5.3.8.7), saved with its binding and also set by a bind's STREAMING_WAIT; no effect on an input that is not bound. A stopped input discards its frames and keeps its reservation |
| START_STREAMING and STOP_STREAMING on a stream output | the talker's stream is stopped and started; GET_STREAM_INFO reports STREAMING_WAIT (7.4.35, 7.4.36, Table 7-145) | NOT_SUPPORTED, nothing changed: an output cannot be stopped (5.4.2.19, 5.4.2.20, 5.3.7.3) |
| GET_STREAM_INFO response (`AemCommandHandler::stream_info_length`) | IEEE 1722.1-2013's 48 octets, which older controllers expect | IEEE 1722.1-2021's 84 (7.4.15.1, 5.4.2.10): the IP fields after the 48 are zero, the streams being AVTP over Ethernet |
| BIND_STREAM, UNBIND_STREAM and GET_STREAM_INPUT_INFO_EX, on a Milan device (`entity.milan`, or the Milan profile) | NOT_IMPLEMENTED, and MVU_BINDING clear in GET_MILAN_INFO | answered by the stream inputs' sinks (5.4.4.6 to 5.4.4.8), a bind from a controller the lock shuts out ENTITY_LOCKED; MVU_BINDING set |
| When a talker stream is put on the wire (`stream.gate_talker_on_listener`) | an ACMP connection, the stream started and MSRP Listener Ready, held five seconds past the withdrawal of its Listener Ready | the stream started and MSRP Listener Ready, with no grace: a Milan talker has no connections (5.5.4.1) and hears of no disconnect |
| Which Talker attribute a stream input's Listener declaration follows | any of the stream's StreamID (IEEE 802.1Q 35.1.2.2) | the one on the destination address and VLAN the talker's PROBE_TX_RESPONSE gave (5.3.8.5) |
| `listener.bindings` | each successful connect is remembered and made again after a restart, the listener as its own controller (file form v1). Empty, they go to `listener-bindings` in the entity's state directory (below); with no state directory either, nothing is remembered | the binding parameters of 5.3.8.3, written at every bind and unbind before the controller is answered, and each saved sink starts in PRB_W_AVAIL (file form v2; either form is read). Empty, they go to `listener-bindings` in the entity's state directory (below); with no state directory either, they last as long as the process |
| When a stream output's Talker attribute is declared | once the entity is ready and its stream addresses are final | only while a listener wants the stream: a PROBE_TX_COMMAND for it arrived in the last 15 s, or a Listener attribute for its StreamID is registered on the port; withdrawn when neither holds, and while MAAP reports the address lost (4.3.3.1). `MsrpHandler::set_talker_waits_for_listener` |
| Talker presentation offset when `presentation_offset_ns` is 0 (the default) | 1 ms | 2 ms (5.3.7.6); a value other than 0 is used as given under either |
| Descriptor lengths when `atdecc.version` is empty (the default) | `2016`: STREAM, AVB_INTERFACE, AUDIO_CLUSTER and the other descriptors that grew are cut to their 1722.1-2013/2016 lengths, for controllers that reject the longer ones | `2021`: the full IEEE 1722.1-2021 descriptors, which are the ones Milan names (5.3.3); `2016` or `2021` given outright is used under either |
| Stream destination addresses when `stream.address_mode` is empty (the default) | `maap`, as under Milan: fixed addresses collide as soon as two entities of one kind share a network. A CONNECT_TX_COMMAND that comes before the block is defended is held, up to 1.8 s inside the listener's 2000 ms (IEEE 1722.1-2021 8.2.2), and answered with the MAAP address, or TALKER_DEST_MAC_FAIL when the block is not defended in time (`NanoAvbAcmpTalker::set_address_ready`) | `maap`: a block acquired and defended by MAAP (4.3.3.1), kept across restarts in `maap-range`; a PROBE_TX_COMMAND before it is defended is answered TALKER_DEST_MAC_FAIL (5.5.4.1) |
| Stream frame shaping (`stream.shaping`) | `spread`, as under Milan | `spread` (4.3.4, IEEE 802.1Q 34.6.1): the frames of each wake on each AVB interface leave spread evenly across it, a slot per AVTPDU the interface's streams owe and a spare, each held with its departure until the TX kicker timer's first wake at or after it sends it (`TalkerStreams::set_tx_spreading`, `kick_tx`, the runner's `make_tx_kicker`); a late wake sends what is due back to back. It wants a kick off the media tick (`stream_tx.kicker`, which the bridge and tone generator tools then run, or the RX timer's kick); without one the frames go back to back. `none` sends them back to back. The entity tools default to `spread`; `AvbEntityAudioIOConfig`'s own default is `none`, so a host written before spreading sends as it did, and `kick_stream_tx()` with no time sends everything held |
| Under `maap`, under either profile | the first ENTITY_AVAILABLE after a Link Up held until the block is defended (`AvbEntityHost::hold_adp()`), ADP's TMR_DELAY running alongside the probing; the draw seeded from the interface MAC address plus the local real-time clock (IEEE 1722-2025 B.3.6.1) | the same; `static` or `maap` given outright is used under either profile. Where the MAAP socket cannot be opened the entity does not start: it has no address it may send to, and `static` is the mode that names one |
| A GET_AUDIO_MAP partition of a port's dynamic mappings | 62 mappings, within an AECPDU's 524 octets of control data (9.2.1.1.7) | 176 mappings, 1420 octets (5.4.1, 5.4.2.26) |
| GET_COUNTERS of a stream input | the running counts of IEEE 1722.1-2021 Clause 7.4.42, bits 0 to 11: AVTPDUs, locks and losses since the input was opened | Milan v1.3 Table 5.13: MEDIA_LOCKED, MEDIA_UNLOCKED and STREAM_INTERRUPTED count events, the others the observation intervals in which they were seen (Table 5.6); no TIMESTAMP_VALID or TIMESTAMP_NOT_VALID; all zeroed each time the input becomes bound (5.3.8.10) |
| GET_COUNTERS of a stream output | the running counts of IEEE 1722.1-2021 Table 7-158 at bits 0, 1, 3, 4 and 7: STREAM_START, STREAM_STOP, MEDIA_RESET, TIMESTAMP_UNCERTAIN, FRAMES_TX | Milan v1.3 Table 5.14, the same bits: STREAM_START and STREAM_STOP count starts and stops, the others the observation intervals in which an AVTPDU sent toggled mr, had tu set, or was sent, each zeroed at a start (Table 5.4) |
| GET_COUNTERS of AVB_INTERFACE 0 and CLOCK_DOMAIN 0 | answered under either profile: LINK_UP, LINK_DOWN and GPTP_GM_CHANGED; LOCKED and UNLOCKED (IEEE 1722.1-2021 7.4.42), not notified | the same counters (5.4.2.25, Tables 5.10 and 5.12), notified when one changed, once a second at most (Table 5.20) |
| A Class A Domain registered from the wire with other parameters | ours is kept (802.1Q) | adopted: re-declared (a talker's Talker Advertise two LeaveAll periods later, 802.1Q 35.2.2.8), the stream frames carry its VLAN and priority, MVRP follows, GET_AVB_INFO is notified (4.2.7.2.1); a VID outside 1 to 4094 or a priority above 7 (802.1Q Table 9-2, 9-3) is left alone and the Domain in force kept |

### AVB interface and clock domain counters

Milan v1.3 5.4.2.25 asks GET_COUNTERS "for each AVB Interface, Clock
Domain, Stream Input and Stream Output". The kit counts AVB_INTERFACE 0
and CLOCK_DOMAIN 0 (`AvbInterfaceCounters`, `ClockDomainCounters`), and
CLOCK_DOMAINs 1 to 3 while the entity reports their lock
(`notify_clock_domain_locked`, which takes domain 0 from the media clock
too, until `release_clock_domain_lock`). The ENTITY, another AVB_INTERFACE
and an unreported domain answer with no counter valid; an index the model
does not have answers NO_SUCH_DESCRIPTOR.

| Counter | Counted when |
|---|---|
| LINK_UP, LINK_DOWN | the Link Up or Link Down the kit is given changes the link's state; a repeat is not counted, and a stop counts the link down, so LINK_UP is LINK_DOWN or one more at any time (5.3.6.3) |
| GPTP_GM_CHANGED | a grandmaster comes into force: the first, or another than the last. The Announces stopping, or ptp4l following none, changes no grandmaster. Under `AvbEntityHost::tell_gptp` the gPTP stack's grandmasters count instead, this entity's own clock among them |
| LOCKED, UNLOCKED | at the end of a cycle, when the media clock's state changed since the last one. What locked means is the entity's (5.3.11.2): with the CRF input as the clock source in force, that input is locked on its stream; otherwise a grandmaster is in force, the gPTP time the media clock is made on |

The optional FRAMES_TX, FRAMES_RX and RX_CRC_ERROR of Table 5.11 are not
kept. The counters run from the kit's construction, across stops and
starts.

### Stream counters

A stream input counts each AVTPDU it receives (`StreamInputCounters`, on
the RX thread), an audio input and a CRF media clock input alike (Milan
v1.3 5.3.8.10 asks Table 5.6 "for each Stream Input"). What a CRF AVTPDU
gives the counters:

| Counter | From a CRF AVTPDU |
|---|---|
| FRAMES_RX | every AVTPDU on the stream, a refused one too |
| SEQ_NUM_MISMATCH, MEDIA_RESET | sequence_num and mr of its header, a refused one's too: it was the next of its stream all the same (Table 5.6 counts them over the Stream Data AVTPDUs received) |
| TIMESTAMP_UNCERTAIN | tu of the header of each accepted one |
| UNSUPPORTED_FORMAT | its type, base frequency, pull, timestamp interval or number of timestamps is not the input's format's, or the frame is too short for them. Such an AVTPDU reaches no consumer: a clock of another format is not this input's clock |
| TIMESTAMP_VALID | each accepted one: a CRF AVTPDU always carries its timestamps |
| LATE_TIMESTAMP, EARLY_TIMESTAMP | its first timestamp against the receive time, as an AAF AVTPDU's avtp_timestamp. A late one is counted and still feeds the clock recovery |
| MEDIA_LOCKED, MEDIA_UNLOCKED | the steady step between first timestamps, judged at the stream's rate: timestamps a PDU times the timestamp interval over the base frequency, 2 ms for Milan's format whatever the entity's sampling rate |

A lead window, off by default, narrows the media lock of every CRF input
(`ListenerStreams::set_crf_lead_window()`). Each AVTPDU's first timestamp is
checked against its receipt on gPTP time: one outside the window gains no
lock and loses one held, and one with no gPTP time to read it against does
neither. A 32-bit window reads every stamp from its low 32 bits widened to
receipt (IEEE 1722-2016 Clause 4.4.4), for the lock and for the stamps the
input's consumers are handed alike, for a talker that sign-extends gPTP's
seconds; `crf_high_bits_differ()` says whether the newest stamp's high bits
were other than its receipt's. A lock lost to the window counts
MEDIA_UNLOCKED only, not STREAM_INTERRUPTED (the stream goes on), so
`crf_media_clock_events()` does not move and no stream output toggles mr.
The input then needs LOCK_RUN_THRESHOLD steady steps again. Under the CRF
clock source CLOCK_DOMAIN 0 counts the input's lock, so it counts UNLOCKED
with it; the timestamps still reach the input's consumer. The window covers
both members of a redundant pair, and the AVTPDUs the kit receives: a data
plane that reports an input's lock (`notify_offload_received()`) checks its
own stamps.

The owner of an input says what it makes of the media clock with
`ListenerStreams::notify_media_lock_verdict()`, for instance whether the
clock domain that selects it has locked from it: pending keeps a lock held
and gains none, refused loses it as the window does (MEDIA_UNLOCKED only, a
stopped input no different, Milan v1.3 Section 5.3.8.7), and either
restarts the run, even when the input is accepted again before its next
AVTPDU. A data plane's reported lock follows the verdict too. The verdict
stands across connections until the owner changes it. A redundant pair
holds its clock while either member is locked (Milan v1.3 Section
8.3.2.1.3): refuse both.

`AvbEntityKit::end_cycle(now_ns)` ends an
observation interval on the reactor thread once `COUNTERS_INTERVAL_NS`,
half a second, has passed since the last: `StreamInputIntervals::fold()`
makes the Milan values from the running counts, and an input still locked
that received nothing for the whole interval has lost its stream
(MEDIA_UNLOCKED and STREAM_INTERRUPTED, but not for an input stopped by
STOP_STREAMING) and starts its next run afresh. An interval ends at the
first reactor cycle after its half second is up, so it lasts half a
second and that cycle's wake-up latency: under the second that Milan
v1.3 Tables 5.4 and 5.6 allow, with room to spare. Under the Milan
profile each stream descriptor whose values changed is notified with an
unsolicited GET_COUNTERS at every second end of an interval
(`COUNTERS_NOTIFY_FOLDS`), so two notifications of one descriptor are
never less than a second apart (Table 5.20). An IEEE 1722.1 entity
notifies none: a controller reads its counters.
Under the Milan profile GET_COUNTERS answers MEDIA_LOCKED,
MEDIA_UNLOCKED and STREAM_INTERRUPTED as they stand and the interval
counters as of the last fold; a bind's reset is answered at once and
notified at the end of its interval. The entity runner calls
`end_cycle()` once each reactor cycle; an entity with a loop of its own
does the same and bounds its wait by `poll_timeout_ms()`, which counts
the end of the interval among its deadlines. A loop that never calls it
ends no interval: a Milan input then answers its event counters and zero
for every interval counter, and nothing is notified.

A stream output counts what its sender puts on the wire
(`TalkerTxCounters`, kept by `TalkerStreams` per STREAM_OUTPUT index):
the AVTPDUs, those with tu set, the mr toggles among them, and each start
and stop of the stream. The stream streams while its gate is open and it
is not stopped, as the media thread finds at each tick
(`transmit_if_due`), and the end of a run (`close_tx`) is a stop. The
sender is the one writer, so the counters are atomics written with a load
and a store, read by the reactor thread. GET_COUNTERS reports them at the
bits of IEEE 1722.1-2021 Table 7-158: STREAM_START, STREAM_STOP,
MEDIA_RESET, TIMESTAMP_UNCERTAIN and FRAMES_TX. Each fold makes the Milan
values of every output too (`StreamOutputIntervals`), notified as an
input's are; under the Milan profile GET_COUNTERS answers STREAM_START and
STREAM_STOP as they stand and the interval counters as of the last fold,
zero once the stream has started since.

A Milan output also reports the signal presence of its channels (Milan
v1.3 Section 5.3.7.7.1) once the entity says what it is:
`TalkerStreams::set_signal_presence(index, channels)`, bit k for channel
k, from whichever thread knows the signal (a store, safe on a real-time
thread). GET_COUNTERS answers the latest report in ENTITY_SPECIFIC_9
(channels 0 to 31) and ENTITY_SPECIFIC_10 (32 to 59), channel 0 at the
most significant bit, the bits past the stream's channels dropped. The
kit compares it at each fold, and a change is notified as any counter's
is. Until the first report both stay invalid. An entity that
reports it says so in GET_MILAN_INFO: `milan.features_flags` with
TALKER_SIGNAL_PRESENCE (Table 5.17). The kit itself measures no signal.

### tu and mr on the talker's AVTPDUs

Every AVTPDU the talker sends, AM824, AAF and CRF alike, carries tu (IEEE
1722-2016 Clause 4.4.4.7, Milan v1.3 Section 4.3.5.2) while no gPTP
grandmaster is in force, and for 0.25 s after one comes into force
(`TalkerStreams::TU_AFTER_GM_CHANGE`, Milan v1.3 Annex B.1.1): another
grandmaster, or the first after none. A start knows none until the first
Announce. The kit follows the Announce handler's grandmaster through its
own observer (`GptpAnnounceHandler::set_on_grandmaster_changed`), which an
integrator replacing the `GptpAnnounceCallbacks` leaves in place, and
tells its talker (`notify_grandmaster_changed`, `notify_grandmaster_lost`).
The window is timed on CLOCK_MONOTONIC_RAW, the clock a media wake is told
on, as gPTP time may step at the change. The talker reads no clock. The
kit gives `notify_grandmaster_changed()` the instant of the reactor cycle
(`tell_cycle_time()`), and `talker_should_transmit()`, which an entity
calls with the wake's instant before each `transmit_if_due()`, passes
that instant on (`TalkerStreams::tell_wake_time()`); each AVTPDU of the
wake takes its tu at it. An instant never told is in no window, so a
talker told no time sends tu only while no grandmaster is in force. The
reactor thread writes the state, one `itc::SeqlockValue` per AVB
interface, and the media thread reads it for each AVTPDU without a lock.
A `TalkerStreams` used without the kit sends tu clear until it is told.

On two AVB interfaces each stream carries tu by the grandmaster of the
interface it is on (Milan v1.3 8.3.4): the kit tells the talker of each
interface's Announce handler apart (`notify_grandmaster_changed(i, now)`,
`notify_grandmaster_lost(i)`). An interface that follows no grandmaster
marks its own streams alone. A grandmaster that comes into force on
interface 0 opens the window on every interface's streams, because the
media clock is on interface 0's gPTP time and that time is about to
move. The calls that name no interface tell every interface.

mr (IEEE 1722-2016 Clause 4.4.4.3; Clause 10.4.3 for CRF) toggles on a
media clock restart of the stream. The talker owes one on every stream
when its media clock re-anchors on a gPTP timeline that stepped
(`MediaClockGenerator::step_count`), as its timestamps then jump, and
`TalkerStreams::toggle_media_clock_restart` asks for one on an open
STREAM_OUTPUT. The next AVTPDU carries the
toggled mr, and so does every one after it until the next restart. A
toggle holds for at least `MR_HOLD_PDUS` (eight) AVTPDUs sent; a restart
owed within the hold toggles mr on the first AVTPDU after it, and
restarts owed before an AVTPDU carries them toggle it once. Any thread
may ask, several at once and a real-time one too: a request is one atomic
load and one atomic add, with no lock and no system call, so a data plane
that re-steps a media clock on its own thread asks at the step. The
requests are counted, and the media thread compares that count with the
one it last followed, so no side waits or writes another's state. A
stream opened again after a stop starts
with mr clear, and a restart asked of the run that stopped is not carried
into the next. MEDIA_RESET counts each toggle sent.

`AvbEntityKit::restart_media_clock(domain)` asks for a restart on each
open stream output of a clock domain. The kit calls it:

| When | Why |
|---|---|
| SET_CLOCK_SOURCE makes another source active in clock domain 0 (the source in force named again is none) | the media clock's source changed |
| the CRF stream the media clock follows toggled mr, was interrupted, or the CRF input lost its stream or was given one | IEEE 1722-2025 4.7.4.4: "any streams deriving timestamps from the CRF stream shall toggle the mr bit if a disruption of the CRF stream occurs or if the mr bit in the CRF stream has been toggled" (10.4.3 says the same of a CRF listener) |

and, per stream output and not per domain, when a SET_SAMPLING_RATE
re-times it, once the entity's data plane has accepted the rate.

The CRF row is looked at once a reactor cycle (`end_cycle()`): the CRF
input counts those events on the RX path
(`ListenerStreams::crf_media_clock_events()`), and the kit follows the
count only while the CRF clock source is the one in force, which is when
`media_rate()` takes the recovery's rate. Several events inside one cycle
are one restart. The first look after the CRF source came into force only
takes the count, since the change of source has toggled mr already, and a
CONNECT repeated for the stream the input is on is no event at all.

`restart_media_clock()` is public for an entity whose data plane sees a
restart the kit cannot: one that receives the CRF stream itself and is
told of a toggled mr. It is the reactor's; from another thread the call is
`TalkerStreams::toggle_media_clock_restart()` per stream.

### The talker's transmit gate

`TalkerGate` decides, stream by stream, whether the talker sends: an ACMP
connection (not under Milan), the stream started, and an MSRP Listener
Ready registered or withdrawn less than the grace ago (five seconds; none
under Milan). The reactor thread writes it. At each Listener Ready
registered or withdrawn it stores the instant on CLOCK_MONOTONIC_RAW when
the declaration was last known registered, then the flag, with release.
The gate reads no clock: the instant is its caller's, or the one the loop
told it for the reactor cycle (`tell_time()`, below). `admitted(idx, now)`
loads the flag with acquire,
then that stamp; `should_transmit()` is `admitted()`, told the media
wake's RAW instant. The media thread and the reactor therefore read one
predicate and agree on when a grace runs out however the wakes fall: a
Ready registered and withdrawn between two wakes still opens its grace,
and one missed over a long gap without wakes is checked against its
stamp. `grace_ends(idx)` is the instant a withdrawn Listener's grace runs
out. Only `note_listener_ready()` writes the stamp: the Listener's
registration alone decides the gate, and a Talker withdrawal leaves it as
it is.

The kit keeps the admitted set on the reactor thread:
`admitted_talker_streams()` lists, in table order, the talker streams the
gate admits, and `set_on_admission_changed()` installs the hook told the
set each time it changes. It is re-evaluated at each gate input: a
Listener Ready registered or withdrawn (`notify_listener_ready()`, which
the host's MSRP hook calls with the instant of the reactor cycle) and an
ACMP connection count changing. A classic stream's grace can run out with no
event at all, so each evaluation also arms one deadline, on the gate's
clock, at the earliest `grace_ends()` of a stream still admitted whose
Listener was withdrawn (`admission_deadline()`; none under Milan, which
has no grace).
`end_cycle(now_ns)` evaluates the set again once it is reached, at the
gate's clock carried forward to `now_ns` (`raw_at()`), in the same call
that ends the counters' interval: one call per reactor cycle, after the
reactor served it, so there is one thing for an entity to forward.
`poll_timeout_ms()` counts the deadline among the ones it does not sleep
past, and from the deadline until `end_cycle()` runs it answers 0, so an
entity that forwards `poll_timeout_ms()` forwards `end_cycle()`, and an
entity with a loop of its own calls it as the runner does. The hook is not told the set in force when it is
installed; a later install replaces an earlier one. STOP_STREAMING
stops the talker's slot, not the gate: the reservation stands, so the
stream stays in the set.

Neither the gate nor the kit reads a clock. The hooks that feed the gate
(MSRP's Listener Ready, ACMP's connect and disconnect) are not handed the
time of their event, and the reactor's clock is not the gate's. So the
loop that drives the reactor tells the entity the time of each cycle on
both clocks: `entity_reactor_clock(entity)` (`avb_entity_reactor_clock.hpp`)
is the clock to construct the `net::MessageReactor` with. Once per cycle,
when the reactor reads its clock and before any handler runs, it reads
CLOCK_MONOTONIC_RAW as well and calls the entity's
`tell_cycle_time(now_ns, raw_now)`. The kit stamps every gate input of the
cycle with `raw_now`; `admitted_talker_streams()` with no instant answers
for it; and `poll_timeout_ms(max_ms, now_ns)` finds the gate's clock at
`now_ns` by carrying the pair forward on the reactor clock (`raw_at()`).

The local real-time clock is told the same way, once: making
`entity_reactor_clock(entity)` reads it and calls the entity's
`tell_realtime(realtime_ns)`, before the entity starts on the reactor. The
kit uses it for one thing, the per-boot half of the MAAP seed (IEEE
1722-2025 B.3.6.1: the draw is seeded from the MAC address plus the local
real-time clock, so a station draws another sequence of ranges on every
boot). A kit told none seeds the draw from the MAC address alone and a
status line says so.

The speed of each AVB interface's link is told too:
`tell_link_speed_of(entity, i)`, in the same header, reads the speed of
interface `i`'s network interface and calls the entity's
`tell_link_speed(i, mbps)`, and the loop calls it before each Link Up of
that interface it tells the entity. An entity with only
`tell_link_speed(mbps)` is told interface 0's speed. The kit uses each
speed for the AccumulatedLatency the stream outputs on that interface
declare.

### The AccumulatedLatency a stream output declares

IEEE 802.1Q-2022 35.2.2.8.6 has a talker start the AccumulatedLatency of
its Talker attribute at its port's portTcMaxLatency, and each bridge add
its own. The kit declares that sum for every stream output, worked for
the AVB interface the stream is on
(`talker_accumulated_latency_ns(avb_interface)`, arithmetic in
`avb_entity_talker_latency.hpp`). Each AVB interface is a port of its
own, so the two legs of a redundant pair each count their own port's
frames and link speed:

| Share of 35.2.2.8.6 | What the kit takes |
|---|---|
| a) the queue of the class | one interval's frames of all the stream outputs on the interface: each TSpec frame size plus 42 octets of preamble, header, tag, check sequence and gap, at the link's speed |
| b) one frame of lower priority | 1542 octets (a tagged 1522-octet frame, preamble and gap) at the link's speed: 12,336 ns at 1 Gbit/s, 123,360 ns at 100 Mbit/s |
| c) inside the device | `talker_internal_latency_ns`, 125,000 ns by default (one Class A interval): a bound taken, not one measured. An entity that knows its send path sets its own |
| d) the link | 800 ns, the propagation delay past which a copper link is not asCapable (Milan v1.3 4.2.6.1.1) |
| e) waiting for the medium | none: the link is full duplex |

An interface told no link speed takes 100 Mbit/s, the slowest link a
stream runs on, so that it never declares too little. An entity that does
not forward `tell_link_speed()` therefore declares the 100 Mbit/s value
on any link, and one that forwards only `tell_link_speed(mbps)` declares
it on every interface but 0.

GET_STREAM_INFO of a stream output reports the same value as
msrp_accumulated_latency wherever the response goes out in IEEE
1722.1-2021's 84 octets (7.4.16.2: "the value that is being advertised by
the Talker itself"; Milan v1.3 5.4.2.10.2: "the value the talker
announces"), which is under the Milan profile. Under the other profile the
response is IEEE 1722.1-2013's 48 octets and the field keeps what it
carried there, the presentation time offset. The length of the response
decides which, not the profile.

An IEEE 1722.1 stream output whose destination address comes from MAAP
has none while its block is being probed, at a start and after a lost
defence. Its GET_STREAM_INFO then carries a zero stream_dest_mac and
leaves STREAM_DEST_MAC_VALID clear (7.4.16.2). A stream output of either
profile has its registered controllers notified when its GET_STREAM_INFO
answer changes (7.5.2; under Milan, Table 5.20), so a controller learns of
a lost address, and of the new one, without asking. A stream input is told
the same way under either profile: a connection made or lost, or an input
stopped or started, reaches every registered controller, not only the one
that asked for it.
An entity with a `TalkerGate` and no kit forwards the instant to
`TalkerGate::tell_time()`. A loop that tells no time still runs, with one
loss: a Listener Ready noted without an instant is not stamped, so its
withdrawal opens no grace, and the gate says so once in the log. A unit
test tells the pair it wants and steps it.

### The format of a stream input

A stream input starts on the format its model authors and takes any other
its formats list describes, set by SET_STREAM_FORMAT. An AAF entry of that
list with the "up to" bit describes every channel count from one to its
own (IEEE 1722-2025 I.2.4), which is how a model lists the five Base
channel counts Milan v1.3 6.5 asks of an input. The bit is zero in a
current format and in the command, so a command that names such an entry
itself is refused NOT_SUPPORTED, as is a format no entry describes.

| What | How it goes |
|---|---|
| What may change | the channel count of an AAF input. The sample rate is the media clock's, and the sample format, bit depth and samples per AVTPDU stay as the model authors them: a listed format that changes one of those is answered NOT_SUPPORTED |
| When | while the input is not in use (the profile table above). The format in force named again is accepted at any time |
| A stream output | keeps the one format its serializer was made for; any other is NOT_SUPPORTED |
| An AVTPDU that is not of the input's format | discarded and counted UNSUPPORTED_FORMAT (4.4.2.2): its nsr, sample format, bit depth and channels per frame are compared, and its length when the format names the samples per AVTPDU. Its sequence_num and mr are still followed, so the AVTPDU after it is not counted out of sequence for it. Under both profiles |
| An AVTPDU of the input's stream in a subtype the input does not take | the same: counted UNSUPPORTED_FORMAT (IEEE 1722.1-2021 Table 7-157: "a stream data AVTPDU ... that contains an unsupported media type") and its sequence_num and mr followed. That is a CRF AVTPDU on an audio input's stream or audio on a CRF input's, and a subtype no input here takes: MMA_STREAM, CVF, TSCF, SVF, RVF, VSF_STREAM, EF_STREAM. When several inputs have the stream, each one that takes the subtype takes the AVTPDU and the others are handed none of it; when none takes it, each of them refuses and counts it for itself. Under both profiles |
| A frame of a subtype that is of no stream | ignored. A subtype is counted when it is defined, is a continuous format and has a stream_id field; what that leaves out: the control formats (NTSCF among them: it names a stream in the same octets, but its alternative header has sequence_num an octet later and no mr, so it would need its own handling) and the subtypes IEEE 1722-2025 Table 7 reserves, since a subtype that is not defined yet may have no stream_id, or have it in another place. AEF as well, AEF_CONTINUOUS being the one assigned subtype below 0x80 that is no stream format: it wraps a complete encrypted AVTPDU (Clause 13) for a handler at packet ingress, which would decrypt it and hand the inner AVTPDU to the inputs. There is no such handler yet. Nothing of these is counted |
| A frame with sv clear | ignored (IEEE 1722-2025 4.7.4.2, 10.4.2 for CRF): its header carries no stream_id, so it is no AVTPDU of the input's stream whatever octets stand there. Nothing of it is counted, and its sequence_num and mr are not followed. Under both profiles |
| What the input feeds | keeps the width the model authors. A consumer (`set_consume`) is handed every channel a narrower stream does not carry as silence, and the raw audio sink gets frames of the authored channel count, zero in the channels the stream lacks. Which channel of the stream each of those channels comes from is the port's audio mappings (below) |
| Where it is reported | GET_STREAM_FORMAT, the STREAM_INPUT descriptor's current_format and GET_STREAM_INFO all give the format in force; the registered controllers are notified of a change (7.5.2) |
| Across a restart | saved in `stream-formats` (below) and restored at the next start (5.3.8.1). A saved format the model no longer describes is left, with a status line, and the input keeps its authored one |

A format is also checked against the audio mappings held (5.4.2.7): one
that would leave out a channel a mapping names is answered BAD_ARGUMENTS.
A stream port input starts with every cluster channel mapped (below), so
a controller that wants a narrower format first removes the mappings of
the channels the format has no place for.

### The audio mappings of a stream port input

Milan v1.3 5.3.3.7 has a stream port input carry no AUDIO_MAP descriptor:
its mappings are dynamic, set by ADD_AUDIO_MAPPINGS and
REMOVE_AUDIO_MAPPINGS and read by GET_AUDIO_MAP (5.4.2.26 to 5.4.2.28).
The models in `examples/` author their input ports that way. The kit owns
the store of the mappings (`DynamicAudioMaps`), hands it to the AEM
handler, which checks and answers the three commands (further below), and
is the data plane the handler asks before a change is in force.

| What | How it goes |
|---|---|
| The mappings a port starts with | its cluster channels in order, each from the channel of the stream input of the port's index that has its place: stream port input *p*, cluster channel *k*, from stream input *p*, channel *k*, for as many channels as the port and the stream's format in force both have. That is what the static maps of the earlier models said, so an entity no controller has mapped receives as before |
| Which stream may feed a port | the stream input of the port's own index. The kit receives each stream on its own, at its own times, and brings no two together, so a mapping of another stream is answered BAD_ARGUMENTS with nothing changed |
| Within that stream | any channel to any cluster channel of the port; one stream channel may feed several cluster channels; a cluster channel with no mapping is silent |
| When | at any time, while the input is bound and receiving too (5.3.10.1). The receive thread follows a change from the next AVTPDU of the input |
| What follows them | everything the input feeds. Channel *k* of what a consumer (`set_consume`, `set_consume_timed`) and the raw audio sink are handed is the port's cluster channel *k*: taken from the stream channel mapped to it, silent when none is. The consumers are called for the channels in that order, once each for an AVTPDU, as before. With the mappings a port starts with, the audio goes through untouched |
| A stream port output | keeps the AUDIO_MAP descriptors its model authors: its mappings are static, and the three commands answer NOT_SUPPORTED for it (5.4.2.26, 5.4.2.27) |
| A stream format or a rate that would break a mapping | SET_STREAM_FORMAT is BAD_ARGUMENTS (5.4.2.7, above). SET_SAMPLING_RATE is not refused for the mappings where the entity gave the kit a unit rate hook (below): that hook moves every stream to the new rate with its unit, so each mapping is still of a stream at its unit's rate afterwards |
| Across a restart | saved in `audio-mappings` at each change and in force again at the next start (5.3.10.1). The file names every port that has dynamic mappings, a port left with none too, so that it starts with none. Saved mappings that no longer hold, because the format saved with them has fewer channels or the model changed, give way to the ones the port starts with, with a status line |
| An entity with its own data plane | `set_on_audio_mappings_changed` before `start()`: the hook is asked in place of the kit's receive path, with all of a port's mappings as they would be, and its answer is the command's. It may take mappings the kit's own path refuses. The mappings are saved and restored the same way; the restored ones are put in force without the hook, and the entity reads them with `audio_mappings()` at its start |

An entity that gives `components().aem_handler` a store of its own
(`set_dynamic_audio_maps`) in place of the kit's has all of it to itself:
the kit seeds no mapping into it and saves none. Such an entity installs
its own hook on the handler as well; with the kit's left in place, the
kit's listener still follows each change.

An earlier version of the models gave each stream port input one static
map. A node that still runs such a model answers the three commands
NOT_SUPPORTED for its input ports and receives by that map, as before.

### Clock sources

A clock domain lists the CLOCK_SOURCE descriptors a controller may choose
between, and the entity runs its media clock from the one in force. The
kit reads what each source of the model is (`clock_source_kind()`,
`avb_entity_clock_sources.hpp`):

| Kind | The descriptor | SET_CLOCK_SOURCE to it |
|---|---|---|
| `Internal` | INTERNAL | accepted |
| `InputStream` | INPUT_STREAM: a stream input, the CRF Media Clock Input among them, or an AM824 input | accepted |
| `Gptp` | EXTERNAL located at a TIMING descriptor (Milan v1.3 7.5.2) | accepted |
| `External` | any other source | NOT_SUPPORTED, unless the entity named it with `run_clock_source(symbol)` |

A source of the `External` kind is one only the entity can know how to
follow: the system time, a word clock input. The model lists it, and the
entity's code says which of them it runs by the source's symbol, before
`start()` (the menu and selection pattern of the controls: a symbol the
blob lacks binds nothing). One nobody named is refused NOT_SUPPORTED,
"the target of the command is not supported", and the source in force
stays, as the response says. A source that is not of the domain's list
is BAD_ARGUMENTS, from the descriptor storage handler, before the kit is
asked.

`active_clock_source_kind()` tells the entity what its media clock is to
follow now; it may be read on the media thread. `media_rate()` follows two
sources by itself, each recovered from a stream input's timestamps: the
CRF input the CRF clock source locates (below), and the AM824 input of the
model's first INPUT_STREAM clock source at an AM824 input
(`am824_clock_source()`, "Frequency and phase from an AM824 stream"). Under
any other source it gives the entity's own rate. While one of the two is in
force the clock domain is locked while that input is locked on its
stream.

A CRF stream input hands each timestamp to its consumer with the mr
bit of the AVTPDU that carried it, so a consumer sees the talker's media
clock restart as a toggle of mr (IEEE 1722-2016 Clause 10.4.3), and with a
source generation. That is never 0 and new for the input's first AVTPDU,
when the input is given a stream (another one, or its own again after
losing it) and on a change of the AVTPDUs' stream_id, and the listener
never hands one out twice, so a consumer kept across `close_rx()` and
`open_stream()` sees a new one too. A CONNECT repeated for the stream the
input is on steps nothing: it is the same talker and the same media
clock. mr alone does not show that another talker's timestamps follow, or
the same talker's after the input lost its stream. `set_crf()` also accepts a consumer of the four
arguments before the source generation. `CrfClockRecovery`'s consumer
starts its estimate again on a toggle of mr or a new source, and
`restart()` publishes the unlocked estimate at once.

#### Frequency and phase from the CRF stream

Milan v1.3 7.6.1 has a Media Clock Reference serve other devices "so they
can synchronize frequency and phase of their internal Media Clock to this
source". `media_rate()` gives the media tick both while the CRF clock
source is in force.

The frequency is in the CRF timestamps and nowhere else. Each is the gPTP
time of one event of the remote media clock, and two of them are a whole
number of events apart. `CrfClockRecovery` counts those events as the
timestamps come (a clock is parts per million off its nominal rate, never
half an event in the tens of milliseconds between two timestamps) and
tracks the gPTP time the timestamps span against the nominal time of the
events counted. The time a PDU is received at is not used for the rate: a
talker sends its PDUs at the pace of its own clock, so a timestamp and its
receive time move together whatever that pace is. Two timestamps more than
50 ms apart leave the count open. When as much time went by between
receiving them, the stream stopped and came back, and the estimate starts
afresh. Any other timestamp that far from the last one, ahead or back, is
taken for a stray and treated as if it had not come: the estimate, its
lock and its count stay as they were. Three AVTPDUs in a row that go on
from each other there are a step of the talker's gPTP time, and the
estimate starts afresh with the third. The
nominal rate is the entity's sampling rate (`set_event_rate()`, which a
change of the sampling rate calls).

The phase is the distance from the generator's next timestamp to the
nearest event of the remote clock, taken from the last CRF timestamp and
the recovered period (`crf_phase_error_ns()`). `CrfPhaseFollower` trims the
recovered rate by a proportional and an integral term of that distance (a
2 rad/s loop, critically damped) and by no more than 10 ppm, so a clock
that begins half a period away closes in about a second and a listener of
the entity's own streams sees an ordinary rate change. The generator's
timestamps, presentation offset included, are what is aligned: a listener
on the same CRF stream presents each sample at one of its own clock's
events. While the estimate is not locked, or the last CRF timestamp is
older than 100 ms, nothing is trimmed and the clock runs on the rate
alone. `crf_phase_error_ns()` of the kit gives the last distance compared.

`start()` binds `crf_recovery()` to one CRF input: the one the CRF clock
source locates, or the first CRF input when the entity names no CRF clock
source. A CRF clock source that locates no CRF input binds it to none,
since `media_rate()` follows that source alone. It leaves alone an input
the host bound a consumer to before `start()` (below), and the other CRF
inputs are the host's.

The source chosen is saved in `clock-sources` (below) at each accepted
SET_CLOCK_SOURCE and put back in force at the next start (Milan v1.3
5.3.11.1). A saved source the model no longer lists, or one the entity
cannot run any more, is left with a status line, and the domain keeps
its authored source.

#### Frequency and phase from an AM824 stream

A model may list an INPUT_STREAM clock source located at an AM824 stream
input, as `dual.json` and `am824-aaf-bridge.json` do, or several, as
`am824-to-aaf-48k.json` does. The kit finds them (`is_am824_clock_source()`,
the first `am824_clock_source()`, fixed at construction) and, at `start()`,
binds each one's input's timestamps to a recovery of its own
(`stream_recovery(source)`, the first's `stream_recovery()`), unless the host
bound a consumer there first (next section). While such a source is in force `media_rate()` gives the rate
recovered from the stream, held on its samples' phase by a
`CrfPhaseFollower`, as it does for a CRF input.

An AM824 timestamp is the gPTP time of one sample, the SYT sample of IEEE
1722-2016 Equation (7), and the input keeps an unwrapped count of data
blocks, so the samples between two timestamps are known exactly.
`ListenerStreams::set_clock_timestamps()` hands each valid timestamp (one
that moved the input's anchor) to its consumer with the index of the sample
it is of, the receive time, the mr bit and the source generation that CRF
inputs get too. `CrfClockRecovery::on_counted_timestamp()` takes the events
between two timestamps as the difference of their sample indices (32 bits,
wrapping) instead of rounding the time between them:

- a count that disagrees with that time by more than a thousandth, or by
  two events, is a stray the same way, and three in a row that agree with
  each other mean the talker began its count again: the estimate starts
  afresh;
- the filter is fed one step every 2 ms or more, a CRF stream's pace. An
  AM824 timestamp comes every 167 us at 96 kHz, where a microsecond of
  jitter would read as 12000 ppm; the samples in between are still counted;
- `make_counted_clock_consumer()` restarts the estimate on a toggled mr and
  on a new source, as `make_clock_consumer()` does for CRF.

A change of the sampling rate is counted in the new events. The CRF path is
unchanged by any of this.

#### A host's own consumer: set_clock_timestamps()

A host that follows a CRF or AM824 input itself registers its consumer
before `start()`, and the kit then leaves that input alone:

| Call | Input | What the kit does then |
|---|---|---|
| `ListenerStreams::set_clock_timestamps(index, fn)` | a CRF or AM824 input | `start()` binds no recovery to it |
| `ListenerStreams::set_crf(index, fn)` | a CRF input | `start()` does not bind `crf_recovery()` to it |
| `ListenerStreams::set_media_timestamps(index, fn)` | an AM824 input | `start()` does not bind `stream_recovery()` to it, and does no counted update on the RX thread for it |

`set_clock_timestamps()` serves both kinds of input and hands its consumer
one `StreamClockTimestamp` (`avb_entity_stream_spec.hpp`), whose times are
gPTP time points. The other two pass the same values as loose integers. An
input has one consumer: the last one set, in any of the three forms.

All may be called before the input exists, which it does not until
`start()` opens it. The consumer is kept for that index and
`open_stream()` binds it when it opens an input of the right kind there: a
media timestamp consumer only to an AM824 input, and it stays inert for an
input of any other kind. `close_rx()` keeps it for the next
`open_stream()`. For an open input of another kind, or when the list of
kept consumers is full, `set_clock_timestamps()` returns an error and
registers nothing. `set_media_timestamps()` returns false, and registers
nothing, for an open input at that index that is not AM824, or when the
list of kept consumers is full.

A host that claims the AM824 input this way and reads `media_rate()` gets
the nominal rate under that input's clock source: the kit's recovery hears
nothing. Such a host follows the input with its own clock:

```cpp
// Before kit.start(): follow AM824 input 0 with a recovery of our own,
// counting the stream's samples at the entity's rate. The recovery must
// outlive the listener.
CrfClockRecovery my_recovery{CrfClockRecovery::Config{.event_rate_hz = 96'000}};
Status const kept = kit.listener()->set_clock_timestamps(
    0, my_recovery.make_counted_clock_consumer());
```

### The AM824 <-> AAF bridge

`AvbEntityAm824AafBridge` (`avb_entity_am824_aaf_bridge.hpp`, the tool
`statusbar-avb-am824-aaf-bridge`) is an entity for a node between AM824
devices and Milan devices. Each AM824 input's eight channels go out on an
AAF output; each AAF input's channels (1, 2, 4, 6 or 8) go out on an AM824
output, the channels the AAF input does not carry silent; and the CRF
output carries the entity's media clock.

The model says which routes there are (`routes()`): the AM824 inputs and the
AAF outputs are taken in the order of their stream indices, the first to the
first, and so are the AAF inputs and the AM824 outputs. `create()` takes a
model with as many outputs of the one format as inputs of the other, one to
`MAX_ROUTES` (4) routes in all, at most one CRF input, every audio stream at
one rate and eight channels on each output, and refuses any other. Two
models ship:

| Model | Routes | Rate |
|---|---|---|
| `examples/am824-aaf-bridge.json` (`dual.json`'s layout) | AM824 to AAF and AAF to AM824 | 96 kHz |
| `examples/am824-to-aaf-48k.json` | AM824 Input 1 to AAF Output 1, AM824 Input 2 to AAF Output 2 | 48 kHz |

The model's clock domain has these sources, picked with SET_CLOCK_SOURCE and
saved by the kit:

- the local clock: the entity is the media clock master. The default of the
  96 kHz model;
- an AM824 input (`is_am824_clock_source()`): the media clock follows that
  talker's. AM824 Input 1 is the default of the 48 kHz model, which is there
  to send on what an AM824 device plays;
- the CRF input (`crf_clock_source_index()`): the media clock follows that
  CRF stream.

The CRF output follows whichever is in force, so devices locked to it
follow the entity's source in turn.

Each route is a `BridgeLane` (`avb_entity_bridge_lane.hpp`):

1. The listener hands each received packet one channel at a time
   (`set_consume_timed()`). The lane gathers the channels of a packet into
   one interleaved block of eight lanes, the ones the packet does not carry
   left silent, and queues it at its presentation time on a lock-free
   single-producer, single-consumer pipe (64 blocks, 8 ms of packets).
2. The media thread takes the blocks that are due into a FIFO of frames
   (1024 frames) and hands its talker exactly the frames of each tick
   (`pull()`).

The output's timestamps come from the entity's media clock, so the two
sides meet only in the FIFO. An input on the entity's clock leaves less
than a packet there. A talker on another clock fills or drains it, and the
lane counts that rather than resample:

| Counter | What it counts |
|---|---|
| `underruns()`, `underrun_frames()` | ticks that found fewer frames than they needed once the stream had begun to play out and while it still arrives, and the silent frames they were filled with |
| `overruns()`, `overrun_frames()` | ticks after which more than `max_fill_frames` waited (the bridge sets two packets at the model's rate), and the oldest frames dropped down to it |
| `blocks_dropped()` | blocks the pipe had no room for |
| `late_blocks()`, `latest_block()` | blocks that came after a tick they were due by, and how late the latest of the last run of them was |
| `fill_frames()` | frames waiting after the last tick |

A slip with late blocks had packets that came, or were read, after their
presentation time. The RX timer has a line of its own in the telemetry: when
its counts and `latest` did not change at the slip, the packets came late; when
they did, the packets were read late. A slip with no late block had a packet
missing, or a talker on another clock.

Nothing is counted while no stream arrives (its last block more than 10 ms
behind the media clock), nor before its first frames are due: the output
is silence then. So the counters stay at zero when the bridge follows the
talker it bridges, through the AM824 input's or a shared CRF clock source,
and climb with the talker's frequency offset from the local clock when the
local clock is in force.
Two AM824 talkers must share one clock: the bridge follows one of them, and
the other's lane slips by the difference.

`process_audio()` runs on the media thread: for each packet of the wake it
advances the media clock at `media_rate()`, pulls each lane's frames and
sends each output from its route's input and the CRF output from the clock.
`last_media_rate()` and the lanes' counters (`lane()`) show what it did; the
tool's telemetry prints them as `[lanes]` lines. The stream inputs are drained by a SCHED_FIFO RX timer
(`stream_rx.rt_timer`, on by default): drained by the reactor, a packet was
sometimes read after its presentation time and left its lane short.

The package ships the bridge's model as `entity_am824_aaf_bridge.bin`, a
Mac-compatible variant as `entity_am824_aaf_bridge_mac.bin`
(`examples/README.md`), and its configuration as
`/etc/statusbar-avb/am824-aaf-bridge.toml`; `statusbar-avb-entity set
am824-aaf-bridge` runs it as the node's entity ([`TOOLS.md`](TOOLS.md)). The
48 kHz model is `entity_am824_to_aaf_48k.bin`, its configuration
`am824-to-aaf-48k.toml` and its kind `am824-to-aaf-48k`.

### Streams carried beside the stream port

Something beside the stream port, a NIC that sends or receives a stream
itself, may carry a stream's frames while the kit's port carries none of
them. The kit keeps the stream's control state (SRP, ACMP, the gate,
sequence, mr, tu and the counters); such a data plane follows it through
the seams below, each of which does nothing until used.

**Frame templates.** Every frame of one talker stream carries the same
bytes but for sequence_num, avtp_timestamp, mr and tu.
`TalkerStreams::frame_template()` gives the headers the talker sends for a
STREAM_OUTPUT now (its destination, the VID and PCP in force, its stream ID
and format) from a given source address, as a `StreamFrameTemplate`: 42
octets for AAF, with sequence_num at 20, avtp_timestamp at 30, mr in octet
19 and tu in octet 21; 38 for CRF, mr and tu both in octet 19, its
timestamps its payload (IEEE 1722-2016 Clauses 4.4.3, 7.2, 10.4).
`write()` copies it and stores the four. `aaf_frame_template()` and
`crf_frame_template()` build one from a serializer's context with the
header code `transmit_aaf()` and `transmit_crf()` use, and the tag is
`stream_frame_header()`'s, so a written template is the frame the talker
sends. AM824 has none.

**Gate.** `AvbEntityKit::set_on_talker_gate_changed()` tells, on the
reactor thread, each change of whether a talker stream streams, as the
media thread's `transmit_if_due()` finds it and STREAM_START and
STREAM_STOP count it: its slot open (from `start()` to `stop()`), MAAP
ready (`MaapAddressAcquirer::set_on_ready_changed()`), admitted, and not
stopped by STOP_STREAMING, which stops the slot and leaves the admitted set
as it is. The kit evaluates it at each evaluation of admission (a gate
input or the admission deadline), at STOP_STREAMING and START_STREAMING,
at each change of MAAP readiness, at the end of `start()`, which so tells
each stream that opens, and in `stop()`, which tells each that closes.
`talker_gate_open()` answers the state in force. The data plane sends a
stream while its gate is open.

**Sequence, mr and tu.** The media thread calls
`TalkerStreams::notify_offload_sent(slot, gate_open, sent)` for
such a stream where it would call `transmit_if_due()`, with the gate it
would pass and what the data plane sent since: the AVTPDUs, those with tu set
(counted at most all of them), and the next sequence_num. They are counted
in `tx_counters()` as the kit's own, so GET_COUNTERS goes on; the stream
starts and stops as `transmit_if_due()` would count it; the serializer's
sequence moves to the one given, and the AAF reframer and the CRF schedule
are left empty, so a stream handed back to the kit goes on from there. It
answers the header the next AVTPDUs carry: the sequence, mr with a
pending `toggle_media_clock_restart()` or media clock re-anchor applied as
`next_mr()` applies it for the kit's next AVTPDU, and tu as
`wake_timestamp_uncertain()` has it at the media wake last told, as the
kit's own AVTPDUs have theirs. The data plane is told the wake as the
port's sender is: through `AvbEntityKit::talker_should_transmit()`, or
`tell_wake_time()` if it does not ask the gate; the talker reads no
clock for it. On a tick the stream does not stream,
mr stays as it stands: the kit's own path asks `next_mr()` only for an
AVTPDU it sends, so restarts owed while nothing goes toggle mr once, when
the stream starts. `offload_header()` answers the header without a
report, as a stream starts. The mr hold runs down by the AVTPDUs reported:
with `OffloadSent::last_mr`, the mr of the last AVTPDU sent, only by those
known to carry the new mr (none before the wire shows it, the last one of
the report where it first does, all after), so it may last longer than
`MR_HOLD_PDUS`, never less (IEEE 1722-2016 Clause 4.4.4.3), and the toggle
is counted when the wire carries it; without it every AVTPDU reported
counts with the mr last answered. A report holds at most one toggle: mr
changes only at a header.

**One writer.** The media thread owns each stream's mr, its hold and its
`TalkerTxCounters`. Both calls are made on it, in `transmit_if_due()`'s
place, so a stream has one writer whichever path sends it: the media
thread calls one of the two for a stream each tick, never both.

**Frames.** `TalkerStreams::set_on_frames_changed()` tells each change of
an open stream's template, on the thread that makes it, the kit's
reactor: a VID or PCP `set_vlan()` moves (a Domain adopted from the wire,
Milan v1.3 4.2.7.2.1; every open stream), a destination
`set_destination()` moves (a MAAP block, `MaapAddressAcquirer::
publish_block()`). Not at `open_stream()`: the data plane reads the
template when the gate opens, and again at each change.

A listener stream may likewise be received beside the port, which then
receives none of it; the kit keeps the input's connection or binding, its
MSRP Listener declaration, the group joined, and its counters.

**What an input receives.** `ListenerStreams::set_on_input_changed()`
tells, on the reactor thread, an input's `InputState`: the stream ID
whose frames it receives (zero for none), whether it is stopped (Milan v1.3
5.3.8.7) and the format in force (5.3.8.1). It is told at `open_stream()`,
so the state in force at open, the stopped state kept by index included;
at each change of the stream (a classic input's connect and disconnect, a
Milan sink's settle and loss), of the stopped state and of the format;
and with stream ID 0 for each input `close_rx()` releases. An index with
no slot is told nothing; `input_state()` answers the state now. It holds
`INPUT_CHANGED_CONSUMERS` consumers, each in its own place (0 by
default), so a data plane and the entity's owner can both follow the
inputs; each is told in place order. The data
plane receives the stream's frames as `frame_is_for_listener()` would,
discards those of a stopped input, and discards an AAF AVTPDU not of the
format in force itself, as the kit's own path does (4.4.2.2).

**Counters.** `ListenerStreams::notify_offload_received()` adds a
`StreamInputCounts`, the per-AVTPDU counts `tally_stream_input_packet()`
keeps and the media lock as the data plane checks it, to the input's
counters (`add_stream_input_counts()`), so GET_COUNTERS and the
observation interval go on, and the AVTPDUs accepted and refused and the
sample frames to its telemetry. A lock gained counts MEDIA_LOCKED, a lock
lost MEDIA_UNLOCKED and STREAM_INTERRUPTED, as at a packet. A stopped
input is not synchronized: its lock is dropped with no interruption
(Milan v1.3 5.3.8.7). An input with no stream leaves its lock to the
reactor, which drops it as it releases the stream, as an interruption
when the talker went (5.3.8.10, Table 5.6), so a report made from the
input hook as the stream goes changes nothing of that. Neither gains a
lock, and nothing of theirs reaches the telemetry. A report with AVTPDUs or a lock clears a pending
restart (a disconnect, a silent interval), as the RX thread's next AVTPDU
does, and gains no lock in that report. One thread reports a stream, in
the RX thread's place: the port receives none of it. It never reports
across `open_stream()` or `close_rx()`, which change the slots it walks. The interval reads
the counts as it reads the kit's own, so an interval with no AVTPDU
reported is silence: report each input at least twice an observation
interval (`COUNTERS_INTERVAL_NS`). The presentation margin statistics stay
the kit's own path's.

### Saved state

What an entity must find again after a restart is kept in files, in one
place per entity. A machine has one state directory (`state.dir`); each
entity keeps its own inside it in a directory named by its entity ID,
sixteen lowercase hex digits with no separators, so that entities of
different programs on one machine never share a file
(`avb_entity_state_dir.hpp`):

```
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/audio-mappings
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/clock-sources
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/control-values
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/entity-name
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/listener-bindings
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/maap-range
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/max-transit-times
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/milan-settings
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/model
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/sampling-rates
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/stream-formats
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/talker-advertises
/var/lib/statusbar-avb/2ccf67fffe0a0b0c/user-names
```

| File | Written | By default |
|---|---|---|
| `audio-mappings` | the audio mappings of each stream port that has dynamic ones (Milan v1.3 5.3.10.1, 5.3.9.1): a line for the port, then one for each of its mappings | under either profile, from the first time a controller changes a mapping; until then the ports have the mappings they start with and there is no such file |
| `clock-sources` | the clock source of each clock domain (Milan v1.3 5.3.11.1), one line per domain | under either profile, from the first time a controller changes a clock source |
| `control-values` | the current values of the CONTROLs the entity keeps across a restart, as hex: one line per control a controller has set (below) | under either profile, by an entity that keeps a control (`keep_control_value`), from the first SET_CONTROL of one; written at most once a second |
| `entity-name` | the entity name a controller set with SET_NAME (Milan v1.3 5.3.13), as hex | under either profile, from the first time a controller names the entity; until then the entity has its configured name and no such file |
| `listener-bindings` | the stream inputs' bindings: under Milan their binding parameters (Milan v1.3 5.3.8.3), under IEEE 1722.1 the connections the listener makes again after a restart (the Fast Connect mode of IEEE 1722.1-2013) | under either profile, from the first connect or bind; a goal for a stream input the model lacks is left out when it is read, since every kind of node on one interface has the same entity ID |
| `maap-range` | the MAAP block the entity defended, probed first at the next start | wherever the addresses come from MAAP: under either profile, unless `stream.address_mode = "static"` |
| `maap-range.1` | the same for the stream outputs on AVB_INTERFACE 1, which acquire their own block on their own network | an entity on two AVB interfaces with stream outputs on the second |
| `max-transit-times` | the presentation time offset a controller set for a stream output with SET_MAX_TRANSIT_TIME (Milan v1.3 5.3.7.6), one line per such output | under either profile, from the first time a controller sets one; an output nobody set has the configured offset and no line |
| `milan-settings` | what the Milan vendor unique commands set: the system unique id and its name (SET_SYSTEM_UNIQUE_ID, Milan v1.3 5.4.4.2), and each clock domain's user media clock reference priority and media clock domain name (SET_MEDIA_CLOCK_REFERENCE_INFO, 5.4.4.4), names as hex: one line for the system, one per clock domain | by a Milan device, from the first time a controller sets one of them; a clock domain at its defaults has no line, and a change of configuration, which puts the clock domains back at their defaults, takes their lines away |
| `sampling-rates` | the sampling rate a controller set for AUDIO_UNIT 0 with SET_SAMPLING_RATE (Milan v1.3 5.3.5.1) | under either profile, by an entity that gives the kit a unit rate hook, from the first rate change its data plane takes; an entity with one rate has no such file |
| `stream-formats` | the current format of each stream input (Milan v1.3 5.3.8.1), one line per input | under either profile, from the first time a controller changes a format; an entity nobody has set a format on has no such file |
| `talker-advertises` | the Talker Advertise of each stream output as it was last handed to MSRP, without its latency, one line per output (below) | under either profile, about a second after the stream addresses are final |
| `user-names` | the group name and the object names a controller set with SET_NAME (Milan v1.3 5.3.13), as hex: one line for the group name, one per renamed object | under either profile, from the first time a controller sets one of them; a name set back to empty is the model's again and loses its line |

### Saved state and the entity's model

Every kind of node on one interface has the same entity ID, so one
directory serves whichever of them runs. Most of what is saved names
descriptors by index, and means nothing on another model: a name, a
clock source index or a binding would land on whatever descriptor has
that index there. The file `model` says whose the files are: the entity
model ID they were saved for, sixteen hex digits. At each start, before
any saved state is read, the kit holds the directory to its own model
(`settle_entity_state_for_model()`):

| The directory | What the kit does |
|---|---|
| has no `model` file (it was written before there was one, or is new) | keeps the files and writes `model` |
| names this entity's model | nothing |
| names an ID this same model went by in an earlier release | keeps the files, writes `model` with the ID of now, and says so in one status line |
| names another model | moves that model's files to `model-<its ID>/` inside the directory, takes back the files this model left in `model-<this ID>/` on an earlier run, writes `model`, and says so in one status line. A model that left none takes a copy of each file set aside that still fits it (below), and when it takes any a second status line says how many |

The files of one model are `audio-mappings`, `clock-sources`,
`control-values`, `listener-bindings`, `max-transit-times`,
`milan-settings`, `sampling-rates`, `stream-formats` and `user-names`. The others are the
entity's whatever its model and stay where they are: `entity-name`, the
`maap-range` files, and `talker-advertises`, which records what the
bridges last had registered for the entity's stream IDs.

An entity that gives no `[entity] model_id` has the one derived from its
model, which changes when the model does. The ENTITY descriptor's
firmware_version is not part of it: a packaged model carries its
package's version there, and a release that leaves a model alone leaves
its ID alone. Releases 4.0.0 to 4.1.3 did hash it, so each of them gave
every model another ID; the kit knows the IDs those releases gave its
model (`earlier_derived_entity_model_ids()`), and files saved under one
of them, in the directory or set aside in `model-<that ID>/`, are this
model's.

A build that edits a model gives it another ID, and most of what was
saved still names the same descriptors. The file `descriptors` in the
directory records the model the files were saved for: one line for each
descriptor but the ENTITY, with a hash of its octets, the ATDECC version
and the profile (`avb_entity_state_carry.hpp`). When the model changes
and the new one has no files of its own, the kit copies over what still
fits:

| Kind | Carried over when |
|---|---|
| `listener-bindings` | every STREAM_INPUT the old model had is unchanged |
| `stream-formats` | every STREAM_INPUT and STREAM_OUTPUT is |
| `max-transit-times` | every STREAM_OUTPUT is |
| `clock-sources` | every CLOCK_DOMAIN and CLOCK_SOURCE is |
| `milan-settings` | every CLOCK_DOMAIN is |
| `sampling-rates` | every AUDIO_UNIT is |
| `control-values` | every CONTROL is |
| `audio-mappings` | every STREAM_PORT_INPUT, STREAM_PORT_OUTPUT, AUDIO_CLUSTER, AUDIO_MAP, STREAM_INPUT and STREAM_OUTPUT is |
| `user-names` | name by name: the group name always, an object's name when that object is unchanged |

The new model may have more descriptors of a type than the old one had;
one that the old model had and the new one lacks, or has otherwise,
stops the kind. The copies are made after `model` is written, so a start
cut short carries less and loses nothing, and the files in
`model-<the old ID>/` stay whole: going back to the old build finds them
as they were. The rule holds between any two models, an edit of one or
another kind of node: what is carried names descriptors that read the
same in both.

Nothing is carried over from files with no `descriptors` record. A
directory written by 4.1.3 or earlier has none until this build first
starts as the same model, which writes it; until then what a changed
model leaves in `model-<the old ID>/` can be copied back by hand where
it still fits. An entity with a configured model ID keeps its state
through an edit of its model, as before.

### Read-only controls and the host's readings

A CONTROL whose control_value_type has the r bit set "may not be changed by
an ATDECC Controller" (IEEE 1722.1-2021 7.3.5.1.1). A SET_CONTROL of one is
answered NOT_SUPPORTED, the status Table 7-126 gives for "trying to set the
value of a read only control", with the value in force in the response and no
notification.

Its value comes from the entity. `AvbEntityKit::publish_control_value(symbol,
value)` makes a value the entity measured the control's current value:

| What | How it goes |
|---|---|
| Which control | the read-only CONTROL the symbol names. A symbol the model lacks, or a control a controller may set, takes nothing |
| The value | as a GET_CONTROL carries it. Checked for its size, and not against minimum and maximum: for a sensor a reading beyond them is the sign of a problem a controller looks for (7.3.5.13) |
| Who is told | every registered controller, when the value differs from the one before: an unsolicited GET_CONTROL response, since 7.5.2 has it that "If the object, such as a CONTROL, is read only then the GET version of the response is sent" |
| A locked entity | goes on measuring and telling. A reading is no change of the entity's state by its user (Milan v1.3 5.3.4.1) |
| Across a restart | nothing is kept: a reading is measured again |

The kit itself shows two readings of the host, for a model that has a control
for them (`avb_entity_host_sensors.hpp`). Each is one control of an array
value type (7.3.6.2.3), an item for each sensor or CPU:

| Symbol | Control | Read from | Options |
|---|---|---|---|
| `temperature_k` | TEMPERATURE (7.3.5.13), ARRAY_INT16 in kelvin scaled by the units' power of ten (tenths, in the tones model), an item for each sensor named | the `temp1_input` file, in thousandths of a degree Celsius, of the hardware monitor whose `name` file holds the sensor's name | `sensors.hwmon`, default `/sys/class/hwmon`; `sensors.temperatures`, the names in the items' order, default `cpu_thermal,rp1_adc` |
| `cpu_usage_percent` | the vendor type `jdks::CONTROL_CPU_USAGE`, ARRAY_INT16 in percent scaled the same way, item n for `cpu<n>`, up to 16 | the `cpu<n>` lines of the kernel's per-CPU time counters | `sensors.cpu_times`, default `/proc/stat` |

They are read in `end_cycle()`, on the reactor thread, each
`sensors.period_ms` (1000 by default) of the time the kit is told: no timer
and no clock of its own. A usage figure is the share of the time between two
readings that the CPU was not idle, so the first reading shows none. An
item is a whole number in the scale the control's units give (7.3.3: a power
of ten of -1 makes it tenths), the nearest to what was read, which keeps a
sensor's noise from being told as news. A reading in which any item changed
is told once, with all of them.

The model says how many items a control has and the configuration which
sensors there are; the kit fills the items both have. A monitor that is not
there, or holds no reading, leaves its item as it was, and so does a CPU the
host lacks and an item no sensor is named for. No number stands for "not
known": while any item of the latest reading was not read, the kit has the
control's descriptor served with the u bit of its value type set (7.3.6.1),
and clear once every item was read
(`DescriptorStorageHandler::set_control_values_unknown()`). That is run-time
state, not the model, and nothing notifies a controller of it. A control
under one of the symbols that is not an ARRAY_INT16 is left as the model has
it. A model with neither control has nothing read.

### Control values across a restart

A CONTROL's current value is the entity's state, and neither IEEE
1722.1-2021 nor Milan v1.3 says whether it outlasts a power cycle. The
entity chooses, control by control: `AvbEntityKit::keep_control_value(symbol)`
names one whose value is kept. The audio entity keeps each tone control it
took (frequency, gain and mute); nothing keeps IDENTIFY, whose value is of
the moment.

A kept control's value is saved in `control-values` when a SET_CONTROL of it
is answered SUCCESS:

```
statusbar-control-values v1
control 1 43dc0000
control 3 ff
```

Each line is a CONTROL descriptor index and its values as SET_CONTROL
carries them. A control nobody has set has no line and keeps its model's
value.

A control under a moving slider is set many times a second, so the saves
are paced (`SavePacer`): the file is written at the end of the reactor
cycle in which a value was set when nothing was written within the second
before, and otherwise when that second is over. The first value of a run
is on disk at once, the last one always within a second, and the file is
written no more than once a second however fast the values come. A value
that still waits when the entity stops is saved by the stop. A stop that is
not orderly, such as a power cut, can lose the last second.

At the next start each saved value is put back as a SET_CONTROL of it
would be (`DescriptorStorageHandler::restore_control_values()`): checked
against the range and step the model's control has, and handed to the
control's handler, so the entity's data plane begins at it. One the model
no longer takes, or for a control the entity no longer keeps, is left out
with a status line, and that control has its model's value. No controller
is told: none is registered at a start.

### The sampling rate across a restart

Milan v1.3 5.3.5.1 has the current sampling rate "saved in a non-volatile
memory and restored after a power cycle". A rate changes only through the
entity's `set_on_unit_rate_changed` hook (below), so the kit saves the rate
each time that hook takes one, in `sampling-rates`.

At the next start the kit puts the saved rate back as a SET_SAMPLING_RATE
of it would: the storage handler checks it against the rates the model
lists (`DescriptorStorageHandler::restore_sampling_rate()`), the unit rate
hook is asked to run the data plane at it, and the streams' formats are
re-timed. No controller is registered yet, so none is told. This happens during `start()`, once the
kit's streams are open and before the saved input formats go back, since a
saved input format is one of the saved rate. An entity that installs the
hook therefore has to take a call to it during `start()`. A rate the hook
refuses, one the model no longer lists, or a saved rate found by an entity
with no hook is left: the unit runs at its model's rate, and a status line
says so.

### The names a controller sets

Milan v1.3 5.3.13 lists the names a device keeps for its user: the
entity_name and group_name of the ENTITY descriptor, and the object_name
of each CONFIGURATION, AUDIO_UNIT, STREAM_INPUT, STREAM_OUTPUT,
AVB_INTERFACE, CLOCK_SOURCE, AUDIO_CLUSTER, CLOCK_DOMAIN, "IDENTIFY"
CONTROL, TIMING, PTP_INSTANCE and PTP_PORT descriptor. All of them "shall
be modifiable by the user" and saved.

The kit turns the list on in the descriptor storage handler at each start
(`DescriptorStorageHandler::manage_user_names()`), under either profile.
From then on SET_NAME and GET_NAME answer for each of those names that the
model has, READ_DESCRIPTOR shows the name in force, and a SET_NAME with an
empty name puts the model's own name back. The object names of every
CONTROL are covered, the identify control's among them. Each accepted
change is saved: the entity name in `entity-name`, the others in
`user-names`, and both are in force again at the next start. A saved name
of an object the model no longer has is dropped, and a status line counts
them. A file that cannot be read is said so in the log and leaves the
model's names.

An entity that serves names through its own handler keeps doing so: the
kit only asks the handler it was given.

### A stream output held back after a restart

IEEE 802.1Q-2022 35.2.2.8: "MSRP does not support changes in any of the
FirstValue fields for an existing StreamID", and a Talker that brings a
stream up again with another FirstValue under the same StreamID must
leave "at least two LeaveAllTime ... time periods between when the
Talker removes the existing Stream registration and declares the new
Stream", or "the FDB may allow the new Stream data to start flowing while
the old Stream bandwidth constraints are still configured".

Within one run the MSRP participant keeps that wait itself. Across a
restart only the state directory can say that a stream's destination
address, VLAN, TSpec or priority is no longer what the bridges last had
registered (`avb_entity_talker_advertises.hpp`):

| When | What the kit does |
|---|---|
| At each start | reads `talker-advertises` and tells the MSRP handler what each stream output declared in the last run (`MsrpHandler::talker_hold_after_restart()`) |
| A stream handed to MSRP with the parameters of the last run | declared as ever; nothing waits |
| A stream handed to MSRP with other parameters | its Talker Advertise is held back two LeaveAll periods from the start and goes out with the first PDU after them, 30 to 45 s after the start. A status line says so at both ends |
| While a stream is held back | its gate is shut (`TalkerGate::note_advertise_held()`), with `gate_talker_on_listener` off too, so `talker_should_transmit()` and the gate hook say so and no frame of the stream is sent |
| About once a second | writes the file again when a stream's parameters changed, but keeps a stream's old line while a wait is running for it: a restart inside the wait holds the stream back again |

A changed AccumulatedLatency holds nothing back: it is the one field a
Talker may change in place (35.2.2.8.6), and the file does not keep it.
A file that cannot be read holds nothing back and is replaced; with no
state directory and no `stream.talker_advertises_file` nothing is kept
and nothing is held back.

The bridges key a registration on the StreamID alone, so the file
belongs to the entity ID, not to one state directory. A host that runs
one entity ID with several state directories, one per configuration it
can switch between, names one `stream.talker_advertises_file`
(`AvbEntityAudioIOConfig::talker_advertises_file`) for all of them, as
it names one `stream.maap_range_file`: a switch that changes a stream's
TSpec or address then holds that stream back as a restart does.

The usual way to meet this is a MAAP block that changed between two
runs. Keeping `maap-range` (above) is what makes it rare: the entity
probes the block it defended last time first.

A key that names a file (`listener.bindings`, `stream.maap_range_file`,
`stream.talker_advertises_file`) is used as given and the state directory
is left alone for that kind. A
new kind of saved state is a new file name in the entity's directory,
not a new path key.

The entity tools default `state.dir` to `/var/lib/statusbar-avb`, which
the package creates and a purge removes. The entity makes only its own
directory there: where the state directory is not there or may not be
written, one status line says so and nothing is saved that no key names.
`AvbEntityAudioIOConfig::state_dir` itself defaults to empty, so an
entity built from a bare configuration (a test, an embedding program)
writes nothing it was not told to.

A Milan model is also a Milan *device*, whichever profile it is held to:
with `entity.milan = true` the entity answers the Milan vendor-unique (MVU)
commands of Milan v1.3 5.4.3 and 5.4.4. GET_MILAN_INFO (5.4.4.1), the one a
Milan controller uses to tell a Milan device from any other ATDECC entity,
answers protocol_version 1, `milan.features_flags` (Table 5.17; 0 by
default), `milan.certification_version` ("0.0.0.0" by default: none
passed) and `milan.specification_version` ("1.3.0.0").
`milan.recheck_adp_on_grandmaster_change` (off by default) is the Milan
listener's; `MILAN_ACMP.md` has it under "Discovery state machine".

The Milan profile makes any model a Milan device as well:
`atdecc.profile = "milan13"` on a model without `entity.milan` answers the
same commands. Milan connection management is found by GET_MILAN_INFO and
run by BIND_STREAM, so an entity that ran it and answered neither could
not be used by any controller (`AvbEntityKit::milan_device`).

Because it answers them, a Milan device also says so: the kit sets
VENDOR_UNIQUE_SUPPORTED and AEM_INTERFACE_INDEX_VALID in the
entity_capabilities of the ENTITY descriptor it serves and of the ADPDU it
advertises (5.3.3.1, 5.6.2), on top of what the model authors. A model
does not author the two itself: the same blob serves a plain 1722.1
entity, which answers no MVU command and so must not claim to.

Under the Milan profile the entity also answers BIND_STREAM,
UNBIND_STREAM and GET_STREAM_INPUT_INFO_EX (5.4.4.6 to 5.4.4.8) from its
stream inputs' sinks; `MILAN_ACMP.md` has how. The MVU_BINDING bit of the
features_flags says that the first two are implemented, so the entity
states it by itself: set under the Milan profile, clear under any other,
whatever `milan.features_flags` gives. A Milan model held to the classic
profile has no sink to bind, and answers the three NOT_IMPLEMENTED. The
REDUNDANCY bit is the entity's to state too: set while it runs a redundant
pair of streams (Milan v1.3 Section 8) on two AVB interfaces, clear
otherwise.

SET_MEDIA_CLOCK_REFERENCE_INFO and GET_MEDIA_CLOCK_REFERENCE_INFO
(5.4.4.4, 5.4.4.5), required of every PAAD-AE, keep each CLOCK_DOMAIN's
user priority and media clock domain name (7.6) for the first
`AemCommandHandler::MAX_CLOCK_DOMAINS` (4) the model has; a later one, or
one the model lacks, is NO_SUCH_DESCRIPTOR. The default priority is
MVU_MCR_PRIO_DEFAULT (128) until the entity names its own with
`set_default_mcr_priority()` (Table 7.3), and the user priority follows it
until a controller sets one. A SET applies the fields its flags mark,
refuses a name that is not well-formed UTF-8 BAD_ARGUMENTS and a
controller the lock shuts out ENTITY_LOCKED, answers the settings in
force, and when it changed them sends that answer, after it, to the other
registered controllers as an MVU notification (5.4.5.3). The settings are
held in memory only: `media_clock_reference_info()` reads them, and
nothing yet reports a change to the entity or restores them, which an
entity that keeps them across a restart (as Milan asks) would need.

SET_SYSTEM_UNIQUE_ID and GET_SYSTEM_UNIQUE_ID (5.4.4.2, 5.4.4.3) keep the
system the entity belongs to, a u64 id and a name (Figure 5.7), 0 and
empty until a controller sets them; they belong to the entity, so a
configuration switch keeps them. A SET refuses a controller the lock
shuts out ENTITY_LOCKED and a name that is not well-formed UTF-8
BAD_ARGUMENTS, answers the id in force, and when it changed it notifies
the other registered controllers as above. The entity keeps the id
across power cycles (5.4.4.2) through two calls: the handler tells
`set_on_system_unique_id_changed()`'s hook each id or name a SET puts in
force, for the entity to save, and the entity puts the saved one back
with `restore_system_unique_id()` on the reactor before it starts, which
notifies nobody. `AemCommandHandler::system_unique_id()` reads the one in
force.

Every other MVU command answers NOT_IMPLEMENTED with its data given back.

Without `entity.milan`, and not under the Milan profile, the entity is a
plain 1722.1 entity and lets every MVU command pass unanswered, as 5.4.4.1 recommends of a Configuration
that is not Milan. The wire structs are in `atdecc_aecp_mvu.hpp`:
`atdecc::AecpMvuDu`, `MvuGetMilanInfoResponse`, `MvuSystemUniqueIdPayload`,
`MvuGetMediaClockReferenceInfoCommand`, `MvuMediaClockReferenceInfoPayload`,
`MvuBindStream`, `MvuStreamInput` and `MvuGetStreamInputInfoExResponse`.

GET_MAX_TRANSIT_TIME (IEEE 1722.1-2021 7.4.78) answers a stream output's
presentation offset: the one above until a controller changes it.
SET_MAX_TRANSIT_TIME (7.4.77) changes it for the one stream output. An
entity with a data plane of its own gives the kit
`AvbEntityKit::set_on_presentation_offset_changed`, which puts the offset
in force or refuses it (STREAM_IS_RUNNING while it cannot). Without the
hook the kit's own talker does it: the media clock carries the configured
offset for every stream, and `TalkerStreams::set_presentation_shift()`
moves the one stream's AVTP timestamps, or its CRF timestamps, by the
difference. The kit refuses with STREAM_IS_RUNNING while the stream is on
the wire (Milan v1.3 5.4.2.30) and takes any value up to 0x7FFFFFFF ns
(5.3.7.6). Either way an offset past 0x7FFFFFFF ns is BAD_ARGUMENTS, a
refusal carries the time in force, and a change is notified. An offset a
controller set is saved in `max-transit-times` and put back in force at
the next start, through the same hook where the entity installed one:
such an entity's hook is then called during `start()`, before the streams
are opened.

Zero is not an offset: it puts the configured offset back (IEEE
1722.1-2021 7.4.77.1, "Setting this field to zero (0) in the command causes
the value of the Max Transit Time to be returned to the default value").
The response and the notification carry that offset, an entity's hook is
told it, and the stream output's line leaves `max-transit-times`.

A controller may set an offset less than the stream can meet. The kit puts
it in force, since Milan allows any value, and warns in its log when the
offset is less than the latency the stream declares
(`talker_accumulated_latency_ns()` of its interface): a frame can then
reach a listener after its presentation time. It says so again when it
puts such a saved offset back at a start.
`AvbEntityKit::presentation_offset_covers_latency()` answers the same
question for an entity that wants to show it.

A listener's side of it: `AvbEntityKit::set_on_upstream_max_transit_time`,
set before start(), has each Milan sink's talker's offset read with
GET_MAX_TRANSIT_TIME (Milan v1.3 5.4.2.31) as the sink settles and as
its talker is rediscovered (TalkerTransitTimes, the entity's own AEM
commands, one at a time to a talker), and reports it. A refusal or no
answer is followed by GET_STREAM_INFO on that STREAM_OUTPUT: a talker of
Milan up to v1.2 gives its offset in msrp_accumulated_latency, told
apart by the PDU length as Milan v1.3 5.4.2.10.2's note says (v1.2
Figure 5.1's 56 octets; 1722.1-2013's 48 and 1722.1-2021's 84 carry the
AccumulatedLatency there and are not used). Otherwise, and on an unbind
or a rebind, it reports unknown. A sink's talker is asked on the AVB
interface the sink is on: each interface has its own reader, which finds
the talker's MAC in that interface's discovery and sends and hears
through that interface's ATDECC handler, so a sink on interface 1 is
read whatever the state of interface 0.
`upstream_transit_source_for()` says which command a value came from.
`read_upstream_max_transit_time()` reads a settled sink's again, at the
owner's choice: a SET_MAX_TRANSIT_TIME on a running binding is not
otherwise seen.

SET_SAMPLING_RATE (IEEE 1722.1-2021 7.4.21) to the rate in force answers
SUCCESS. Another rate the AUDIO_UNIT lists answers NOT_SUPPORTED unless
the entity gives the kit `AvbEntityKit::set_on_unit_rate_changed`, so no
unit reports a rate its data plane does not run. With the hook, a change
of AUDIO_UNIT 0 re-times its streams, the audio streams at its rate in
its clock domain (7.2.3): each AAF stream to its format at the new rate,
channels kept (`aaf_format_at_rate()`), when its descriptor lists that
format; an AM824 stream, or one that lists none, makes it NOT_SUPPORTED,
and a bound Milan input or a connected IEEE 1722.1 input
STREAM_IS_RUNNING (Milan v1.3 5.4.2.7), as does a dynamic audio mapping
held on a stream at the old rate (5.4.2.13). The hook moves the data
plane, all or none, and answers for a talker that cannot change while it
streams. On SUCCESS GET_STREAM_FORMAT and READ_DESCRIPTOR follow, and
each re-timed stream is notified as a SET_STREAM_FORMAT after the
response (`AemCommandHandler::call_after_response()`) to every registered
controller, the requester included: a change beyond what it requested
(Milan v1.3 5.4.5.3). The kit's own
`TalkerStreams` and `ListenerStreams`, its stream specs, `sample_rate()`
and the TSpecs it declares keep the rate they were built with: the media
thread reads them, and they have no way to change rate. An entity whose
streams run on them answers the hook NOT_SUPPORTED; the hook is for one
that runs its streams itself. Another unit, or a unit 0 whose clock
domain another unit shares, keeps its rate. The kit installs its hook on
the storage handler when it is built: one the entity installed before is
replaced, one installed after replaces the kit's.

A STREAM_PORT without AUDIO_MAP descriptors has dynamic audio mappings
(IEEE 1722.1-2021 7.4.44 to 7.4.46, Milan v1.3 5.4.2.26 to 5.4.2.28),
kept in a `DynamicAudioMaps` store (`nanoavb_dynamic_audio_maps.hpp`, up to
1024 mappings over every port, about 20 KB) that the entity owns and hands
to its `AemCommandHandler` with `set_dynamic_audio_maps`; without one,
GET_AUDIO_MAP, ADD and REMOVE answer NOT_IMPLEMENTED, as they did before,
and the handler holds no mapping memory. A port with AUDIO_MAP descriptors
answers them NOT_SUPPORTED. GET_AUDIO_MAP partitions an input port's
cluster channels, and an output port's stream channels (each STREAM_OUTPUT
counted at the most channels any format it lists has, so the partition is
fixed for the configuration), in order, into maps of the size the table
above gives, and answers map_index P with the mappings of partition P.
On an input port, ADD_AUDIO_MAPPINGS accepts a command whose every mapping
names a cluster channel of the port and a channel of a stream input's
current format at the audio unit's rate (unless the port converts rates),
no cluster channel mapped from two stream channels; on an output port the
same, but no stream channel fed from two cluster channels (a cluster
channel may feed several stream channels); REMOVE_AUDIO_MAPPINGS
removes what it lists, a mapping listed twice ignored, one not held
refusing the whole command. Anything else is BAD_ARGUMENTS, past the
store's capacity NO_RESOURCES, with nothing changed. A change goes to the
entity's `set_on_audio_mappings_changed` hook first, all of the port's
mappings at once, and is kept only when the hook answers SUCCESS; without
the hook both commands answer NOT_IMPLEMENTED. The response echoes the
command and a change is notified as it, after it. The entity changes a
port itself with `apply_local_audio_mappings` (a REMOVE then an ADD, all
or nothing, through the same hook, refused while `local_change_refusal()`
refuses), which notifies every registered controller of what changed as
REMOVE then ADD in AECPDUs of at most 63 mappings, and seeds a port's
defaults, or mappings it restores, with `seed_audio_mappings`, which
notifies nobody. A configuration switch forgets every port's mappings.
A SET_STREAM_FORMAT that would leave a channel a held mapping names, or
move its stream off the unit's rate, is BAD_ARGUMENTS (5.4.2.7), and a
SET_SAMPLING_RATE to a rate a held mapping's stream does not run at, on a
port that does not convert rates, NOT_SUPPORTED (5.4.2.13), from a
controller or the entity alike, so every mapping held still holds
(`mappings_hold()`).
The kit hands the handler its own store and is its hook (the audio
mappings of a stream port input, above). An entity whose rate hook moves
its streams with their unit says so with `set_streams_follow_unit_rate`,
as the kit does for an entity that gave it one, and the handler then
refuses no SET_SAMPLING_RATE for the mappings held.

Profile-independent, because both documents agree: only the ENTITY
descriptor can be acquired or locked (NOT_SUPPORTED otherwise); while
acquired, only the acquirer may lock or unlock; a failed SET answers the
value in force; the unsolicited notification of a command goes to every
registered controller except the one that sent it (7.5.2, 5.4.5.3), and
after the command's response, with those its hooks raise (four held at
most, the command's own last; one of the command's type past those is not
sent, each controller's sequence id spent so it sees the gap, 5.4.5.1), and
after those what a hook left with `AemCommandHandler::call_after_response()`,
which notifies every registered controller, the requester included (5.4.5.3);
SET_CONTROL of the IDENTIFY control honours acquire and
lock like any other control (7.4.25.2, 5.4.2.17). The last one has a knob,
`atdecc.identify_bypasses_lock`, off by default, for installations that
want any controller to be able to make a held box show itself.

What the box shows is an LED. Milan v1.3 5.3.12 expects a PAAD in
identification mode "to show, by some visual/audible effect (for example
blinking some LEDs)" that it is. `identify.led` names a directory of the
kernel's LED class (`/sys/class/leds/ACT` is the Raspberry Pi 5's green
LED): while the IDENTIFY control is 255 the kit hands that LED to the
kernel's timer trigger, which blinks it, and at 0 gives it back the trigger
it had (`IdentifyLed`). With no LED named, a line in the log is the only
sign. A model needs an IDENTIFY control for any of this; every model the
entity tools ship has one.

An acquisition has a knob of its own, `atdecc.acquire_shared`, off by
default. Some controllers acquire every entity they use and keep it, and
an acquired entity answers every other controller's SET with
ENTITY_ACQUIRED (IEEE 1722.1-2021 7.4.1). Milan settles that by granting
no acquisition at all (v1.3 5.4.2.1), which such a controller may not
accept. With the key set, the classic profile grants the acquisition and
shuts nobody out with it:

| | `acquire_shared` off | `acquire_shared` on |
|---|---|---|
| ACQUIRE_ENTITY of a free entity | SUCCESS | SUCCESS |
| ACQUIRE_ENTITY by a second controller | the CONTROLLER_AVAILABLE handshake, then ENTITY_ACQUIRED or the entity | the same |
| the owner the entity reports | the acquirer | the acquirer |
| a SET from another controller | ENTITY_ACQUIRED | answered as the acquirer's is |
| LOCK_ENTITY from another controller | ENTITY_ACQUIRED | SUCCESS: the lock is then the exclusive access, the acquirer shut out with the rest |
| under the Milan profile | NOT_SUPPORTED to every ACQUIRE_ENTITY | the same: the key has nothing to act on |

#### The variant that grants an acquisition

Milan v1.3 5.4.2.1: "The PAAD-AE shall not reply SUCCESS to an ACQUIRE_ENTITY
command. It should reply with the NOT_SUPPORTED error code." Its Note gives
the reason: the one valid cause to keep other controllers' set requests out
is "a short sequence of atomic operations", and LOCK_ENTITY serves that.

Some controllers will not use an entity they cannot acquire, and there may
be several of them on one network. For those,
`atdecc.profile = "milan13-shared-acquire"` is the Milan profile with that one
answer changed (`AemCommandHandler::set_milan_acquire`): every
ACQUIRE_ENTITY is answered SUCCESS.

| | `"milan13"` | `"milan13-shared-acquire"` |
|---|---|---|
| ACQUIRE_ENTITY of a free entity | NOT_SUPPORTED | SUCCESS |
| ACQUIRE_ENTITY by a second controller | NOT_SUPPORTED | SUCCESS, at once: the owner is not asked CONTROLLER_AVAILABLE, and its PERSISTENT flag holds nobody off |
| the owner the entity reports | none | the controller that acquired it last and has not released it |
| a release | NOT_SUPPORTED | SUCCESS from any controller: the owner's frees the entity, another's changes nothing |
| a SET from another controller | answered | answered: the acquisition keeps nobody out, whatever `acquire_shared` says |
| LOCK_ENTITY | the one exclusive access | the same, and it shuts the acquirer out with the rest |
| everything else | Milan v1.3 | Milan v1.3 |

It is a departure from a "shall not", so an entity under it is not a
compliant Milan PAAD-AE in that answer. What 5.4.2.1 is there to prevent, a
controller kept out by another's acquisition, does not happen under it. A
Milan model with no profile named is plain `"milan13"`: the variant is never
chosen for an entity by the kit, only named in its configuration. The
packaged `audio-tones-aaf` kind names it; `audio-io` does not.

The acquisition of the standard, with its CONTROLLER_AVAILABLE handshake and
the others shut out, is the classic profile with `acquire_shared` off:
`entity.milan = false`, or `atdecc.profile = "classic"`.

### The gPTP grandmaster: the one ptp4l follows

ADP's gptp_grandmaster_id, GET_AVB_INFO, GET_AS_PATH and GPTP_GM_CHANGED
all read one value, `GptpAnnounceHandler::grandmaster_identity()`. IEEE
1722.1-2021 6.2.2.16 makes it the grandmaster of the primary PTP instance,
which on these hosts is ptp4l. The Announces on the wire are not the same
thing: the entity's raw socket also sees those of other domains, and those
its own ptp4l sends while it is master. After a link change ptp4l is master
for about a second before it hears the switch, so an entity that followed
the wire named its own clock, then the switch, and counted two changes for
each one ptp4l made.

`gptp.grandmaster_source` picks where the value comes from:

| Value | The grandmaster in force |
|---|---|
| `ptp4l` (the entity tools' default) | the one ptp4l's PARENT_DATA_SET names while it follows another clock, its own while it is the grandmaster with a port in MASTER, none while it only listens or does not answer |
| `announces` (`AvbEntityAudioIOConfig`'s default) | the one the last Announce on the wire names, none after the announce receipt timeout |

With `ptp4l`, the host (`AvbEntityHost::follow_ptp4l_grandmaster`) puts a
`ptpclient::PtpManagementClient` on the reactor with the control plane
(`Ptp4lGrandmasterPort`, docs/LINUXPTP.md) and tells the gPTP handler each
state it learns (`followed_grandmaster()`; the handler's
`use_followed_grandmaster()` and `follow_grandmaster()`). The callbacks
are told as before, given an Announce made of the PARENT_DATA_SET. The
wire's Announces still give `last_announce()`, and the path trace, but only
those that name the grandmaster in force. A servo step or unlock (a SLAVE
port gone UNCALIBRATED) keeps the grandmaster. `gptp.ptp4l_uds` is ptp4l's
socket, `/var/run/ptp4l` by default; it is root's, and the read-only
`/var/run/ptp4lro` serves an entity that is not, polled every 2 s instead
of notified. `gptp.ptp4l_domain` must be ptp4l's domainNumber, 0 by
default. Off Linux no client can be made, and the Announces name the
grandmaster whatever the key says.

An entity on two AVB interfaces asks each interface's own ptp4l, since
each is its own gPTP end station (Milan v1.3 8.3.4).
`gptp.ptp4l_uds_1` is interface 1's socket: `auto`, the default, is
`/var/run/ptp4l-<interface_1>`, where linuxptp4avb's `gptp@<interface_1>`
instance answers; empty leaves interface 1 on the Announces it sees. Both
take `gptp.ptp4l_domain`.

The entity's gPTP state machine locks when a grandmaster comes into force,
so an entity whose ptp4l never answers (not running, another domain, a
socket it may not open) never locks and never advertises: the ctl log
says `ptp4l: status 0` with the errno. Such a host wants
`gptp.grandmaster_source=announces`.

### Two AVB interfaces

An entity may run on two AVB networks, as Milan v1.3 Section 8 has a
redundant entity do: `interface_1` (`further_interfaces` in the
configuration) names the network interface of AVB_INTERFACE 1. Each
interface is its own gPTP end station, Ready on its own (8.3.4), with
its own ADP advertiser, MVRP and MSRP, MAAP acquirer and range file
(`maap-range.1`), stream port, link monitor and gPTP lock timeout. The
two are two Ethernet ports with two MAC addresses (8.3.1): a start whose
`interface_1` is the first interface again, or has its MAC address, is
refused.

The model says which stream outputs go where: a STREAM_OUTPUT's
avb_interface_index puts it on its interface, and its redundant_streams
list names its copy on the other one (IEEE 1722.1-2021 Table 7-8).
Such a stream's StreamID is the MAC of its interface's NIC, with the
interface in the seventh octet, and it is declared, probed, held back
and sent on its own interface alone. AECP is answered out of the
interface it came in on, and ACMP is taken and answered on the
interface of its stream (8.3.2.5). GET_AVB_INFO and GET_AS_PATH answer
each interface from its own state, and GET_MILAN_INFO says REDUNDANCY
while the entity runs a redundant pair.

The entity has one media clock, on interface 0's gPTP time, and the two
networks need not follow one grandmaster. The streams of interface 1
carry their timestamps on interface 1's gPTP time: the tools read the
PHC behind `interface_1` (`ptp.device_1` names another) against the
media clock's at one CLOCK_MONOTONIC_RAW instant each cycle, take the
median of the last nine offsets, and add the offset to every timestamp
of those streams (`TalkerStreams::set_interface_time_offset`). One
reading more than 1 ms from the offset in force is left out, as if it
had never come. Three in a row that agree are a step (a grandmaster
change on one network), which is then followed.
While either PHC's line is not healthy the offset in force is held. A
PHC that does not open, or a media clock that fell back to the system
clock, leaves interface 1's streams on the media clock's time, and a
line says so.

A stream input is on the interface its avb_interface_index names, and
each interface's streams take the VLAN and priority of that interface's
own Domain (8.3.5).

The two inputs of a redundant pair (8.2.5, Annex D) render as one: each
AVTPDU's presentation time is moved onto interface 0's timeline by the
offset, the first copy to arrive is rendered, and the other network's
copy of it is dropped. The merge is per AVTPDU, so it expects a talker
that cuts both streams on the same sample boundaries. An AVTPDU whose
time is more than 50 ms from the last one rendered, ahead or back, is not
rendered and leaves the pair where it was, unless both networks were
silent for as long; the pair moves there with the third in a row, from
either network. A CRF pair takes its AVTPDUs by the same rule.

Nearer than that, each network's `sequence_num` tells a wrong time from
AVTPDUs that were lost (`SequencePlace`). Lost ones skip a
`sequence_num`, and the next time moves on by the time of the ones
missing. A time that moves on by anything else is out of place, and only
that AVTPDU is left out. A CRF pair counts a disruption of its clock when
AVTPDUs were lost on both networks, when `mr` toggled or when the time
moved for good, and none for an AVTPDU that came with a wrong time.

Interface 1's inputs join their pairs only while its offset can be
trusted (`GptpOffsetGate`): measured, with a grandmaster on interface 1,
and on one basis for a second, with no step followed and no grandmaster
come into force on either network. A leg read through an offset in doubt
could look newer than its pair and silence the leg that is right.
Interface 0 losing its grandmaster starts no hold: its clock runs on, the
offset stands, and interface 1's leg may be the only one left. The
grandmaster interface 0 follows next starts the hold, and so does the
step of its clock that follows.

The entity's state (`AvbEntityHost::entity_state_string()`, and
`state_string()` of the entities that run on two interfaces) is that of
the interface that has come furthest: Ready before Degraded before Init
before Down. An entity that loses one network is Ready while the other
is. A host told `EntityStateRule::every_ready`
(`set_entity_state_rule()`) reads Partial then instead: Ready only while
every interface is, Partial while some but not all are Ready, and the
furthest state while none is. Partial is not a supervisor state: it
says nothing of a grandmaster lost and streams held over (Degraded),
and it also covers start-up, while one interface is Ready before the
other. `state_string(i)` is each interface's. `EntityUpkeep` logs
interface 0's state (`entity: A -> B`), and the entity's under
`every_ready`.

## Constraints to preserve

- RT discipline: hooks on the media/RX threads must be `inplace_function`
  (no allocation), following the existing SPSC/seqlock/triple-buffer
  patterns.
- The aemxml build path stays pure-stdlib Python (CMake invokes bare
  `python3` for blob generation; dev tooling via uv is separate).
- One PHC per NIC, owned by gPTP — media clock domains are software rates.
- gPTP profile caveat: the media-clock stack is exercised with the Standard
  profile + free-running switch GM (`GPS_MEDIA_CLOCK.md`); conclusions do
  not automatically transfer to the AVnu Automotive profile.
