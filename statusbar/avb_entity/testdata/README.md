<!-- SPDX-License-Identifier: MIT -->
# Test data

## `simple2.bin`

ATDECC AEM descriptor-storage blob — a binary serialisation of an AVDECC
entity model consumed by `AvbEntityAm824IO::create` via the
`descriptor_storage_blob` configuration field. Loaded as a fixture by
`statusbar/avb_entity/avb_entity_am824_io_test.cpp`.

The blob describes a single 8-channel AM824 entity:

- 1 entity
- 1 configuration
- 1 stream input
- 1 stream output
- 1 AVB interface

These counts are asserted by the test that consumes it.

The blob is **generated externally** from an AEMXML model description; no
in-tree generator currently exists, so this file is a committed fixture.
If regenerated, the expected descriptor counts in
`avb_entity_am824_io_test.cpp` must be updated to match.

To inspect the blob, run `statusbar-descriptor-storage` (see
`statusbar/atdecc/atdecc_descriptor_storage_tool.cpp`).

## `entity_audio.bin`, `entity_audio_aaf.bin`, `entity_audio_tones_aaf.bin`, `entity_audio_tones_aaf_48k.bin`, `entity_audio_tones_aaf_48k_mac.bin`, `entity_tone.bin`, `entity_tone_aaf.bin`, `entity_tone_aaf_crf.bin`, `entity_am824_aaf_bridge_mac.bin`, `entity_am824_aaf_bridge_redundant.bin`, `entity_am824_to_aaf_48k.bin`

The shipped models of `examples/` (`dual.json`, `audio-aaf.json`, `audio-tones-aaf.json`, `audio-tones-aaf-48k.json`, `audio-tones-aaf-48k-mac.json`, `tone.json`,
`tone-aaf.json`, `tone-aaf-crf.json`, `am824-aaf-bridge-mac.json`, `am824-aaf-bridge-redundant.json`, `am824-to-aaf-48k.json`), compiled with the version the
tests expect. After a model changes, write them again from the top of the
repository and commit them with it:

```
for pair in dual:entity_audio audio-aaf:entity_audio_aaf audio-tones-aaf:entity_audio_tones_aaf audio-tones-aaf-48k:entity_audio_tones_aaf_48k audio-tones-aaf-48k-mac:entity_audio_tones_aaf_48k_mac tone:entity_tone tone-aaf:entity_tone_aaf tone-aaf-crf:entity_tone_aaf_crf \
            am824-aaf-bridge-mac:entity_am824_aaf_bridge_mac am824-aaf-bridge-redundant:entity_am824_aaf_bridge_redundant \
            am824-to-aaf-48k:entity_am824_to_aaf_48k; do
    python3 python/aemxml/aemxml_tool.py json2bin "examples/${pair%%:*}.json" \
        "statusbar/avb_entity/testdata/${pair##*:}.bin" --set version=0.0.0-test
done
```

`python/aemxml/aemxml_test.py` holds each blob of this directory that has a
model to what the model compiles to
(`test_the_committed_test_blobs_are_their_models`), so a blob left behind
by a change to its model or to the generator fails there.

## `entity_crf_generator.bin`

`examples/crf-generator.json` compiled the same way: one CRF stream
output and no audio, and a clock domain of four sources: the local
oscillator, gPTP (an EXTERNAL source located at a TIMING, Milan v1.3
7.5), the system time and IEEE 1588 PTP. No tool runs it yet; the tests
of the clock sources read it.

```
python3 python/aemxml/aemxml_tool.py json2bin examples/crf-generator.json \
    statusbar/avb_entity/testdata/entity_crf_generator.bin --set version=0.0.0-test
```

## `entity_tone_controls.bin`

The model `entity_tone_controls.json` beside it, compiled the same way:
`examples/audio-aaf.json` with tone controls other than those of
`examples/audio-tones-aaf.json`
(`avb_entity_tone_controls.hpp`), for what the audio entity does with a
control it cannot use. Tone 1 has both controls with ranges wider than a
tone can play (1 Hz to 100 kHz, up to +20 dBFS); tone 2 a LINEAR_UINT16
frequency control and a usable gain control; tone 3 a usable frequency
control and a gain control in dB where dBFS is wanted; tone 4 a frequency
control that holds 0 Hz and no gain control; tones 5 to 8 a mute control
alone: tone 5's holds 255, tone 6's is a LINEAR_UINT16, tone 7's has a
unit, and tone 8's holds 7, which is no mute. Loaded by
`avb_entity_audio_io_test.cpp`. Write it again from the top of the
repository:

```
python3 python/aemxml/aemxml_tool.py json2bin statusbar/avb_entity/testdata/entity_tone_controls.json \
    statusbar/avb_entity/testdata/entity_tone_controls.bin --set version=0.0.0-test
```

## `entity_rates.bin`

The rate model `entity_rates.json` beside it, compiled the same way: an
AUDIO_UNIT listing 48, 96 and 192 kHz, an AAF stream input and output
listing their 8-channel format at 48 and 96 kHz, a CRF stream output,
and stream ports of eight one-channel clusters without AUDIO_MAP
descriptors. It keeps the Milan v1.3 5.3.3 model rules
(`examples/verify_models.py`'s `milan_model_faults`). Loaded by
`avb_entity_kit_test.cpp` for SET_SAMPLING_RATE, and compiled into
`nanoavb_aem_fuzzer.cpp` with `#embed`. Write it again from the top of
the repository:

```
python3 python/aemxml/aemxml_tool.py json2bin statusbar/avb_entity/testdata/entity_rates.json \
    statusbar/avb_entity/testdata/entity_rates.bin --set version=0.0.0-test
```
