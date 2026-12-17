<!-- SPDX-License-Identifier: MIT -->
# AVB command-line tools

Every program the `statusbar-avb` package installs, grouped by purpose, plus
the service units, configuration files and data the package puts beside them.
This is a reference index: each tool also documents itself.

- `--help` prints usage and the full option list (generated from the tool's
  argument specs, so it never drifts). Four tools take their arguments
  another way and are marked below; each still answers `--help`:
  `statusbar-descriptor-storage` and `statusbar-gptp-ntpshm` take one
  positional argument, `statusbar-gps-ratio-tracker` space-separated
  `--flag value` pairs, and `statusbar-avtp-crypto-tool` takes
  `<command> [hex...]` and prints its command list for `--help` or no
  arguments.
- Tools built on the shared config facility additionally support shell
  `--completion=bash|zsh|fish` and a TOML config cascade
  (`--config-load=FILE`, `--config-save=FILE`, `--config-dump`, and a default
  `~/.config/<tool>/config.toml`). Every flag has the same name as a TOML key,
  so a unit file can carry its whole configuration in one `--config-load`.
- Every installed name is `statusbar-<target>` with underscores turned into
  dashes; the build applies the prefix uniformly (`statusbar_prefix_tool_names`
  in the shared CMake), so a build-tree binary has the same name as the
  installed one.
- **Platform** is `all` unless marked `Linux-only` (those depend on raw
  `AF_PACKET` sockets, PHC/`/dev/ptp0`, NTP SHM, or `PACKET_MMAP`/XDP, and are
  gated off non-Linux builds in CMake).

Examples use `eth0`; substitute your interface. Live AVB and raw-socket tools
need `CAP_NET_RAW` (plus `CAP_NET_ADMIN` for some). The Debian package's
postinst grants `cap_net_raw,cap_net_admin,cap_sys_nice,cap_ipc_lock` to every
installed `statusbar-*` ELF binary with `setcap`, so on a packaged system the
tools run unprivileged; from a build tree, run as root or `setcap` by hand.

The library code's diagnostics (the entities' state lines, gPTP and PTP
setup, grandmaster changes, the bridge telemetry, the stun and udptun
traces) go through core's logger and land on **stderr**, unbuffered, on a
terminal or in the journal. Reports a tool prints as its product (timing
and wake statistics, `--help`, the controllers' answers) stay on stdout.
A build with core's `STATUSBAR_LOGGING=OFF` compiles the diagnostics out.

---

## AVB endpoints — run a live entity

| Tool | Purpose | Platform |
|---|---|---|
| `statusbar-avb-audio-io` | Dual-format AVB entity: one AM824 and one AAF stream pair plus a CRF media clock. Streams a built-in test tone when nothing feeds it; optional inter-site UDP tunnel (`--udptun.*`). The entity the `statusbar-avb-entity` service runs. | Linux-only |
| `statusbar-avb-tones` | The tones entity, for a device with no codec: the audio-tones-aaf model's tones on its AAF outputs, a CRF output, and what its AAF inputs receive added to the tones (input channel c to output channel c, the first eight channels of each); its CRF input sets the media clock rate when a controller selects it. The `tones` kind of `statusbar-avb-entity`. | Linux-only |
| `statusbar-avb-tones-pipewire` | The tones entity again, which also plays what its stream outputs carry to a PipeWire sink, on every channel of the sink, and with `--pipewire.capture` adds what PipeWire captures to its tones. Built only with `-DSTATUSBAR_AVB_ENABLE_PIPEWIRE=ON`; the `statusbar-avb-pipewire` package holds it. See "The tones entity to a PipeWire sink" below. | Linux-only |
| `statusbar-avb-memory-map` | What the tones or audio entity holds once made from a model, part by part, as text, CSV or Markdown, and its budget check (MEMORY_BUDGET.md). Every platform. |
| `statusbar-avb-tone-generator` | Talker-only entity: 8 channels of continuous sine tones (white piano keys from C4 by default) as AAF plus a CRF media clock, or AM824 + AAF + CRF, locked to gPTP. The entity the `statusbar-avb-tone-generator` service runs. | Linux-only |
| `statusbar-avb-am824-aaf-bridge` | AM824 <-> AAF bridge, 96 kHz: an AM824 input's 8 channels out as AAF, an AAF input's (1 to 8) out as AM824, and a CRF output carrying the media clock, which follows the clock source a controller picks: the local clock (default), the AM824 input or the CRF input. The `am824-aaf-bridge` kind of `statusbar-avb-entity`. Its Mac-compatible model (`entity_am824_aaf_bridge_mac.bin`, model ID `70:b3:d5:ff:fe:ed:c0:05`) gives the AM824 input port a static AUDIO_MAP, which a Mac needs to send it audio, and keeps the AAF input's mappings dynamic; the shipped `am824-aaf-bridge.toml` holds the two lines that select it (`descriptor-storage` and `[entity] model_id`), commented out. With the model `entity_am824_to_aaf_48k.bin` it is the `am824-to-aaf-48k` kind: two AM824 inputs of 8 channels out as two AAF streams, 48 kHz, nothing the other way, CRF in and out, the media clock an AM824 input's unless a controller picks another. | Linux-only |
| `statusbar-avb-am824-io` | AVB entity: one N-ch 48 kHz AM824 listener/talker pair with a configurable DSP biquad (peak EQ). | Linux-only |
| `statusbar-avb-stereo-io` | AVB entity: one stereo 48 kHz AM824 listener/talker pair with a configurable DSP biquad (descriptors built in). | Linux-only |
| `statusbar-nanoavb` | Demonstration entity wiring the nanoavb components (ADP/ACMP/MVRP/MSRP/gPTP) under a state-machine supervisor. | all |

```sh
# The packaged entity models live in /usr/local/share/statusbar-avb/; audio-io
# and the tone generator default to them, am824-io needs one named.
statusbar-avb-audio-io       --interface=eth0
statusbar-avb-audio-io       --interface=eth0 --descriptor-storage=my_entity.bin --net.backend=xdp
statusbar-avb-tone-generator --interface=eth0 --streams=aaf+crf --tone.base_note=60
statusbar-avb-am824-aaf-bridge --interface=eth0
statusbar-avb-am824-aaf-bridge --interface=eth0 --descriptor-storage=/usr/local/share/statusbar-avb/entity_am824_aaf_bridge_mac.bin
statusbar-avb-am824-io       --interface=eth0 --descriptor-storage=entity.bin
statusbar-avb-stereo-io      --interface=eth0 --ptp.driver=linuxptp --ptp.device=/dev/ptp0
statusbar-nanoavb            --interface=eth0 --ptp.driver=system

# Compile your own model from its JSON source first:
statusbar-aemxml json2bin examples/dual.json my_entity.bin
```

`--interface` is **required** on all six (no default). `--descriptor-storage`
defaults to the packaged blob on `avb-audio-io` (`entity_audio.bin`) and the
tone generator (`entity_tone*.bin`, picked by `--streams=all|aaf|aaf+crf`) and
the bridge (`entity_am824_aaf_bridge.bin`), and is required on
`avb-am824-io`. Useful flags on the entity tools:
`--ptp.driver=linuxptp|ntpshm|system`, `--ptp.device=auto|/dev/ptpN` (`auto`, the
default: the PHC behind `--interface`, opened again under its new number when the
link comes back; a path is used as it is), `--vlan_id`,
`--entity.id`/`--entity.name`, `--atdecc.version=2016|2021` (empty, the
default, takes the profile's: 2021 under Milan, 2016 otherwise),
`--atdecc.profile=classic|milan13` and `--entity.milan` (a Milan model
answers GET_MILAN_INFO, takes `milan13` as its default profile, and under
that profile answers BIND_STREAM, UNBIND_STREAM and
GET_STREAM_INPUT_INFO_EX; `--atdecc.profile=milan13` alone does the same
for any model; see `ENTITY_CONSTRUCTION_KIT.md`), `--presentation_offset_ns` (0, the default,
takes the profile's: 2 ms under Milan, 1 ms otherwise),
`--talker_internal_latency_ns` (the entity's own share of the MSRP
AccumulatedLatency its stream outputs declare, 125000 by default; see
`ENTITY_CONSTRUCTION_KIT.md`),
`--net.backend=rawnet|mmap|xdp`
(+ `--net.xdp_queue`). `avb-am824-io` and `avb-stereo-io` also take
`--filter.freq_hz`/`--filter.gain_db`/`--filter.q`, the peak filter their
audio passes through.
`avb-am824-io` and `avb-stereo-io` take `--stream.address_mode=maap|static`
too (empty, the default, is `maap`): under `maap` the talker's address comes
from MAAP, with the same waits as below and no range file (each start draws
afresh), and the RX joins only what ACMP connects; under `static` the
talker sends to `--talker.dest_mac` and the RX also joins that group at
start, so two of the same tool hear each other with no controller.
`avb-audio-io` adds `--udptun.*` (peer/egress/listen/wcl_ns/rendezvous/max_tai_error_us),
`--tx_pcap.path`, `--gate.talker_on_listener`, `--media.*`, `--tone.*`,
`--srp.*` workarounds and `--stream.address_mode=static|maap` (empty, the
default, is `maap` under either profile; under `maap` an entity whose
MAAP socket does not open does not start, and
the first ENTITY_AVAILABLE after a Link Up waits until the MAAP block is
defended, Milan's TMR_DELAY running alongside the probing, so a listener
that discovers the entity is never told TALKER_DEST_MAC_FAIL for an
address still being probed, and a CONNECT_TX_COMMAND that comes before
the block is defended waits for it, up to 1.8 s; with
`--stream.maap_range_file=<path>` the block defended is saved there and
probed first at the next start, so a restart keeps its destination
addresses and a bridge still holding the StreamIDs does not refuse the
new Talker Advertise for tens of seconds; with no file named it is
`maap-range` in the entity's state directory). `--state.dir=<dir>`
(default `/var/lib/statusbar-avb`, made by the package) is where each
entity keeps its saved state, in `<dir>/<entity ID as 16 hex digits>/`:
see "Saved state" in `ENTITY_CONSTRUCTION_KIT.md`.
`--stream.talker_advertises_file=<path>` keeps the Talker Advertise each
stream output last declared there instead of in `talker-advertises` of
that directory (IEEE 802.1Q-2022 35.2.2.8).

`avb-tone-generator`, `avb-audio-io` and `avb-am824-aaf-bridge` take
`--interface_1=<name>` for an entity on two AVB networks (Milan v1.3
Section 8): AVB_INTERFACE 1 runs on that interface with its own gPTP,
ADP, MVRP, MSRP, MAAP, stream port, link monitor and lock timeout, and
carries the stream outputs the model puts on it, their timestamps on
that network's gPTP time from the PHC behind it (`--ptp.device_1` names
another). Its grandmaster comes from its own ptp4l's socket,
`--gptp.ptp4l_uds_1`, by default `/var/run/ptp4l-<interface_1>` (the
`gptp@<interface_1>` instance of linuxptp4avb). "Two AVB interfaces" in
`ENTITY_CONSTRUCTION_KIT.md` has what is done and what is still to come.

### The tones entity to a PipeWire sink

`statusbar-avb-tones-pipewire` is `statusbar-avb-tones` with one thing
added: the audio its stream outputs carry (the tones, with what the AAF
inputs receive added) is also played to a PipeWire sink on the host, an
HDMI output for one. With `--pipewire.capture` it also takes audio from
PipeWire and adds it to the tones (see "Capturing from PipeWire" below).
It is the same entity on the network, with the same model and options.
Its model is the 48 kHz one, `entity_audio_tones_aaf_48k.bin`, unless
another is named.

Build it with a statusbar-audio that has the PipeWire module:

```sh
# statusbar-audio:  -DSTATUSBAR_ENABLE_PIPEWIRE=ON   (needs libpipewire-0.3-dev, 1.4.0 or later)
# statusbar-avb:    -DSTATUSBAR_AVB_ENABLE_PIPEWIRE=ON
statusbar-avb-tones-pipewire --interface=eth0
statusbar-avb-tones-pipewire --interface=eth0 --pipewire.channels=8 \
    --pipewire.target=alsa_output.platform-hdmi-sound.hdmi-stereo
```

| Option | Default | Meaning |
|---|---|---|
| `--pipewire.channels` | 2 | Channels played to. The entity's channels are folded onto them: channel i is added to output i mod N at a gain of one over the most channels any output takes (1/4 for eight onto two), so every output has content and a sum cannot pass full scale. A display takes 2, 6 or 8. |
| `--pipewire.target` | empty | The `node.name` of the sink, as `wpctl inspect <id>` shows it. Empty follows the default sink. A named sink is that sink or none: while it is away nothing plays, and it plays when the sink comes. |
| `--pipewire.fill_ms` | 22 | Audio held between the entity and PipeWire. It covers a late wake of either side. |
| `--pipewire.node_name` | `statusbar-avb-tones` | The name other PipeWire programs show for the stream. |

The entity's media clock and the sink's clock are two clocks. A
rate-matched ring sits between them and steers PipeWire's resampler so
the ring holds its fill (statusbar-audio's `AUDIO_PIPEWIRE_MODULE.md`).
The entity's packets are made and sent the same whatever PipeWire does:

- With no PipeWire to reach when the program starts, it says so once and
  tries again every 5 s.
- A stream that stops is started again when the main loop next looks,
  and every 5 s after that until it starts. When PipeWire itself stops
  and comes back, the program says `the stream stopped; starting it
  again`, then `not started`, and plays again at the first try that
  finds PipeWire. For as long as that takes the ring is full and each
  packet is counted in `dropped`, and the new stream finds the ring too
  full once and starts it again: `starts` and `too full` go up by one.
- The program runs as the user whose PipeWire it plays to, or is given
  that user's runtime directory:
  `PIPEWIRE_RUNTIME_DIR=/run/user/<uid>`. Root reaches a user's PipeWire
  that way.

With `--verbose` (the default) two lines a second on standard error say
what the output is doing:

```
PipeWire output: playing  rate +12.4 ppm  fill 1058 (1049 to 1096)  starts 1 underruns 0 too full 0 dropped 0 unfolded 0
PipeWire output: an input's sample reaches the sink's device 54.0 ms after its presentation time (handover +0.000, ring 32.7, PipeWire 21.3)
```

- `rate` is the media clock's rate against the sink's clock, as the ring
  measures it. It swings by some hundreds of ppm for the first 10 to 20 s.
- `fill` is the ring's fill at the low point of the sink's cycle, in
  frames: the last, and the lowest and highest since it started.
- `underruns` and `too full` count the times the output stopped and
  started again; `dropped` counts packets the ring had no room for.
- The second line adds up the time from an input sample's presentation
  time to the sink's device: the handover (the mix delay less the
  presentation offset, fixed), the mean wait in the ring, and what
  PipeWire reports for its graph and the device's buffer. A display or a
  converter after the device adds its own, which is not in it.

#### Capturing from PipeWire

With `--pipewire.capture` the program also records from a PipeWire
source, a USB audio interface's input for one, or from what a sink
plays, and adds it to the tones of every packet at unity, before what
the AAF inputs receive is added. The entity's stream outputs carry it,
and so does its own PipeWire output. The tones stay: a controller turns
them down with the tone controls where only the captured audio is
wanted.

```sh
statusbar-avb-tones-pipewire --interface=eth0 --pipewire.capture \
    --pipewire.capture_target=alsa_input.usb-0000-00.analog-stereo
```

| Option | Default | Meaning |
|---|---|---|
| `--pipewire.capture` | off | Capture from PipeWire and add it to the tones. |
| `--pipewire.capture_channels` | 2 | Channels captured. They are spread onto the entity's eight so every one has content: channel j gets captured channel j mod N, so stereo puts left on the even channels and right on the odd. With more captured channels than the entity's, each entity channel takes the sum at a gain of one over the most any takes. |
| `--pipewire.capture_target` | empty | The `node.name` of the source, as `wpctl inspect <id>` shows it. Empty follows the default source. A named source is that source or none, as the sink is. |
| `--pipewire.capture_fill_ms` | 22 | Audio held between PipeWire and the entity. |
| `--pipewire.capture_sink_monitor` | off | Record what a sink plays in place of a source: `--pipewire.capture_target` then names the sink, and empty is the default sink. |

The capture stream is named after the playback one with `-capture`
after it (`statusbar-avb-tones-capture`). The source's clock and the
media clock are two clocks here too: a second rate-matched ring sits
between them and steers PipeWire's resampler so it holds its fill. The
capture is started, kept and tried again every 5 s as the playback is,
and the entity's packets go out the same whatever it does: while the
capture is not running each packet gets silence from it.

Two more lines a second say what the input is doing:

```
PipeWire input: capturing  rate +7.9 ppm  fill 1057 (913 to 1149)  starts 1 underruns 0 too full 0 dropped 0 unspread 0 clipped 0
PipeWire input: a sample the source's device took is in a packet made 54.0 ms later (PipeWire 21.3, ring 32.7)
```

- `rate`, `fill`, `starts`, `underruns`, `too full` and `dropped` are
  the input ring's, as for the output; `dropped` counts captured audio
  the ring had no room for.
- `unspread` counts packets whose audio the capture could not be added
  to, which should stay 0.
- `clipped` counts samples that the tones and the capture together took
  past full scale, which were clipped to it. Turn the tones or the
  source down when it climbs.
- The second line is how old a captured sample is when it goes into a
  packet: what PipeWire reports for the device's buffer and its graph,
  and the mean wait in the ring. The packet's presentation time is a
  presentation offset after that.

It comes in a package of its own, `statusbar-avb-pipewire`, so that
`statusbar-avb` depends on no PipeWire library. Build the packages with
`STATUSBAR_ENABLE_PIPEWIRE=ON ./scripts/container-build.sh`, for
statusbar-audio and then for statusbar-avb. The package adds a kind to
the selector, `tones-pipewire`, and installs:

| Path | What it is |
|---|---|
| `/usr/local/bin/statusbar-avb-tones-pipewire` | The program. |
| `/etc/statusbar-avb/tones-pipewire.toml` | The kind's configuration. A dpkg conffile. It names `eth0` as shipped: run `statusbar-avb-entity interface <name>` again after the install where the interface has another name. |
| `/usr/local/share/statusbar-avb/entities.d/pipewire.list` | The kind's line for the selector. |
| `/lib/systemd/system/statusbar-avb-node.service.d/pipewire.conf` | Has `statusbar-avb-node.service` read the file below. |
| `/etc/default/statusbar-avb-pipewire` | `PIPEWIRE_RUNTIME_DIR=/run/user/1000`: whose PipeWire the service's entity plays to. A dpkg conffile. |

On a node with no desktop, PipeWire and a session manager run for one
user with nobody logged in, and the service, which runs as root, plays
to that user's PipeWire:

```sh
sudo apt install pipewire wireplumber
sudo loginctl enable-linger <user>        # the user's PipeWire starts at boot
sudo usermod -aG audio,pipewire <user>    # the sound devices; realtime priority for PipeWire
sudoedit /etc/default/statusbar-avb-pipewire    # /run/user/<the number `id -u <user>` prints>
sudo statusbar-avb-entity set tones-pipewire
journalctl -u statusbar-avb-node -f       # the two "PipeWire output:" lines
```

As that user, `wpctl status` lists the sinks and marks the default one,
and `wpctl inspect <id>` shows a sink's `node.name` for
`[pipewire] target`.

## ATDECC — control & inspection

| Tool | Purpose | Platform |
|---|---|---|
| `statusbar-atdecc-ctl` | Scriptable controller: resolve entity names → connect/disconnect, set/get clock source and signal selector, probe RX/TX state, identify, validate models, run TOML batches, supervise connections. | all |
| `statusbar-acmp-controller` | One-shot ACMP CONNECT/DISCONNECT (RX, to the listener) or CONNECT_TX/DISCONNECT_TX (direct to the talker) to set up or tear down a stream. | all |
| `statusbar-atdecc-controller` | Interactive terminal-UI controller (ADP discovery, AEM descriptor read, ACMP connection management, SET_NAME of a stream or an entity, SET_MAX_TRANSIT_TIME of a stream output), on an interface or a local entity's ATDECC socket. | all |
| `statusbar-atdecc-monitor` | Passively monitor ADP/AEM/ACMP from a live interface, a local entity's ATDECC socket, or a pcap; optional active descriptor-tree enumeration of one target. | all |
| `statusbar-aem-control` | GET or SET one CONTROL descriptor's values on a target (`--set=` comma-separated values; omit to GET). Values are shown and taken in their unit, the wire number times the power of ten its units carry: an INT16 of 3426 in tenths of a kelvin reads 342.6. `--raw` shows and takes the wire numbers. A control whose descriptor has the u bit set reads `not known (holds …)`. | all |
| `statusbar-aem-get-counters` | Poll a target's descriptor counters (GET_COUNTERS) at an interval, printing values and deltas, each counter named by its descriptor's table: a stream input by default, `--descriptor-type` for a stream output (0x0006), the AVB interface (0x0009), a clock domain (0x0024) or the entity (0). One command is in flight at a time. A poll whose command and retry both time out is printed as unanswered and counts toward `--count`. A target not discovered within 5 seconds of the start ends the run. Exits with 2 when the target was not found or a poll had no answer. | all |
| `statusbar-aem-set-clock-source` | Discover a target and SET (default) or GET its CLOCK_DOMAIN media-clock source. | all |
| `statusbar-atdecc-mvu` | Send one Milan vendor-unique command to a target and print its answer: `milan-info` (GET_MILAN_INFO), `bind` (BIND_STREAM), `unbind` (UNBIND_STREAM), `stream-input-info` (GET_STREAM_INPUT_INFO_EX). Exits 0 for SUCCESS, 1 for another status, 2 for no response. | all |
| `statusbar-aecp-aa-analyzer` | Offline analysis of AECP Address-Access / Memory-Object firmware-upload sessions in a capture. | all |
| `statusbar-descriptor-storage` | Dump a `.aem` / `.bin` DescriptorStorage blob (configurations, descriptors, string symbols). One positional `<file>`. | all |
| `statusbar-aemxml` | Compile and convert AEM entity models (Python): `json2bin` builds the descriptor-storage blob the entity tools load from a declarative `examples/*.json` model; `json2xml`, `xml2json`, `xml2bin`, `bin2xml`, `bin2json`, `validate` (needs `lxml`), `dump`, `upgrade` (2013 → 2021 AEMXML schema) and `downgrade`. | all |
| `statusbar-aemxml-cross-check` | Python: compile a JSON model to a blob, read it back with the C++ `statusbar-descriptor-storage` reader (`--tool=` or `--build-dir=`) and check the two agree on the configuration count and every descriptor and symbol. The model is the optional positional argument, `examples/simple_stereo.json` in a source tree when none is named; `--set NAME=VALUE` gives a `${name}` reference its value, as `json2bin` takes it. | all |

`statusbar-aem-control --timeout-ms` is how long the tool waits for its
target to be discovered. Each of its two commands then has the AEM state
machine's timeout.

The controller and `statusbar-atdecc-monitor --enumerate` read an entity's
model the same way: ENTITY, its CONFIGURATION, every descriptor the
configuration's descriptor_counts list, and from each descriptor read the
ones it owns. IEEE 1722.1-2021 7.2.2 has the counts list the top level
descriptors only, so a unit's stream ports, a port's clusters and maps, a
control block's controls, a LOCALE's STRINGS and a PTP_INSTANCE's PTP_PORTs
are found through the base index and count their owner gives
(`atdecc_aem_children.hpp`). An entity that counts them as well has each
read once.

An entity says how many descriptors, streams and connections it has in
16-bit numbers, so each of these tools has limits on what it keeps. What is
past one is refused, counted and told, and what is kept stays as it is:

| Option | Default | Tools |
|---|---|---|
| `--max-descriptors-per-type` | 60000 | `atdecc-ctl`, `atdecc-controller`, `atdecc-monitor` |
| `--max-descriptors-per-configuration` | 100000 | `atdecc-ctl`, `atdecc-controller` |
| `--max-descriptors-per-entity` | 100000 | `atdecc-monitor --enumerate` |
| `--max-streams-per-entity` | 256 | `atdecc-ctl`, `atdecc-controller` |
| `--max-connections` | 4096 | `atdecc-controller`, `atdecc-monitor` |
| `--max-entities` | 1024 | `atdecc-monitor --enumerate` |

A program that uses the classes sets the same limits when it makes one:
`ControllerSimple` takes a `ControllerLimits`, `ControllerTuiApp` a
`ControllerTuiLimits` and `Enumerator` an `EnumeratorLimits`
(`atdecc_controller_limits.hpp`). The controller tells of a limit it reached
with a `LimitReachedEvent`, once for each entity and limit.

```sh
statusbar-atdecc-ctl --interface=eth0 --command=list
statusbar-atdecc-ctl --interface=eth0 --command=connect --talker=node-a:0 --listener=node-d:0 --trace
statusbar-atdecc-ctl --interface=eth0 --command=set-clock-source --entity=MyDevice --clock-domain=0 --clock-source=1
statusbar-atdecc-ctl --interface=eth0 --command=set-signal-selector --entity=MyDevice --descriptor=0 --signal-type=AUDIO_CLUSTER --signal-index=2
statusbar-atdecc-ctl --interface=eth0 --command=identify --entity=MyDevice --state=on
statusbar-acmp-controller --interface=eth0 --action=CONNECT \
  --talker-entity-id=00:11:22:33:44:55:66:77 --talker-uid=0 \
  --listener-entity-id=aa:bb:cc:dd:ee:ff:00:11 --listener-uid=1
statusbar-atdecc-controller --interface=eth0
statusbar-atdecc-monitor --interface=eth0 --show-descriptors
statusbar-atdecc-monitor --socket=/run/avb-entity/atdecc.sock --enumerate
statusbar-atdecc-monitor --pcap=capture.pcapng --enumerate
statusbar-aem-control --interface=eth0 --target-entity-id=00:11:22:ff:fe:33:44:55 --descriptor-index=1          # GET
statusbar-aem-control --interface=eth0 --target-entity-id=00:11:22:ff:fe:33:44:55 --descriptor-index=1 --set=-3.0
statusbar-aem-get-counters --interface=eth0 --target-entity-id=00:11:22:ff:fe:33:44:55 --descriptor-index=0
statusbar-aem-get-counters --interface=eth0 --target-entity-id=00:11:22:ff:fe:33:44:55 --descriptor-type=0x0024 --count=1
statusbar-aem-set-clock-source --interface=eth0 --target-entity-id=00:11:22:ff:fe:33:44:55 --clock-domain-index=0 --clock-source-index=5
statusbar-aecp-aa-analyzer --input=capture.pcapng --verbose
statusbar-descriptor-storage entity.aem
statusbar-aemxml json2bin examples/dual.json entity.bin
statusbar-aemxml dump entity.bin
```

`--socket=PATH` (monitor and controller) reaches one entity on this host
through its local ATDECC socket (an entity started with
`--atdecc.socket=PATH`) instead of
`--interface`: no raw-socket privileges, only that entity, and only its own
traffic (see NANOAVB_ARCHITECTURE.md, "Local ATDECC socket"). The tools send
an ENTITY_DISCOVER every 5 s while otherwise idle.

`atdecc-ctl --command` accepts `list`, `validate`, `connect`, `disconnect`,
`get-rx-state`, `get-tx-state`, `set-clock-source`, `get-clock-source`,
`set-signal-selector`, `get-signal-selector`, `set-name`, `get-name`,
`set-max-transit-time`, `get-max-transit-time`, `get-audio-map`,
`add-audio-mappings`, `remove-audio-mappings`, `identify`
(`--state=on|off`), `batch` (TOML `--file`) and `supervise` (`--file`,
`--watch-ms`).
`--backend=raw|avb` picks the controller's own state machines over the raw
socket (default) or, on macOS, the system AVB framework (needed to reach the
Mac's own virtual entities); `statusbar-atdecc-controller` takes the same
`--backend`.

In `statusbar-atdecc-controller` six keys type a value on the status
line, sent with Enter and dropped with Esc:

| Key | Where | What it sends |
|---|---|---|
| `n` | on a stream in the talker or listener pane | SET_NAME of that STREAM_OUTPUT or STREAM_INPUT (its object name) |
| `N` | on a stream in either pane; `n` or `N` in an entity's detail view | SET_NAME of that entity's name |
| `t` | on a stream in the talker pane | SET_MAX_TRANSIT_TIME of that STREAM_OUTPUT, in nanoseconds |
| `m` | on a stream in the talker or listener pane | GET_AUDIO_MAP of a stream port of that stream's entity: type the port's index (nothing for port 0) |
| `+` | the same | ADD_AUDIO_MAPPINGS: type the port's index, a space, and the mappings |
| `-` | the same | REMOVE_AUDIO_MAPPINGS: the same line |

A name is cut at 64 octets; an empty one is sent as it is, which an entity
that keeps its model's names takes as "the default again". A name the
entity took is read back, so the lists show it. The status line then has
the entity's answer, with the time in force when it refuses a new one
(STREAM_IS_RUNNING while the stream is running, on a Milan entity). The
same commands are `ControllerService::set_name()`, `get_name()`,
`set_max_transit_time()` and `get_max_transit_time()`, and the
`ControllerSimple` actions SetName, GetName, SetMaxTransitTime and
GetMaxTransitTime, for a program built on the controller.

For the three audio map keys the pane says which way the port faces: a
STREAM_PORT_INPUT in the listener pane, a STREAM_PORT_OUTPUT in the talker
pane. The stream under the cursor only names the entity; the port is the
one typed, since an entity may have one port for all its streams or one
for each. Mappings are written as for `atdecc-ctl` (below), so a line is
`1 1:1:0:0,1:0:1:0`: port 1, then `stream:channel:cluster:channel` with
commas between. A line that is not that is cleared and can be typed again.

The map an entity answers is shown in the right pane, one mapping a line,
what is fed and then what feeds it (`cluster 0 channel 0 <- stream 1
channel 1` for an input port). A port whose mappings fill more than one
map has the others asked for and added to the same view. After an add or
a remove the entity took, the port's map is read again, so the pane shows
the result; a refusal is on the status line with the mappings it was
about. Esc leaves the view.

The name and max transit time commands take `--entity` and:

| Command | Options | Sends |
|---|---|---|
| `set-name` | `--descriptor-type` (a name like `STREAM_OUTPUT` or an integer; `ENTITY` by default), `--descriptor` (its index), `--name-index` (an ENTITY's 1 is its group name), `--name`, or `--default-name` for an empty name | SET_NAME |
| `get-name` | the same three that name the descriptor | GET_NAME |
| `set-max-transit-time` | `--descriptor` (the STREAM_OUTPUT index), `--max-transit-time-ns` (0 asks the entity for its default) | SET_MAX_TRANSIT_TIME |
| `get-max-transit-time` | `--descriptor` | GET_MAX_TRANSIT_TIME |

Each prints the entity's answer with the name or the time it gave, the
time in force when it refuses a new one, and exits 0 only for SUCCESS. A
name longer than 64 octets is refused by the tool. It sets no bound on the
time: an entity says what it takes. `set-name` without `--name` is an
error, so that a name is not emptied by a forgotten option;
`--default-name` sends the empty name an entity takes as "the default
again".

```bash
statusbar-atdecc-ctl --interface=eth0 --command=set-name --entity=node-a --name="Stage left"
statusbar-atdecc-ctl --interface=eth0 --command=set-name --entity=node-a --descriptor-type=STREAM_OUTPUT --descriptor=1 --name=Keys
statusbar-atdecc-ctl --interface=eth0 --command=set-max-transit-time --entity=node-a --descriptor=1 --max-transit-time-ns=3000000
```

The audio mapping commands read and change the dynamic mappings of a
stream port (IEEE 1722.1-2021 7.4.44 to 7.4.46, Milan v1.3 5.4.2.26 to
5.4.2.28). They take `--entity` and:

| Command | Options | Sends |
|---|---|---|
| `get-audio-map` | `--descriptor` (the stream port's index), `--map-index` (0 by default) | GET_AUDIO_MAP |
| `add-audio-mappings` | `--descriptor`, `--mappings` | ADD_AUDIO_MAPPINGS |
| `remove-audio-mappings` | `--descriptor`, `--mappings` | REMOVE_AUDIO_MAPPINGS |

The port is a STREAM_PORT_INPUT unless `--descriptor-type=STREAM_PORT_OUTPUT`
says otherwise. A mapping is four numbers with colons between them,
`stream index:stream channel:cluster offset:cluster channel`, and
`--mappings` takes a list of them with commas between, 63 at most, which is
what one command carries. `get-audio-map` prints the port's mappings in
that same form, so what it prints can be given back to the other two:

```bash
statusbar-atdecc-ctl --interface=eth0 --command=get-audio-map --entity=node-a --descriptor=1
#   GET_AUDIO_MAP SUCCESS STREAM_PORT_INPUT 1 map 0 of 1 mappings=1:0:0:0,1:1:1:0,1:2:2:0,...
# the first two cluster channels, each from the other's stream channel
statusbar-atdecc-ctl --interface=eth0 --command=remove-audio-mappings --entity=node-a --descriptor=1 --mappings=1:0:0:0,1:1:1:0
statusbar-atdecc-ctl --interface=eth0 --command=add-audio-mappings --entity=node-a --descriptor=1 --mappings=1:1:0:0,1:0:1:0
```

An entity with more cluster channels than one response holds answers in
several maps: the line says `map 0 of N`, and `--map-index` asks for the
others. An ADD or a REMOVE prints the mappings the entity's answer
echoes, whatever its status, and each command exits 0 only for SUCCESS.
A Milan entity refuses a SET_STREAM_FORMAT that leaves out a channel a
mapping names (5.4.2.7), so an input is narrowed by removing the mappings
of the channels that go and then setting the format. The same commands
are `ControllerService::get_audio_map()` and `change_audio_mappings()`,
and the `ControllerSimple` actions GetAudioMap, AddAudioMappings and
RemoveAudioMappings; in `statusbar-atdecc-controller` they are the keys
`m`, `+` and `-` (above).

An entity may be named by its entity ID in place of its name
(`--entity=00:11:22:ff:fe:33:44:55`). The tool waits for it as it does for
a name: a command goes to the address the entity's ENTITY_AVAILABLE came
from.

Every `atdecc-ctl` command starts with an ENTITY_DISCOVER and a discovery
window (1.5 s unless `--discover-ms` says otherwise). An entity may answer
later than that: IEEE 1722.1-2021 6.2.4.2.2 has it wait a random time up to 1/5 of its valid time,
which is up to 4 s for a Milan device and 12.4 s at most. So an entity that a
command names (`--talker`, `--listener`, `--entity`, or an operation of a
`batch` file) and that has not been seen yet is waited for, until 13 s after
the start, and the command goes on as soon as it is there. `list` without
`--entity` names nothing that could be waited for, so its window is 13 s unless
`--discover-ms` says otherwise: by then every entity has answered. `supervise`
resolves its names once a pass and does not wait.

A connect or a disconnect ends on the listener's answer to the tool's
command, whatever its status. SUCCESS prints `OK`; a disconnect answered
NOT_CONNECTED prints `OK (was not connected)` and succeeds, since the sink
is not connected to that talker, which is what was asked (IEEE 1722.1-2021
Table 8-3). Any other status fails and is named, for example `FAILED:
Listener Talker Timeout`. An attempt with no answer sends the command
again, for listeners that answer only a later one; when none is answered
the tool prints `FAILED (no response after retries)`.

`--trace` on a connect or a disconnect prints what was seen of the handshake's
four messages and a verdict. With an IEEE 1722.1 listener the verdict names the
first leg that broke. A Milan listener answers the controller by itself (Milan
v1.3 5.5.2.4 and 5.5.2.5): it probes the talker after a bind, with the same two
messages, and sends the talker nothing at an unbind. The trace watches up to
1.5 s more for that probe and its answer, and its verdict then says bound or
unbound, and whether the talker has answered a probe.

## AVTP, capture & audio

| Tool | Purpose | Platform |
|---|---|---|
| `statusbar-avtp-retransmit` | Round-trip an AVTP stream (AM824/AAF/CRF) from a pcap through deserialize→serialize, writing a new pcap (wire round-trip check); can rewrite addresses, stream id, presentation offset and format on the way. | all |
| `statusbar-avtp-to-wav` | Decode an AVTP AAF or AM824/MBLA audio stream from a pcap into a 32-bit-float BWF wav. | all |
| `statusbar-pcap-dump` | Print each packet's timestamp and decoded frame from a PCAP/PCAPng file. | all |
| `statusbar-bpf-dump` | Live-capture frames of one EtherType off an interface through core's BPF reader and print the decoded contents. | all |
| `statusbar-rttest-send-avtp-tool` | Realtime-timer-driven AVTP/AAF transmitter for TSN egress testing (mmap/bpf/xdp backends, optional PTP scheduling, wake and duration histograms). | Linux-only |

```sh
statusbar-avtp-retransmit --input=in.pcap --stream-id=00:11:22:33:44:55:0001 --format=am824 --output=out.pcap
statusbar-avtp-to-wav --input=capture.pcap --output=out.wav
statusbar-pcap-dump --file=capture.pcapng
statusbar-bpf-dump --device=eth0 --ethertype=0x22f0
statusbar-rttest-send-avtp-tool --interface=eth0 --backend=mmap
```

## Timing — gPTP / PTP / media clock

| Tool | Purpose | Platform |
|---|---|---|
| `statusbar-gptp-slave` | gPTP slave-only follower daemon; disciplines to a grandmaster and reports the gPTP↔CLOCK_MONOTONIC_RAW offset and rate. | Linux-only |
| `statusbar-gptp-ntpshm` | Read the current PTP time and local offset from linuxptp's NTP SHM segment. One positional argument, the segment number (default 0). | Linux-only |
| `statusbar-ptpclient-wake` | Demonstrate precision periodic wake timing disciplined to a PTP clock; prints wake-error stats. | Linux-only |
| `statusbar-gps-ratio-tracker` | Track the frequency ratio r = switch_gPTP_rate / GPS_rate (PHC vs GPS-disciplined REALTIME) for the GPS-rate media clock. Space-separated `--flag value` arguments (`--help` lists them). | Linux-only |

```sh
statusbar-gptp-slave --interface=eth0 --profile=standard --verbose
statusbar-gptp-ntpshm 0
statusbar-ptpclient-wake --ptp.driver=linuxptp --ptp.device=/dev/ptp0 --ptp.period=1000000
sudo statusbar-gps-ratio-tracker --device /dev/ptp0 --filter kalman
```

`gptp-slave` options: `--profile=standard|automotive`, `--manual-peer-delay=<ns>`,
`--phase-jump-threshold=<ns>`, `--servo-kp`/`--servo-ki`, `--software`,
`--no-bridge` (the gPTP time bridge is kept against CLOCK_MONOTONIC_RAW, the
application's one timing reference, and its offset and rate are printed; this
turns it off), `--holdover-drift-ppb=<n>` (how fast the bridge's worst-case
error grows while no Sync arrives, default 15000), `--fixed-error-ns=<ns>`
(an error of this port's hardware and link that no measurement shows, added
to the bridge's worst-case error, default 0).

`ptpclient-wake` takes the `--ptp.*` options every PTP-timed tool takes, among
them `--ptp.spin_ns` (the busy-spin window before each wake, which a timer
keeps to half its period),
`--ptp.spin_yield_interval_ns` (the least time between two `sched_yield()`s
of that spin, 20 us by default; 0 never yields, which suits a realtime
thread alone on an isolated core) and
`--ptp.holdover_drift_ppb` (how fast the PHC link's worst-case error grows
while the PHC cannot be read) and `--ptp.fixed_error_ns` (an error of this
machine's hardware that no fit shows, added to that worst case: the PHC's
offset from its master, PHY asymmetry, timestamp granularity). Both are
figures of the hardware the tool runs on, so they are set where it is
deployed. When it stops it prints the wake-error
statistics and how much of the spin window was left at each wake; see
[PTP_WAKE_TIMING.md](PTP_WAKE_TIMING.md).

## SRP / MSRP

| Tool | Purpose | Platform |
|---|---|---|
| `statusbar-msrp-functional-test` | Offline harness: replay a pcap's peer frames through MSRP/MVRP and check the emitted PDUs and events against optional TOML expectations. | all |

```sh
statusbar-msrp-functional-test --input=capture.pcapng --peer-mac=a8:20:66:3c:f8:6e --our-mac=11:22:33:44:55:66
```

## Inter-site tunnel & NAT rendezvous

| Tool | Purpose | Platform |
|---|---|---|
| `statusbar-owlm-tool` | One-way latency measurement: stamp small UDP datagrams in the gPTP domain and track per-source latency stats; `--mode=reflect` for a remote reflector; `--csv-output`/`--bin-output` for offline analysis. | Linux-only |
| `statusbar-owlm-analyze` | Python (numpy / pandas / matplotlib): `summarize`, `plot`, `join`, `events` and `gaps` over the CSV or `.colbin` files `statusbar-owlm-tool` writes. | all |
| `statusbar-stun-client-tool` | STUN rendezvous client: REGISTER to a server, learn the reflexive address, pair with a peer, NAT keepalive. `--record` saves the session to a file and `--replay` runs such a file again. | all |
| `statusbar-stun-server-tool` | STUN rendezvous server: pair two clients in a session and return each one's reflexive and peer address. | all |

```sh
statusbar-owlm-tool --gptp-interface=eth0 --owlm-interface=eth1 --peer=10.0.0.5 --tx-interval-us=1000
statusbar-owlm-tool --gptp-interface=eth0 --peer=10.0.0.5 --tx-interval-us=1000 --csv-output=a.csv
statusbar-owlm-analyze summarize a.csv -o a.summary
statusbar-stun-server-tool --port=3478 --key=<64-hex>
statusbar-stun-client-tool --server=stun.example.com:3478 --key=<64-hex> --eui64=AA:BB:CC:DD:EE:FF:00:11
statusbar-stun-client-tool --server=stun.example.com:3478 --key=<64-hex> --eui64=AA:BB:CC:DD:EE:FF:00:11 --record=session.replay
statusbar-stun-client-tool --replay=session.replay --key=<64-hex> --verbose
```

`--record` writes the file when the client ends, by itself or on Ctrl+C or
SIGTERM; a client that is killed or crashes leaves an empty recording. A file
that is there already is refused. The recording has the session's addresses,
identifiers and packets and can be read by its owner only. The key is not in
it, so `--replay` has to be given the same key. `--replay` opens no socket. It
exits with 0 when the client did again all that was recorded, and otherwise
prints the first difference and exits with 1.

## Crypto

| Tool | Purpose | Platform |
|---|---|---|
| `statusbar-avtp-crypto-tool` | Hex-in/hex-out front end to the crypto primitives (AES, SIV/GCM-SIV, SHA/HMAC, HKDF, Ed25519/X25519, P-256 ECDSA/ECDH, ECIES, HPKE, the IEEE 1722 EECF/ESCF payloads). | all |

```sh
statusbar-avtp-crypto-tool sha256 <hex-message>
statusbar-avtp-crypto-tool aes128_encrypt <key-hex> <plaintext-hex>
```

Invoked as `<command> [hex_args...]` (not flags); `--help` or no arguments
prints the command list. Commands include `aes128_encrypt`/`aes256_encrypt`,
`aes128_siv_encrypt`, `aes256_gcm_siv_encrypt`, `sha256`/`sha512`/`sha256_hmac`,
`hkdf`/`hkdf_extract`/`hkdf_expand`, `ed25519_sign`/`ed25519_verify`,
`x25519`, `p256_ecdsa_sign`/`p256_ecdh`, `ecies_encrypt` (the IEEE 1363a-2004
triple as V||C||T), `eecf_ecc1_encrypt`/`eecf_ecc1_decrypt` (the IEEE
1722-2025 17.3.2 EECF encrypted_payload, V||T||C) and
`eecf_ecc2_encrypt`/`eecf_ecc2_decrypt` and `eecf_ecc3_encrypt`/
`eecf_ecc3_decrypt` (the HPKE-based ECC2 and ECC3 encrypted_payloads,
enc||C||T, with the 12-octet EECF header as aad; experimental, not in IEEE
1722), `hpke_x25519_keypair` (RFC 9180 DeriveKeyPair) and `escf_sign`/
`escf_verify` (the ESCF signature_value for sig 00, ECSSA_DSA_EMSA1_SHA256,
or 01, ED25519, which is experimental; see `IEEE_1722_CRYPTO_AMENDMENT.md`).

## Diagnostics

| Tool | Purpose | Platform |
|---|---|---|
| `statusbar-adp-l2send-probe` | Raw-socket ADPDU send probe (optionally `PACKET_QDISC_BYPASS`) that reads driver TX counters to localize where frames are dropped before the wire; `--listen` counts what arrives. | Linux-only |

```sh
statusbar-adp-l2send-probe --interface=eth0 --compare
```

## State-machine documentation generators

Each emits the protocol state machines as Graphviz **DOT** or **Markdown**
(pipe DOT through `dot -Tpng`/`-Tsvg`). With no `--machine` they emit all
machines; `--output-dir=DIR` writes one file per machine. The committed
`docs/sm/` tree is their output: the build's `docs-sm` target regenerates it
(Markdown plus SVG, `dot` required), and it is regenerated whenever a state
machine changes.

| Tool | State machines | Platform |
|---|---|---|
| `statusbar-atdecc-sm` | ACMP controller/talker/listener, ADP discovery, AECP AEM controller | all |
| `statusbar-avtp-sm` | AVTP MAAP (multicast address acquisition) | all |
| `statusbar-gptp-sm` | gPTP slave-role port state machine | all |
| `statusbar-srp-sm` | MRP applicant / registrar / leaveall / periodic | all |
| `statusbar-nanoavb-sm` | NanoAVB supervisor, gPTP, MVRP, ADP, ACMP, MSRP, talker/listener engines | all |
| `statusbar-stun-sm-tool` | STUN client + server-session | all |

```sh
statusbar-atdecc-sm  --format=markdown --machine=acmp_controller_sm
statusbar-nanoavb-sm --format=dot --machine=supervisor_sm | dot -Tpng -o supervisor.png
statusbar-srp-sm     --output-dir=docs/sm/srp --format=markdown   # all machines as .md
```

## What else the package installs

The Debian runtime package (`statusbar-avb`) ships, beside the binaries above:

| Path | What it is |
|---|---|
| `/lib/systemd/system/statusbar-avb-entity.service` | Runs `statusbar-avb-audio-io --config-load=/etc/statusbar-avb/entity.toml`. Shipped **disabled**; `systemctl enable --now statusbar-avb-entity` after editing the conffile. Like the two units below it is ordered after `network.target` (and `gptp.service` where there is one), not `network-online.target`: an entity needs its link, not an IP address, and on a link with no DHCP server network-online would hold it back until the wait-online services time out. `Restart=on-failure` covers an interface that is not there yet. |
| `/lib/systemd/system/statusbar-avb-tone-generator.service` | Runs `statusbar-avb-tone-generator --config-load=/etc/statusbar-avb/tone-generator.toml`. Shipped **disabled**, enabled the same way. |
| `/lib/systemd/system/statusbar-avb-node.service` | Runs the entity kind `/etc/statusbar-avb/node.conf` selects, through `statusbar-avb-entity run`. Shipped **disabled** with `ENTITY=none`; conflicts with the two units above, so a node never runs two entities. See "Choosing the entity a node runs" below. |
| `/usr/local/bin/statusbar-avb-entity` | Lists the entity kinds and selects one: `list`, `show`, `set <kind>`, `set none`. Names the network interface in every configuration: `interface <name>`. |
| `/usr/local/bin/statusbar-gps-ntp` | Points chrony at the site's GPS NTP server with a fast, filtered poll: `show`, `set <server>`, `remove`. See [The site's GPS NTP server](#the-sites-gps-ntp-server). |
| `/etc/statusbar-avb/node.conf` | `ENTITY=<kind>`: the kind `statusbar-avb-node.service` runs. A dpkg conffile. |
| `/usr/local/share/statusbar-avb/entities.list` | The selectable kinds: name, program, configuration file in `/etc/statusbar-avb/`, description. |
| `/etc/statusbar-avb/entity.toml`, `/etc/statusbar-avb/audio-aaf.toml`, `/etc/statusbar-avb/audio-tones-aaf.toml`, `/etc/statusbar-avb/tone-generator.toml`, `/etc/statusbar-avb/am824-aaf-bridge.toml`, `/etc/statusbar-avb/am824-to-aaf-48k.toml` | The entities' configuration; dpkg conffiles, so site edits survive upgrades. Every key is the tool's flag of the same name. The shipped files hold generic defaults only (`interface = "eth0"`, the packaged model, the test tone); peers, keys and CPU pinning are left commented out. |
| `/usr/local/share/statusbar-avb/entity_audio.bin`, `entity_audio_aaf.bin`, `entity_audio_tones_aaf.bin`, `entity_tone.bin`, `entity_tone_aaf.bin`, `entity_tone_aaf_crf.bin`, `entity_am824_aaf_bridge.bin`, `entity_am824_aaf_bridge_mac.bin`, `entity_am824_to_aaf_48k.bin` | The packaged AEM models, compiled at build time from `examples/*.json` by `statusbar-aemxml json2bin`; the defaults of `--descriptor-storage` on the service entities and the bridge. The `_mac` blob is the bridge's Mac-compatible model, used only when its configuration names it. |
| `/lib/udev/rules.d/60-statusbar-ptp.rules` | Makes `/dev/ptp*` world-readable so an unprivileged talker timestamps in the gPTP domain instead of falling back to the system clock. |
| `/usr/lib/python3/dist-packages/aemxml/` | The Python AEM model package behind `statusbar-aemxml`. |

The postinst grants the capabilities named at the top to every `statusbar-*`
ELF binary, reloads udev, and across an upgrade restarts each of the three
entity services (`statusbar-avb-entity`, `statusbar-avb-tone-generator`,
`statusbar-avb-node`) that was running; a stopped one stays stopped. The `-dev` package installs the headers, the static
libraries, the CMake package, this `docs/` tree (including `docs/sm/`) under
`/usr/local/share/doc/statusbar-avb/`, and `statusbar-avb-functional-test`
with its data under `/usr/local/share/statusbar-avb/functional-test-data/`:
the package's own tests that need real sockets and a real kernel, to be run on
a target (`-A` runs all of them; `STATUSBAR_FUNCTIONAL_TEST_DATA_DIR` points
it at other data). It is a different program from
`statusbar-msrp-functional-test` above. No man pages are shipped; each unit's
`Documentation=` line points at its conffile, which names the tool and its
`--help`.

---

See also: [`ENTITY_CONSTRUCTION_KIT.md`](ENTITY_CONSTRUCTION_KIT.md) for the
entity tools' configuration keys, [`OWLM.md`](OWLM.md), [`UDPTUN.md`](UDPTUN.md),
[`GPS_MEDIA_CLOCK.md`](GPS_MEDIA_CLOCK.md), the `*_STATE_MACHINES.md` docs, and
[`AEM_ENTITY_MODEL.md`](AEM_ENTITY_MODEL.md) for the concepts behind these tools.

## Choosing the entity a node runs

Every entity kind the package installs is listed in
`/usr/local/share/statusbar-avb/entities.list`; `statusbar-avb-node.service`
runs the one `/etc/statusbar-avb/node.conf` names, with that kind's own
configuration file.

```sh
statusbar-avb-entity list                 # the kinds; * marks the one selected
sudo statusbar-avb-entity set tone-generator
sudo statusbar-avb-entity set audio-io    # switch: rewrites node.conf, restarts the service
sudo statusbar-avb-entity set none        # no entity
```

`set` enables `statusbar-avb-node.service` and disables
`statusbar-avb-entity.service` and `statusbar-avb-tone-generator.service`,
which would run a second entity on the same interface. Editing `node.conf` by
hand and restarting `statusbar-avb-node.service` does the same. Each kind's
settings stay in its own file (`entity.toml` for audio-io, `audio-aaf.toml` for audio-aaf, the same program as a
Milan device with the model `entity_audio_aaf.bin`, `audio-tones-aaf.toml` for audio-tones-aaf, that entity with
the model `entity_audio_tones_aaf.bin`, whose tones have controls, `am824-aaf-bridge.toml` for the bridge, `am824-to-aaf-48k.toml` for the bridge
from AM824 to AAF at 48 kHz, `tone-generator.toml`
for the tone generator), so switching kinds keeps both. A new kind is one line
in `entities.list` and its configuration file. Another package adds its kinds
with a file of the same form beside it, `entities.d/<name>.list`, as
`statusbar-avb-pipewire` does for `tones-pipewire`.

The packaged configurations name the interface `eth0`. On a node whose
Ethernet interface has another name, one command names it everywhere:

```sh
statusbar-avb-entity interface            # the interface each configuration names
sudo statusbar-avb-entity interface end0
```

It sets the top-level `interface` of every kind's configuration file and
`PTP_INTERFACE` in `/etc/default/gptp`, where the linuxptp4avb package has
installed that file, then restarts those of `gptp.service` and the entity
units that are running. A second interface (`interface_1`) is left as it is.
On a running system the interface has to exist.

## The site's GPS NTP server

The tunnel gateway and `statusbar-owlm-tool --wire-clock=gps-tai` take
absolute time from the system clock, which chrony holds to the site's GPS NTP
server. Two sites agree as well as their system clocks do, so how chrony
polls that server matters. One command sets it:

```sh
statusbar-gps-ntp show                    # the server lines in chrony's files, and chrony's own list
sudo statusbar-gps-ntp set gps.example    # poll it sixteen times a second
sudo statusbar-gps-ntp remove             # take that line out again
```

`set` writes one line to `/etc/chrony/sources.d/statusbar-gps.sources` and has
the running chrony reload its sources; chrony is not restarted:

```
server gps.example iburst prefer minpoll -4 maxpoll -4 filter 64
```

chrony then asks the server sixteen times a second, takes the median of 64
answers and corrects the clock every four seconds. A node stamps NTP packets
in software, so one answer carries tens of microseconds of jitter, and the
median of 64 carries very little. The `filter` is what makes the fast poll
work: polled once a second without it, chrony steers on that jitter and the
clock is worse than with the slow poll. Measured on one node against its own
hardware clock, twenty minutes each:

| chrony's poll of the GPS server | Wander of the system clock (rms) | Its rate over 10 s (rms) |
|---|---|---|
| every 16 to 64 s | 15.5 us | 280 ppb |
| once a second, no `filter` | 22.0 us | 3600 ppb |
| once a second, `filter 64` | 1.7 us | 162 ppb |
| sixteen a second, `filter 64` | 0.4 us | 20 ppb |

Two nodes on one LAN that follow the same GPS server disagreed by 26 to
176 us over ten minutes with the slow poll, and by less than 8 us with the
line above.

chrony polls faster than once a second only a server that answers within
10 ms, so the server has to be on the local network. A server polled that fast
is selected about 75 s after it is added.

Where another of chrony's files already names the server, `set` says which
file and line and changes nothing: a server named twice is refused by
chrony. `set --take-over <server>` comments those lines out, keeps the file
as it was beside it (`<file>.before-statusbar-gps-ntp`), and goes on. A
server the running chrony already follows is replaced with the other sources
held offline, so the clock coasts until the server is selected again and is
not pulled to a server on the internet meanwhile. The package sets nothing at
install, since the server differs per site.
