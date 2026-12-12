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
| `audio-tones-aaf.json` | 3 in (AAF, AAF, CRF) + 2 out (AAF, CRF): `audio-aaf.json` with a frequency, a gain and a mute CONTROL for each of the eight tones of its AAF output, read-only CONTROLs for the CPU's temperature and the usage of four CPUs, a second AAF input whose stream port has static mappings (both below), and its own model name | `AvbEntityAudioIO` with `entity_audio_tones_aaf.bin`: the `audio-tones-aaf` kind |
| `tone.json` | talker, 3 out (AM824, AAF, CRF) + a CRF clock input | `AvbEntityToneGenerator` (All) |
| `tone-aaf.json` | talker, 1 out (AAF) + a CRF clock input | ToneGenerator (AafOnly) |
| `tone-aaf-crf.json` | talker, 2 out (AAF, CRF) + a CRF clock input | ToneGenerator (AafCrf) |
| `am824-aaf-bridge.json` | 3 in (AM824, AAF, CRF) + 3 out (AM824, AAF, CRF), 96 kHz; clock sources Local (default), the AM824 input and the CRF input | `AvbEntityAm824AafBridge` (`statusbar-avb-am824-aaf-bridge`): AM824 in to AAF out, AAF in to AM824 out |
| `am824-aaf-bridge-mac.json` | the bridge model with a static AUDIO_MAP on the AM824 input port; the AAF input port's mappings stay dynamic; its own entity model ID, `70:b3:d5:ff:fe:ed:c0:05` | `AvbEntityAm824AafBridge`, for a Mac (below) |
| `am824-aaf-bridge-redundant.json` | the bridge model on two AVB interfaces (Milan v1.3 Section 8): its AAF and CRF outputs and inputs each with a copy on AVB_INTERFACE 1, the two of a pair naming each other in redundant_streams, each mapping and clock source of one mirrored on the other; run with `interface_1`; entity model ID `70:b3:d5:ff:fe:ed:c0:06` | `AvbEntityAm824AafBridge`, sending each output's audio on both interfaces and taking each input's from whichever network has it |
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

## Host readings

`audio-tones-aaf.json` gives the configuration five read-only CONTROL
descriptors after IDENTIFY, which show what the host says of itself:

| CONTROL | Name | Symbol | Control type | Value | Range | Default |
|---------|------|--------|--------------|-------|-------|---------|
| 1 | `CPU Temperature` | `cpu_temperature_k` | TEMPERATURE (IEEE 1722.1-2021 7.3.5.13) | one LINEAR_FLOAT, kelvin | 273.15 to 358.15 (0 to 85 degrees Celsius), step 0.1 | 323.15 |
| 1 + *n* | `CPU n Usage` | `cpu_<n>_usage_percent` | `70-B3-D5-ED-C0-00-00-02`, the vendor type `JDKS_CPU_USAGE` (`statusbar/atdecc/atdecc_jdks.hpp`) | one LINEAR_FLOAT, percent | 0 to 100, step 0.1 | 0 |

The entity kit reads the sensors once a second
(`statusbar/avb_entity/avb_entity_host_sensors.hpp`): the temperature from a
thermal zone's file and each CPU's times from `/proc/stat`, CPU *n* of the
model being the kernel's `cpu<n - 1>`. A usage figure is the share of the time
since the reading before that the CPU was not idle. Each reading is shown to a
tenth, and a reading that changed is told to the registered controllers with
an unsolicited GET_CONTROL response, the form 7.5.2 gives for a read-only
object. A SET_CONTROL of one of them is answered NOT_SUPPORTED.

The temperature may be shown beyond the control's range: 7.3.5.13 has a
controller take that as the sign of a problem. The range here ends at 85
degrees Celsius, where a Raspberry Pi 5 throttles its CPU. A host with no such
sensor leaves the control at the model's value. The files and the time between
readings are the options `sensors.cpu_temperature`, `sensors.cpu_times` and
`sensors.period_ms`.

Any model may have these controls: the kit shows a reading for each of the
symbols a model has, `cpu_1_usage_percent` to `cpu_16_usage_percent` among
them, and reads nothing for a model that has none.

## Tone controls

`audio-tones-aaf.json` has twenty-four CONTROL descriptors for its tones,
CONTROL 6 to 29 after the configuration's own six (IDENTIFY and the host
readings above), three for each tone the entity plays on its output,
tone *n* (1 to 8) being channel *n* of the AAF stream output:

| CONTROL | Name | Symbol | Control type | Value | Range | Default |
|---------|------|--------|--------------|-------|-------|---------|
| 3*n* + 3 | `Tone n Frequency` | `tone_<n>_frequency_hz` | FREQUENCY (IEEE 1722.1-2021 7.3.5.66) | one LINEAR_FLOAT, hertz | 20 to 20000, step 1 | 999 + *n*: 1000 for tone 1 up to 1007 for tone 8 |
| 3*n* + 4 | `Tone n Gain` | `tone_<n>_gain_dbfs` | GAIN (7.3.5.5) | one LINEAR_FLOAT, dBFS, the tone's peak level | -100 to 0, step 0.1 | -20 |
| 3*n* + 5 | `Tone n Mute` | `tone_<n>_mute` | MUTE (7.3.5.3) | one LINEAR_UINT8, no unit | 0 (unmuted) or 255 (muted) | 0 |

The three controls of a tone are grouped in a CONTROL_BLOCK named for it,
`Tone 1` to `Tone 8` (CONTROL_BLOCK 0 to 7, symbols `tone_1` to `tone_8`), so
that a controller shows a tone as one thing: IEEE 1722.1-2021 7.2.34 has a
control block "group a functional set of Controls together". The blocks are
the configuration's. A CONTROL_BLOCK holds controls and cannot hold another
block, so there is no one descriptor for the eight together; a controller
that wants them under one heading makes it from their names.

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
`am824-aaf-bridge-redundant.json -> entity_am824_aaf_bridge_redundant.bin`). They are declarative, editable without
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
one exception is the bridge's Mac-compatible variant, which breaks one rule
on purpose (see "The Mac-compatible bridge model" below):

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

Four ctests guard the pipeline: `statusbar/avb/aem_json_models_compile`
(`verify_models.py` — every model compiles and parses back, and keeps the rules above),
`statusbar/avb/aem_json_models_schema` (`validate_schema.py` — every model matches the
authoring schema; skips without jsonschema — `uv sync --group validate` in `../python/`,
or Debian python3-jsonschema, activates it),
`statusbar/avb/aem_descriptor_storage_cross_check` (`descriptor_storage_cross_check.py` —
the C++ DescriptorStorage parser reads a Python-written blob and sees the same
descriptor/symbol tables), and `statusbar/avb/aemxml_python_unit` (the aemxml unit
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
(LEVEL_DB, PERCENT, …). Other value types are authored as raw hex in `value_details`.
`block_latency`, `control_latency`, `control_domain`, and `reset_time` are plain
integers. The schema completes and validates all of these names in the editor.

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
