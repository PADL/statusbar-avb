# AEM entity models (declarative)

Declarative JSON descriptions of the AVB entities' IEEE 1722.1 AEM descriptor models.
They are compiled to the binary `.aem` descriptor-storage blob the entities load at
startup, by the pure-stdlib Python tool:

```
python3 ../python/aemxml/aemxml_tool.py json2bin dual.json dual.aem
```

The same tool also converts to/from AEMXML (`json2xml`, `xml2json`, `xml2bin`) — AEMXML
being the interchange format other ATDECC controllers read and write — so these models are
portable, not a private schema. `../python/aemxml/model.py` is the underlying Python AEM model (IR) that
all three front-ends (JSON, AEMXML, direct Python) feed.

## Variables

String values in a model may reference build-time variables as `${name}`, supplied with
repeatable `--set name=value` options:

```
python3 ../python/aemxml/aemxml_tool.py json2bin tone.json tone.aem --set version=1.8.0
```

A model that references an unset variable fails to compile (the error names the variable
and its JSON path), so a `${...}` can never silently reach the wire. A string that is
exactly one reference takes the value with JSON type coercion (`--set nch=8` +
`"channels": "${nch}"` → the number 8); embedded references splice as text
(`"jdk-${site}"`); `$${` escapes a literal `${`. Typical use: `"firmware": "${version}"`
stamped by the build so the blob's ENTITY descriptor matches the package version.

## Models

| File | Shape | Entity |
|------|-------|--------|
| `bridge.json` | 1 AM824 in + 1 out | `AvbEntityAm824IO` |
| `dual.json` | 2 in (AM824, AAF) + 3 out (AM824, AAF, CRF) | `AvbEntityAudioIO` |
| `audio-aaf.json` | 2 in (AAF, CRF) + 2 out (AAF, CRF), 96 kHz: `dual.json` with no AM824 stream, one stream port each way, clock sources Internal and the CRF input. The model the Milan tests ran on | `AvbEntityAudioIO`, run with `--descriptor-storage` naming `entity_audio_aaf.bin`: the `audio-aaf` kind of `statusbar-avb-entity` |
| `audio-tones-aaf.json` | 3 in (AAF, AAF, CRF) + 2 out (AAF, CRF): `audio-aaf.json` with a frequency, a gain and a mute CONTROL for each of the eight tones of its AAF output, a control block of the host's readings (the temperatures and the usage of the CPUs, each one read-only array CONTROL), a second AAF input whose stream port has static mappings (both below), and its own model name | `AvbEntityAudioIO` with `entity_audio_tones_aaf.bin`: the `audio-tones-aaf` kind |
| `audio-tones-aaf-48k.json` | 3 in (AAF, AAF, CRF) + 2 out (AAF, CRF): `audio-tones-aaf.json` at 48 kHz | `AvbEntityTones` with `entity_audio_tones_aaf_48k.bin` |
| `audio-tones-aaf-48k-mac.json` | 2 in (AAF, CRF) + 2 out (AAF, CRF): `audio-tones-aaf-48k.json` without its Milan AAF input; the AAF input left has static mappings (below) | `AvbEntityTones` on the NUCLEO-H753ZI (the `zephyr` repository's `tones_entity`) |
| `tone.json` | talker, 3 out (AM824, AAF, CRF) + a CRF clock input | `AvbEntityToneGenerator` (All) |
| `tone-aaf.json` | talker, 1 out (AAF) + a CRF clock input | ToneGenerator (AafOnly) |
| `tone-aaf-crf.json` | talker, 2 out (AAF, CRF) + a CRF clock input | ToneGenerator (AafCrf) |
| `am824-aaf-bridge.json` | 3 in (AM824, AAF, CRF) + 3 out (AM824, AAF, CRF), 96 kHz; clock sources Local (default), the AM824 input and the CRF input | `AvbEntityAm824AafBridge` (`statusbar-avb-am824-aaf-bridge`): AM824 in to AAF out, AAF in to AM824 out |
| `am824-aaf-bridge-mac.json` | the bridge model with a static AUDIO_MAP on the AM824 input port; the AAF input port's mappings stay dynamic; its own entity model ID, `70:b3:d5:ff:fe:ed:c0:05` | `AvbEntityAm824AafBridge`, for a Mac (below) |
| `am824-aaf-bridge-redundant.json` | the bridge model on two AVB interfaces (Milan v1.3 Section 8): its AAF and CRF outputs and inputs each with a copy on AVB_INTERFACE 1, the two of a pair naming each other in redundant_streams, each mapping and clock source of one mirrored on the other; run with `interface_1`; entity model ID `70:b3:d5:ff:fe:ed:c0:06` | `AvbEntityAm824AafBridge`, sending each output's audio on both interfaces and taking each input's from whichever network has it |
| `am824-to-aaf-48k.json` | 3 in (AM824, AM824, CRF) + 3 out (AAF, AAF, CRF), 48 kHz; clock sources Local, AM824 Input 1 (default), AM824 Input 2 and the CRF input; static AUDIO_MAPs on both AM824 input ports (below) | `AvbEntityAm824AafBridge` with `entity_am824_to_aaf_48k.bin`: AM824 Input 1 to AAF Output 1 and Input 2 to Output 2, sixteen channels, the `am824-to-aaf-48k` kind |
| `crf-generator.json` | talker, 1 out (CRF); clock sources Local, gPTP, system time and IEEE 1588 PTP | none yet: a dedicated media clock reference (Milan v1.3 Table 7.3) |
| `simple_stereo.json` | 2-ch stereo AM824 in + out | the `descriptor_storage_cross_check` fixture |

## Two AAF inputs: one Milan, one with static mappings

`audio-tones-aaf.json` has two AAF stream inputs, each with a stream port
and eight clusters of its own, and its CRF input after them:

| STREAM_INPUT | Name | Formats | STREAM_PORT_INPUT | Mappings |
|---|---|---|---|---|
| 0 | `StreamInputAAF` | AAF 96 kHz, up to 8 channels | 0, clusters `Input 1` to `Input 8` | dynamic: no AUDIO_MAP, as Milan v1.3 5.3.3.7 has it; a controller sets them with ADD_AUDIO_MAPPINGS |
| 1 | `StreamInputAAFStatic` | AAF 96 kHz, 8 channels | 1, clusters `Static Input 1` to `Static Input 8` | static: one AUDIO_MAP, channel *k* of the stream to cluster *k*; ADD_AUDIO_MAPPINGS is answered NOT_SUPPORTED |
| 2 | `StreamInputCRF` | CRF | | |

The first is the input of `audio-aaf.json`, unchanged. The second is for a
controller that reads a listener's channels from static maps alone, as a Mac
does, and cannot use an input whose mappings are dynamic.

The second input is not a Milan input, in two rules: its port has an
AUDIO_MAP (5.3.3.7: "The STREAM_PORT_INPUT descriptors shall not have any
attached AUDIO_MAP descriptors"), and it lists one channel count where 6.5
has an input list all five. Its eight static mappings take every channel of
its one format, and a format of fewer channels would leave some of them
naming channels the stream no longer has. `verify_models.py` lets the model
through by naming that input (`STATIC_INPUT_MODELS`); every other Milan rule
holds for the model.

The two inputs are separate in the model and in the entity: each has its
own clusters, both can be connected at once, and each is received on its
own. The model does not say that only one of them is meant to be used at a
time. AEM has no way to say that of two stream inputs of one configuration.

`audio-tones-aaf-48k-mac.json` is for a small board, which has the time to
mix one AAF input and little to spare with two. It keeps the static input
alone, as STREAM_INPUT 0, so a Mac can use it. With no Milan AAF input it is
not a Milan listener for audio: a controller cannot change which channel
goes where. `audio-tones-aaf-48k.json` has both inputs.

## Host readings

`audio-tones-aaf.json` gives the configuration one control block, `Host`
(CONTROL_BLOCK 0, symbol `host`), which holds two read-only CONTROL
descriptors that show what the host says of itself:

| CONTROL | Name | Symbol | Control type | Value | Range | Default |
|---------|------|--------|--------------|-------|-------|---------|
| 1 | `Temperature: SoC, RP1` | `temperature_k` | TEMPERATURE (IEEE 1722.1-2021 7.3.5.13) | ARRAY_INT16 of two items, tenths of a kelvin: the processor, then the I/O controller | 2731 to 3581 (273.1 to 358.1 K, about 0 to 85 degrees Celsius), step 1 | 3231 (323.1 K) |
| 2 | `CPU Usage: CPU 1 to CPU 4` | `cpu_usage_percent` | `70-B3-D5-ED-C0-00-00-02`, the vendor type `JDKS_CPU_USAGE` (`statusbar/atdecc/atdecc_jdks.hpp`) | ARRAY_INT16 of four items, tenths of a percent: item *n* is the kernel's `cpu<n>` | 0 to 1000 (0 to 100.0 %), step 1 | 0 |

Each reading is one control of an array value type (7.3.6.2.3): its items
share one minimum, maximum, step, default and unit, and a GET_CONTROL
carries them one after another. An array has one string reference for all its
items, which the model leaves at NO_STRING: the control's name and
description say what the items are, in their order.

The items are whole numbers, and their units say what scale they are in: a
unit is a code and a power of ten the number is multiplied by (7.3.3). Both
controls have `"unit_multiplier": -1`, so 3426 on the wire is 342.6 K and 471
is 47.1 %. A controller that applies the multiplier shows a tenth; one that
does not shows the whole number.

The block is the configuration's because the readings act on no signal: its
signal source and the controls' are INVALID, and its final_control_index is
0, which 7.2.33 has for a block with no internal signal chain.

The entity kit reads the sensors once a second
(`statusbar/avb_entity/avb_entity_host_sensors.hpp`):

- A temperature is the `temp1_input` file of a hardware monitor, a directory
  of `/sys/class/hwmon` found by the name its `name` file holds, since the
  kernel numbers the directories anew at each boot. On a Raspberry Pi 5 the
  processor's is `cpu_thermal` and the I/O controller's is `rp1_adc`.
- The CPU times come from `/proc/stat`. A usage figure is the share of the
  time since the reading before that the CPU was not idle.

Each item is the nearest whole number of the control's scale, a tenth here.
A reading in which any item changed is told to the registered controllers
with one unsolicited GET_CONTROL response that carries every item, the form
7.5.2 gives for a read-only object. A SET_CONTROL of a reading is answered
NOT_SUPPORTED.

A temperature may be shown beyond the control's range: 7.3.5.13 has a
controller take that as the sign of a problem. The range here ends at about
85 degrees Celsius, where a Raspberry Pi 5 throttles its CPU.

An item the entity could not read keeps the number it had, and no number
stands for "not known". The control says so instead: while any item of the
latest reading was not read, its descriptor is served with the u bit of
`control_value_type` set, which 7.3.6.1 has for a value that "is not known
or does not yet exist", and without the bit once every item was read. An
item is not read when its sensor is missing or holds no temperature, when
the configuration names no sensor for it, when the host has no CPU for it,
and, for the usage, at the first reading, which has none before it to
measure from. The bit is the running entity's: the model does not author it,
so the blob and the entity model ID are the same with a sensor as without.
A GET_CONTROL carries values alone, so a controller finds the bit by reading
the descriptor, and nothing tells it when the bit changes; the items that do
change are told as always.

The options are `sensors.hwmon` (the directory of the monitors),
`sensors.temperatures` (the monitors' names in the items' order,
`cpu_thermal,rp1_adc` by default), `sensors.cpu_times` and
`sensors.period_ms`.

Any model may have these two controls, with as many items as it wants shown
and in the scale it wants: the kit fills the items a control has, the first
sensors named or the first CPUs, in the scale the control's own units give,
and reads nothing for a model that has neither symbol. A control under one of
the symbols that is not an ARRAY_INT16 is left as the model has it.

The Raspberry Pi 5 has a third temperature, of its power management IC,
which the kernel does not show as a file: the firmware answers for it over
its mailbox device, to root. The model has no item for it.

## Tone controls

`audio-tones-aaf.json` has twenty-four CONTROL descriptors for its tones,
CONTROL 3 to 26 after IDENTIFY and the two host readings above, three for
each tone the entity plays on its output, tone *n* (1 to 8) being channel
*n* of the AAF stream output:

| CONTROL | Name | Symbol | Control type | Value | Range | Default |
|---------|------|--------|--------------|-------|-------|---------|
| 3*n* | `Tone n Frequency` | `tone_<n>_frequency_hz` | FREQUENCY (IEEE 1722.1-2021 7.3.5.66) | one LINEAR_FLOAT, hertz | 20 to 20000, step 1 | 999 + *n*: 1000 for tone 1 up to 1007 for tone 8 |
| 3*n* + 1 | `Tone n Gain` | `tone_<n>_gain_dbfs` | GAIN (7.3.5.5) | one LINEAR_FLOAT, dBFS, the tone's peak level | -100 to 0, step 0.1 | -20 |
| 3*n* + 2 | `Tone n Mute` | `tone_<n>_mute` | MUTE (7.3.5.3) | one LINEAR_UINT8, no unit | 0 (unmuted) or 255 (muted) | 0 |

The three controls of a tone are grouped in a CONTROL_BLOCK named for it,
`Tone 1` to `Tone 8` (CONTROL_BLOCK 1 to 8, symbols `tone_1` to `tone_8`), so
that a controller shows a tone as one thing: IEEE 1722.1-2021 7.2.33 has a
control block "group a functional set of Controls together". The eight
blocks are the audio unit's, since a tone's signal is made and stays inside
the unit: the hierarchy is CONFIGURATION, AUDIO_UNIT, CONTROL_BLOCK,
CONTROL. The unit names its blocks with `number_of_control_blocks` and
`base_control_block`, and a tone's three controls are its block's alone,
reached through the block's `base_control` and `number_of_controls`.

Each owner counts what it owns itself and nothing beneath that. The
configuration's descriptor_counts (7.2.2, "the counts of the top level
descriptors") say one CONTROL, IDENTIFY, and one CONTROL_BLOCK, the `Host`
block; the audio unit has eight blocks and no control of its own. The
configuration's own come first in each run of indexes, so its block is
CONTROL_BLOCK 0 and the tones follow it:

```
CONFIGURATION 0            counts: CONTROL 1, CONTROL_BLOCK 1
  CONTROL 0                  Identify
  CONTROL_BLOCK 0 "Host"
    CONTROL 1                  Temperature: SoC, RP1
    CONTROL 2                  CPU Usage: CPU 1 to CPU 4
  AUDIO_UNIT 0               number_of_control_blocks 8, base_control_block 1
    CONTROL_BLOCK n "Tone n"   n = 1 to 8
      CONTROL 3n                 Tone n Frequency
      CONTROL 3n + 1             Tone n Gain
      CONTROL 3n + 2             Tone n Mute
```

A CONTROL_BLOCK holds controls and cannot hold another block, so there is
no one descriptor for the eight tones together; a controller that wants them
under one heading makes it from their names.

The model also says how a tone's signal runs, in the signal source fields of
the descriptors it passes (`signal_type`, `signal_index`). Read from the
stream back to the oscillator, for tone *n*:

```
STREAM_OUTPUT 0 (aaf_out), channel n-1
  AUDIO_MAP of STREAM_PORT_OUTPUT 0: stream 0 channel n-1 = cluster n-1 channel 0
    AUDIO_CLUSTER "Output n"     signal: CONTROL_BLOCK n
      CONTROL_BLOCK "Tone n"     final_control_index: the mute; signal: AUDIO_UNIT 0
        CONTROL "Tone n Mute"        signal: CONTROL "Tone n Gain"
        CONTROL "Tone n Gain"        signal: CONTROL "Tone n Frequency"
        CONTROL "Tone n Frequency"   signal: AUDIO_UNIT 0
```

The frequency control stands for the oscillator. Its signal and the block's
are the audio unit's, which is what IEEE 1722.1-2021 has for "a signal which
is sourced internally from the Unit". A cluster that takes a control block
as its source takes the output of the block's final control.

Each of the three stages of the path also declares a latency: the
oscillator, the gain and the mute. The numbers are placeholders, the time
of one sample at 96 kHz, 10417 ns, for every stage, put there so that the
latency fields hold values a controller can read. Nothing was measured, and
the entity does not delay a tone by them. The output cluster is not a stage
and adds nothing of its own.

| Descriptor | Field | Value | What the field is (IEEE 1722.1-2021) |
|------------|-------|-------|--------------------------------------|
| CONTROL `Tone n Frequency` | `block_latency` | 10417 ns | from the output of the control's source to its own output (7.2.22); the oscillator, whose source is the unit |
| CONTROL `Tone n Gain` | `block_latency` | 10417 ns | the same, from the frequency control's output |
| CONTROL `Tone n Mute` | `block_latency` | 10417 ns | the same, from the gain control's output |
| AUDIO_CLUSTER `Output n` | `block_latency` | 0 | from the output of the cluster's source, the block's mute, to the IEEE 1722 timing reference plane (7.2.16) |
| AUDIO_CLUSTER `Output n` | `path_latency` | 31251 ns | from the far end of the signal path to the timing reference plane (7.2.16): the three stages added up |

A CONTROL_BLOCK has no latency field of its own (7.2.33); what a block adds
is what its controls say. `control_latency` and `reset_time` of the tone
controls stay zero, as do the latency fields of the stream input ports'
clusters and of the controls no signal passes.

`AvbEntityAudioIO` binds the three symbols of each of its first eight tones
(`statusbar/avb_entity/avb_entity_tone_controls.hpp`). A tone that has a
control starts at the value the control holds in the model, and a
SET_CONTROL moves it while it plays, at the entity's next packet. The
oscillator is a simple one: a new frequency starts the tone again at the
phase it began with and a new level is in force at once, so either may be
heard as a click. A muted tone is silent and keeps its frequency and its
gain, a SET of either while it is muted included: it plays with them when it
is unmuted. A value outside the control's range is answered
BAD_ARGUMENTS, as is a frequency at or above half the sample rate or a level
above 0 dBFS whatever the range says.

What a controller set is kept: the entity saves the value of each tone
control in its state directory, at most once a second however fast the
values come, and each tone starts at its saved values after a restart
("Control values across a restart" in `docs/ENTITY_CONSTRUCTION_KIT.md`). A
control nobody has set starts at its model's default.

The eight tones are made together. The oscillator's sample type is two
vectors of four floats (`ToneFrame`), and its coefficient and state are of
that type, so one multiply and one subtract make a sample of all eight.

A tone whose model has no such control, or one that is not a single
LINEAR_FLOAT value in hertz or in dBFS, plays `tone.freq_hz` at
`tone.amplitude` as every tone did before; the tool's banner says how many
controls it bound and how many it left out. To set one from another unit:

```
statusbar-aem-control --interface=eth0 --target-entity-id=<entity> --descriptor-index=1 --set=440
statusbar-aem-control --interface=eth0 --target-entity-id=<entity> --descriptor-index=2 --set=-12
```

## Source of truth

These JSON files are the **single source of truth** for the shipped `.aem` blobs.
`statusbar/tools/CMakeLists.txt` generates the runtime `entity_*.bin` blobs from them at
build time via `aemxml_tool.py json2bin` (`dual.json -> entity_audio.bin`,
`audio-aaf.json -> entity_audio_aaf.bin`,
`audio-tones-aaf.json -> entity_audio_tones_aaf.bin`,
`tone.json -> entity_tone.bin`, `tone-aaf.json -> entity_tone_aaf.bin`,
`tone-aaf-crf.json -> entity_tone_aaf_crf.bin`,
`am824-aaf-bridge.json -> entity_am824_aaf_bridge.bin`,
`am824-aaf-bridge-mac.json -> entity_am824_aaf_bridge_mac.bin`,
`am824-aaf-bridge-redundant.json -> entity_am824_aaf_bridge_redundant.bin`,
`am824-to-aaf-48k.json -> entity_am824_to_aaf_48k.bin`). They are declarative, editable without
recompiling, and able to express arbitrary entities (Mixer/Matrix/Selector/Splitter
descriptors included). Because the generator is host Python, cross builds need no
build-host-runnable generator binary. The C++ `DescriptorStorage` *parser*
(`statusbar/atdecc`) is the runtime consumer.

(The retired C++ generator, `aem_entity_blob_tool.cpp` with five hardcoded model shapes,
was kept during the migration as a CONTENT-parity reference until every model was proven
byte-equivalent at the descriptor level, then deleted.)

## Milan models

Every model here keeps the Milan v1.3 descriptor rules that a model decides
(section 5.3.3), and `verify_models.py` fails a model that breaks one. The
exceptions are the bridge's Mac-compatible variant and the 48 kHz bridge,
which break one rule on purpose, on their AM824 inputs alone (see "The
Mac-compatible bridge model" below):

| Rule | In the model |
|---|---|
| An AUDIO_CLUSTER has one channel (5.3.3.8) | a stream port of eight channels is eight clusters of `"channels": 1`, and the maps of an output port pair stream channel *i* with cluster *i*, `cluster_ch` 0 |
| A channel of a Stream Output has one static mapping at most (5.3.3.9) | each output port's maps name its own stream: port 0 maps stream 0, port 1 stream 1 |
| A Stream Port Input has no AUDIO_MAP (5.3.3.7, 5.3.3.9) | an entry of `input_ports` has `clusters` and no `maps`: its mappings are dynamic. The entity gives each port its first mappings when it starts, cluster *i* from channel *i* of the stream input of the port's index, and a controller changes them with ADD_AUDIO_MAPPINGS and REMOVE_AUDIO_MAPPINGS |
| A STREAM_INPUT's buffer_length is at least 2.126 ms (5.3.3.4) | `"buffer_length": 2126000` (nanoseconds) on every entry of `streams_in`; left out, the field is 0 |
| An AVB_INTERFACE has GPTP_SUPPORTED and SRP_SUPPORTED (5.3.3.5) | both in `avb_interfaces[].flags` |
| A Stream Input that lists the Base format at a rate lists it for 1, 2, 4, 6 and 8 channels (6.5) | one entry of `formats` with `"up_to": true` beside the `format` the input starts on (below) |
| A stream's `format` is one its `formats` describe (5.3.3.4) | follows from the two keys; a `formats` list that leaves the `format` out fails the model |
| An AAF Media Talker has a CRF Media Clock Input in each clock domain (7.2.2) | every model with an AAF output has a `streams_in` entry in the Milan Clock Reference Format, `"format": "0x041060010000BB80"` |
| An AAF Media Listener with two or more AAF inputs in a clock domain has a CRF Media Clock Input and Output there (7.2.2, 7.2.3) | no model has two AAF inputs; one that gains a second needs both |
| Each CRF input is one CLOCK_SOURCE, an INPUT_STREAM located at that STREAM_INPUT, and a configuration with a stream output has an INTERNAL one (5.3.3.6) | `clock_sources`: `"type": "INPUT_STREAM", "location_type": 5, "location_index": <the input>` beside the `"INTERNAL"` entry, both in the clock domain's `sources` |
| gPTP as a media clock source is an EXTERNAL CLOCK_SOURCE with no flags, located at a TIMING that is SINGLE with one PTP_INSTANCE; that instance is GRANDMASTER_CAPABLE with one PTP_PORT on AVB_INTERFACE 0; the configuration has one AVB_INTERFACE (5.3.3.12 to 5.3.3.14, 7.5) | `crf-generator.json` has it; see "gPTP as a media clock source" below |

### The Mac-compatible bridge model

A Mac (Audio MIDI Setup) sends audio to a listener only through static
AUDIO_MAPs on its stream port inputs, and reads no dynamic mappings. Milan
v1.3 5.3.3.7 and 5.3.3.9 forbid static maps there, so the default bridge
model gives a Mac nothing to send to. `am824-aaf-bridge-mac.json` gives the
AM824 input port a static map, stream channel *n* to cluster *n*, and keeps
the AAF input port's mappings dynamic. AM824 is not a Milan format and
Milan controllers do not connect it, so a Milan controller sees the AAF
side as it does on the default model.

The variant has its own entity model ID, since a controller keeps a model
it has read by that ID: the entity derives the ID from the model it loads,
with nothing to set. `verify_models.py` holds it to every Milan rule but
the one on input port maps, and to that one too for any port with a static
mapping of a stream that is not AM824. To run it, uncomment the line in
`/etc/statusbar-avb/am824-aaf-bridge.toml` that names
`entity_am824_aaf_bridge_mac.bin`.

`am824-to-aaf-48k.json` has static maps on both its AM824 input ports for the
same reason. It has no AAF input, so it has no port a Milan controller would
map, and no second variant without the maps.

### gPTP as a media clock source

A clock domain that can follow gPTP says so with four descriptors (Milan
v1.3 7.5). In a model they are a clock source and two more keys of the
configuration:

```json
"clock_sources": [
  { "name": "Internal", "type": "INTERNAL" },
  { "name": "gPTP", "symbol": "gptp_clock", "type": "EXTERNAL",
    "location_type": "TIMING", "location_index": 0 }
],
"timing": { "localized_description": { "en-US": "gPTP" } },
"ptp_instance": {
  "flags": ["GRANDMASTER_CAPABLE"],
  "ptp_port": { "port_number": 1, "type": "P2P_LINK_LAYER",
                "avb_interface": 0, "profile_identifier": "00-80-C2-00-01-00" }
}
```

- `location_type` takes a descriptor type's name or its number.
- `timing` (or `timings`, an array) is a TIMING descriptor: `algorithm`
  is SINGLE unless given, and `ptp_instances` names PTP_INSTANCE 0 unless
  given.
- `ptp_instance` (or `ptp_instances`) is a PTP_INSTANCE with the PTP_PORT
  descriptors it owns in `ptp_port` or `ptp_ports`. PTP_PORT indices run
  through the instances in order.
- A model leaves `clock_identity` out. The entity reads the instance with
  its interface's clock identity, the one the AVB_INTERFACE reports. An
  instance that names a clock identity keeps it.
- `verify_models.py` holds a clock source located at a TIMING to the
  rules of the table above.

`buffer_length` says how much audio the input can hold. The entity kit
hands received samples on with their presentation time and holds none
itself, so the figure is a promise made for whatever consumes them: a
consumer that plays out has to keep 2.126 ms of room for it to be true.

The generator keeps one more rule for every model: a CONFIGURATION's
descriptor_counts list the top level descriptors only (IEEE 1722.1-2021
7.2.2, Milan v1.3 5.3.3.2). STRINGS, the stream ports, the clusters and
the maps are not counted there: each is reached from the descriptor that
owns it. A controller has to follow those owners to see them, as
`statusbar-atdecc-controller` and `statusbar-atdecc-monitor --enumerate`
do.

What a model does not decide is not authored. The entity adds
VENDOR_UNIQUE_SUPPORTED and AEM_INTERFACE_INDEX_VALID to its
entity_capabilities when it runs as a Milan device (`entity.milan`, or
`atdecc.profile = "milan13"`), and
sends the 2021 descriptor lengths under the Milan profile; see
`../docs/ENTITY_CONSTRUCTION_KIT.md`. The same blobs serve a plain
IEEE 1722.1 entity unchanged.

An AAF stream input says which channel counts it takes with one entry of
its `formats` list (6.6, IEEE 1722-2025 I.2.4):

```json
"format":  { "type": "AAF", "rate": 96000, "channels": 8, "depth": 32 },
"formats": [ { "type": "AAF", "rate": 96000, "channels": 8, "depth": 32, "up_to": true } ]
```

`format` is the format the input uses until a controller sets another.
The `up_to` entry describes every channel count from one to eight at that
rate, so a SET_STREAM_FORMAT may name any of them. `up_to` belongs in
`formats` only: a current format never has the bit. With `formats` left
out the list is the `format` alone, which is what a stream output wants:
its static mappings hold in that one format.

The data plane takes its channel count from the first stream port: the
channels of its clusters, summed.

Five ctests guard the pipeline: `statusbar/avb/aem_json_models_compile`
(`verify_models.py` — every model compiles and parses back, and keeps the rules above),
`statusbar/avb/aem_json_models_schema` (`validate_schema.py` — every model matches the
authoring schema; skips without jsonschema — `uv sync --group validate` in `../python/`,
or Debian python3-jsonschema, activates it),
`statusbar/avb/aem_descriptor_storage_cross_check` and
`statusbar/avb/aem_descriptor_storage_cross_check_tones_48k` (`descriptor_storage_cross_check.py`
— the C++ DescriptorStorage parser reads a Python-written blob and sees the same
descriptor/symbol tables, for `simple_stereo.json` and `audio-tones-aaf-48k.json`), and `statusbar/avb/aemxml_python_unit` (the aemxml unit
suite).

## Editor support (JSON Schema)

Each model's `"$schema"` key points at
[`../standards/ieee1722.1-schema/atdecc_aem.schema.json`](../standards/ieee1722.1-schema/atdecc_aem.schema.json),
so editors with JSON-Schema support (VS Code out of the box) get completion, hover
documentation, enum validation for every flag/type name, and typo detection
(`additionalProperties: false`) while authoring a model. The schema mirrors exactly what
`json_reader.py` accepts — including the dict-form `localized_description` — and the
`aem_json_models_schema` ctest keeps it from drifting.

## Localized strings

Author localized names as a `{locale: text}` dict directly at any
`localized_description` field — the string table and the per-language LOCALE + STRINGS
descriptors are generated automatically:

```json
"streams_out": [
  {
    "name": "StreamOutputAAF",
    "localized_description": { "en-US": "AAF Audio", "de-DE": "AAF-Audio" }
  }
]
```

Rules (see `tone-aaf-crf.json` for a full multi-language model):

- Every descriptor with a localized name takes the dict form: configurations, streams,
  jacks, AVB interfaces, audio units, clusters, controls, clock sources, clock domains.
- One LOCALE (plus its STRINGS descriptors) is generated per language, in order of first
  appearance; every locale has the same table layout, so one wire reference resolves in
  all of them. A language missing from some entry falls back to that entry's first-listed
  text, never an empty name.
- Identical dicts share one table slot. Slots 0 and 1 hold the entity `vendor` and
  `model` names (which may themselves be dicts), matching the ENTITY descriptor's fixed
  vendor/model string references.
- Omitting `localized_description` means NO_STRING (`0xFFFF`) — no more authoring
  `65535` by hand.
- The old forms still work when a model manages its own table: a config-level `strings`
  array with raw integer references (`offset << 3 | index`) or `{"offset": O, "index":
  I}` objects. Mixing an explicit `strings` array with dict-form localization in the same
  configuration is an error. With neither present, the table defaults to
  `[vendor, model, configuration-name]` in an `en` locale.

## Controls

CONTROL descriptors are authored with symbolic names and typed values — the
`value_details` wire payload and the descriptor's `number_of_values` are generated:

```json
"controls": [
  {
    "name": "Volume",
    "control_type": "GAIN",
    "value_type": "LINEAR_INT32",
    "localized_description": { "en-US": "Volume", "de-DE": "Lautstärke" },
    "values": [
      { "min": -60, "max": 12, "step": 1, "default": 0, "unit": "LEVEL_DB" }
    ]
  }
]
```

`control_type` takes a standard name (ENABLE, IDENTIFY, MUTE, GAIN, …, per IEEE 1722.1
Clause 7.3.4) or a hex EUI-64 for vendor types. `value_type` takes a ControlValueType
name; `read_only: true` / `unsettable: true` set the R/U flag bits. The typed `values`
form covers LINEAR_* (list of `{current/min/max/step/default/unit/string_ref}` items),
numeric SELECTOR_* (`{current/default/options/unit}`), and UTF8 (a plain string); each
value item's `string_ref` accepts the dict form. `unit` takes a UnitsCode name
(LEVEL_DB, PERCENT, …), and `unit_multiplier` the power of ten the item's numbers are
multiplied by (IEEE 1722.1-2021 7.3.3), 0 when left out: an integer item with
`"unit": "TEMPERATURE_KELVIN", "unit_multiplier": -1` holds tenths of a kelvin, 3426 for
342.6 K. The ARRAY_* types are authored with `array` in place of `values`:

```json
{ "name": "Levels", "control_type": "GAIN", "value_type": "ARRAY_FLOAT",
  "array": { "min": -60.0, "max": 12.0, "step": 0.5, "default": 0.0, "unit": "LEVEL_DB", "count": 8 } }
```

An array's items share one minimum, maximum, step, default and unit (IEEE 1722.1-2021
7.3.6.2.3). `count` is the number of items, each starting at the default; `current` gives
their values in place of it. The descriptor's number_of_values is the number of items, and
the one string reference an array has for its items is written NO_STRING.
Other value types are authored as raw hex in `value_details`.
`block_latency`, `control_latency`, `control_domain`, and `reset_time` are plain
integers. The schema completes and validates all of these names in the editor.

## Signal paths

A control, a control block and an audio cluster each say where their signal
comes from. The source is authored in one of two ways:

```json
{ "name": "Gain", "symbol": "ch1_gain", "signal": "ch1_oscillator", ... }
{ "name": "Gain", "signal_type": "CONTROL", "signal_index": 6, ... }
```

`signal` names the source by its `symbol`, which any descriptor of the same
configuration may carry. When the blob is built the symbol becomes the
source's descriptor type and index, so the reference holds when a descriptor
added elsewhere moves the indices. The source may come before or after the
descriptor that names it. A symbol that nothing has, a descriptor naming
itself, and a source of a type IEEE 1722.1-2021 does not list as a signal
source for the descriptor are refused. `signal_type` with `signal_index` gives
the same thing in numbers; the two forms are not mixed in one descriptor.
`signal_output` goes with either form (the output of a splitter or
demultiplexer, the column of a matrix).

A control, control block or cluster that gives no source reads INVALID 0.
That is what IEEE 1722.1-2021 has for a control that acts on no signal, an
IDENTIFY control say (7.2.22), and for a cluster of a stream input port
(7.2.16), so neither needs a word in the model. A cluster of a stream
output port has a source, and one whose model names none reads INVALID too:
the model has not said where its signal comes from. ENTITY, which these
fields read before, is no signal source in the standard; a model may still
write `"signal_type": "ENTITY"` to get it.

A control block names the last control of its internal chain with
`final_control`, the symbol of one of its own controls, or with the number
`final_control_index`. A descriptor whose source is the block takes the
output of that control.

A control block belongs to the configuration (`control_blocks` of the
configuration) or to an audio unit (`control_blocks` of the unit): IEEE
1722.1-2021 7.2.33 has a block group controls "within the Configuration or
Unit". The shipped models keep their blocks at the configuration:

```json
"controls": [ { "name": "Identify", "control_type": "IDENTIFY", ... } ],
"control_blocks": [
  { "name": "Tone 1", "symbol": "tone_1", "final_control": "tone_1_mute", "controls": [ ... ] }
]
```

A control authored in a block is the block's alone. The same holds for a
control authored in a unit, a port or an AVB interface: each has one owner,
which names it by a base index and a count.

The configuration's descriptor_counts count the descriptors the
configuration owns itself (7.2.2). Of CONTROLs that is the configuration's
`controls`, and of CONTROL_BLOCKs its `control_blocks`. The configuration's
own are numbered first, so a count of N is the indices 0 to N-1. CONTROL
indices then go to the controls of the AVB interfaces, of the
configuration's blocks, and of each unit with its blocks and ports;
CONTROL_BLOCK indices go to each unit's blocks, and the unit's
`number_of_control_blocks` and `base_control_block` are filled in. A unit's
`number_of_controls` counts the controls authored in the unit's `controls`
and leaves out those of its blocks.

A controller finds a control that is not counted by reading its owner. Ours
reads every counted descriptor and then, from each descriptor read, the
ones it owns, and shows a descriptor once however many times it is named,
so it reads an entity that counts every control the same way.

The conversions keep the hierarchy. `bin2json` and `bin2xml` give a block
the controls it names, inside the block, and a unit the blocks it names;
`json2xml` writes a block with its controls inside it and the
`number_of_controls` and `base_control` its descriptor has. What they
leave out is under "Known gaps" below.

An audio cluster also takes `path_latency` and `block_latency`, both in
nanoseconds. `block_latency` of a control is in nanoseconds too;
`control_latency` and `reset_time` are in microseconds. A `block_latency`
is the latency of its own stage, measured from the output of the
descriptor's signal source. A cluster's `path_latency` is of the whole path
between the IEEE 1722 timing reference plane and the path's other end, so
for a cluster of a stream output port it is the cluster's `block_latency`
and that of every stage behind it added up. The tool writes the numbers a
model gives and does not add them up itself.

## Descriptor fields that are not authored content

A handful of per-descriptor bytes are *not* authored by these models and are filled in
elsewhere:

- **AVB_INTERFACE** `mac_address`, `clock_identity`, and the gPTP BMCA parameters
  (`priority1`, `clock_class`, `clock_accuracy`, `priority2`, …, `port_number`) — filled
  at runtime from the live NIC and gPTP: where the interface's ptp4l is followed, from
  ptp4l's own DEFAULT_DATA_SET and its port's PORT_DATA_SET; otherwise the NIC's
  address, the clock identity made from it, and the gPTP defaults.
- **STREAM_INPUT/OUTPUT** the 2021 `redundant_offset` / `number_of_redundant_streams` /
  `timing` trailer-offset fields (bytes 132–137) — computed by `flatten.py` during
  serialization. `redundant_offset` is the end of the formats, 138 + 8 × N, whether or
  not there are redundant streams (IEEE 1722.1-2021 Table 7-8), and READ_DESCRIPTOR
  places it there again for the formats it serves.

## Known gaps

- **`bin2json` flattens locales**: `json_writer.py` emits a single explicit `strings`
  table and does not reconstruct the dict form, so converting a *multi-locale* blob back
  to JSON loses the per-language grouping.
- **AEMXML carries no control values**: `aemxml_writer.py` writes a control's type,
  signal source and latencies and an empty `values` element, so a model that went
  through `json2xml` or `bin2xml` has lost each control's minimum, maximum, step,
  default and unit.
- **`bin2json` writes no `localized_description`**: a descriptor's reference into the
  strings is not written back, for controls and control blocks among the rest.
- **`bin2json` writes no selector, mixer or matrix**: `json_writer.py` has no writer
  for SIGNAL_SELECTOR, MIXER, MATRIX, the splitters, combiners, multiplexers,
  demultiplexers and transcoders, or MEMORY_OBJECT. `bin2xml` keeps them.
- **`bin2json` and `bin2xml` leave an AVB interface's controls at the configuration**:
  `unflatten.py` gives a control block, a unit and a port the controls they name, and
  not an AVB_INTERFACE, a JACK or a PTP_INSTANCE.
