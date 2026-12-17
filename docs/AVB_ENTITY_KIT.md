<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->

# AVB entity kit - runtime behaviour

`AvbEntityKit` (`statusbar/avb_entity/avb_entity_kit.hpp`) runs an AVB entity
from its AEM blob: the stream tables, the talker and listener paths, admission
and the Talker Advertise declarations, the AEM commands a controller uses to
change formats, rates, offsets, names and mappings, and the persistent state.
`AvbEntityHost` is the control plane underneath it. This document records the
behaviour the headers state as contracts, and why.

## Reactor-side upkeep

`EntityUpkeep` does what the reactor side of `run_entity_main_loop` does, for a
host whose main thread is a `net::MessageReactor` rather than the runner's own
loop. It works on the `AvbEntityKit`, so any kit entity can use it.

- `attach()` drives the first link-up synchronously (so the supervisor leaves
  Down before any announce), installs a `net::LinkMonitor` for later link
  changes, and the gPTP grandmaster-changed callback (ADP gPTP info and
  `on_gptp_announce`).
- `tick()`, every reactor pass, drains the entity's ctl/media log channels (and
  any added) to a sink; detects a grandmaster regained under an unchanged
  identity and calls `on_gptp_announce`; fires the Init timeout
  (`GPTP_LOCK_TIMEOUT`) as `on_timeout`; folds the stream counters at their
  interval; and logs state changes on the ctl channel. Talker admission needs
  no tick: the kit's own timer re-evaluates it at the admission deadline.

The grandmaster edge detection runs on the reactor thread so that the state
machine and MSRP stack are only ever driven from one thread.

## Stream limits and the TSpec

`MAX_ENTITY_STREAMS` bounds one direction's descriptors. A CRF stream is a
STREAM_OUTPUT (STREAM_INPUT) like any other and uses a slot in the same table,
so the bound is the sum: 16 audio + 4 CRF = 20, one CRF input and one CRF
output per CLOCK_DOMAIN (`AvbEntityHost::MAX_CLOCK_DOMAINS`). The split is the
host's to enforce; the kit composes any 20 it can serve. The blob may declare more (the
spec allows 65535); deriving specs from such a blob is an error rather than a
silent truncation. It sizes the stream tables (`StreamSpecs`, `TalkerStreams`,
`ListenerStreams` and its pending registrations), the transmit gate, MAAP's
stream list (one address per talker stream, CRF included: one block of up to
20), the shaper's admitted set and the tone generator's renders. Collaborators
sized elsewhere are checked against it in `avb_entity_kit.hpp`.

`srp_max_frame_size` follows Milan v1.3 Section 4.3.3.2, Table 4.4: the AVTPDU
header plus the payload, MaxIntervalFrames 1. AAF reserves exactly the class A
samples per PDU the talker sends (AAF PCM32 48 kHz N channels: 24*N + 24); CRF
its timestamps (28 for one). The byte for a sampling clock a little faster than
nominal (`MILAN_TSPEC_SPARE_BYTES`) is the shaper's, added to the frame after
the 68-octet minimum (`TSpec::clock_drift_bytes`, Table 4.4 step 3): the CRF's
5696 kbit/s. A classic entity sizes its TSpecs the same way. AM824, not a
Milan format, reserves a spare sample instead: its talker may send nominal+1
samples on a wake.

The raw TX render (`StreamRawRenderFn`) is the fast path alongside the float
`StreamRenderFn`: the payload is interleaved big-endian samples of the
stream's AAF format, `payload.size() == frames x channels x bytes per sample`.
For an AM824 stream it is `frames x channels` quadlets, block by block, each
the label (0x40, MBLA) and a 24-bit two's-complement sample, big-endian.

## IEC 61883-6 (AM824) streams

The IEC 61883-6 stream-format word (IEEE 1722-2016 Annex I,
`avtp::Am824StreamFormat`) is: octet 0 the subtype (0x00), octet 1 sf (1),
fmt (0x10) and r, octet 2 the FDF (evt[7:3], sfc[2:0]), octet 3 DBS, octet 4
b, nb, ut (up to DBS channels) and sc (synchronous clock), octet 5 the IEC 60958
label count, octet 6 the MBLA label count, octet 7 the MIDI (high nibble) and
SMPTE (low nibble) counts. `0x00a0020840000800` is 48 kHz, non-blocking, 8
MBLA; the MOTU 16A lists `0x00a00N0860000800` (nb, ut) on its inputs and
`0x00a00N0870000800` (nb, ut, sc) on its outputs.

`decode_stream_format` decodes as `StreamKind::am824` only what the kit
carries (`am824_format_supported`): AM824 data (evt 0), non-blocking, MBLA
only (DBS equal to the MBLA count, no IEC 60958, MIDI or SMPTE), 32 to 192
kHz, and 1 to 64 channels in a frame within the MTU. Any other 61883 word is `StreamKind::other`,
so SET_STREAM_FORMAT refuses it NOT_SUPPORTED and a model naming it opens no
slot. The `ut` and `sc` flags are read (`avtp::Am824StreamFormat`) but not
honoured: the stream carries exactly DBS channels, and an input refuses packets
with another DBS.

`transmit_am824_raw` sends one packet on the caller's sample-index grid: 6, 12
or 24 data blocks at 48, 96 or 192 kHz, the class A cadence AAF uses. It keeps
no DBC of its own: the DBC is the first sample index mod 256, so the
SYT_INTERVAL boundary (8, 16, 32 blocks) is on the index grid and a restart
lands on the same count. `pts_ns` is the presentation time of the first block;
the AVTP timestamp and the SYT carry that of the block whose DBC is a multiple
of SYT_INTERVAL (IEEE 1722-2016 Equation (7)), `pts_ns` plus that many integer
sample periods (`Am824StreamOutputContext::build_packet_header`, the same
arithmetic the receiver extrapolates with), tv set, 3 packets in 4 at each
rate; a packet without one has tv clear and SYT 0xFFFF. The FDF is the stream's
own rate. Both AM824 send paths set tu as the AAF ones do.

With a timed sink and no `StreamConsumeFn`, an AM824 input is not decoded to
float either (`am824_rx_packet`): the sink gets the quadlets as received and
the first block's presentation time, extrapolated by DBC from the last tv
packet. A packet whose DBS or SFC is not the input's current format is
discarded and counted in UNSUPPORTED_FORMAT; a DBC that does not follow the last
packet's is counted in the context's `dbc_discontinuities`, a statistic beside
`sequence_gaps` (no IEEE 1722.1 counter carries it).

## Profile

`AudioIoConfig::milan` selects the ATDECC profile. Unset follows the model's
(the blob's ENTITY profile symbol, aemxml's entity `"milan"`); a model that
says nothing is Milan. Only behaviour that could break a classic controller
follows it: under Milan, ACQUIRE_ENTITY answers NOT_SUPPORTED (Milan v1.3
Section 5.4.2.1).

A Milan entity implements Milan v1.3: GET_MILAN_INFO's specification_version,
the MVU layouts and commands (docs/MVU.md), GET_STREAM_INFO's form, the
STREAM_OUTPUT counters' positions and the TSpec's MaxFrameSize above. Milan
v1.3 Section 5.3.1 makes GET_MILAN_INFO's fields part of the entity model: an
entity that changes its features reports another entity_model_id.
`AudioIoConfig::signal_presence` says the application reports each output's
signal presence (`TalkerStreams::set_signal_presence`, a channel bit mask, any
thread; reported from the start as none), cut to the channels the stream's
format has when GET_COUNTERS answers; GET_MILAN_INFO then says
TALKER_SIGNAL_PRESENCE (v1.3 only).

## Talker admission

With `gate_talker_on_listener` (the default) each talker stream emits its AVTP
stream only when the stream is Started and an MSRP Listener Ready or Listener
Ready Failed is registered for it (Milan v1.2 Section 5.3.7.3). A classic
entity holds it across an MRP LeaveAll re-registration blip by a short grace
window; a Milan entity relies on its registrar's 5 s LeaveTime and stops at the
last Listener's Lv (Milan v1.3 Section 4.2.7.2.2). Listener Asking
Failed does not admit. ACMP connections play no part: a Milan listener binds
with PROBE_TX and makes none, and a classic listener declares Ready after
CONNECT_RX anyway. With no listener the talker stays silent. The CRF media
clock is a first-class stream and gates on its own reservation; it does not
follow the audio talkers. Setting the flag false streams unconditionally from
link-up with no reservation (bench and debug only).

## Talker gating and MAAP

Each talker stream gates independently on its own reservation; a CRF stream is
first-class and does not transmit merely because an audio stream is admitted.
On a MAAP conflict the TX gate closes until a new block is defended (the
handler is already re-probing; `on_acquired` re-opens it). The media thread's
slot keeps its MAC while gated; the control plane's goes to zero.

## Talker Advertise declarations

In the Milan profile a talker stream declares its Talker Advertise (Milan v1.2
Section 4.3.3.1) only while MAAP has its address and a PROBE_TX_COMMAND came
within 15 s or a Listener is registered for it; classic declares once the
address is valid. After a withdrawal, a different declaration waits two
LeaveAll periods. The kit's own timer runs the declarations at each deadline (a
probe window closing, a hold ending).

A Talker Advertise's AccumulatedLatency is the talker port's portTcMaxLatency
(IEEE 802.1Q-2022 Clause 35.2.2.8.6), `talker_accumulated_latency_ns()` over
`port_tc_max_latency_ns()` (docs/ENTITY_CONSTRUCTION_KIT.md): one interval's frames
of every talker stream (their TSpecs, `talker_tspec()`), one 1542-octet frame of
other traffic at the link speed the loop told (`tell_link_speed`, 100 Mbit/s
untold), the configured internal share and 800 ns of link. Configured streams
count, not only admitted ones. GET_STREAM_INFO reports the value the stream
declares in the IEEE 1722.1-2021 layout and the presentation time offset in the
older ones.

The admitted set changes after an MSRP listener declaration for a talker stream
is registered or withdrawn, after the Talker declarations are withdrawn, or
when a stream is Started or Stopped, or when `end_cycle()` finds the admission
deadline reached: the earliest end of a grace window whose stream is still
admitted (`admission_deadline()`). The host's `on_listener_ready` hook lands in
`notify_listener_ready`, at the instant the loop told (`tell_cycle_time`).

The presentation time offset (Milan v1.3 Section 5.3.7.6) is changed with
SET_MAX_TRANSIT_TIME (or, classic, SET_STREAM_INFO's MSRP_ACC_LAT_VALID) while
the stream is not streaming; GET_MAX_TRANSIT_TIME reports it. An entity hook
applies it; without one the kit's own talker shifts the stream's timestamps by
the difference from the configured offset. It is saved in the state directory's
`max-transit-times` file and put back at the next start.

## Presentation offset

The presentation-time offset is how far in the future the listener presents
the samples. It must exceed the worst-case talker plus network transit time or
the listener flags LATE_TIMESTAMP. The default 2 ms is Milan v1.2 Section
5.3.7.6's default for every stream output; the deterministic GPS-rate media
clock (`ptpclient::MediaClockGenerator`) owns this lead. The kit's per-output
value starts from the config; a controller may change it (SET_STREAM_INFO /
SET_MAX_TRANSIT_TIME) when the entity applies it
(`AvbEntityKit::set_on_presentation_offset_changed`).

## Class A VID changes

The Class A VID in use is adopted from the bridge's MSRP Domain, or restored
to the configured VID on link up (Milan v1.2 Section 4.2.7.2.1). The host then
joins the new VLAN (Milan v1.2 Section 4.3.2), moves every ACMP talker stream's
stream_vlan_id, lets the entity re-tag its stream frames
(`TalkerStreams::set_vlan_id`) and re-advertises the talker streams: each old
Talker Advertise leaves at once and the new one is declared two LeaveAll periods
later (IEEE 802.1Q-2022 Clause 35.2.2.8).

start() after a stop() declares the Domain again, which resumes MSRP (every
peer registration flushed, then a LeaveAll): a restart with the link up reports
no link up and runs no advertise hook, so nothing else would.

GET_AVB_INFO of interface 0 is notified asynchronously (Milan v1.2 Table 5.22)
when a field the table lists changes; the events that can change one call
`refresh_avb_info()`, and a mirrored device's updates notify themselves.

AS_CAPABLE (IEEE 1722.1-2021 Clause 7.4.40.2) follows the entity's own gPTP
state until the integrator reports the gPTP stack's asCapable for the port with
`AvbEntityHost::notify_port_as_capable` (from ptp4l, `PtpManagementState::as_capable`;
linuxptp's `asCapable true` says nothing of the link and is not reported);
`std::nullopt` returns to the entity's own state. It is never set while the link
is down (IEEE 802.1AS-2020 Clause 10.2.5.1).

## Listener VLAN

`bind_listener_vlan` keeps the SR-class VID in use (configured, or adopted from
the MSRP Domain) on the interface's receive VLAN filter through every VID
change, until `stop()` unbinds it. It is a no-op when the blob declares no
stream inputs (a talker only sends tagged frames). `start()` calls it with its
own `net::vlan::VlanLinkClient` unless it was called first (tests pass a
recorder).

## Stream formats and the sampling rate

SET_STREAM_FORMAT accepts any audio format the stream's descriptor lists, at any
rate and of either audio kind: a stream's rate is set through its format, and a
descriptor may list AAF and IEC 61883-6 AM824 formats together (up to the
descriptor's 46 formats), so a controller moves the stream between them. A CRF
stream keeps its format, and no stream changes to or from CRF (BAD_ARGUMENTS).
A kind change re-shapes the slot under its lock as any format change
does, the talker's sequence number and sample count going on, and moves an
input's pre-joined loopback group to the output of its new kind. Milan
v1.2 Section 5.4.2.7 refuses it STREAM_IS_RUNNING on a bound input or a
streaming output. A format at another rate than the AUDIO_UNIT's is accepted only
while no port map names the stream (an input's dynamic mappings, a static
AUDIO_MAP of either direction), else BAD_ARGUMENTS: Section 5.4.2.27 maps no
stream at another rate than its unit's onto a port without rate conversion, so
such a stream exists unmapped (Section 5.4.2.7 names BAD_ARGUMENTS for a format
the mappings forbid). A controller removes the mappings first. A port whose
port_flags set ASYNC_ or SYNC_SAMPLE_RATE_CONV (IEEE 1722.1-2021 Clause
7.2.13.1; Milan v1.3 Section 5.3.3.7) converts, so its maps hold at any listed
rate; the entity's format hook refuses a rate its data plane cannot convert.

That rate rule is a "should" in Section 5.4.2.27, so it is no part of a
mapping's validity under Section 5.3.3.4's "shall" ("only stream formats where
these mappings are valid"). An entity whose outputs copy their samples at the
stream's own rate opts its outputs out with
`set_output_mappings_across_rates(true)` before `start()`: an output stream then
accepts any listed rate with its static AUDIO_MAPs, or the kit's identity, still in
force; the channel rule of Section 5.4.2.7 still holds. The default follows the
"should"; inputs always do, unless their port converts. The entity's hook
(`set_on_stream_format_changed`) applies it to its data plane, and the kit
re-shapes the stream (its spec, its TX or RX slot at the format's rate, a
declared talker's TSpec at that rate's samples per frame). Without a hook only
the stream's current format is accepted; an entity whose data plane runs at the
unit's rate refuses another (`TalkerStreams::transmit_if_due` feeds streams at
its media clock's rate; a stream at another rate is sent from the entity's own
clock with `transmit_aaf_raw`). `ListenerStreams` measures each input's media
lock at its own format's rate.

A talker format that raises every talker's TSpec bandwidth together (Milan
v1.2 Table 4.4, the shaper's arithmetic) past the class A budget, 75% of
`link_mbps()` (IEEE 802.1Q-2022 Clause 34.3.1; each Link Up's told speed,
`tell_link_speed`, and the shaper keep it current, 1000 Mbit/s until either
does), is refused NO_RESOURCES. Every
talker counts, admitted or not: an output's format changes only while it does
not stream, so the check is the last chance to keep them all admissible.
Milan v1.2 Section 5.4.2.7 names no status for this. Listeners do not count.

### Whose data plane: `kit_data_plane`

`AvbEntityAudioIOConfig::kit_data_plane` says whether the kit's own engines (its
talker and listener streams) are the entity's data plane. Off, the default, the
entity moves its own: SET_SAMPLING_RATE asks the unit-rate hook and moves the
descriptors alone (the kit's specs, engines, `sample_rate()` and TSpecs keep their
rate); a stream input's SET_STREAM_FORMAT goes to the listener and is saved in the
state directory's `stream-formats` file; a stream output's is NOT_SUPPORTED; a
dynamic output port is unmapped and every held mapping refuses a rate it would
break unless the entity's unit-rate hook moves every stream with its unit (Milan v1.3
Section 5.4.2.13); a presentation offset is the entity's hook's
alone. On, the rest of this section applies: the kit re-shapes its engines for a
SET_STREAM_FORMAT (an input's only when the entity installed a format hook; without
one it follows the listener alone, as with the switch off), refuses a streaming
output's presentation offset STREAM_IS_RUNNING, keeps stream formats in its persistent state, gives
each dynamic output port the identity its engines route, and an output port's
identity is the kit's own to drop or keep at another rate
(`AemCommandHandler::set_output_mappings_follow_streams`). Either way the AEM
handler's refusals come first: a held mapping (BAD_ARGUMENTS or NOT_SUPPORTED) and
a bound or connected input (STREAM_IS_RUNNING).

SET_SAMPLING_RATE (IEEE 1722.1-2021 Clause 7.4.21; Milan v1.3 Section 5.4.2.13)
to the unit's current rate is a no-op SUCCESS; a rate the AUDIO_UNIT does not
list is NOT_SUPPORTED (the storage handler). Another listed rate of AUDIO_UNIT 0
needs the entity's unit-rate hook (`set_on_unit_rate_changed`; without it the
unit keeps its rate, NOT_SUPPORTED). The unit's audio streams are those in its
clock domain (Clauses 7.2.3, 7.2.6), whichever port carries them; a unit that
shares its clock domain with another AUDIO_UNIT keeps its rate (NOT_SUPPORTED),
since nothing in the model ties a stream of that domain to one of them. Of the
unit's streams at its rate, each idle one (not a bound input, not a streaming
output) whose descriptor lists its format at the new rate (sample format and
channels kept, class A framing) follows the unit. One that cannot follow keeps
its format, unless a port that converts no rates maps it (a static AUDIO_MAP, a
dynamic mapping, or the identity the kit installed on a dynamic output port,
which a re-time would otherwise remove under the running stream; ASYNC_ and
SYNC_SAMPLE_RATE_CONV ports convert, Milan v1.3
Section 5.3.3.7): then the request is NOT_SUPPORTED, the one status Section
5.4.2.13 names. Clause 7.4.21 names no STREAM_IS_RUNNING.

The streams that follow are checked against the class A budget first
(NO_RESOURCES). The unit-rate hook then moves the data plane, all or none, even
with no stream to move; then each stream goes through the SET_STREAM_FORMAT
path above and so through the entity's format hook, and the output mappings are
refreshed once. A stream the format hook refuses puts back those re-timed and
the data plane (the unit-rate hook asked for the old rate) and answers its
status. CRF streams and streams at another rate keep their formats. The
re-timed streams are notified after the response, as unsolicited
SET_STREAM_FORMATs to every other registered controller (Milan v1.3 Section 5.4.5.2).
Another unit's rate is NOT_SUPPORTED: the kit's rate is AUDIO_UNIT 0's, and
another unit's streams keep the mapping rules at the rate the kit was built
with. An entity whose talkers send through `TalkerStreams` at the unit's rate
refuses another rate in its hooks. The rate is persisted and restored before
the formats; while the unit is off its authored rate every stream of it is saved
at its format, so one that stayed at the old rate stays there after a restart.

`request_entity_name` serves SET_NAME for a host's own control socket: it is
applied with the same checks as the ATDECC command, every registered controller
is notified and the value is saved.

## Dynamic audio mappings

Every STREAM_PORT_INPUT without a static AUDIO_MAP keeps dynamic mappings
(nanoavb's ADD/REMOVE_AUDIO_MAPPINGS validate them against the model; Milan
v1.3 Sections 5.3.10.1, 5.4.2.26-28). The store, its hook, the mappings a port
starts with and the `audio-mappings` file are upstream's (ENTITY_CONSTRUCTION_KIT.md):
a change goes to the entity's `set_on_audio_mappings_changed()` hook, or without one
to the kit's listener, and is saved; at a start each port has its saved mappings, or
its first ones, seeded without the hook, and an entity with its own data plane reads
them with `audio_mappings()` once `start()` returns. `default_input_mappings(k)` is
the identity a port-per-stream data plane routes, for an entity that rebuilds a
port's mappings: none while stream k is at another rate than the unit's on a port
that does not convert (Section 5.4.2.27). Such a stream leaves the unit's rate only
with no mappings (above); when it comes back, the port stays empty until its owner
restores them (a controller's ADD, or the entity's `request_audio_mappings`). On a
converting port the mappings, and the default, hold at any rate.

Every STREAM_PORT_OUTPUT without a static AUDIO_MAP carries the kit's own
identity, built as the input default from STREAM_OUTPUT k, while stream k is at
the unit's rate (at any rate on a converting port or under
`set_output_mappings_across_rates`), and none otherwise; the kit re-derives it after every format
change, told to the registered controllers as unsolicited
REMOVE/ADD_AUDIO_MAPPINGS. GET_AUDIO_MAP answers it; a controller's ADD or
REMOVE is NOT_SUPPORTED. That falls short of Milan v1.2: Sections 5.3.9.1 and
5.4.2.27-28 make a port without AUDIO_MAP controller-mappable, so a Milan model
gives its output ports static AUDIO_MAPs, on which GET/ADD/REMOVE answer
NOT_SUPPORTED as Sections 5.4.2.26-28 require. It follows the formats, at a start too:
whatever `audio-mappings` kept for the port, the restore ends on the identity of the
restored format. A model's static output
maps stay as they are and keep their streams at the unit's rate, unless their port
converts or the entity opts out (above). A SET_STREAM_FORMAT that would drop a mapped
channel of a stream input is refused BAD_ARGUMENTS (Section 5.4.2.7): the controller
removes those mappings first. A saved set the entity's data plane cannot route goes
back to the default through `fall_back_to_default_mappings()`, saved once `start()` has
restored the saved ones (before it, the store does not hold them).

`request_audio_mappings(port, add, remove)` is the same change made locally
(a narrower input format's lost channels, a host's routing socket): a REMOVE of
`remove` then an ADD of `add` under the controller's rules, all or nothing, one
hook call; a change is notified as the REMOVE and ADD it amounts to and saved.

Milan v1.3 Section 5.3.4.1 has a locked entity refuse changes by other than
ATDECC. Under `atdecc.profile = "milan13"` every local path of the AEM handler
(`apply_local_name`, `apply_local_audio_mappings`,
`apply_local_descriptor_value`, and `set_local_identify`, Milan v1.3 Section
5.4.2.17) answers ENTITY_LOCKED while a controller holds the lock, and so do
the kit's local setters (`request_entity_name`, `request_audio_mappings`) and
a host's own SET_STREAM_FORMAT through `local_change_refusal()`. Under
classic they go through.
`request_clock_source` follows a source the host has already applied, so it
is never refused.

## Persistence

With `state_dir` set, `start()` loads the entity's `entity-state` file
(`<state_dir>/<entity ID>/entity-state`, `avb_entity_state_dir.hpp`) before the control
plane advertises and applies what it holds through the same validation a
controller's command gets (a saved value the model no longer accepts is dropped
with a warning). From then on the kit rewrites it after every change: a
successful SET_NAME, SET_STREAM_FORMAT, SET_CLOCK_SOURCE or
presentation offset command, a listener binding made or removed, a
SET_SYSTEM_UNIQUE_ID or SET_MEDIA_CLOCK_REFERENCE_INFO. Nothing is written when
the file already says it, and an entity that changed nothing from the model's
defaults makes no directory. A Milan listener's bindings are the host's
`listener-bindings` file in the same directory (MILAN_ACMP.md), not this one. See [PERSISTENT_STATE.md](PERSISTENT_STATE.md).

## Media clock reference priority

`default_mcr_priorities` sets each CLOCK_DOMAIN's Default Media Clock Reference
Priority by index (Milan v1.3 Section 7.6.1.1, Table 7.3); the last entry also
serves the domains after it, so one entry sets the whole entity. `start()`
applies it before the saved state, so a user priority still at the old default
follows it and a saved one stays (Section 7.6.1.2). Empty keeps MVU_MCR_PRIO_DEFAULT (128). The
default is part of the entity model (Section 5.4.4.4): an entity that changes
it must change its entity_model_id too. The tools accept
`--mcr.default_priority=224[,192...]`.

## Clock sources and clock domains

SET_CLOCK_SOURCE (IEEE 1722.1-2021 Clause 7.4.23) on any CLOCK_DOMAIN accepts a
source the domain lists, then asks the entity's `set_on_clock_source_changed`
hook, which re-clocks that domain or refuses with an AEM status (no hook:
accepted). GET_CLOCK_SOURCE and READ_DESCRIPTOR report the selection; it is
notified and saved, and a saved one goes through the hook again at `start()`,
so a refusal there leaves the model's authored source. CLOCK_DOMAIN 0's
selection is also `active_clock_source()`, which `media_rate()` reads.

## GET_STREAM_INFO

Talker in Milan v1.2's form (its Section 5.4.2.10.2, Tables 5.11-5.12): STREAM_FORMAT_VALID
and MSRP_ACC_LAT_VALID always; the stream ID and VID always (valid while
declaring, undefined otherwise); the destination address while MAAP has one;
REGISTERING (flags_ex) while declaring and registering any Listener,
REGISTERING_FAILED while that Listener is Asking Failed; FAST_CONNECT,
SAVED_STATE, STREAMING_WAIT and BOUND 0; pbsta and acmpsta 0. The entity never
declares Talker Failed, so MSRP_FAILURE_VALID stays 0. Classic: CONNECTED from
the ACMP connection count; STREAMING_WAIT after STOP_STREAMING until
START_STREAMING (IEEE 1722.1-2021 Table 7-145), each command pushed to the
registered controllers as an unsolicited GET_STREAM_INFO. (Milan refuses
STOP_STREAMING on an output, Milan v1.2 Section 5.4.2.20.) A Milan listener
queries this to verify the stream before sustaining a connection.

The response form is the profile's (`AemCommandHandler::stream_info_length()`):
Milan's IEEE 1722.1-2021 84 octets, classic IEEE 1722.1-2013's 48. A
controller tells them by length, and the form gives an output's
msrp_accumulated_latency its meaning (Milan v1.3 Section 5.4.2.10.2): the
presentation time offset in 2013's, the AccumulatedLatency the Talker
Advertise declares in 2021's. A Milan output uses Milan v1.3 Table 5.9's flags:
NOT_REGISTERING_SRP while declaring without a Listener, REGISTERING_FAILED with
Listener Asking Failed, CONNECTED with Listener Ready or Ready Failed. A
classic output whose MAAP block is being probed answers stream_dest_mac zero with
STREAM_DEST_MAC_VALID clear (IEEE 1722.1-2021 Clause 7.4.16.2). Every output's
answer is compared at each cycle's end and a change notified, under either
profile (IEEE 1722.1-2021 Clause 7.5.2; ENTITY_CONSTRUCTION_KIT.md).

A Milan input in 2021's form uses Milan v1.3 Table 5.8: NOT_REGISTERING_SRP
while bound and not registering, CONNECTED for v1.2's BOUND (the same bit); its
pbsta and acmpsta are the MVU GET_STREAM_INPUT_INFO_EX's (Milan v1.3 Section
5.4.4.8).

Milan listener (Milan v1.2 Section 5.4.2.10.1, Tables 5.9-5.10; in 2021's form
as above):
STREAM_FORMAT_VALID always; BOUND, FAST_CONNECT and SAVED_STATE while bound,
STREAMING_WAIT while bound and stopped; the stream ID, destination address and
VLAN ID (and their VALID flags) while settled, as the PROBE_TX_RESPONSE had
them; REGISTERING (flags_ex) and MSRP_ACC_LAT_VALID while registering a
matching Talker Advertise or Talker Failed, with its accumulated latency (the
internal ingress delay counted as 0); for a Talker Failed REGISTERING_FAILED,
MSRP_FAILURE_VALID and its bridge and code; pbsta and acmpsta.

## GET_COUNTERS

Stream outputs: Milan v1.3 (Section 5.4.2.25, Table 5.14) STREAM_START,
STREAM_STOP, MEDIA_RESET, TIMESTAMP_UNCERTAIN and FRAMES_TX from the interval
counts at IEEE 1722.1-2021's bit values 0x01, 0x02, 0x08, 0x10 and 0x80, and,
once the application reports it, signal presence (Section 5.3.7.7.1) in
ENTITY_SPECIFIC_9 (channels 0-31) and ENTITY_SPECIFIC_10 (32-59), channel 0 at
the MSB, notified with the other counters at most once a second. Classic (IEEE 1722.1-2021 Clause
7.4.42.2.5): STREAM_START and STREAM_STOP as Milan's, then the running totals
of mr toggles (bit 3), tu PDUs (bit 4) and PDUs (FRAMES_TX, bit 7).

The kit answers for ENTITY (no counters beyond ENTITY_SPECIFIC, so none
valid), AVB_INTERFACE 0 and the CLOCK_DOMAINs (docs/ENTITY_CONSTRUCTION_KIT.md,
"AVB interface and clock domain counters"). CLOCK_DOMAIN 0 follows the media
clock until the entity reports its lock with `notify_clock_domain_locked`, and
again after `release_clock_domain_lock(0)`; the others, up to four, count once
the entity reports them and stop at their release. Other interfaces and
domains the model has answer with none valid. Only configuration 0 is served.

The gPTP state an AVB interface reports (GET_AVB_INFO's grandmaster and domain,
GET_AS_PATH, ADP) and locks on comes from one `nanoavb::GptpStateSource`:
`nanoavb::GptpState` names the grandmaster in force (unset: none, and not
locked), whether it is this system's own clock, its domain and the path trace
(IEEE 802.1AS-2020 Clause 10.3.9.23). A source pushes each change to one
observer on the reactor thread, with the state before it; nothing polls it.

By default the source is the interface's `GptpAnnounceHandler`, a tap of the
gPTP Announces on the wire. An Announce receipt timeout makes a
grandmaster-capable entity (AVB_INTERFACE 0 priority1 below 255, IEEE
802.1AS-2020 Clause 8.6.2.1) its own grandmaster: A lost and found again is
two changes. The tap also receives the host gPTP instance's own Announces;
between the host's grandmaster and another it keeps the better in force (IEEE
802.1AS-2020 Clauses 10.3.5, 10.3.11.2.1 (a)), so the two do not flip, and
alone they count, since then the host is the grandmaster and they are the only
sign of it the lock can follow. Every reader of the grandmaster (the host, the
kit, `EntityUpkeep`, `InterfaceWatch`) reads it through `gptp_source(i)`, and
`grandmaster()` reads it without copying the state.

There is one source per AVB interface: an entity on two networks (Milan v1.3
Section 8.3.4) has a grandmaster and a path on each. A host whose gPTP stack
knows an interface's state (ptp4l's PARENT_DATA_SET, or a stack built into the
system) calls `AvbEntityHost::use_gptp_state_source(interface, source)` before
`start_control_plane` (it refuses afterwards: the sockets are open by then;
it refuses an interface not added, and a source another interface uses,
since a source has one observer; a source given in place of another is
measured from the replaced one's state),
with a `nanoavb::SuppliedGptpState` it feeds through `supply()` at the reactor
cycle's instant (`AvbEntityKit::cycle_time_ns`), or a source of its own. That
interface then reports that state alone: its grandmaster, domain and path, an
unsolicited GET_AS_PATH and GET_AVB_INFO of that interface when they change,
and its gPTP lock (a grandmaster named is locked; its Announce events no longer
drive it). The kit opens no Announce socket on it; an interface given no source
keeps its tap. Interface 0's grandmaster is the entity's (ADP, AVTP tu,
GPTP_GM_CHANGED): the first call for it drops the grandmaster the tap had in
force, so the stack's first report is no change, and no grandmaster is in force
until the stack names one. The
stack says which clock is its own (`own_grandmaster`): a boundary clock's
identity need not be the AVB NIC's. It also names this system's PTP Instance
(`clock_identity`): one clockIdentity for all of its ports (IEEE 802.1AS-2020
Clauses 8.5.2.2, 10.2.4.22), so a stack over several NICs names the one it
derived from its first, and the AVB_INTERFACE descriptor's clock_identity
reports it, with or without a readable NIC MAC (without one, the descriptor
keeps the MAC it serves) (`gptp_state_for_ptp4l` gives ptp4l's DEFAULT_DATA_SET
clockIdentity). With it the stack names that instance's port on the
interface's link (`port_number`, IEEE 1588-2019 Clause 7.5.2.3), which the
descriptor's port_number reports (`gptp_state_for_ptp4l` gives the followed
port's, as PORT_PROPERTIES_NP names it: port 2 of a ptp4l whose second port is
the AVB one); 0 leaves the descriptor's own. A stack may also name the
instance's params (`instance_params`): AVB_INTERFACE's priority1, clockQuality,
priority2 and message intervals then report them with the state's domain (IEEE 1722.1-2021
Clause 7.2.8), and without them the model's or the descriptor handler's stand.
`gptp_state_for_ptp4l` gives DEFAULT_DATA_SET's priorities and clockQuality,
read when ptp4l is found (a priority changes with a restart of ptp4l, which
the client finds), the clockQuality as GRANDMASTER_SETTINGS_NP last answered,
both as PARENT_DATA_SET notifies them while ptp4l is its own grandmaster, and
the followed port's intervals from its PORT_DATA_SET. A supplied path is complete, as the stack gives it (ptp4l's
PATH_TRACE_LIST ends with its own clock), and the kit appends nothing; only
the Announce tap's path trace gets the interface's clock appended for
GET_AS_PATH. A proxy entity's AVB info mirror reports
the mirrored device's grandmaster. A host feeding the source
from ptp4l builds each state with `gptp_state_for_ptp4l` for the port its
client follows, the interface's own (`port_interface`): the clock's
grandmaster (parentDS, IEEE 1588-2019 Clause 8.2.3), the one ptp4l follows or
its own clock while a port is MASTER and it may be grandmaster, whichever port
ptp4l follows it through, while that port is in the domain (any state but
INITIALIZING, FAULTY and DISABLED: a client-only standby in LISTENING has
it); none otherwise, and none while a client told to follow a port has not had it named
(a client told to follow none goes by any port); its PATH_TRACE_LIST as the
path, or the grandmaster then ptp4l's clock when the list is empty or refused,
an empty list held for a new grandmaster included
(a parent that sends no path trace, such as a PTPv1 grandmaster on another
port, leaves it empty: IEEE 802.1AS-2020 Clause 10.3.11.2.1 (d)), so the path
ends at the clock AVB_INTERFACE reports. It supplies only reports `ptp4l_report_settled` accepts, keeping its last
state while ptp4l is unreachable or has not yet told every port's state
(DEFAULT_DATA_SET's numberPorts), as after each fetch.
`gptp_grandmaster_source = "ptp4l"` still
keeps the tap: it follows the grandmaster ptp4l names by the same rule
(`ptp4l_names_grandmaster`, `GrandmasterSource::followed`) and the path from that grandmaster's Announces.

AVTP tu (IEEE 1722-2016 Clause 4.4.4.7, Milan v1.3 Section 4.3.5.2) follows
the same source. A grandmaster change sets tu for 0.25 s (Milan v1.3 Annex
B.1.1). While no grandmaster is known, and the entity is not its own, tu stays
set until one is: an Announce receipt timeout on an entity that cannot be
grandmaster, and, under a supplied state source, until the stack names one and
while it names none. When the entity becomes the grandmaster itself, tu clears
at once, a running window cut short, and stays clear, since its own time base
does not step: a grandmaster-capable entity whose Announces time out, or the
stack naming its own clock. Under a supplied source the host tells the kit each
`GrandmasterTransition` and the Announce handler no longer touches tu.

CRF: a CRF STREAM_INPUT hands each timestamp to its `StreamCrfFn` with the
PDU's mr bit, so the entity sees a media clock restart as a toggle (IEEE
1722-2016 Clause 10.4), and with a source generation that steps when the input
is given a stream or loses one, or the PDUs' stream_id changes; a CONNECT
repeated for the stream the input is on steps nothing. `CrfClockRecovery`
starts its estimate again on either. `start()` binds `crf_recovery()` to one
CRF input, the one an InputStream CRF clock source locates (none when that is
no CRF input; the first with no CRF clock source), unless the host bound its
own consumer there with `ListenerStreams::set_crf` before `start()`; the other
CRF inputs are the host's.
`TalkerStreams::toggle_media_clock_restart` toggles a STREAM_OUTPUT's mr from
its next AAF, AM824 or CRF PDU on, raw or float, where it stays for at least
eight PDUs (`MR_HOLD_PDUS`) before another request toggles it; it is callable
from any thread. While the CRF clock source is in force the kit restarts clock
domain 0's media clock itself once a cycle when the CRF input it follows counts
a toggled mr, an interruption or a change of stream
(`ListenerStreams::crf_media_clock_events`, IEEE 1722-2025 4.7.4.4); a host
whose talker timestamps follow another CRF input calls
`AvbEntityKit::restart_media_clock` or the toggle for those streams. A stream
reopened after a stop starts with mr clear and counts no MEDIA_RESET for it.

## Local ATDECC socket

Controllers on the same host (la_avdecc's local protocol interface,
`statusbar-atdecc-monitor --socket`) reach the
entity over an AF_UNIX datagram socket, without raw-socket privileges
(`nanoavb_local_port.hpp`).

## Streams offloaded from the kit

A talker stream's frames may be sent by something beside the stream port (a
NIC or FPGA that packetises the stream itself), from the stream's
`TalkerStreams::frame_template()` (STREAM_PORTS.md), while the kit sends none
of it. The kit keeps the stream's control state and its per-packet decisions;
that data plane follows them and reports back:

- **Gate.** `set_on_talker_gate_changed` tells each change of
  `talker_should_transmit()` on the reactor, as STREAM_START and STREAM_STOP
  count it: a reservation, STOP_STREAMING or START_STREAMING, MAAP, the grace
  running out. The data plane sends while it is open.
- **Sequence and mr.** `offload_header()` gives the stream's next sequence_num
  and mr, a pending `toggle_media_clock_restart` applied as for an AVTPDU the
  kit sends. `notify_offload_sent()` reports the AVTPDUs sent since, how many
  with tu set (at most all of them), and the next sequence_num; they are
  counted as the kit's own (`tx_counters()`, so GET_COUNTERS), run down the mr
  hold, and leave the serializer's sequence there, so the kit's own path goes
  on from it. It answers the header the next AVTPDUs carry. Both answer
  `resource_unavailable_try_again`, applying nothing, while the stream is being
  re-shaped (report again), and `no_such_device` for no stream.
- **One writer.** The thread that reports a stream must be its only writer, and
  the kit must not transmit it meanwhile: the guard the two calls try protects
  against a re-shape (`reformat_stream()`) only. The kit's own transmits do not
  all lock it (`transmit_crf_raw()` does not), and its counters are written
  without read-modify-write.
- **mr at a report boundary.** AVTPDUs counted before the data plane applied a
  new mr carry the old one. With `OffloadSent::last_mr`, the mr of the last
  AVTPDU sent, a toggle is counted once the wire carries it, and the hold runs
  down only by the AVTPDUs known to carry the new mr: none before it shows, one
  in the report where it first shows, all after. The hold may so last longer
  than `MR_HOLD_PDUS`, never less (IEEE 1722-2016 Clause 4.4.4.3 asks for at
  least). Without `last_mr` every reported AVTPDU counts with the mr last
  answered, and a toggle near a report boundary can be counted, and its hold
  run down, a report early.
- **tu.** Each header `offload_header()` and `notify_offload_sent()` answer
  carries tu at the media wake last told (`tell_wake_time()`), as the kit's
  own AVTPDUs have it.
- **Frames.** `TalkerStreams::set_on_frames_changed` tells each change of an
  open stream's template on the control thread: a Domain's VID or PCP
  (`set_vlan()`), a MAAP block's destination (`set_destination()`, from
  `MaapAddressAcquirer::publish_block`), a format once the entity's
  `set_on_stream_format_changed` hook accepted it (none for a refused format or
  the format in force). The data plane reads the template again.
- **Hooks.** None of them may throw (some are called from `noexcept`
  functions), and what each captures must outlive the kit: `stop()` closes the
  gates through `set_on_talker_gate_changed`.
- **Presentation offset.** As for the kit's own path, through
  `set_on_presentation_offset_changed`.

A listener stream may likewise be received beside the stream port, which then
receives none of it; the kit keeps the input's connection, MSRP declaration,
group membership and counters:

- **What it receives.** `ListenerStreams::set_on_input_changed` tells each
  change of the stream ID an input matches frames by (published when it
  connects, classic, or settles, Milan; zero when it disconnects, unsettles or
  stop() releases it) and of whether it discards them
  (`set_stream_stopped`, Milan v1.2 Section 5.3.8.7), on the reactor. Its
  format follows `set_on_stream_format_changed`.
- **Counters.** `notify_offload_received()` adds a `StreamInputCounts` (the
  per-packet counts `tally_stream_input_packet()` keeps, and the media lock as
  the data plane checks it) to the input's counters, so GET_COUNTERS and the
  observation-interval fold go on, and the accepted AVTPDUs and sample frames
  to its telemetry. A lock gained counts MEDIA_LOCKED, a lock lost
  MEDIA_UNLOCKED and STREAM_INTERRUPTED, except while the input is stopped or
  unbound, when it goes without an interruption (Milan v1.2 Sections 5.3.8.7,
  5.3.8.10). Any report with AVTPDUs or a lock value clears the reactor's
  pending unlock (a bind, an unbind, a silent interval), as a packet's tally
  does, and gains no lock in that report. The presentation margin statistics
  stay the kit's own path's.
- **Report cadence.** Report each input at least once an observation interval
  (1 s). At a fold a locked input counts as silent, and so stopped, when a
  report arrived and no AVTPDU did, or when no report arrived for
  `StreamInputIntervals::OFFLOAD_QUIET_INTERVALS` (2) intervals in a row; one
  slow report is no interruption.
- **Hooks.** As for talkers: `set_on_input_changed` must not throw, and what it
  captures must outlive the kit, since `stop()` releases every input through it.

## Notes on the kit's event wiring

- A stream streams only while declaring its Talker Advertise (Milan v1.2
  Section 5.3.7.3): a Listener still registered for a withdrawn stream (in its
  re-declare hold, or with the control plane down) opens nothing. When the
  stream declares again, the gate re-learns the listener state from the live
  registration, since a withdraw forgot it and a registration that stayed in
  place raises no fresh MSRP event.
- A settled Milan input joins its stream's VID with MVRP (Milan v1.2 Section
  4.4.1) and holds it on the NIC's VLAN filter (docs/SHAPER.md): the probe
  answer's VID, or with none (0) the matched Talker Advertise's once it is
  registered. The kit records the VID each input joined and leaves that one,
  so the join count stays balanced. The Milan MSRP Listener declaration is
  made only once the talker's attribute is registered on the destination and
  VLAN the probe answer named (any VLAN for 0); one on another VLAN is
  ignored. The MSRP participant keeps the registered attribute when an Lv
  names another destination or VLAN for its StreamID; a join with another
  value is adopted (a talker that moved), so two talkers declaring one
  StreamID on two VLANs at once is not told apart.
- Every backend counts multicast memberships per socket
  (PACKET_ADD_MEMBERSHIP) and drops them when the port closes, so each join
  has one leave: a pre-joined group is left when its input's kind changes, a
  connection's group when it disconnects or a repeated connect names another,
  and stop() releases each input's connection (its group left) before the
  closing port drops the pre-joined rest.
  stop() then drops the inputs' connections, after the bindings are saved: a
  Milan input is unbound, a classic input disconnected with its fast-connect
  goal kept. The next start() reloads the saved bindings and reconnects them
  through the connect path, which joins the group, declares the Listener and
  joins the VID.
- A binding change (bound, rebound, unbound, its controller or started state)
  is saved once the reactor pass that made it is done, after the ACMP response.
- Until a talker's address is valid the stream has no destination address:
  the configured static default must not reach a listener (CONNECT_TX and
  PROBE_TX answer TALKER_DEST_MAC_FAIL, GET_TX_STATE and GET_STREAM_INFO show
  zero), or the listener would join a group the talker never streams to. A
  stream also waits for its MAAP address before declaring, since a pre-MAAP
  destination would not match the address ACMP hands the listener. (An IEEE
  1722.1 talker answers such a CONNECT_TX as its state machine does.)

## See also

- [`ENTITY_CONSTRUCTION_KIT.md`](ENTITY_CONSTRUCTION_KIT.md) - the kit's design and build order
- [`PERSISTENT_STATE.md`](PERSISTENT_STATE.md) - the state file
- [`MILAN_TALKER.md`](MILAN_TALKER.md), [`MILAN_ACMP.md`](MILAN_ACMP.md) - the Milan stream paths
- [`SHAPER.md`](SHAPER.md) - talker traffic shaping and the listener VLAN
- [`STREAM_PORTS.md`](STREAM_PORTS.md) - the frame transport
- [`NANOAVB_ARCHITECTURE.md`](NANOAVB_ARCHITECTURE.md) - the entity stack underneath
