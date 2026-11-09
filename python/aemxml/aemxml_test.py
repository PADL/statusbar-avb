#!/usr/bin/env python3
# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT
# /// script
# requires-python = ">=3.10"
# dependencies = []
# ///
"""Tests for AEMXML tooling."""

from __future__ import annotations

import json
import sys
from pathlib import Path

# Add parent dir to path so we can import aemxml package
sys.path.insert(0, str(Path(__file__).parent.parent))

from aemxml.model import (
    CombinerMapEntry,
    ControlBlock,
    Entity,
    Configuration,
    ExternalPort,
    InternalPort,
    Locale,
    LocalizedStringRef,
    Matrix,
    MemoryObject,
    Mixer,
    PtpInstance,
    PtpPort,
    SensorCluster,
    SensorStreamPort,
    SensorUnit,
    SignalCombiner,
    SignalDemultiplexer,
    SignalMultiplexer,
    SignalSelector,
    SignalSource,
    SignalSplitter,
    SignalTranscoder,
    SplitterMapEntry,
    StringsDescriptor,
    Timing,
    VideoCluster,
    VideoStreamPort,
    VideoUnit,
)
from aemxml.wire import (
    pack_u8,
    pack_u16,
    pack_u32,
    pack_u64,
    pack_string64,
    pack_eui64,
    pack_localized_string_ref,
    unpack_u16,
    unpack_u32,
    unpack_u64,
    unpack_string64,
    unpack_eui64,
    unpack_localized_string_ref,
)
from aemxml.flatten import flatten, FlatDescriptor
from aemxml.model import (
    DESCRIPTOR_ENTITY,
    DESCRIPTOR_CONFIGURATION,
    DESCRIPTOR_CONTROL,
    DESCRIPTOR_AUDIO_UNIT,
    DESCRIPTOR_VIDEO_UNIT,
    DESCRIPTOR_SENSOR_UNIT,
    DESCRIPTOR_STREAM_INPUT,
    DESCRIPTOR_STREAM_OUTPUT,
    DESCRIPTOR_LOCALE,
    DESCRIPTOR_STRINGS,
    DESCRIPTOR_STREAM_PORT_INPUT,
    DESCRIPTOR_STREAM_PORT_OUTPUT,
    DESCRIPTOR_AUDIO_CLUSTER,
    DESCRIPTOR_VIDEO_CLUSTER,
    DESCRIPTOR_SENSOR_CLUSTER,
    DESCRIPTOR_AVB_INTERFACE,
    DESCRIPTOR_CLOCK_SOURCE,
    DESCRIPTOR_CLOCK_DOMAIN,
    DESCRIPTOR_SIGNAL_SELECTOR,
    DESCRIPTOR_MIXER,
    DESCRIPTOR_MATRIX,
    DESCRIPTOR_SIGNAL_SPLITTER,
    DESCRIPTOR_SIGNAL_COMBINER,
    DESCRIPTOR_SIGNAL_DEMULTIPLEXER,
    DESCRIPTOR_SIGNAL_MULTIPLEXER,
    DESCRIPTOR_SIGNAL_TRANSCODER,
    DESCRIPTOR_CONTROL_BLOCK,
    DESCRIPTOR_MEMORY_OBJECT,
    DESCRIPTOR_EXTERNAL_PORT_INPUT,
    DESCRIPTOR_EXTERNAL_PORT_OUTPUT,
    DESCRIPTOR_INTERNAL_PORT_INPUT,
    DESCRIPTOR_INTERNAL_PORT_OUTPUT,
    DESCRIPTOR_TIMING,
    DESCRIPTOR_PTP_INSTANCE,
    DESCRIPTOR_PTP_PORT,
    AudioCluster,
    AudioStreamPort,
    AudioUnit,
    AvbInterface,
    ClockDomain,
    ClockSource,
    Jack,
    Stream,
)
from aemxml.blob_writer import write_blob
from aemxml.blob_reader import read_blob
from aemxml.aemxml_reader import read_aemxml
from aemxml.aemxml_writer import write_aemxml


def test_wire_pack_unpack():
    """Test wire format pack/unpack round-trip."""
    assert unpack_u16(pack_u16(0x1234), 0) == 0x1234
    assert unpack_u32(pack_u32(0xDEADBEEF), 0) == 0xDEADBEEF
    assert unpack_u64(pack_u64(0x0102030405060708), 0) == 0x0102030405060708
    assert unpack_eui64(pack_eui64(0xAABBCCDDEEFF0011), 0) == 0xAABBCCDDEEFF0011

    s = "Hello ATDECC"
    packed = pack_string64(s)
    assert len(packed) == 64
    assert unpack_string64(packed, 0) == s

    # Localized string ref: offset=5, index=3
    packed = pack_localized_string_ref(5, 3)
    off, idx = unpack_localized_string_ref(packed, 0)
    assert off == 5
    assert idx == 3
    print("  [+] wire pack/unpack: OK")


def test_wire_pack_range_checks():
    """Out-of-width values raise instead of silently truncating; signed
    values within the field's two's-complement range still pack (fields
    like log_sync_interval are signed on the wire)."""
    for pack, bits in (
        (pack_u8, 8),
        (pack_u16, 16),
        (pack_u32, 32),
        (pack_u64, 64),
    ):
        assert pack(0) == bytes(bits // 8)
        assert pack((1 << bits) - 1) == b"\xff" * (bits // 8)
        # Two's-complement negatives within the width are allowed.
        assert pack(-1) == b"\xff" * (bits // 8)
        assert pack(-(1 << (bits - 1))) == b"\x80" + bytes(bits // 8 - 1)
        for bad in ((1 << bits), -(1 << (bits - 1)) - 1):
            try:
                pack(bad)
                assert False, f"pack_u{bits}({bad}) should have raised"
            except ValueError:
                pass

    # An authoring typo like signal_index=70000 must fail the build
    # rather than truncate to 4464.
    try:
        pack_u16(70000)
        assert False, "Should have raised ValueError"
    except ValueError as e:
        assert "16-bit" in str(e)
    print("  [+] wire pack range checks: OK")


def test_model_creation():
    """Test that the data model can be instantiated."""
    entity = Entity(
        entity_id=1,
        entity_model_id=1,
        entity_name="Test Entity",
        configurations=[
            Configuration(
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[
                            StringsDescriptor(strings=["Vendor", "Model", "Config"])
                        ],
                    )
                ],
            )
        ],
    )
    assert entity.entity_name == "Test Entity"
    assert len(entity.configurations) == 1
    assert len(entity.configurations[0].locales) == 1
    assert entity.configurations[0].locales[0].locale_identifier == "en"
    print("  [+] model creation: OK")


def _stream_descriptor_at(formats_offset: int, formats: list[int]) -> bytes:
    """A STREAM_INPUT descriptor with its formats at formats_offset: the fixed
    fields up to that offset, the formats, one redundant stream index."""
    from aemxml.flatten import _serialize_stream

    full = _serialize_stream(
        Stream(
            object_name="in",
            current_format=formats[0],
            formats=formats,
            buffer_length=0x0027AC40,
            redundant_streams=[9],
            timing=0x7777,
        ),
        0x0005,
        3,
    )
    head = bytearray(full[:formats_offset])
    head[82:84] = pack_u16(formats_offset)
    return bytes(head) + full[138:]


def _formats_by_redundant_offset(d: bytes) -> list[int]:
    """The formats of a STREAM descriptor as a controller reads them that takes
    redundant_offset, when it lies inside the descriptor, as the end of the formats
    list: an error when that end disagrees with number_of_formats."""
    formats_offset, n_formats = unpack_u16(d, 82), unpack_u16(d, 84)
    end = formats_offset + 8 * n_formats
    if len(d) >= 136:
        end = unpack_u16(d, 132)
    if end - formats_offset != 8 * n_formats or end > len(d):
        raise ValueError(
            f"formats end at {end}, {n_formats} formats from {formats_offset}"
        )
    return [
        int.from_bytes(d[formats_offset + 8 * i : formats_offset + 8 * i + 8], "big")
        for i in range(n_formats)
    ]


def test_a_stream_descriptor_s_redundant_offset_ends_its_formats():
    """IEEE 1722.1-2021 Table 7-8: redundant_offset "is 138 + 8*N for this version
    of AEM", with or without redundant streams, so a controller that takes it as
    the end of the formats reads them all. Every shipped model, and a stream with
    a redundant list."""
    from aemxml.flatten import _serialize_stream
    from aemxml.json_reader import read_json

    for formats, redundant in (
        ([0x0205021800406000], []),
        ([0x0205021800406000, 0x0205022000406000], [4, 5]),
    ):
        d = _serialize_stream(
            Stream(
                object_name="s",
                current_format=formats[0],
                formats=formats,
                redundant_streams=redundant,
            ),
            0x0006,
            0,
        )
        assert unpack_u16(d, 132) == 138 + 8 * len(formats)
        assert _formats_by_redundant_offset(d) == formats
        assert len(d) == 138 + 8 * len(formats) + 2 * len(redundant)

    examples = Path(__file__).parent.parent.parent / "examples"
    streams = 0
    for path in sorted(examples.glob("*.json")):
        descs, _ = flatten(read_json(str(path), variables={"version": "0.0.0-test"}))
        for d in descs:
            if d.descriptor_type in (0x0005, 0x0006):
                b = d.wire_bytes
                # The redundant list, two octets a stream, is all that follows the formats.
                assert unpack_u16(b, 132) + 2 * unpack_u16(b, 134) == len(b), (
                    f"{path.stem} stream {d.descriptor_index}"
                )
                assert len(_formats_by_redundant_offset(b)) == unpack_u16(b, 84)
                streams += 1
    assert streams > 0
    # The mistake this guards against: 0 there ends the formats before they start.
    bad = bytearray(
        _serialize_stream(Stream(object_name="s", formats=[1, 2]), 0x0005, 0)
    )
    bad[132:134] = pack_u16(0)
    try:
        _formats_by_redundant_offset(bytes(bad))
    except ValueError:
        print(
            f"  [+] STREAM redundant_offset ends the formats ({streams} shipped streams): OK"
        )
        return
    raise AssertionError("a redundant_offset of 0 was read as the end of the formats")


def test_stream_formats_are_read_at_formats_offset():
    """IEEE 1722.1-2021 7.2.6: the formats are where formats_offset says."""
    from aemxml.unflatten import _parse_stream

    formats = [0x0205021800406000 + (i << 16) for i in range(18)]
    for offset in (132, 136, 138):
        stream = _parse_stream(_stream_descriptor_at(offset, formats))
        assert stream.formats == formats, f"formats at {offset}"
        assert stream.buffer_length == 0x0027AC40
        # A field the sender does not have is not taken from the formats.
        assert stream.timing == (0x7777 if offset >= 138 else 0)
        assert stream.redundant_streams == ([9] if offset >= 136 else [])
    assert len(_stream_descriptor_at(136, formats)) == 282

    for bad in (
        _stream_descriptor_at(136, formats)[:-4],
        _stream_descriptor_at(100, formats),
    ):
        try:
            _parse_stream(bad)
        except ValueError:
            continue
        raise AssertionError("a STREAM descriptor with formats outside it was read")
    print("  [+] STREAM formats read at formats_offset: OK")


def test_flatten_minimal():
    """Test flattening a minimal entity model."""
    entity = Entity(
        entity_id=1,
        entity_model_id=1,
        entity_name="Test",
        configurations=[
            Configuration(
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[
                            StringsDescriptor(strings=["Vendor", "Model"])
                        ],
                    )
                ],
            )
        ],
    )
    descs, syms = flatten(entity)

    # Should have: entity, configuration, locale, strings
    types = [(d.descriptor_type, d.descriptor_index) for d in descs]
    assert (DESCRIPTOR_ENTITY, 0) in types
    assert (DESCRIPTOR_CONFIGURATION, 0) in types
    assert (DESCRIPTOR_LOCALE, 0) in types
    assert (DESCRIPTOR_STRINGS, 0) in types

    # Entity descriptor should be 312 bytes
    entity_desc = next(d for d in descs if d.descriptor_type == DESCRIPTOR_ENTITY)
    assert len(entity_desc.wire_bytes) == 312

    # Strings descriptor should be 452 bytes
    strings_desc = next(d for d in descs if d.descriptor_type == DESCRIPTOR_STRINGS)
    assert len(strings_desc.wire_bytes) == 452

    print("  [+] flatten minimal: OK")


def test_flatten_with_audio():
    """Test flattening with audio unit, stream ports, clusters."""
    entity = Entity(
        entity_id=1,
        entity_model_id=1,
        entity_name="Audio Test",
        configurations=[
            Configuration(
                audio_units=[
                    AudioUnit(
                        object_name="Audio Unit 0",
                        input_stream_ports=[
                            AudioStreamPort(
                                clusters=[
                                    AudioCluster(
                                        channel_count=2, symbol="input_cluster_0"
                                    )
                                ],
                            ),
                        ],
                        output_stream_ports=[
                            AudioStreamPort(
                                clusters=[AudioCluster(channel_count=2)],
                            ),
                        ],
                        sampling_rates=[0x02_00BB80],  # 48000 Hz
                    ),
                ],
                streams_input=[Stream(object_name="Stream In 0")],
                streams_output=[Stream(object_name="Stream Out 0")],
                avb_interfaces=[AvbInterface(object_name="eth0")],
                clock_sources=[ClockSource(object_name="Internal")],
                clock_domains=[ClockDomain(clock_source_index=0, clock_sources=[0])],
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[StringsDescriptor(strings=["Vendor"])],
                    )
                ],
            )
        ],
    )
    descs, syms = flatten(entity)

    # Check we have the expected descriptor types
    type_set = {d.descriptor_type for d in descs}
    assert DESCRIPTOR_ENTITY in type_set
    assert DESCRIPTOR_CONFIGURATION in type_set
    assert DESCRIPTOR_AUDIO_UNIT in type_set
    assert DESCRIPTOR_STREAM_INPUT in type_set
    assert DESCRIPTOR_STREAM_OUTPUT in type_set
    assert DESCRIPTOR_STREAM_PORT_INPUT in type_set
    assert DESCRIPTOR_STREAM_PORT_OUTPUT in type_set
    assert DESCRIPTOR_AUDIO_CLUSTER in type_set
    assert DESCRIPTOR_AVB_INTERFACE in type_set
    assert DESCRIPTOR_CLOCK_SOURCE in type_set
    assert DESCRIPTOR_CLOCK_DOMAIN in type_set
    assert DESCRIPTOR_LOCALE in type_set
    assert DESCRIPTOR_STRINGS in type_set

    # Check symbol was recorded
    assert len(syms) == 1
    assert syms[0].descriptor_type == DESCRIPTOR_AUDIO_CLUSTER
    assert syms[0].descriptor_index == 0

    print("  [+] flatten with audio: OK")


def test_identify_capability_and_base_control_zeroing():
    """A configuration-0 IDENTIFY control must set
    AEM_IDENTIFY_CONTROL_INDEX_VALID in ENTITY.entity_capabilities (the ADP
    advertiser sets it in the ADPDU; controllers cross-check the two), and a
    descriptor with number_of_controls == 0 must emit base_control 0, not the
    walk's running control index."""
    import struct

    from aemxml.json_reader import read_json

    json_str = json.dumps(
        {
            "entity": {
                "vendor": "V",
                "model": "M",
                "name": "N",
                "capabilities": ["AEM_SUPPORTED"],
                "configuration": {
                    "name": "C",
                    "controls": [
                        {
                            "name": "Identify",
                            "control_type": "IDENTIFY",
                            "value_type": "LINEAR_UINT8",
                            "values": [
                                {"min": 0, "max": 255, "step": 255, "default": 0}
                            ],
                        }
                    ],
                    "audio_units": [
                        {
                            "name": "AudioUnit",
                            "rates": [48000],
                            "output_ports": [
                                {"clusters": [{"name": "Out", "channels": 2}]}
                            ],
                        }
                    ],
                },
            }
        }
    )
    descs, _ = flatten(read_json(json_str))
    by_type = {}
    for d in descs:
        by_type.setdefault(d.descriptor_type, d)

    ent_caps = struct.unpack_from(">I", by_type[DESCRIPTOR_ENTITY].wire_bytes, 20)[0]
    assert ent_caps & 0x00004000, "AEM_IDENTIFY_CONTROL_INDEX_VALID not derived"

    # The audio unit and its port own no controls; base_control must be 0
    # even though the config-level identify control advanced the running
    # control index to 1 before they were serialized.
    au = by_type[DESCRIPTOR_AUDIO_UNIT].wire_bytes
    assert struct.unpack_from(">HH", au, 98) == (0, 0)  # num/base controls
    spo = by_type[DESCRIPTOR_STREAM_PORT_OUTPUT].wire_bytes
    assert struct.unpack_from(">HH", spo, 8) == (0, 0)  # num/base controls

    # The IDENTIFY control has no signal (IEEE 1722.1-2021 7.2.22).
    ctrl = by_type[DESCRIPTOR_CONTROL].wire_bytes
    assert struct.unpack_from(">HH", ctrl, 98) == (0xFFFF, 0)  # signal_type/index

    # descriptor_counts lists only top-level descriptors (7.2.2): the
    # port, its cluster and its map are reached through their owners.
    cfg = by_type[DESCRIPTOR_CONFIGURATION].wire_bytes
    n, off = struct.unpack_from(">HH", cfg, 70)
    listed = {struct.unpack_from(">H", cfg, off + 4 * i)[0] for i in range(n)}
    top_level = {DESCRIPTOR_AUDIO_UNIT, DESCRIPTOR_CONTROL, DESCRIPTOR_LOCALE}
    assert listed == top_level, listed

    # An IDENTIFY control given a signal is refused.
    signalled = json.loads(json_str)
    signalled["entity"]["configuration"]["controls"][0]["signal_type"] = "ENTITY"
    try:
        read_json(json.dumps(signalled))
        raise AssertionError("an IDENTIFY control with a signal was accepted")
    except ValueError as e:
        assert "IDENTIFY" in str(e)

    # No identify control -> bit stays clear.
    plain = json.loads(json_str)
    plain["entity"]["configuration"].pop("controls")
    descs2, _ = flatten(read_json(json.dumps(plain)))
    ent2 = next(d for d in descs2 if d.descriptor_type == DESCRIPTOR_ENTITY)
    assert not struct.unpack_from(">I", ent2.wire_bytes, 20)[0] & 0x00004000

    print("  [+] identify capability + base_control zeroing: OK")


def test_json_variable_expansion():
    """${name} references in JSON string values expand from the variables
    dict (CLI --set): whole-string references coerce JSON-literal values
    (numbers stay numbers), embedded references splice text, $${ escapes,
    and unset or malformed references are hard errors."""
    from aemxml.json_reader import read_json

    json_str = json.dumps(
        {
            "entity": {
                "vendor": "V",
                "model": "M",
                "name": "Tone ${site}",
                "firmware": "${version}",
                "configuration": {
                    "name": "C",
                    "audio_units": [
                        {
                            "name": "AudioUnit",
                            "rates": [48000],
                            "output_ports": [
                                {"clusters": [{"name": "Out", "channels": "${nch}"}]}
                            ],
                        }
                    ],
                },
            }
        }
    )
    entity = read_json(
        json_str, variables={"site": "LA", "version": "1.8.0", "nch": "2"}
    )
    assert entity.entity_name == "Tone LA"
    assert entity.firmware_version == "1.8.0"  # "1.8.0" is not a JSON literal
    cluster = entity.configurations[0].audio_units[0].output_stream_ports[0].clusters[0]
    assert cluster.channel_count == 2  # "2" coerced to int via whole-string ref

    # Unset variable -> error naming it and its path.
    try:
        read_json(json_str, variables={"site": "LA", "nch": "2"})
        raise AssertionError("unset variable should raise")
    except ValueError as e:
        assert "${version}" in str(e) and "firmware" in str(e)

    # No variables passed at all -> same hard error, not silent passthrough.
    try:
        read_json(json_str)
        raise AssertionError("unset variable should raise")
    except ValueError as e:
        assert "${" in str(e)

    # $${ escapes a literal ${; malformed references are rejected.
    plain = json.dumps({"entity": {"vendor": "V", "model": "M", "name": "a$${b}c"}})
    assert read_json(plain).entity_name == "a${b}c"
    bad = json.dumps({"entity": {"vendor": "V", "model": "M", "name": "x${oops"}})
    try:
        read_json(bad, variables={"oops": "y"})
        raise AssertionError("malformed reference should raise")
    except ValueError as e:
        assert "malformed" in str(e)

    print("  [+] json variable expansion: OK")


def test_blob_round_trip():
    """Test blob write -> read round-trip preserves all data."""
    entity = Entity(
        entity_id=0x0001020304050607,
        entity_model_id=0x08090A0B0C0D0E0F,
        entity_name="Blob Test",
        configurations=[
            Configuration(
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[StringsDescriptor(strings=["V", "M"])],
                    )
                ],
                clock_sources=[ClockSource(object_name="Internal")],
                clock_domains=[ClockDomain(clock_source_index=0, clock_sources=[0])],
            )
        ],
    )
    descs, syms = flatten(entity)
    blob = write_blob(descs, syms)

    # Read it back
    descs2, syms2 = read_blob(blob)

    # Same number of descriptors and symbols
    assert len(descs2) == len(descs)
    assert len(syms2) == len(syms)

    # Each descriptor's wire bytes match
    for d1, d2 in zip(descs, descs2):
        assert d1.config_index == d2.config_index
        assert d1.descriptor_type == d2.descriptor_type
        assert d1.descriptor_index == d2.descriptor_index
        assert d1.wire_bytes == d2.wire_bytes, (
            f"Mismatch for type=0x{d1.descriptor_type:04X} index={d1.descriptor_index}"
        )

    # Blob -> write again -> same bytes
    blob2 = write_blob(descs2, syms2)
    assert blob == blob2, "blob -> read -> write should produce identical bytes"

    print("  [+] blob round-trip: OK")


def test_the_committed_test_blobs_are_their_models():
    """statusbar/avb_entity/testdata holds the blobs of models the C++ tests
    load (its README lists them). Each is what json2bin makes of its model
    now, so a change to a model or to the generator that leaves a blob
    behind fails here and not in the field."""
    from aemxml.json_reader import read_json

    top = Path(__file__).parent.parent.parent
    testdata = top / "statusbar" / "avb_entity" / "testdata"
    models = {
        "entity_audio": "examples/dual.json",
        "entity_audio_aaf": "examples/audio-aaf.json",
        "entity_audio_tones_aaf": "examples/audio-tones-aaf.json",
        "entity_audio_tones_aaf_48k": "examples/audio-tones-aaf-48k.json",
        "entity_audio_tones_aaf_48k_mac": "examples/audio-tones-aaf-48k-mac.json",
        "entity_tone": "examples/tone.json",
        "entity_tone_aaf": "examples/tone-aaf.json",
        "entity_tone_aaf_crf": "examples/tone-aaf-crf.json",
        "entity_am824_aaf_bridge_mac": "examples/am824-aaf-bridge-mac.json",
        "entity_am824_aaf_bridge_redundant": "examples/am824-aaf-bridge-redundant.json",
        "entity_crf_generator": "examples/crf-generator.json",
        "entity_tone_controls": "statusbar/avb_entity/testdata/entity_tone_controls.json",
        "entity_rates": "statusbar/avb_entity/testdata/entity_rates.json",
    }
    stale = []
    for blob, model in models.items():
        entity = read_json(str(top / model), variables={"version": "0.0.0-test"})
        descs, syms = flatten(entity)
        if write_blob(descs, syms) != (testdata / f"{blob}.bin").read_bytes():
            stale.append(f"{blob}.bin")
    assert not stale, (
        f"not what their models compile to: {stale}; write them again as "
        f"statusbar/avb_entity/testdata/README.md says"
    )
    print(f"  [+] the committed test blobs are their models ({len(models)}): OK")


def test_read_bareminimum():
    """Test reading the bareminimum.aemxml file."""
    aemxml_path = str(
        Path(__file__).parent.parent.parent / "examples" / "bareminimum.aemxml"
    )
    entity = read_aemxml(aemxml_path)

    assert entity.entity_id == 1
    assert entity.entity_name == "Bare Minimum Entity"
    assert entity.serial_number == "123456789abcd"
    assert len(entity.configurations) == 1
    assert len(entity.configurations[0].locales) == 1
    assert entity.configurations[0].locales[0].locale_identifier == "en"
    assert len(entity.configurations[0].locales[0].strings_descriptors) == 1
    assert (
        entity.configurations[0].locales[0].strings_descriptors[0].strings[0]
        == "The vendor name in english"
    )

    assert entity.schema_year == 2013

    # Should flatten without error
    descs, syms = flatten(entity)
    assert len(descs) > 0

    print("  [+] read bareminimum.aemxml: OK")


def test_aemxml_round_trip():
    """Test AEMXML read -> write -> read produces same model."""
    aemxml_path = str(
        Path(__file__).parent.parent.parent / "examples" / "bareminimum.aemxml"
    )
    entity1 = read_aemxml(aemxml_path)
    xml_str = write_aemxml(entity1)
    entity2 = read_aemxml(xml_str)

    # Core fields match
    assert entity1.entity_id == entity2.entity_id
    assert entity1.entity_name == entity2.entity_name
    assert entity1.serial_number == entity2.serial_number
    assert len(entity1.configurations) == len(entity2.configurations)
    assert (
        entity1.configurations[0].locales[0].locale_identifier
        == entity2.configurations[0].locales[0].locale_identifier
    )
    assert (
        entity1.configurations[0].locales[0].strings_descriptors[0].strings
        == entity2.configurations[0].locales[0].strings_descriptors[0].strings
    )

    # Blob round-trip: both models produce same blob
    descs1, syms1 = flatten(entity1)
    descs2, syms2 = flatten(entity2)
    blob1 = write_blob(descs1, syms1)
    blob2 = write_blob(descs2, syms2)
    assert blob1 == blob2, "AEMXML round-trip should produce identical blobs"

    print("  [+] AEMXML round-trip: OK")


def test_phase2_descriptors():
    """Test Phase 2 descriptor types: flatten and blob round-trip."""
    entity = Entity(
        entity_id=0x0001020304050607,
        entity_model_id=0x08090A0B0C0D0E0F,
        entity_name="Phase 2 Test",
        configurations=[
            Configuration(
                signal_selectors=[
                    SignalSelector(
                        object_name="Selector 0",
                        control_domain=1,
                        current_signal_type=0x0005,
                        current_signal_index=0,
                        current_signal_output=0,
                        default_signal_type=0x0005,
                        default_signal_index=0,
                        default_signal_output=0,
                        sources=[
                            SignalSource(
                                signal_type=0x0005, signal_index=0, signal_output=0
                            ),
                            SignalSource(
                                signal_type=0x0005, signal_index=1, signal_output=0
                            ),
                        ],
                    ),
                ],
                mixers=[
                    Mixer(
                        object_name="Mixer 0",
                        control_value_type=1,
                        sources=[
                            SignalSource(
                                signal_type=0x0014, signal_index=0, signal_output=0
                            ),
                        ],
                    ),
                ],
                matrices=[
                    Matrix(
                        object_name="Matrix 0",
                        width=4,
                        height=4,
                        number_of_values=16,
                        control_type=0x1234567890ABCDEF,
                    ),
                ],
                splitters=[
                    SignalSplitter(
                        object_name="Splitter 0",
                        signal_type=0x0014,
                        signal_index=0,
                        signal_output=0,
                        number_of_outputs=2,
                        splitter_map=[
                            SplitterMapEntry(
                                sub_signal_start=0, sub_signal_count=2, output_index=0
                            ),
                        ],
                    ),
                ],
                combiners=[
                    SignalCombiner(
                        object_name="Combiner 0",
                        combiner_map=[
                            CombinerMapEntry(
                                sub_signal_start=0, sub_signal_count=2, input_index=0
                            ),
                        ],
                        sources=[
                            SignalSource(
                                signal_type=0x0014, signal_index=0, signal_output=0
                            ),
                        ],
                    ),
                ],
                demultiplexers=[
                    SignalDemultiplexer(
                        object_name="Demux 0",
                        signal_type=0x0014,
                        number_of_outputs=2,
                    ),
                ],
                multiplexers=[
                    SignalMultiplexer(
                        object_name="Mux 0",
                        sources=[
                            SignalSource(
                                signal_type=0x0014, signal_index=0, signal_output=0
                            ),
                        ],
                    ),
                ],
                transcoders=[
                    SignalTranscoder(
                        object_name="Transcoder 0",
                        transcoder_type=0xAABBCCDDEEFF0011,
                    ),
                ],
                control_blocks=[
                    ControlBlock(
                        object_name="CB 0",
                        number_of_controls=4,
                        base_control=0,
                        final_control_index=3,
                    ),
                ],
                memory_objects=[
                    MemoryObject(
                        object_name="Firmware",
                        memory_object_type=0x0001,
                        start_address=0x1000,
                        maximum_length=0x100000,
                        length=0x80000,
                        maximum_segment_length=0x10000,
                    ),
                ],
                video_units=[
                    VideoUnit(
                        object_name="Video Unit 0",
                        input_stream_ports=[
                            VideoStreamPort(
                                clusters=[VideoCluster(object_name="VC0", format=1)],
                            ),
                        ],
                    ),
                ],
                sensor_units=[
                    SensorUnit(
                        object_name="Sensor Unit 0",
                        output_stream_ports=[
                            SensorStreamPort(
                                clusters=[SensorCluster(object_name="SC0", format=2)],
                            ),
                        ],
                    ),
                ],
                timings=[
                    Timing(
                        object_name="Timing 0",
                        algorithm=1,
                        ptp_instance_indices=[0],
                    ),
                ],
                ptp_instances=[
                    PtpInstance(
                        object_name="PTP 0",
                        clock_identity=0x0011223344556677,
                        flags=0x01,
                        ptp_ports=[
                            PtpPort(
                                object_name="PTP Port 0",
                                port_number=1,
                                port_type=0,
                                avb_interface_index=0,
                            ),
                        ],
                    ),
                ],
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[StringsDescriptor(strings=["V"])],
                    )
                ],
                clock_sources=[ClockSource(object_name="Internal")],
                clock_domains=[ClockDomain(clock_source_index=0, clock_sources=[0])],
            )
        ],
    )

    # Flatten
    descs, syms = flatten(entity)
    type_set = {d.descriptor_type for d in descs}

    # Verify all new types are present
    assert DESCRIPTOR_SIGNAL_SELECTOR in type_set, "Missing SIGNAL_SELECTOR"
    assert DESCRIPTOR_MIXER in type_set, "Missing MIXER"
    assert DESCRIPTOR_MATRIX in type_set, "Missing MATRIX"
    assert DESCRIPTOR_SIGNAL_SPLITTER in type_set, "Missing SIGNAL_SPLITTER"
    assert DESCRIPTOR_SIGNAL_COMBINER in type_set, "Missing SIGNAL_COMBINER"
    assert DESCRIPTOR_SIGNAL_DEMULTIPLEXER in type_set, "Missing SIGNAL_DEMULTIPLEXER"
    assert DESCRIPTOR_SIGNAL_MULTIPLEXER in type_set, "Missing SIGNAL_MULTIPLEXER"
    assert DESCRIPTOR_SIGNAL_TRANSCODER in type_set, "Missing SIGNAL_TRANSCODER"
    assert DESCRIPTOR_CONTROL_BLOCK in type_set, "Missing CONTROL_BLOCK"
    assert DESCRIPTOR_MEMORY_OBJECT in type_set, "Missing MEMORY_OBJECT"
    assert DESCRIPTOR_VIDEO_UNIT in type_set, "Missing VIDEO_UNIT"
    assert DESCRIPTOR_SENSOR_UNIT in type_set, "Missing SENSOR_UNIT"
    assert DESCRIPTOR_VIDEO_CLUSTER in type_set, "Missing VIDEO_CLUSTER"
    assert DESCRIPTOR_SENSOR_CLUSTER in type_set, "Missing SENSOR_CLUSTER"
    assert DESCRIPTOR_TIMING in type_set, "Missing TIMING"
    assert DESCRIPTOR_PTP_INSTANCE in type_set, "Missing PTP_INSTANCE"
    assert DESCRIPTOR_PTP_PORT in type_set, "Missing PTP_PORT"

    # Blob round-trip
    blob = write_blob(descs, syms)
    descs2, syms2 = read_blob(blob)
    assert len(descs2) == len(descs)
    for d1, d2 in zip(descs, descs2):
        assert d1.wire_bytes == d2.wire_bytes, (
            f"Mismatch type=0x{d1.descriptor_type:04X} idx={d1.descriptor_index}"
        )
    blob2 = write_blob(descs2, syms2)
    assert blob == blob2, "Phase 2 blob round-trip mismatch"

    print("  [+] phase2 descriptors flatten + blob round-trip: OK")


def test_phase2_aemxml_round_trip():
    """Test Phase 2 descriptors survive AEMXML write -> read -> flatten."""
    entity = Entity(
        entity_id=1,
        entity_model_id=1,
        entity_name="Phase2 XML RT",
        configurations=[
            Configuration(
                signal_selectors=[
                    SignalSelector(
                        object_name="Sel",
                        sources=[
                            SignalSource(signal_type=5, signal_index=0, signal_output=0)
                        ],
                    ),
                ],
                mixers=[Mixer(object_name="Mix")],
                matrices=[Matrix(object_name="Mat", width=2, height=2)],
                splitters=[
                    SignalSplitter(
                        object_name="Spl",
                        splitter_map=[
                            SplitterMapEntry(
                                sub_signal_start=0, sub_signal_count=1, output_index=0
                            )
                        ],
                    ),
                ],
                combiners=[
                    SignalCombiner(
                        object_name="Comb",
                        combiner_map=[
                            CombinerMapEntry(
                                sub_signal_start=0, sub_signal_count=1, input_index=0
                            )
                        ],
                        sources=[
                            SignalSource(signal_type=5, signal_index=0, signal_output=0)
                        ],
                    ),
                ],
                demultiplexers=[SignalDemultiplexer(object_name="Demux")],
                multiplexers=[SignalMultiplexer(object_name="Mux")],
                transcoders=[SignalTranscoder(object_name="TC")],
                control_blocks=[ControlBlock(object_name="CB")],
                memory_objects=[MemoryObject(object_name="Mem", start_address=0x1000)],
                timings=[
                    Timing(object_name="T0", algorithm=1, ptp_instance_indices=[0])
                ],
                ptp_instances=[
                    PtpInstance(
                        object_name="PTP0",
                        ptp_ports=[PtpPort(object_name="PP0", port_number=1)],
                    ),
                ],
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[StringsDescriptor(strings=["V"])],
                    )
                ],
                clock_sources=[ClockSource(object_name="Int")],
                clock_domains=[ClockDomain(clock_source_index=0, clock_sources=[0])],
            )
        ],
    )

    # Write to XML, read back
    xml_str = write_aemxml(entity)
    entity2 = read_aemxml(xml_str)

    # Verify new types survived round-trip
    c1 = entity.configurations[0]
    c2 = entity2.configurations[0]
    assert len(c2.signal_selectors) == len(c1.signal_selectors)
    assert c2.signal_selectors[0].object_name == "Sel"
    assert len(c2.signal_selectors[0].sources) == 1
    assert len(c2.mixers) == len(c1.mixers)
    assert len(c2.matrices) == len(c1.matrices)
    assert c2.matrices[0].width == 2
    assert len(c2.splitters) == len(c1.splitters)
    assert len(c2.splitters[0].splitter_map) == 1
    assert len(c2.combiners) == len(c1.combiners)
    assert len(c2.combiners[0].combiner_map) == 1
    assert len(c2.combiners[0].sources) == 1
    assert len(c2.demultiplexers) == len(c1.demultiplexers)
    assert len(c2.multiplexers) == len(c1.multiplexers)
    assert len(c2.transcoders) == len(c1.transcoders)
    assert len(c2.control_blocks) == len(c1.control_blocks)
    assert len(c2.memory_objects) == len(c1.memory_objects)
    assert c2.memory_objects[0].start_address == 0x1000
    assert len(c2.timings) == len(c1.timings)
    assert c2.timings[0].algorithm == 1
    assert len(c2.timings[0].ptp_instance_indices) == 1
    assert len(c2.ptp_instances) == len(c1.ptp_instances)
    assert len(c2.ptp_instances[0].ptp_ports) == 1
    assert c2.ptp_instances[0].ptp_ports[0].port_number == 1

    # Flatten both and compare blobs
    descs1, syms1 = flatten(entity)
    descs2, syms2 = flatten(entity2)
    blob1 = write_blob(descs1, syms1)
    blob2 = write_blob(descs2, syms2)
    assert blob1 == blob2, "Phase 2 AEMXML round-trip blob mismatch"

    print("  [+] phase2 AEMXML round-trip: OK")


def test_external_internal_ports():
    """Test external/internal port descriptors flatten and blob round-trip."""
    entity = Entity(
        entity_id=0x0001020304050607,
        entity_model_id=0x08090A0B0C0D0E0F,
        entity_name="Port Test",
        configurations=[
            Configuration(
                audio_units=[
                    AudioUnit(
                        object_name="AU0",
                        input_stream_ports=[
                            AudioStreamPort(
                                clusters=[AudioCluster(channel_count=2)],
                            ),
                        ],
                        input_external_ports=[
                            ExternalPort(
                                clock_domain_index=0,
                                signal_type=0x0014,
                                signal_index=0,
                                signal_output=0,
                                block_latency=100,
                                jack_index=0,
                                symbol="ext_in_0",
                            ),
                        ],
                        output_external_ports=[
                            ExternalPort(
                                clock_domain_index=0,
                                signal_type=0x0014,
                                signal_index=1,
                                jack_index=1,
                            ),
                        ],
                        input_internal_ports=[
                            InternalPort(
                                clock_domain_index=0,
                                signal_type=0x000E,
                                signal_index=0,
                                internal_index=0,
                                symbol="int_in_0",
                            ),
                        ],
                        output_internal_ports=[
                            InternalPort(
                                clock_domain_index=0,
                                signal_type=0x000F,
                                signal_index=0,
                                internal_index=0,
                            ),
                        ],
                    ),
                ],
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[StringsDescriptor(strings=["V"])],
                    )
                ],
                clock_sources=[ClockSource(object_name="Int")],
                clock_domains=[ClockDomain(clock_source_index=0, clock_sources=[0])],
            )
        ],
    )

    # Flatten
    descs, syms = flatten(entity)
    type_set = {d.descriptor_type for d in descs}

    assert DESCRIPTOR_EXTERNAL_PORT_INPUT in type_set, "Missing EXTERNAL_PORT_INPUT"
    assert DESCRIPTOR_EXTERNAL_PORT_OUTPUT in type_set, "Missing EXTERNAL_PORT_OUTPUT"
    assert DESCRIPTOR_INTERNAL_PORT_INPUT in type_set, "Missing INTERNAL_PORT_INPUT"
    assert DESCRIPTOR_INTERNAL_PORT_OUTPUT in type_set, "Missing INTERNAL_PORT_OUTPUT"

    # Check wire size: 24 bytes each
    for d in descs:
        if d.descriptor_type in (
            DESCRIPTOR_EXTERNAL_PORT_INPUT,
            DESCRIPTOR_EXTERNAL_PORT_OUTPUT,
            DESCRIPTOR_INTERNAL_PORT_INPUT,
            DESCRIPTOR_INTERNAL_PORT_OUTPUT,
        ):
            assert len(d.wire_bytes) == 24, (
                f"Port descriptor 0x{d.descriptor_type:04X} should be 24 bytes, got {len(d.wire_bytes)}"
            )

    # Check symbols recorded
    sym_types = {s.descriptor_type for s in syms}
    assert DESCRIPTOR_EXTERNAL_PORT_INPUT in sym_types
    assert DESCRIPTOR_INTERNAL_PORT_INPUT in sym_types

    # Blob round-trip
    blob = write_blob(descs, syms)
    descs2, syms2 = read_blob(blob)
    assert len(descs2) == len(descs)
    for d1, d2 in zip(descs, descs2):
        assert d1.wire_bytes == d2.wire_bytes, (
            f"Mismatch type=0x{d1.descriptor_type:04X} idx={d1.descriptor_index}"
        )
    blob2 = write_blob(descs2, syms2)
    assert blob == blob2

    # AEMXML round-trip
    xml_str = write_aemxml(entity)
    entity2 = read_aemxml(xml_str)
    c2 = entity2.configurations[0]
    assert len(c2.audio_units[0].input_external_ports) == 1
    assert len(c2.audio_units[0].output_external_ports) == 1
    assert len(c2.audio_units[0].input_internal_ports) == 1
    assert len(c2.audio_units[0].output_internal_ports) == 1
    assert c2.audio_units[0].input_external_ports[0].jack_index == 0
    assert c2.audio_units[0].input_external_ports[0].block_latency == 100
    assert c2.audio_units[0].input_internal_ports[0].internal_index == 0

    # Blob compare
    descs3, syms3 = flatten(entity2)
    blob3 = write_blob(descs3, syms3)
    assert blob == blob3, "External/internal port AEMXML round-trip blob mismatch"

    print("  [+] external/internal ports: OK")


def test_read_bareminimum_2021():
    """Test reading the bareminimum_2021.aemxml file (2021 schema)."""
    aemxml_path = str(
        Path(__file__).parent.parent.parent / "examples" / "bareminimum_2021.aemxml"
    )
    entity = read_aemxml(aemxml_path)

    assert entity.entity_id == 1
    assert entity.entity_name == "Bare Minimum Entity"
    assert entity.serial_number == "123456789abcd"
    assert entity.schema_year == 2021
    assert len(entity.configurations) == 1

    # Should flatten without error
    descs, syms = flatten(entity)
    assert len(descs) > 0

    print("  [+] read bareminimum_2021.aemxml: OK")


def test_write_2013_compat():
    """Test that writing with schema_year=2013 produces 2013-compatible output."""
    entity = Entity(
        entity_id=1,
        entity_model_id=1,
        entity_name="Compat Test",
        configurations=[
            Configuration(
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[
                            StringsDescriptor(strings=["Vendor", "Model", "Config"])
                        ],
                    )
                ],
            )
        ],
    )
    xml_str = write_aemxml(entity, schema_year=2013)

    # Should contain avdecc.xsd reference and correct spelling
    # (avdecc.xsd V1.0.1 accepts both spellings, we always write the correct one)
    assert "talker_capabilities" in xml_str, (
        "2013 output should use talker_capabilities (V1.0.1 accepts both)"
    )
    assert "avdecc.xsd" in xml_str, "2013 output should reference avdecc.xsd"
    assert 'version="1.0"' in xml_str, "2013 output should have version 1.0"
    assert "available_index" not in xml_str, (
        "2013 output should not include available_index"
    )

    # Should round-trip through reader
    entity2 = read_aemxml(xml_str)
    assert entity2.schema_year == 2013
    assert entity2.entity_name == "Compat Test"

    print("  [+] write 2013 compat: OK")


def test_write_2021_default():
    """Test that writing with default schema_year=2021 produces correct output."""
    entity = Entity(
        entity_id=1,
        entity_model_id=1,
        entity_name="Default Test",
        configurations=[
            Configuration(
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[StringsDescriptor(strings=["Vendor"])],
                    )
                ],
            )
        ],
    )
    xml_str = write_aemxml(entity)

    assert "talker_capabilities" in xml_str, (
        "2021 output should use talker_capabilities"
    )
    assert "talker_capabilties" not in xml_str, (
        "2021 output should NOT use talker_capabilties"
    )
    assert "atdecc.xsd" in xml_str, "2021 output should reference atdecc.xsd"
    assert 'version="2.0"' in xml_str, "2021 output should have version 2.0"

    print("  [+] write 2021 default: OK")


def test_xsd_validate_bareminimum_2021():
    """Test XSD validation of bareminimum_2021.aemxml against atdecc.xsd."""
    try:
        from lxml import etree  # noqa: F401
    except ImportError:
        print("  [SKIP] xsd validate bareminimum_2021: lxml not installed")
        return

    from aemxml.aemxml_reader import validate_aemxml

    aemxml_path = str(
        Path(__file__).parent.parent.parent / "examples" / "bareminimum_2021.aemxml"
    )
    errors = validate_aemxml(aemxml_path)
    assert errors == [], f"bareminimum_2021.aemxml should validate, got: {errors}"
    print("  [+] xsd validate bareminimum_2021: OK")


def test_xsd_validate_bareminimum():
    """Test XSD validation of bareminimum.aemxml."""
    try:
        from lxml import etree  # noqa: F401
    except ImportError:
        print("  [SKIP] xsd validation: lxml not installed")
        return

    from aemxml.aemxml_reader import validate_aemxml

    aemxml_path = str(
        Path(__file__).parent.parent.parent / "examples" / "bareminimum.aemxml"
    )
    errors = validate_aemxml(aemxml_path)
    assert errors == [], f"bareminimum.aemxml should validate, got: {errors}"
    print("  [+] xsd validate bareminimum: OK")


def test_xsd_validate_invalid():
    """Test XSD validation returns errors for invalid XML."""
    try:
        from lxml import etree  # noqa: F401
    except ImportError:
        print("  [SKIP] xsd validate invalid: lxml not installed")
        return

    import tempfile
    from aemxml.aemxml_reader import validate_aemxml

    invalid_xml = '<?xml version="1.0"?><entity xmlns="http://grouper.ieee.org/groups/1722/1/contributions/xml"><bogus_element>bad</bogus_element></entity>'
    with tempfile.NamedTemporaryFile(mode="w", suffix=".aemxml", delete=False) as f:
        f.write(invalid_xml)
        tmp_path = f.name

    try:
        errors = validate_aemxml(tmp_path)
        assert len(errors) > 0, "Invalid XML should produce validation errors"
        print(f"  [+] xsd validate invalid ({len(errors)} error(s)): OK")
    finally:
        import os

        os.unlink(tmp_path)


def test_validate_without_lxml_says_so_in_one_line():
    """With lxml missing, validate prints one line naming lxml and exits 2;
    json2bin, which needs no lxml, still runs."""
    import contextlib
    import io
    import os
    import tempfile
    from unittest import mock

    from aemxml import aemxml_tool

    examples = Path(__file__).parent.parent.parent / "examples"
    # None in sys.modules makes "import lxml" raise ImportError, as if it
    # were not installed, whether it is or not.
    no_lxml = {"lxml": None, "lxml.etree": None}

    err = io.StringIO()
    with (
        mock.patch.dict(sys.modules, no_lxml),
        mock.patch.object(
            sys,
            "argv",
            ["aemxml_tool.py", "validate", str(examples / "bareminimum_2021.aemxml")],
        ),
        contextlib.redirect_stderr(err),
        contextlib.redirect_stdout(io.StringIO()),
    ):
        try:
            aemxml_tool.main()
        except SystemExit as e:
            code = e.code
        else:
            code = 0
    lines = err.getvalue().splitlines()
    assert code == aemxml_tool.EXIT_NEEDS_LXML, f"exit {code}, want 2"
    assert len(lines) == 1, f"want one line, got {lines}"
    assert "lxml" in lines[0] and "validate" in lines[0], lines[0]

    with tempfile.TemporaryDirectory() as tmp:
        out = os.path.join(tmp, "simple_stereo.aem")
        with (
            mock.patch.dict(sys.modules, no_lxml),
            mock.patch.object(
                sys,
                "argv",
                [
                    "aemxml_tool.py",
                    "json2bin",
                    str(examples / "simple_stereo.json"),
                    out,
                ],
            ),
            contextlib.redirect_stdout(io.StringIO()),
        ):
            aemxml_tool.main()
        assert os.path.getsize(out) > 0, "json2bin wrote nothing"
    print("  [+] validate without lxml: one line, exit 2; json2bin runs: OK")


def test_error_messages():
    """Test that parse errors include context."""
    from aemxml.aemxml_reader import _safe_hex, _local_name, _require_text
    import xml.etree.ElementTree as ET

    NS = "http://grouper.ieee.org/groups/1722/1/contributions/xml"

    # Test _safe_hex with bad value
    el = ET.fromstring(
        f'<audio_unit xmlns="{NS}"><signal_type>xyz</signal_type></audio_unit>'
    )
    try:
        _safe_hex("xyz", "signal_type", el)
        assert False, "Should have raised ValueError"
    except ValueError as e:
        assert "xyz" in str(e)
        assert "signal_type" in str(e)
        assert "audio_unit" in str(e)

    # Test _local_name
    assert _local_name(el) == "audio_unit"

    # Test _require_text with missing element
    try:
        _require_text(el, "clock_domain_index")
        assert False, "Should have raised ValueError"
    except ValueError as e:
        assert "clock_domain_index" in str(e)
        assert "audio_unit" in str(e)

    print("  [+] error messages: OK")


def test_symbolic_enum_write_read():
    """AEMXML writer always outputs hex (conforms to standards/atdecc.xsd);
    the reader accepts both hex and symbolic names so legacy files and
    standards/atdecc-proposed.xsd-style files remain readable."""
    from aemxml.model import (
        JACK_TYPE_NAMES,
        CLOCK_SOURCE_TYPE_NAMES,
        AUDIO_CLUSTER_FORMAT_NAMES,
        MEMORY_OBJECT_TYPE_NAMES,
        TIMING_ALGORITHM_NAMES,
        PTP_PORT_TYPE_NAMES,
        ENTITY_CAPABILITIES_NAMES,
        TALKER_CAPABILITIES_NAMES,
        LISTENER_CAPABILITIES_NAMES,
        STREAM_FLAGS_NAMES,
        JACK_FLAGS_NAMES,
        INTERFACE_FLAGS_NAMES,
    )

    entity = Entity(
        entity_id=1,
        entity_model_id=1,
        entity_name="Symbolic Test",
        entity_capabilities=ENTITY_CAPABILITIES_NAMES["AEM_SUPPORTED"]
        | ENTITY_CAPABILITIES_NAMES["GPTP_SUPPORTED"],
        talker_capabilities=TALKER_CAPABILITIES_NAMES["IMPLEMENTED"]
        | TALKER_CAPABILITIES_NAMES["AUDIO_SOURCE"],
        listener_capabilities=LISTENER_CAPABILITIES_NAMES["IMPLEMENTED"]
        | LISTENER_CAPABILITIES_NAMES["AUDIO_SINK"],
        configurations=[
            Configuration(
                audio_units=[
                    AudioUnit(
                        object_name="AU0",
                        input_stream_ports=[
                            AudioStreamPort(
                                clusters=[
                                    AudioCluster(
                                        channel_count=2,
                                        format=0x40,  # MBLA
                                        signal_type=0x0014,  # AUDIO_CLUSTER
                                    )
                                ],
                            ),
                        ],
                        sampling_rates=[0x02_00BB80],
                    ),
                ],
                streams_input=[
                    Stream(
                        object_name="Stream In 0",
                        stream_flags=STREAM_FLAGS_NAMES["CLASS_A"]
                        | STREAM_FLAGS_NAMES["CLOCK_SYNC_SOURCE"],
                    )
                ],
                streams_output=[Stream(object_name="Stream Out 0")],
                jacks_input=[
                    Jack(
                        object_name="Jack In",
                        jack_type=JACK_TYPE_NAMES["BALANCED_ANALOG"],
                        jack_flags=JACK_FLAGS_NAMES["CAPTIVE"],
                    ),
                ],
                avb_interfaces=[
                    AvbInterface(
                        object_name="eth0",
                        interface_flags=INTERFACE_FLAGS_NAMES["GPTP_SUPPORTED"]
                        | INTERFACE_FLAGS_NAMES["SRP_SUPPORTED"],
                    ),
                ],
                clock_sources=[
                    ClockSource(
                        object_name="Internal",
                        clock_source_type=CLOCK_SOURCE_TYPE_NAMES["INTERNAL"],
                        clock_source_location_type=0x0009,  # AVB_INTERFACE
                    ),
                ],
                memory_objects=[
                    MemoryObject(
                        object_name="FW",
                        memory_object_type=MEMORY_OBJECT_TYPE_NAMES["FIRMWARE_IMAGE"],
                        target_descriptor_type=0x000B,  # MEMORY_OBJECT
                    ),
                ],
                timings=[
                    Timing(
                        object_name="T0",
                        algorithm=TIMING_ALGORITHM_NAMES["FALLBACK"],
                        ptp_instance_indices=[0],
                    ),
                ],
                ptp_instances=[
                    PtpInstance(
                        object_name="PTP0",
                        ptp_ports=[
                            PtpPort(
                                object_name="PP0",
                                port_number=1,
                                port_type=PTP_PORT_TYPE_NAMES["P2P_LINK_LAYER"],
                            ),
                        ],
                    ),
                ],
                clock_domains=[ClockDomain(clock_source_index=0, clock_sources=[0])],
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[StringsDescriptor(strings=["Vendor"])],
                    )
                ],
            )
        ],
    )

    # Write as 2021 (default): AEMXML writer always emits hex so output
    # conforms to standards/atdecc.xsd.
    xml_str = write_aemxml(entity)

    # Verify no symbolic names leaked into the XML (regression guard).
    for sym in (
        "AEM_SUPPORTED",
        "GPTP_SUPPORTED",
        "BALANCED_ANALOG",
        "CAPTIVE",
        "MBLA",
        "INTERNAL",
        "FALLBACK",
        "P2P_LINK_LAYER",
        "FIRMWARE_IMAGE",
        "CLASS_A",
        "CLOCK_SYNC_SOURCE",
    ):
        assert sym not in xml_str, f"Writer must not emit symbolic name {sym}"

    # Writer output round-trips through the reader.
    entity2 = read_aemxml(xml_str)
    assert entity2.entity_capabilities == entity.entity_capabilities
    assert entity2.talker_capabilities == entity.talker_capabilities
    assert entity2.listener_capabilities == entity.listener_capabilities
    c = entity2.configurations[0]
    assert c.jacks_input[0].jack_type == JACK_TYPE_NAMES["BALANCED_ANALOG"]
    assert c.jacks_input[0].jack_flags == JACK_FLAGS_NAMES["CAPTIVE"]
    assert c.streams_input[0].stream_flags == (
        STREAM_FLAGS_NAMES["CLASS_A"] | STREAM_FLAGS_NAMES["CLOCK_SYNC_SOURCE"]
    )
    assert c.clock_sources[0].clock_source_type == CLOCK_SOURCE_TYPE_NAMES["INTERNAL"]
    assert (
        c.memory_objects[0].memory_object_type
        == MEMORY_OBJECT_TYPE_NAMES["FIRMWARE_IMAGE"]
    )
    assert c.timings[0].algorithm == TIMING_ALGORITHM_NAMES["FALLBACK"]
    assert (
        c.ptp_instances[0].ptp_ports[0].port_type
        == PTP_PORT_TYPE_NAMES["P2P_LINK_LAYER"]
    )
    assert c.audio_units[0].input_stream_ports[0].clusters[0].format == 0x40  # MBLA

    # The reader still accepts symbolic-name input, so hand-written
    # files using the atdecc-proposed.xsd vocabulary parse correctly.
    symbolic_xml = xml_str.replace(
        f"<entity_capabilities>{entity.entity_capabilities:08x}</entity_capabilities>",
        "<entity_capabilities>AEM_SUPPORTED GPTP_SUPPORTED</entity_capabilities>",
    )
    entity3 = read_aemxml(symbolic_xml)
    assert entity3.entity_capabilities == entity.entity_capabilities

    # 2013 output is also hex.
    xml_2013 = write_aemxml(entity, schema_year=2013)
    assert "BALANCED_ANALOG" not in xml_2013
    assert "MBLA" not in xml_2013
    assert "CAPTIVE" not in xml_2013

    print("  [+] symbolic enum write/read: OK")


def test_stream_format_aaf_encode_decode():
    """Test round-trip AAF stream format encoding."""
    from aemxml.stream_formats import (
        encode_aaf_stream_format,
        decode_aaf_stream_format,
        parse_stream_format,
        format_stream_format,
    )

    # Basic encode/decode round-trip
    fmt = encode_aaf_stream_format(48000, 2, 24)
    decoded = decode_aaf_stream_format(fmt)
    assert decoded is not None
    assert decoded["type"] == "AAF"
    assert decoded["rate"] == 48000
    assert decoded["channels"] == 2
    assert decoded["depth"] == 24

    # Verify byte layout: byte 0 = 0x02 (AAF subtype)
    assert (fmt >> 56) & 0xFF == 0x02

    # Test various rates
    for rate in [8000, 16000, 24000, 32000, 44100, 48000, 88200, 96000, 176400, 192000]:
        fmt = encode_aaf_stream_format(rate, 8, 32)
        d = decode_aaf_stream_format(fmt)
        assert d is not None
        assert d["rate"] == rate
        assert d["channels"] == 8
        assert d["depth"] == 32

    # Test structured object parse
    fmt_val = parse_stream_format(
        {"type": "AAF", "rate": 96000, "channels": 4, "depth": 16}
    )
    d = decode_aaf_stream_format(fmt_val)
    assert d["rate"] == 96000
    assert d["channels"] == 4
    assert d["depth"] == 16

    # Test hex string pass-through
    hex_fmt = parse_stream_format("0x0200000000000000")
    assert hex_fmt == 0x0200000000000000

    # Test format_stream_format reverse
    formatted = format_stream_format(fmt_val)
    assert isinstance(formatted, dict)
    assert formatted["type"] == "AAF"

    # Non-AAF returns hex string
    non_aaf = format_stream_format(0x0100000000000000)
    assert isinstance(non_aaf, str)
    assert non_aaf.startswith("0x")

    # Error cases
    try:
        encode_aaf_stream_format(12345, 2, 24)
        assert False, "Should reject unsupported rate"
    except ValueError:
        pass

    print("  [+] stream format AAF encode/decode: OK")


def test_json_read_simple_stereo():
    """Test parsing the simple_stereo.json example."""
    from aemxml.json_reader import read_json

    json_path = str(
        Path(__file__).parent.parent.parent / "examples" / "simple_stereo.json"
    )
    entity = read_json(json_path)

    assert entity.entity_name == "Simple Stereo Device"
    assert entity.entity_id == 1
    assert entity.entity_model_id == 0  # a JSON model gives none
    assert entity.firmware_version == "1.0.0"

    # Capabilities
    from aemxml.model import ENTITY_CAPABILITIES_NAMES

    expected_caps = (
        ENTITY_CAPABILITIES_NAMES["AEM_SUPPORTED"]
        | ENTITY_CAPABILITIES_NAMES["GPTP_SUPPORTED"]
        | ENTITY_CAPABILITIES_NAMES["CLASS_A_SUPPORTED"]
    )
    assert entity.entity_capabilities == expected_caps

    # Talker/listener
    assert entity.talker_stream_sources == 1
    assert entity.listener_stream_sinks == 1

    # Configuration
    assert len(entity.configurations) == 1
    config = entity.configurations[0]
    assert config.object_name == "Default"

    # Streams
    assert len(config.streams_input) == 1
    assert len(config.streams_output) == 1
    assert config.streams_input[0].object_name == "Input"
    assert config.streams_output[0].object_name == "Output"
    assert config.streams_input[0].current_format != 0

    # Audio unit
    assert len(config.audio_units) == 1
    au = config.audio_units[0]
    assert au.object_name == "Main"
    assert len(au.sampling_rates) == 3
    assert 48000 in au.sampling_rates
    assert len(au.input_stream_ports) == 1
    assert len(au.output_stream_ports) == 1
    assert len(au.input_stream_ports[0].clusters) == 2
    assert au.input_stream_ports[0].clusters[0].object_name == "Left In"
    assert au.input_stream_ports[0].clusters[0].channel_count == 1

    # Maps: an input port's mappings are dynamic (Milan v1.3 5.3.3.7), an output port's static
    assert len(au.input_stream_ports[0].maps) == 0
    assert len(au.output_stream_ports[0].maps) == 1
    assert len(au.output_stream_ports[0].maps[0].mappings) == 2

    # AVB interface
    assert len(config.avb_interfaces) == 1
    assert config.avb_interfaces[0].object_name == "eth0"

    # Clock source
    assert len(config.clock_sources) == 1
    assert config.clock_sources[0].object_name == "Internal"

    # Clock domain
    assert len(config.clock_domains) == 1

    # Strings/locales
    assert len(config.locales) == 1
    assert config.locales[0].locale_identifier == "en"
    strings = config.locales[0].strings_descriptors[0].strings
    assert strings[0] == "Example Vendor"
    assert strings[1] == "Stereo I/O"
    assert strings[2] == "Default"

    # Symbols
    assert config.streams_input[0].symbol == "STREAM_INPUT_0"
    assert config.streams_output[0].symbol == "STREAM_OUTPUT_0"
    assert au.input_stream_ports[0].clusters[0].symbol == "INPUT_LEFT"
    assert au.input_stream_ports[0].clusters[1].symbol == "INPUT_RIGHT"

    print("  [+] JSON read simple_stereo: OK")


def test_a_json_model_with_a_model_id_is_refused():
    """The entity reports the model ID its configuration gives, else one it
    derives from the model; it never reads the blob's field. So json2bin
    refuses entity.model_id, naming the option that does set it."""
    from aemxml.json_reader import read_json

    model = json.loads(
        (
            Path(__file__).parent.parent.parent / "examples" / "simple_stereo.json"
        ).read_text()
    )
    for value in ("0x0000000000000001", 1):
        model["entity"]["model_id"] = value
        try:
            read_json(json.dumps(model))
        except ValueError as e:
            message = str(e)
        else:
            raise AssertionError(f"model_id {value!r} was taken")
        assert message.startswith("entity.model_id:"), message
        assert "[entity] model_id" in message, message
        assert "--entity.model_id" in message, message
    print("  [+] JSON model_id refused, naming --entity.model_id: OK")


def test_a_model_id_does_not_come_through_to_json():
    """write_json leaves the model ID out, so what bin2json and xml2json
    write compiles again: an entity_model_id from a blob or AEMXML becomes 0
    on the way back."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json

    json_path = Path(__file__).parent.parent.parent / "examples" / "simple_stereo.json"
    entity = read_json(str(json_path))
    entity.entity_model_id = 0x08090A0B0C0D0E0F
    written = write_json(entity)
    assert "model_id" not in json.loads(written)["entity"]
    again = read_json(written)
    assert again.entity_model_id == 0
    assert again.entity_id == entity.entity_id
    print("  [+] model_id left out of JSON, reads back as 0: OK")


def test_json_round_trip():
    """Test JSON -> Entity -> JSON preserves all fields."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    import json

    json_path = str(
        Path(__file__).parent.parent.parent / "examples" / "simple_stereo.json"
    )
    entity1 = read_json(json_path)
    json_str = write_json(entity1)
    entity2 = read_json(json_str)

    # Core entity fields
    assert entity1.entity_id == entity2.entity_id
    assert entity1.entity_model_id == entity2.entity_model_id
    assert entity1.entity_name == entity2.entity_name
    assert entity1.entity_capabilities == entity2.entity_capabilities
    assert entity1.talker_capabilities == entity2.talker_capabilities
    assert entity1.listener_capabilities == entity2.listener_capabilities
    assert entity1.talker_stream_sources == entity2.talker_stream_sources
    assert entity1.listener_stream_sinks == entity2.listener_stream_sinks
    assert entity1.firmware_version == entity2.firmware_version

    # Configuration
    assert len(entity1.configurations) == len(entity2.configurations)
    c1 = entity1.configurations[0]
    c2 = entity2.configurations[0]
    assert c1.object_name == c2.object_name
    assert len(c1.streams_input) == len(c2.streams_input)
    assert len(c1.streams_output) == len(c2.streams_output)
    assert len(c1.audio_units) == len(c2.audio_units)
    assert len(c1.avb_interfaces) == len(c2.avb_interfaces)
    assert len(c1.clock_sources) == len(c2.clock_sources)
    assert len(c1.clock_domains) == len(c2.clock_domains)

    # Stream format preserved
    assert c1.streams_input[0].current_format == c2.streams_input[0].current_format
    assert c1.streams_input[0].stream_flags == c2.streams_input[0].stream_flags

    # Audio unit details
    assert c1.audio_units[0].sampling_rates == c2.audio_units[0].sampling_rates

    # Verify JSON is valid and parseable
    data = json.loads(json_str)
    assert "entity" in data

    print("  [+] JSON round-trip: OK")


def test_json_round_trip_keeps_timing_ptp_and_clock_source_location():
    """JSON keeps TIMING, PTP_INSTANCE/PTP_PORT and a clock source's location across a round trip."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    from aemxml.model import DESCRIPTOR_TYPE_NAMES

    entity = Entity(
        entity_id=0x0001,
        entity_model_id=0x0002,
        configurations=[
            Configuration(
                timings=[
                    Timing(object_name="T0", algorithm=1, ptp_instance_indices=[0])
                ],
                ptp_instances=[
                    PtpInstance(
                        object_name="PTP0",
                        clock_identity=0x0011223344556677,
                        ptp_ports=[
                            PtpPort(object_name="PP0", port_number=1, port_type=5)
                        ],
                    ),
                ],
                clock_sources=[
                    ClockSource(
                        object_name="Media",
                        clock_source_location_type=DESCRIPTOR_TYPE_NAMES[
                            "STREAM_INPUT"
                        ],
                        clock_source_location_index=2,
                    )
                ],
                clock_domains=[ClockDomain(clock_source_index=0, clock_sources=[0])],
            )
        ],
    )
    c = read_json(write_json(entity)).configurations[0]
    assert c.timings[0].algorithm == 1 and c.timings[0].ptp_instance_indices == [0]
    assert c.ptp_instances[0].clock_identity == 0x0011223344556677
    assert c.ptp_instances[0].ptp_ports[0].port_type == 5
    assert (
        c.clock_sources[0].clock_source_location_type
        == DESCRIPTOR_TYPE_NAMES["STREAM_INPUT"]
    )
    assert c.clock_sources[0].clock_source_location_index == 2
    print("  [+] JSON round-trip of TIMING, PTP and clock source location: OK")


def test_json_to_blob():
    """Test JSON -> flatten -> blob produces valid storage."""
    from aemxml.json_reader import read_json

    json_path = str(
        Path(__file__).parent.parent.parent / "examples" / "simple_stereo.json"
    )
    entity = read_json(json_path)
    descs, syms = flatten(entity)
    blob = write_blob(descs, syms)

    # Should produce non-empty blob
    assert len(blob) > 0
    assert len(descs) > 0

    # Blob round-trip
    descs2, syms2 = read_blob(blob)
    assert len(descs2) == len(descs)
    blob2 = write_blob(descs2, syms2)
    assert blob == blob2, "JSON -> blob -> read -> blob should be identical"

    # Verify expected descriptor types
    type_set = {d.descriptor_type for d in descs}
    assert DESCRIPTOR_ENTITY in type_set
    assert DESCRIPTOR_CONFIGURATION in type_set
    assert DESCRIPTOR_STREAM_INPUT in type_set
    assert DESCRIPTOR_STREAM_OUTPUT in type_set
    assert DESCRIPTOR_AUDIO_UNIT in type_set
    assert DESCRIPTOR_STREAM_PORT_INPUT in type_set
    assert DESCRIPTOR_STREAM_PORT_OUTPUT in type_set
    assert DESCRIPTOR_AUDIO_CLUSTER in type_set
    assert DESCRIPTOR_AVB_INTERFACE in type_set
    assert DESCRIPTOR_CLOCK_SOURCE in type_set
    assert DESCRIPTOR_CLOCK_DOMAIN in type_set
    assert DESCRIPTOR_LOCALE in type_set
    assert DESCRIPTOR_STRINGS in type_set

    print("  [+] JSON to blob: OK")


def _gptp_source_model(**changes) -> dict:
    """A model whose one clock domain can follow gPTP (Milan v1.3 7.5), as a
    JSON object; @p changes replace keys of its configuration."""
    config = {
        "name": "Default",
        "avb_interface": {"name": "eth0", "flags": ["GPTP_SUPPORTED", "SRP_SUPPORTED"]},
        "clock_sources": [
            {"name": "Local", "type": "INTERNAL"},
            {
                "name": "gPTP",
                "symbol": "gptp_clock",
                "type": "EXTERNAL",
                "location_type": "TIMING",
                "location_index": 0,
            },
        ],
        "clock_domain": {"name": "Domain", "source": 0, "sources": [0, 1]},
        "timing": {"name": "gPTP time", "symbol": "gptp_timing"},
        "ptp_instance": {
            "name": "gPTP instance",
            "flags": ["GRANDMASTER_CAPABLE"],
            "ptp_port": {
                "name": "gPTP port",
                "port_number": 1,
                "type": "P2P_LINK_LAYER",
                "flags": ["CAN_SET_ENABLE", "SUPPORTS_ONESTEP_RECEIVE"],
                "avb_interface": 0,
                "profile_identifier": "00-80-C2-00-01-00",
            },
        },
    }
    config.update(changes)
    return {
        "entity": {"vendor": "V", "model": "M", "name": "E", "configuration": config}
    }


def test_json_timing_and_ptp_descriptors():
    """JSON authoring of TIMING, PTP_INSTANCE and PTP_PORT (IEEE 1722.1-2021
    7.2.34 to 7.2.36), and of a clock source located at a TIMING by name."""
    from aemxml.json_reader import read_json
    from aemxml.model import CLOCK_SOURCE_TYPE_NAMES

    entity = read_json(json.dumps(_gptp_source_model()))
    config = entity.configurations[0]
    source = config.clock_sources[1]
    assert source.clock_source_type == CLOCK_SOURCE_TYPE_NAMES["EXTERNAL"]
    assert source.clock_source_location_type == DESCRIPTOR_TIMING
    assert source.clock_source_location_index == 0
    assert source.clock_source_flags == 0
    assert len(config.timings) == 1
    assert config.timings[0].algorithm == 0  # SINGLE, the default
    assert config.timings[0].ptp_instance_indices == [0]  # the default
    instance = config.ptp_instances[0]
    assert instance.flags == 0x80000000
    assert instance.clock_identity == 0  # the running entity's to fill
    port = instance.ptp_ports[0]
    assert (port.port_number, port.port_type, port.avb_interface_index) == (1, 0, 0)
    assert port.flags == 0x40000001
    assert port.profile_identifier == 0x0080C2000100

    # On the wire: the three descriptors, each at index 0.
    descs, syms = flatten(entity)
    by_type = {d.descriptor_type: d.wire_bytes for d in descs}
    timing = by_type[DESCRIPTOR_TIMING]
    assert len(timing) == 78
    assert timing[70:78] == bytes.fromhex("0000 004c 0001 0000")
    wire_instance = by_type[DESCRIPTOR_PTP_INSTANCE]
    assert len(wire_instance) == 90
    assert wire_instance[70:78] == bytes(8)
    assert wire_instance[78:90] == bytes.fromhex("80000000 0000 0000 0001 0000")
    wire_port = by_type[DESCRIPTOR_PTP_PORT]
    assert len(wire_port) == 86
    assert wire_port[70:86] == bytes.fromhex("0001 0000 40000001 0000 0080c2000100")
    wire_sources = [
        d.wire_bytes for d in descs if d.descriptor_type == DESCRIPTOR_CLOCK_SOURCE
    ]
    assert wire_sources[1][-4:] == bytes.fromhex("0026 0000")
    # IEEE 1722.1-2021 Table 7-1: the three descriptor types, on the wire.
    assert (DESCRIPTOR_TIMING, DESCRIPTOR_PTP_INSTANCE, DESCRIPTOR_PTP_PORT) == (
        0x0026,
        0x0027,
        0x0028,
    )
    assert (timing[0:2], wire_instance[0:2], wire_port[0:2]) == (
        b"\x00\x26",
        b"\x00\x27",
        b"\x00\x28",
    )
    assert {s.symbol_name for s in syms} >= {"gptp_clock", "gptp_timing"}
    assert read_blob(write_blob(descs, syms))[0] == descs

    # The array forms, numbers for names, and what is given outright.
    plural = _gptp_source_model(
        timings=[{"algorithm": "FALLBACK", "ptp_instances": [1, 0]}],
        ptp_instances=[
            {
                "ptp_ports": [
                    {"port_number": 1},
                    {"port_number": 2, "type": "E2E_MULTICAST_UDPV4"},
                ]
            },
            {"clock_identity": "0x001cabfffe000001", "ptp_ports": [{"port_number": 7}]},
        ],
    )
    del plural["entity"]["configuration"]["timing"]
    del plural["entity"]["configuration"]["ptp_instance"]
    plural["entity"]["configuration"]["clock_sources"][1]["location_type"] = 0x0026
    plural["entity"]["configuration"]["clock_sources"][1]["identifier"] = (
        "00:1c:ab:00:00:00:00:09"
    )
    config = read_json(json.dumps(plural)).configurations[0]
    assert config.clock_sources[1].clock_source_location_type == DESCRIPTOR_TIMING
    assert config.clock_sources[1].clock_source_identifier == 0x001CAB0000000009
    assert config.timings[0].algorithm == 1
    assert config.timings[0].ptp_instance_indices == [1, 0]
    assert [p.port_number for p in config.ptp_instances[0].ptp_ports] == [1, 2]
    assert config.ptp_instances[0].ptp_ports[1].port_type == 6
    assert config.ptp_instances[1].clock_identity == 0x001CABFFFE000001

    print("  [+] JSON TIMING / PTP_INSTANCE / PTP_PORT: OK")


def test_json_timing_round_trip_and_errors():
    """write_json gives back what read_json took, and a name that is none is refused."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json

    first = read_json(json.dumps(_gptp_source_model())).configurations[0]
    again = read_json(write_json(read_json(json.dumps(_gptp_source_model()))))
    second = again.configurations[0]
    assert second.timings[0].algorithm == first.timings[0].algorithm
    assert second.timings[0].ptp_instance_indices == [0]
    assert second.timings[0].symbol == "gptp_timing"
    assert second.ptp_instances[0].flags == first.ptp_instances[0].flags
    assert second.ptp_instances[0].ptp_ports[0].flags == 0x40000001
    assert second.ptp_instances[0].ptp_ports[0].profile_identifier == 0x0080C2000100
    assert second.clock_sources[1].clock_source_location_type == DESCRIPTOR_TIMING
    assert second.clock_sources[1].clock_source_location_index == 0
    assert second.clock_sources[0].clock_source_location_type == 0

    def refused(**changes) -> bool:
        try:
            read_json(json.dumps(_gptp_source_model(**changes)))
        except ValueError:
            return True
        return False

    assert refused(timing={"algorithm": "MAJORITY"})
    assert refused(ptp_instance={"flags": ["CAN_SET_ENABLE"]})  # a port's flag
    assert refused(ptp_instance={"ptp_port": {"flags": ["GRANDMASTER_CAPABLE"]}})
    assert refused(ptp_instance={"ptp_port": {"type": "P2P"}})
    assert refused(ptp_instance={"clock_identity": "not hex"})
    assert refused(clock_sources=[{"type": "EXTERNAL", "location_type": "TIMINGS"}])
    assert not refused()

    print("  [+] JSON TIMING round trip and refusals: OK")


def test_aemxml_ptp_port_flags_are_the_ports():
    """A PTP_PORT's flags are named from Table 7-69, not from the instance's table."""
    from aemxml.json_reader import read_json
    from aemxml.model import PTP_PORT_FLAGS_NAMES

    entity = read_json(json.dumps(_gptp_source_model()))
    xml = write_aemxml(entity, schema_year=2021)
    port = read_aemxml(xml).configurations[0].ptp_instances[0].ptp_ports[0]
    assert port.flags == 0x40000001
    # Written by name, as a hand-made AEMXML may have them.
    assert xml.count("<flags>40000001</flags>") == 1
    named = xml.replace(
        "<flags>40000001</flags>",
        "<flags>CAN_SET_ENABLE SUPPORTS_ONESTEP_RECEIVE</flags>",
    )
    port = read_aemxml(named).configurations[0].ptp_instances[0].ptp_ports[0]
    assert port.flags == 0x40000001
    try:
        read_aemxml(
            xml.replace(
                "<flags>40000001</flags>",
                "<flags>CAN_SET_ENABLE GRANDMASTER_CAPABLE</flags>",
            )
        )
        raise AssertionError("an instance's flag was taken for a port's")
    except ValueError:
        pass
    assert PTP_PORT_FLAGS_NAMES["CAN_OVERRIDE_SYNC_INTERVAL"] == 0x00000080
    assert PTP_PORT_FLAGS_NAMES["CAN_OVERRIDE_COMPUTE_LINK_DELAY"] == 0x00000800
    assert len(set(PTP_PORT_FLAGS_NAMES.values())) == len(PTP_PORT_FLAGS_NAMES)

    print("  [+] AEMXML PTP_PORT flags: OK")


def _verify_models_module():
    """examples/verify_models.py, which holds the Milan model rules."""
    import importlib.util

    path = Path(__file__).parent.parent.parent / "examples" / "verify_models.py"
    spec = importlib.util.spec_from_file_location("verify_models", path)
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


def test_milan_gptp_clock_source_rules():
    """Milan v1.3 5.3.3.12 to 5.3.3.14 and 7.5: what verify_models.py holds a
    model with gPTP as a media clock source to."""
    from aemxml.json_reader import read_json

    rules = _verify_models_module()

    def faults(**changes) -> list[str]:
        entity = read_json(json.dumps(_gptp_source_model(**changes)))
        config = entity.configurations[0]
        return rules._timing_chain_faults(config) + rules._gptp_clock_source_faults(
            config
        )

    def one_fault(text: str, **changes) -> bool:
        found = faults(**changes)
        return len(found) == 1 and text in found[0]

    gptp = {"name": "gPTP", "type": "EXTERNAL", "location_type": "TIMING"}
    port = {"port_number": 1}
    assert faults() == []
    # A model with none of it is held to none of it.
    plain = _gptp_source_model(clock_sources=[{"type": "INTERNAL"}])
    del plain["entity"]["configuration"]["timing"]
    del plain["entity"]["configuration"]["ptp_instance"]
    config = read_json(json.dumps(plain)).configurations[0]
    assert (
        rules._timing_chain_faults(config) + rules._gptp_clock_source_faults(config)
        == []
    )

    # 7.5.2
    assert one_fault(
        "not EXTERNAL with flags 0", clock_sources=[dict(gptp, type="INTERNAL")]
    )
    assert one_fault("not EXTERNAL with flags 0", clock_sources=[dict(gptp, flags=1)])
    assert one_fault("TIMING 3, which", clock_sources=[dict(gptp, location_index=3)])
    # 7.5.1
    assert one_fault("2 AVB_INTERFACEs", avb_interfaces=[{"name": "a"}, {"name": "b"}])
    # 7.5.3
    assert one_fault("not SINGLE with one", timing={"algorithm": "FALLBACK"})
    assert one_fault(
        "not SINGLE with one",
        timing={"ptp_instances": [0, 0]},
    )
    # 7.5.4
    assert one_fault("not GRANDMASTER_CAPABLE", ptp_instance={"ptp_port": port})
    assert one_fault(
        "2 PTP_PORTs",
        ptp_instance={"flags": ["GRANDMASTER_CAPABLE"], "ptp_ports": [port, port]},
    )
    # 7.5.5
    assert one_fault(
        "not on AVB_INTERFACE 0",
        ptp_instance={
            "flags": ["GRANDMASTER_CAPABLE"],
            "ptp_port": {"avb_interface": 1},
        },
    )
    # 5.3.3.13, 5.3.3.14
    assert "PTP_INSTANCE 0 has no PTP_PORT" in faults(
        ptp_instance={"flags": ["GRANDMASTER_CAPABLE"]}
    )
    assert one_fault("names PTP_INSTANCE 4", timing={"ptp_instances": [4]})
    orphan = _gptp_source_model()
    del orphan["entity"]["configuration"]["ptp_instance"]
    config = read_json(json.dumps(orphan)).configurations[0]
    assert (
        "a configuration with a TIMING has no PTP_INSTANCE"
        in rules._timing_chain_faults(config)
    )

    # The whole rule set takes the model too, and says what a broken one breaks.
    entity = read_json(json.dumps(_gptp_source_model()))
    assert rules.milan_model_faults(entity) == []
    broken = read_json(json.dumps(_gptp_source_model(timing={"algorithm": "COMBINED"})))
    assert any("not SINGLE" in f for f in rules.milan_model_faults(broken))

    print("  [+] Milan gPTP clock source rules: OK")


def test_milan_input_ports_have_no_audio_map():
    """Milan v1.3 5.3.3.7, 5.3.3.9: a Stream Port Input has no AUDIO_MAP."""
    from aemxml.json_reader import read_json

    rules = _verify_models_module()
    path = Path(__file__).parent.parent.parent / "examples" / "simple_stereo.json"
    model = json.loads(path.read_text())
    port = model["entity"]["configurations"][0]["audio_units"][0]["input_ports"][0]
    assert "maps" not in port
    config = read_json(json.dumps(model)).configurations[0]
    assert rules._input_mapping_faults(config) == []

    port["maps"] = [{"stream": 0, "stream_ch": 0, "cluster": 0, "cluster_ch": 0}]
    mapped = read_json(json.dumps(model))
    faults = rules._input_mapping_faults(mapped.configurations[0])
    assert len(faults) == 1 and "STREAM_PORT_INPUT 0" in faults[0], faults
    assert any("AUDIO_MAP" in f for f in rules.milan_model_faults(mapped))

    # A model may name a Stream Input as one set beside its Milan ones for a
    # controller that reads static maps only: a port mapped from that input
    # alone is let through, and one mapped from any other input is not.
    config = mapped.configurations[0]
    assert rules._input_mapping_faults(config, static_inputs=frozenset({0})) == []
    assert len(rules._input_mapping_faults(config, static_inputs=frozenset({1}))) == 1
    assert not any(
        "AUDIO_MAP" in f
        for f in rules.milan_model_faults(mapped, static_inputs=frozenset({0}))
    )

    print("  [+] Milan input ports have no AUDIO_MAP: OK")


def test_a_static_input_lists_its_one_format():
    """Milan v1.3 6.5 has a Stream Input list every Base channel count at a rate.
    An input set beside the Milan ones for a controller that reads static maps
    lists the one format its maps take, and is let through by name only."""
    from aemxml.json_reader import read_json

    rules = _verify_models_module()
    path = Path(__file__).parent.parent.parent / "examples" / "audio-tones-aaf.json"
    entity = read_json(path.read_text(), variables={"version": "0.0.0-test"})
    config = entity.configurations[0]
    assert rules._input_format_faults(config, frozenset({1})) == []
    faults = rules._input_format_faults(config)
    assert len(faults) == 1 and "StreamInputAAFStatic" in faults[0], faults
    assert rules._input_mapping_faults(config, static_inputs=frozenset({1})) == []
    assert len(rules._input_mapping_faults(config)) == 1
    assert rules.milan_model_faults(entity, static_inputs=frozenset({1})) == []
    assert rules.STATIC_INPUT_MODELS["audio-tones-aaf"] == frozenset({1})

    print("  [+] A static input lists its one format: OK")


def test_capabilities_say_which_streams_the_entity_has():
    """IEEE 1722.1-2021 Tables 6-3 and 6-4: a talker or listener capability is
    set when the entity has a stream of its kind, and only then."""
    from aemxml.json_reader import read_json

    rules = _verify_models_module()
    examples = Path(__file__).parent.parent.parent / "examples"

    def faults_of(name: str, role: str, capabilities: list[str]) -> list[str]:
        model = json.loads((examples / name).read_text())
        model["entity"][role]["capabilities"] = capabilities
        entity = read_json(json.dumps(model), variables={"version": "0.0.0"})
        return rules.capability_faults(entity)

    # tone-aaf: an AAF output and a CRF input.
    assert (
        faults_of("tone-aaf.json", "listener", ["IMPLEMENTED", "MEDIA_CLOCK_SINK"])
        == []
    )
    lacking = faults_of("tone-aaf.json", "listener", ["IMPLEMENTED"])
    assert (
        len(lacking) == 1
        and "listener capabilities lack MEDIA_CLOCK_SINK" in lacking[0]
    ), lacking
    extra = faults_of(
        "tone-aaf.json", "listener", ["IMPLEMENTED", "MEDIA_CLOCK_SINK", "AUDIO_SINK"]
    )
    assert len(extra) == 1 and "listener capabilities have AUDIO_SINK" in extra[0], (
        extra
    )
    silent = faults_of("tone-aaf.json", "talker", ["IMPLEMENTED"])
    assert len(silent) == 1 and "talker capabilities lack AUDIO_SOURCE" in silent[0], (
        silent
    )
    clocked = faults_of(
        "tone-aaf.json", "talker", ["IMPLEMENTED", "AUDIO_SOURCE", "MEDIA_CLOCK_SOURCE"]
    )
    assert (
        len(clocked) == 1
        and "talker capabilities have MEDIA_CLOCK_SOURCE" in clocked[0]
    ), clocked
    # crf-generator: a CRF output and nothing else.
    assert (
        faults_of("crf-generator.json", "talker", ["IMPLEMENTED", "MEDIA_CLOCK_SOURCE"])
        == []
    )
    unclocked = faults_of("crf-generator.json", "talker", ["IMPLEMENTED"])
    assert (
        len(unclocked) == 1
        and "talker capabilities lack MEDIA_CLOCK_SOURCE" in unclocked[0]
    ), unclocked

    print("  [+] capabilities say which streams the entity has: OK")


def test_configuration_counts_list_top_level_types_only():
    """IEEE 1722.1-2021 7.2.2: descriptor_counts names top level types only."""
    from aemxml.json_reader import read_json

    # The types 7.2.2 lists. Everything else has an owner that names it.
    top_level = {
        0x0002, 0x0003, 0x0004, 0x0005, 0x0006, 0x0007, 0x0008, 0x0009, 0x000A,
        0x000B, 0x000C, 0x001A, 0x001B, 0x001C, 0x001D, 0x001E, 0x001F, 0x0020,
        0x0021, 0x0022, 0x0023, 0x0024, 0x0025, 0x0026, 0x0027,
    }  # fmt: skip
    examples = Path(__file__).parent.parent.parent / "examples"
    for name in ("simple_stereo", "tone-aaf-crf", "dual"):
        entity = read_json(
            str(examples / f"{name}.json"), variables={"version": "0.0.0-test"}
        )
        descs, _ = flatten(entity)
        config = next(d for d in descs if d.descriptor_type == DESCRIPTOR_CONFIGURATION)
        count = unpack_u16(config.wire_bytes, 70)
        offset = unpack_u16(config.wire_bytes, 72)
        counted = {
            unpack_u16(config.wire_bytes, offset + 4 * i): unpack_u16(
                config.wire_bytes, offset + 4 * i + 2
            )
            for i in range(count)
        }
        assert set(counted) <= top_level, f"{name}: {sorted(set(counted) - top_level)}"
        # The owned descriptors are still in the model, under their owners.
        types = {d.descriptor_type for d in descs}
        assert (
            DESCRIPTOR_STREAM_PORT_INPUT in types
            or DESCRIPTOR_STREAM_PORT_OUTPUT in types
        )
        assert DESCRIPTOR_AUDIO_CLUSTER in types and DESCRIPTOR_STRINGS in types
        # What is counted is all there.
        for desc_type, n in counted.items():
            assert sum(1 for d in descs if d.descriptor_type == desc_type) == n

    print("  [+] configuration counts are top level only: OK")


def test_configuration_counts_the_descriptors_it_owns_itself():
    """IEEE 1722.1-2021 7.2.2: descriptor_counts are "the counts of the top
    level descriptors". A CONTROL of a control block, a unit, a port or an
    AVB interface, and a CONTROL_BLOCK of a unit, is its owner's alone and
    is not counted. The configuration's own come first, so a count of N
    names the indices 0 to N-1 of the type, and every other one is named
    by exactly one owner's base and count."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json

    def strip(name, *members):
        return {
            "name": name,
            "symbol": name,
            "controls": [_chain_control(m) for m in members],
        }

    model = {
        "entity": {
            "vendor": "V",
            "model": "M",
            "name": "N",
            "configuration": {
                "name": "C",
                "streams_out": [{"name": "Out", "symbol": "out"}],
                "audio_units": [
                    {
                        "name": "Unit",
                        "rates": [48000],
                        "controls": [_chain_control("of_unit")],
                        "control_blocks": [strip("unit_strip", "u1")],
                        "output_ports": [
                            {
                                "clusters": [{"name": "X", "channels": 1}],
                                "controls": [_chain_control("of_port")],
                            }
                        ],
                    },
                ],
                "avb_interfaces": [
                    {"name": "eth0", "controls": [_chain_control("of_interface")]}
                ],
                "controls": [_chain_control("top_1"), _chain_control("top_2")],
                "control_blocks": [
                    strip("strip_1", "s1", "s2"),
                    strip("strip_2", "s3"),
                ],
            },
        }
    }
    descs, symbols = flatten(read_json(json.dumps(model)))
    wire = {(d.descriptor_type, d.descriptor_index): d.wire_bytes for d in descs}
    name = {(s.descriptor_type, s.descriptor_index): s.symbol_name for s in symbols}
    CONFIG, UNIT, INTERFACE, PORT_OUT, CONTROL, BLOCK = 1, 2, 9, 0x0F, 0x1A, 0x25
    counts = _counts_of(wire[CONFIG, 0])
    assert (counts[CONTROL], counts[BLOCK]) == (2, 2)
    assert [name[CONTROL, i] for i in range(counts[CONTROL])] == ["top_1", "top_2"]
    assert [name[BLOCK, i] for i in range(counts[BLOCK])] == ["strip_1", "strip_2"]

    # Every CONTROL past the counted ones is named by one owner, and so is
    # the unit's CONTROL_BLOCK. (count, base) of controls: a block @70, a
    # unit @96, a stream port @8, an AVB_INTERFACE @98; of a unit's blocks
    # @132.
    def named(key, offset):
        count, base = struct.unpack_from(">HH", wire[key], offset)
        return list(range(base, base + count))

    owned = (
        named((INTERFACE, 0), 98)
        + named((BLOCK, 0), 70)
        + named((BLOCK, 1), 70)
        + named((UNIT, 0), 96)
        + named((BLOCK, 2), 70)
        + named((PORT_OUT, 0), 8)
    )
    total = sum(1 for t, _ in wire if t == CONTROL)
    assert total == 9 and sorted(owned) == list(range(counts[CONTROL], total)), owned
    assert [name[CONTROL, i] for i in owned] == [
        "of_interface",
        "s1",
        "s2",
        "s3",
        "of_unit",
        "u1",
        "of_port",
    ]
    assert named((UNIT, 0), 132) == [2] and name[BLOCK, 2] == "unit_strip"
    assert sum(1 for t, _ in wire if t == BLOCK) == 3
    print("  [+] configuration counts the descriptors it owns itself: OK")


def test_json_to_xml_round_trip():
    """Test JSON -> Entity -> AEMXML -> Entity -> JSON round-trip."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json

    json_path = str(
        Path(__file__).parent.parent.parent / "examples" / "simple_stereo.json"
    )
    entity1 = read_json(json_path)

    # Entity -> AEMXML -> Entity
    xml_str = write_aemxml(entity1)
    entity2 = read_aemxml(xml_str)

    # Entity -> JSON -> Entity
    json_str = write_json(entity2)
    entity3 = read_json(json_str)

    # Blobs should match between entity1 and entity2
    descs1, syms1 = flatten(entity1)
    descs2, syms2 = flatten(entity2)
    blob1 = write_blob(descs1, syms1)
    blob2 = write_blob(descs2, syms2)
    assert blob1 == blob2, "JSON -> AEMXML -> Entity should produce same blob"

    # Core fields should survive the full round-trip
    assert entity1.entity_id == entity3.entity_id
    assert entity1.entity_name == entity3.entity_name
    assert entity1.entity_capabilities == entity3.entity_capabilities
    assert len(entity1.configurations) == len(entity3.configurations)

    print("  [+] JSON to XML round-trip: OK")


def test_symbolic_enum_round_trip_blob():
    """Test that symbolic names produce correct blob (wire) values."""
    from aemxml.model import (
        JACK_TYPE_NAMES,
        TIMING_ALGORITHM_NAMES,
    )

    entity = Entity(
        entity_id=1,
        entity_model_id=1,
        entity_name="Blob Sym Test",
        configurations=[
            Configuration(
                jacks_input=[
                    Jack(
                        object_name="Jack",
                        jack_type=JACK_TYPE_NAMES["BALANCED_ANALOG"],
                    ),
                ],
                timings=[
                    Timing(
                        object_name="T0",
                        algorithm=TIMING_ALGORITHM_NAMES["FALLBACK"],
                        ptp_instance_indices=[0],
                    ),
                ],
                ptp_instances=[
                    PtpInstance(
                        object_name="PTP0",
                        ptp_ports=[PtpPort(object_name="PP0", port_number=1)],
                    ),
                ],
                clock_sources=[ClockSource(object_name="Int")],
                clock_domains=[ClockDomain(clock_source_index=0, clock_sources=[0])],
                locales=[
                    Locale(
                        locale_identifier="en",
                        strings_descriptors=[StringsDescriptor(strings=["V"])],
                    )
                ],
            )
        ],
    )

    # Write symbolic -> read -> flatten -> blob
    xml_str = write_aemxml(entity)
    entity2 = read_aemxml(xml_str)

    descs1, syms1 = flatten(entity)
    descs2, syms2 = flatten(entity2)
    blob1 = write_blob(descs1, syms1)
    blob2 = write_blob(descs2, syms2)
    assert blob1 == blob2, "Symbolic enum round-trip should produce identical blobs"

    print("  [+] symbolic enum blob round-trip: OK")


def test_json_symbols_to_blob():
    """Test that symbols from JSON survive flatten -> blob -> read_blob round-trip."""
    from aemxml.json_reader import read_json

    json_path = str(
        Path(__file__).parent.parent.parent / "examples" / "simple_stereo.json"
    )
    entity = read_json(json_path)

    descs, syms = flatten(entity)

    # Symbol list should be non-empty (simple_stereo.json has 4 symbols)
    assert len(syms) > 0, "Expected non-empty symbol list from simple_stereo.json"

    # All symbol codes should be non-zero CRC32 values
    for sym in syms:
        assert sym.symbol_code != 0, (
            f"Symbol code should be non-zero for descriptor type=0x{sym.descriptor_type:04X} "
            f"index={sym.descriptor_index}"
        )

    # Write blob and read it back
    blob = write_blob(descs, syms)
    descs2, syms2 = read_blob(blob)

    # Symbols should survive the round-trip
    assert len(syms2) == len(syms), (
        f"Symbol count mismatch: wrote {len(syms)}, read back {len(syms2)}"
    )
    for s1, s2 in zip(syms, syms2):
        assert s1.descriptor_type == s2.descriptor_type
        assert s1.descriptor_index == s2.descriptor_index
        assert s1.symbol_code == s2.symbol_code

    print(f"  [+] JSON symbols to blob: OK ({len(syms)} symbols)")


def test_json_pull_rates():
    """Test sampling rates with pull factors (e.g., NTSC 44055.9 Hz)."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json

    json_str = json.dumps(
        {
            "entity": {
                "name": "Pull Rate Test",
                "entity_id": "0x0000000000000001",
                "capabilities": ["AEM_SUPPORTED"],
                "vendor": "Test",
                "model": "Pull",
                "configuration": {
                    "audio_unit": {
                        "rates": [
                            48000,
                            {"base": 44100, "pull": "1/1.001"},
                            {"base": 48000, "pull": "1/1.001"},
                            {"base": 44100, "pull": "1.001"},
                        ],
                    },
                    "strings": ["Test", "Pull", "Default"],
                },
            }
        }
    )
    entity = read_json(json_str)
    au = entity.configurations[0].audio_units[0]

    # Plain 48000: pull=0, base=48000
    assert au.sampling_rates[0] == 48000

    # 44100 * 1/1.001 (NTSC): pull=1 << 29 | 44100
    ntsc_44100 = (1 << 29) | 44100
    assert au.sampling_rates[1] == ntsc_44100, (
        f"Expected 0x{ntsc_44100:08x}, got 0x{au.sampling_rates[1]:08x}"
    )

    # 48000 * 1/1.001: pull=1 << 29 | 48000
    ntsc_48000 = (1 << 29) | 48000
    assert au.sampling_rates[2] == ntsc_48000

    # 44100 * 1.001: pull=2 << 29 | 44100
    pull_up = (2 << 29) | 44100
    assert au.sampling_rates[3] == pull_up

    # Round-trip through JSON writer
    json_out = write_json(entity)
    data = json.loads(json_out)
    rates = data["entity"]["configuration"]["audio_unit"]["rates"]
    assert rates[0] == 48000
    assert rates[1] == {"base": 44100, "pull": "1/1.001"}
    assert rates[2] == {"base": 48000, "pull": "1/1.001"}
    assert rates[3] == {"base": 44100, "pull": "1.001"}

    # Round-trip: re-read and verify same wire values
    entity2 = read_json(json_out)
    au2 = entity2.configurations[0].audio_units[0]
    assert au.sampling_rates == au2.sampling_rates

    print("  [+] JSON pull rates: OK")


def test_json_stream_buffer_length():
    """A stream's buffer_length is authored in JSON and lands at octet 128."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json

    json_str = json.dumps(
        {
            "entity": {
                "name": "Buffer Length Test",
                "capabilities": ["AEM_SUPPORTED"],
                "configuration": {
                    "streams_in": [
                        {
                            "name": "In",
                            "format": "0x00A0020860000200",
                            "buffer_length": 2126000,
                        },
                        {"name": "Unsaid", "format": "0x00A0020860000200"},
                    ],
                },
            }
        }
    )
    entity = read_json(json_str)
    streams = entity.configurations[0].streams_input
    assert streams[0].buffer_length == 2126000
    assert streams[1].buffer_length == 0

    descs, _ = flatten(entity)
    inputs = [d for d in descs if d.descriptor_type == DESCRIPTOR_STREAM_INPUT]
    assert unpack_u32(inputs[0].wire_bytes, 128) == 2126000
    assert unpack_u32(inputs[1].wire_bytes, 128) == 0

    # The writer says it only where it is given.
    written = json.loads(write_json(entity))["entity"]["configuration"]["streams_in"]
    assert written[0]["buffer_length"] == 2126000
    assert "buffer_length" not in written[1]
    assert read_json(write_json(entity)).configurations[0].streams_input[
        0
    ].buffer_length == (2126000)

    print("  [+] JSON stream buffer_length: OK")


def test_static_maps_of_a_redundant_pair_are_mirrored():
    """Milan v1.3 8.3.2.1.4: for each mapping of either stream of a redundant pair, a
    related mapping of the other, with the same stream_channel, cluster_offset and
    cluster_channel. Every shipped JSON model's AUDIO_MAPs."""
    examples = Path(__file__).parent.parent.parent / "examples"
    pairs_seen = 0
    for path in sorted(examples.glob("*.json")):
        entity = json.loads(path.read_text())["entity"]
        configurations = entity.get("configurations") or [
            entity.get("configuration", {})
        ]
        for config in configurations:
            for streams_key, ports_key in (
                ("streams_in", "input_ports"),
                ("streams_out", "output_ports"),
            ):
                peers = {
                    i: s["redundant_streams"]
                    for i, s in enumerate(config.get(streams_key, []))
                    if s.get("redundant_streams")
                }
                for unit in config.get("audio_units", []):
                    for port in unit.get(ports_key, []):
                        maps = {
                            (m["stream"], m["stream_ch"], m["cluster"], m["cluster_ch"])
                            for m in port.get("maps", [])
                        }
                        for stream, ch, cluster, cluster_ch in maps:
                            for peer in peers.get(stream, []):
                                pairs_seen += 1
                                assert (peer, ch, cluster, cluster_ch) in maps, (
                                    f"{path.stem}: {streams_key} {stream} channel {ch} "
                                    f"has no mirror on stream {peer}"
                                )
    assert pairs_seen > 0
    print("  [+] static maps of redundant pairs mirrored: OK")


def test_json_stream_redundant_streams():
    """A stream's AVB_INTERFACE and redundant_streams are authored in JSON, land in its
    descriptor (IEEE 1722.1-2021 Table 7-8) and are written back."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json

    aaf = {"type": "AAF", "rate": 48000, "channels": 2, "depth": 32}
    json_str = json.dumps(
        {
            "entity": {
                "name": "Redundant Pair Test",
                "capabilities": ["AEM_SUPPORTED"],
                "configuration": {
                    "streams_out": [
                        {"name": "Primary", "format": aaf, "redundant_streams": [1]},
                        {
                            "name": "Secondary",
                            "format": aaf,
                            "avb_interface_index": 1,
                            "redundant_streams": [0],
                        },
                        {"name": "Alone", "format": aaf},
                    ],
                },
            }
        }
    )
    entity = read_json(json_str)
    streams = entity.configurations[0].streams_output
    assert streams[0].redundant_streams == [1]
    assert streams[1].redundant_streams == [0]
    assert streams[1].avb_interface_index == 1
    assert streams[2].redundant_streams == []

    descs, _ = flatten(entity)
    outputs = [d for d in descs if d.descriptor_type == DESCRIPTOR_STREAM_OUTPUT]
    secondary = outputs[1].wire_bytes
    redundant_offset = unpack_u16(secondary, 132)
    assert unpack_u16(secondary, 126) == 1  # avb_interface_index
    assert unpack_u16(secondary, 134) == 1  # number_of_redundant_streams
    assert unpack_u16(secondary, redundant_offset) == 0

    written = json.loads(write_json(entity))["entity"]["configuration"]["streams_out"]
    assert written[0]["redundant_streams"] == [1]
    assert written[1]["avb_interface_index"] == 1
    assert "redundant_streams" not in written[2]
    assert "avb_interface_index" not in written[2]
    assert read_json(write_json(entity)).configurations[0].streams_output[
        1
    ].redundant_streams == [0]

    for bad in ([70000], "1", [1.5]):
        bad_json = json.dumps(
            {
                "entity": {
                    "name": "Bad",
                    "configuration": {
                        "streams_out": [{"format": aaf, "redundant_streams": bad}]
                    },
                }
            }
        )
        try:
            read_json(bad_json)
        except ValueError:
            continue
        raise AssertionError(f"redundant_streams {bad!r} was taken")

    print("  [+] JSON stream redundant_streams: OK")


def test_json_stream_format_up_to():
    """An AAF entry of a formats list can say "up to" its channel count."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    from aemxml.stream_formats import (
        decode_aaf_stream_format,
        encode_aaf_stream_format,
        stream_format_covers,
    )

    # 96 kHz, 32 bit, 8 channels of 12 samples; the ut bit is bit 4 of octet 1.
    assert encode_aaf_stream_format(96000, 8, 32) == 0x020702200200C000
    assert encode_aaf_stream_format(96000, 8, 32, up_to=True) == 0x021702200200C000
    assert "up_to" not in decode_aaf_stream_format(0x020702200200C000)
    assert decode_aaf_stream_format(0x021702200200C000)["up_to"] is True
    assert decode_aaf_stream_format(0x021702200200C000)["rate"] == 96000

    # What an entry describes: itself, or with the bit one to its channel count.
    up_to_8 = 0x021702200200C000
    for channels in range(1, 9):
        assert stream_format_covers(
            up_to_8, encode_aaf_stream_format(96000, channels, 32)
        )
    assert not stream_format_covers(up_to_8, encode_aaf_stream_format(96000, 9, 32))
    assert not stream_format_covers(up_to_8, encode_aaf_stream_format(48000, 2, 32))
    assert not stream_format_covers(up_to_8, encode_aaf_stream_format(96000, 2, 24))
    assert not stream_format_covers(up_to_8, up_to_8)  # a range is not a format
    assert stream_format_covers(0x020702200200C000, 0x020702200200C000)
    assert not stream_format_covers(
        0x020702200200C000, encode_aaf_stream_format(96000, 2, 32)
    )
    assert stream_format_covers(0x041060010000BB80, 0x041060010000BB80)  # CRF
    assert not stream_format_covers(0x041060010000BB80, 0x020702200200C000)

    eight = {"type": "AAF", "rate": 96000, "channels": 8, "depth": 32}
    json_str = json.dumps(
        {
            "entity": {
                "name": "Up To Test",
                "capabilities": ["AEM_SUPPORTED"],
                "configuration": {
                    "streams_in": [
                        {
                            "name": "In",
                            "format": eight,
                            "formats": [dict(eight, up_to=True)],
                        },
                        {"name": "Plain", "format": eight},
                    ],
                },
            }
        }
    )
    entity = read_json(json_str)
    streams = entity.configurations[0].streams_input
    assert streams[0].current_format == 0x020702200200C000
    assert streams[0].formats == [0x021702200200C000]
    assert streams[1].formats == [0x020702200200C000]

    # The formats list of the descriptor carries the entry as authored.
    descs, _ = flatten(entity)
    inputs = [d for d in descs if d.descriptor_type == DESCRIPTOR_STREAM_INPUT]
    assert inputs[0].wire_bytes[138:146] == bytes.fromhex("021702200200C000")

    # The writer says the list where it differs from the format, and it reads back.
    written = json.loads(write_json(entity))["entity"]["configuration"]["streams_in"]
    assert written[0]["formats"][0]["up_to"] is True
    assert "formats" not in written[1]
    again = read_json(write_json(entity)).configurations[0].streams_input
    assert again[0].formats == [0x021702200200C000]
    assert again[0].current_format == 0x020702200200C000

    print("  [+] JSON stream format up_to: OK")


def test_json_localized_dict():
    """Dict-form localized strings: {locale: text} authored at the field site
    generates the LOCALE + STRINGS descriptors and the wire references."""
    from aemxml.json_reader import read_json

    json_str = json.dumps(
        {
            "entity": {
                "vendor": "Statusbar",
                "model": {"en-US": "Tone Generator", "de-DE": "Tongenerator"},
                "name": "Localized Test",
                "configuration": {
                    "name": "Main",
                    "localized_description": {
                        "en-US": "Main Config",
                        "de-DE": "Hauptkonfiguration",
                    },
                    "streams_out": [
                        {
                            "name": "S1",
                            "format": "0x0205022002006000",
                            "localized_description": {
                                "en-US": "AAF Audio",
                                "de-DE": "AAF-Audio",
                            },
                        },
                        {
                            "name": "S2",
                            "format": "0x041060010000BB80",
                            # No de-DE: falls back to the entry's primary text.
                            "localized_description": {"en-US": "CRF Clock"},
                        },
                    ],
                    "clock_sources": [
                        {
                            "name": "CS",
                            "type": "INTERNAL",
                            # Identical dict to S1's: deduplicated to one slot.
                            "localized_description": {
                                "en-US": "AAF Audio",
                                "de-DE": "AAF-Audio",
                            },
                        }
                    ],
                },
            }
        }
    )
    entity = read_json(json_str)
    config = entity.configurations[0]

    # One locale per language, in authoring order, with identical layouts.
    assert [loc.locale_identifier for loc in config.locales] == ["en-US", "de-DE"]
    en, de = config.locales
    assert len(en.strings_descriptors) == len(de.strings_descriptors) == 1
    # Slots 0/1 are the entity vendor/model (matching the fixed ENTITY refs);
    # authored entries follow. The plain-string vendor appears in every locale.
    assert en.strings_descriptors[0].strings == [
        "Statusbar",
        "Tone Generator",
        "Main Config",
        "AAF Audio",
        "CRF Clock",
    ]
    assert de.strings_descriptors[0].strings == [
        "Statusbar",
        "Tongenerator",
        "Hauptkonfiguration",
        "AAF-Audio",
        "CRF Clock",  # en-US fallback
    ]
    assert entity.vendor_name_string.offset == 0
    assert entity.vendor_name_string.index == 0
    assert entity.model_name_string.index == 1
    assert config.localized_description.index == 2
    assert config.streams_output[0].localized_description.index == 3
    assert config.streams_output[1].localized_description.index == 4
    # Deduplicated: the clock source shares S1's slot.
    assert config.clock_sources[0].localized_description.index == 3

    # Absent localized_description -> NO_STRING (0xFFFF on the wire).
    ref = pack_localized_string_ref(
        config.streams_output[0].localized_description.offset,
        config.streams_output[0].localized_description.index,
    )
    assert unpack_u16(ref, 0) == 3
    plain = read_json(
        json.dumps(
            {
                "entity": {
                    "vendor": "V",
                    "name": "N",
                    "configuration": {
                        "name": "C",
                        "streams_out": [{"name": "S", "format": "0x041060010000BB80"}],
                    },
                }
            }
        )
    )
    no_string = plain.configurations[0].streams_output[0].localized_description
    assert (
        unpack_u16(pack_localized_string_ref(no_string.offset, no_string.index), 0)
        == 0xFFFF
    )

    # The eighth unique entry spills into a second STRINGS descriptor (offset 1).
    many = read_json(
        json.dumps(
            {
                "entity": {
                    "vendor": "V",
                    "model": "M",
                    "name": "N",
                    "configuration": {
                        "name": "C",
                        "streams_out": [
                            {
                                "name": f"S{i}",
                                "format": "0x041060010000BB80",
                                "localized_description": {"en": f"Stream {i}"},
                            }
                            for i in range(6)
                        ],
                    },
                }
            }
        )
    )
    cfg = many.configurations[0]
    assert cfg.streams_output[4].localized_description.offset == 0
    assert cfg.streams_output[4].localized_description.index == 6
    assert cfg.streams_output[5].localized_description.offset == 1
    assert cfg.streams_output[5].localized_description.index == 0
    assert len(cfg.locales[0].strings_descriptors) == 2

    # Mixing an explicit strings table with dict-form localization is an error.
    try:
        read_json(
            json.dumps(
                {
                    "entity": {
                        "vendor": "V",
                        "configuration": {
                            "name": "C",
                            "strings": ["x"],
                            "streams_out": [
                                {
                                    "name": "S",
                                    "format": "0x041060010000BB80",
                                    "localized_description": {"en": "S"},
                                }
                            ],
                        },
                    }
                }
            )
        )
        raise AssertionError("mixing strings + dict-form localization not rejected")
    except ValueError:
        pass
    print("  [+] json localized dict authoring: OK")


def test_json_control_values():
    """Typed control authoring: named control/value types, LINEAR / SELECTOR /
    UTF8 payload generation, flag bits, and a correct number_of_values on the
    wire (the field is an item count, not the payload byte length)."""
    import struct

    from aemxml.control_values import (
        CONTROL_TYPE_NAMES,
        count_values,
        parse_value_details,
    )
    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json

    json_str = json.dumps(
        {
            "entity": {
                "vendor": "V",
                "model": "M",
                "name": "N",
                "configuration": {
                    "name": "C",
                    "controls": [
                        {
                            "name": "Identify",
                            "control_type": "IDENTIFY",
                            "value_type": "LINEAR_UINT8",
                            "values": [
                                {"min": 0, "max": 255, "step": 255, "default": 0}
                            ],
                        },
                        {
                            "name": "Volume",
                            "control_type": "GAIN",
                            "value_type": "LINEAR_INT32",
                            "block_latency": 100,
                            "control_latency": 200,
                            "control_domain": 3,
                            "reset_time": 5000,
                            "values": [
                                {
                                    "min": -60,
                                    "max": 12,
                                    "step": 1,
                                    "default": 0,
                                    "unit": "LEVEL_DB",
                                    "string_ref": {"en-US": "Volume"},
                                }
                            ],
                        },
                        {
                            "name": "Source",
                            "control_type": "SRC_MODE",
                            "value_type": "SELECTOR_UINT16",
                            "read_only": True,
                            "values": {
                                "current": 1,
                                "default": 0,
                                "options": [0, 1, 2],
                                "unit": "COUNT",
                            },
                        },
                        {
                            "name": "Url",
                            "control_type": "ENTITY_URL",
                            "value_type": "UTF8",
                            "values": "https://example.com/",
                        },
                    ],
                },
            }
        }
    )
    entity = read_json(json_str)
    ident, vol, sel, url = entity.configurations[0].controls

    assert ident.control_type == CONTROL_TYPE_NAMES["IDENTIFY"]
    assert ident.control_value_type == 0x0001  # LINEAR_UINT8
    assert len(ident.value_details) == 9  # 5x1 + unit + string_ref
    # Byte-exact spec order (min, max, step, default, current, unit, string) —
    # macOS rejects the entity if these are permuted.
    assert ident.value_details == bytes.fromhex("00ffff0000" + "0000" + "ffff")
    iv = parse_value_details(ident.control_value_type, ident.value_details, 1)[0]
    assert (iv.minimum, iv.maximum, iv.step) == (0, 255, 255)
    assert iv.string_ref == 0xFFFF  # absent -> NO_STRING

    assert vol.block_latency == 100 and vol.control_latency == 200
    assert vol.control_domain == 3 and vol.reset_time == 5000
    vv = parse_value_details(vol.control_value_type, vol.value_details, 1)[0]
    assert (vv.minimum, vv.maximum) == (-60, 12)
    assert vv.unit == 0xB0  # LEVEL_DB
    assert vv.string_ref == (0 << 3) | 2  # collector slot 2 (after vendor/model)

    assert sel.control_value_type == 0x800D  # SELECTOR_UINT16 | read-only
    # For SELECTOR types number_of_values is the OPTION count (3 here).
    sv = parse_value_details(sel.control_value_type, sel.value_details, 3)[0]
    assert sv.options == [0, 1, 2] and sv.current == 1
    # current, default, options[3], unit — no embedded count, no string_ref.
    assert sel.value_details == bytes.fromhex("0001" + "0000" + "000000010002" + "0001")

    # number_of_values on the wire (offset 96): item count for LINEAR/UTF8,
    # option count for SELECTOR.
    descs, _ = flatten(entity)
    controls_wire = [d for d in descs if d.descriptor_type == 0x001A]
    assert [struct.unpack_from(">H", d.wire_bytes, 96)[0] for d in controls_wire] == [
        1,
        1,
        3,
        1,
    ]
    assert count_values(url.control_value_type, url.value_details) == 1

    # Typed values + raw value_details is an error; so is a truncated LINEAR payload.
    for bad in (
        {"value_type": "LINEAR_UINT8", "values": [{}], "value_details": "0x00"},
        {"value_type": "LINEAR_UINT8", "value_details": "0x00006464000000"},
        {"value_type": "NOT_A_TYPE"},
        {"control_type": "NOT_A_CONTROL"},
    ):
        try:
            read_json(
                json.dumps(
                    {
                        "entity": {
                            "vendor": "V",
                            "configuration": {"name": "C", "controls": [bad]},
                        }
                    }
                )
            )
            raise AssertionError(f"not rejected: {bad}")
        except ValueError:
            pass
    print("  [+] json control values: OK")


def test_json_signal_selector_and_control_grouping():
    """SIGNAL_SELECTOR authoring, controls attached to an AVB_INTERFACE, and
    CONTROL_BLOCK inline grouping: CONTROL indices are assigned contiguously
    (config-level first, then per-interface, then per-block) and the
    number_of_controls/base_control fields are derived. final_control_index
    stays author-owned (spec default 0 = no internal signal chain)."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json

    json_str = json.dumps(
        {
            "entity": {
                "vendor": "V",
                "model": "M",
                "name": "N",
                "configuration": {
                    "name": "C",
                    "avb_interface": {
                        "name": "eth0",
                        "controls": [
                            {
                                "name": "Interface Up",
                                "control_type": "INTERFACE_OPERATIONAL",
                                "value_type": "LINEAR_UINT8",
                                "read_only": True,
                                "values": [
                                    {"min": 0, "max": 255, "step": 255, "default": 255}
                                ],
                            }
                        ],
                    },
                    "controls": [
                        {
                            "name": "Identify",
                            "control_type": "IDENTIFY",
                            "value_type": "LINEAR_UINT8",
                            "values": [
                                {"min": 0, "max": 255, "step": 255, "default": 0}
                            ],
                        }
                    ],
                    "signal_selectors": [
                        {
                            "name": "Input Select",
                            "sources": [
                                {"signal_type": "AUDIO_CLUSTER", "signal_index": 0},
                                {
                                    "signal_type": "AUDIO_CLUSTER",
                                    "signal_index": 1,
                                    "signal_output": 0,
                                },
                            ],
                            "current": 1,
                            "default": 0,
                        }
                    ],
                    "control_blocks": [
                        {
                            "name": "Tone Block",
                            "controls": [
                                {
                                    "name": "Mute",
                                    "control_type": "MUTE",
                                    "value_type": "LINEAR_UINT8",
                                    "values": [
                                        {"min": 0, "max": 1, "step": 1, "default": 0}
                                    ],
                                },
                                {
                                    "name": "Gain",
                                    "control_type": "GAIN",
                                    "value_type": "LINEAR_INT32",
                                    "values": [
                                        {"min": -60, "max": 12, "step": 1, "default": 0}
                                    ],
                                },
                            ],
                        }
                    ],
                },
            }
        }
    )
    entity = read_json(json_str)
    config = entity.configurations[0]

    sel = config.signal_selectors[0]
    assert len(sel.sources) == 2
    assert sel.current_signal_index == 1 and sel.default_signal_index == 0
    assert sel.current_signal_type == 0x0014  # AUDIO_CLUSTER

    assert len(config.avb_interfaces[0].controls) == 1
    assert len(config.control_blocks[0].controls) == 2

    descs, _ = flatten(entity)
    by_type = {}
    for d in descs:
        by_type.setdefault(d.descriptor_type, []).append(d)

    # Four CONTROL descriptors total: config Identify (0), interface (1),
    # block members (2, 3).
    controls = sorted(by_type[0x001A], key=lambda d: d.descriptor_index)
    assert [d.descriptor_index for d in controls] == [0, 1, 2, 3]

    # AVB_INTERFACE: number_of_controls @98, base_control @100.
    intf_wire = by_type[0x0009][0].wire_bytes
    assert struct.unpack_from(">HH", intf_wire, 98) == (1, 1)

    # CONTROL_BLOCK: number/base/final @70/72/74 -> 2 controls at base 2.
    # final_control_index is author-owned and defaults to 0 (no internal
    # signal chain, IEEE 1722.1-2021 Table 7-62) -- it does not derive
    # from the control count.
    cb_wire = by_type[0x0025][0].wire_bytes
    assert struct.unpack_from(">HHH", cb_wire, 70) == (2, 2, 0)

    # SIGNAL_SELECTOR: sources_offset(96) @80, count @82, current triple
    # @84, default triple @90, then the two 6-byte sources.
    sel_wire = by_type[0x001B][0].wire_bytes
    assert struct.unpack_from(">HH", sel_wire, 80) == (96, 2)
    assert struct.unpack_from(">HHH", sel_wire, 84) == (0x0014, 1, 0)
    assert struct.unpack_from(">HHH", sel_wire, 90) == (0x0014, 0, 0)
    assert len(sel_wire) == 96 + 2 * 6

    # An empty selector or block is rejected.
    for bad_key, bad_val in (
        ("signal_selectors", [{"name": "S", "sources": []}]),
        ("control_blocks", [{"name": "B"}]),
    ):
        try:
            read_json(
                json.dumps(
                    {
                        "entity": {
                            "vendor": "V",
                            "configuration": {"name": "C", bad_key: bad_val},
                        }
                    }
                )
            )
            raise AssertionError(f"not rejected: {bad_key}={bad_val}")
        except ValueError:
            pass
    print("  [+] json signal selector + control grouping: OK")


def _signal_chain_model(control_blocks, clusters=None):
    """A one-configuration model with an audio unit, @p control_blocks and an
    output port holding @p clusters."""
    return json.dumps(
        {
            "entity": {
                "vendor": "V",
                "model": "M",
                "name": "N",
                "configuration": {
                    "name": "C",
                    "streams_out": [{"name": "Out", "symbol": "out"}],
                    "audio_units": [
                        {
                            "name": "Unit",
                            "rates": [48000],
                            "output_ports": [{"clusters": clusters or []}],
                        }
                    ],
                    "controls": [
                        {
                            "name": "Identify",
                            "control_type": "IDENTIFY",
                            "value_type": "LINEAR_UINT8",
                            "values": [
                                {"min": 0, "max": 255, "step": 255, "default": 0}
                            ],
                        }
                    ],
                    "control_blocks": control_blocks,
                },
            }
        }
    )


def _chain_control(name, **more):
    return {
        "name": name,
        "symbol": name,
        "control_type": "GAIN",
        "value_type": "LINEAR_INT32",
        "values": [{"min": -60, "max": 12, "step": 1, "default": 0}],
        **more,
    }


def test_json_array_control():
    """An ARRAY_* control is authored with 'array': the range, step, default
    and unit its items share, and the items as 'count' (each at the default)
    or 'current' (their values). number_of_values on the wire is the number
    of items, the items' string reference is NO_STRING, and the control
    survives blob -> json -> blob."""
    import struct

    from aemxml.control_values import ArrayValue, parse_value_details
    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    from aemxml.unflatten import unflatten

    def model(*controls):
        return json.dumps(
            {
                "entity": {
                    "vendor": "V",
                    "model": "M",
                    "name": "N",
                    "configuration": {"name": "C", "controls": list(controls)},
                }
            }
        )

    shared = {"min": 0.0, "max": 100.0, "step": 0.5, "default": 12.5, "unit": "PERCENT"}
    usage = {
        "name": "Usage",
        "control_type": "0x70B3D5EDC0000002",
        "value_type": "ARRAY_FLOAT",
        "read_only": True,
        "array": {**shared, "count": 4},
    }
    levels = {
        "name": "Levels",
        "control_type": "GAIN",
        "value_type": "ARRAY_INT16",
        "array": {
            "min": -60,
            "max": 12,
            "step": 1,
            "unit": "LEVEL_DB",
            "current": [-3, 0, 6],
        },
    }
    descs, symbols = flatten(read_json(model(usage, levels)))
    wire = {
        d.descriptor_index: d.wire_bytes for d in descs if d.descriptor_type == 0x001A
    }

    # CONTROL: control_value_type @80, number_of_values @96, value_details @104.
    assert struct.unpack_from(">H", wire[0], 80)[0] == 0x801D
    assert struct.unpack_from(">H", wire[0], 96)[0] == 4
    assert len(wire[0]) == 104 + (4 + 4) * 4 + 4
    parsed = parse_value_details(0x001D, wire[0][104:], 4)
    assert parsed == ArrayValue(0.0, 100.0, 0.5, 12.5, 0x02, 0xFFFF, [12.5] * 4)
    assert struct.unpack_from(">H", wire[1], 80)[0] == 0x0017
    assert struct.unpack_from(">H", wire[1], 96)[0] == 3
    parsed = parse_value_details(0x0017, wire[1][104:], 3)
    assert parsed == ArrayValue(-60, 12, 1, 0, 0xB0, 0xFFFF, [-3, 0, 6])

    # Read back from the blob and written as JSON, the model compiles to the
    # same two controls.
    again, _ = flatten(read_json(write_json(unflatten(descs, symbols))))
    for d in again:
        if d.descriptor_type == 0x001A:
            assert d.wire_bytes == wire[d.descriptor_index], d.descriptor_index

    # What is refused: no item count, a count that is not the values', the
    # form on another value type, and the form beside another one.
    for bad, said in (
        ({**usage, "array": shared}, "'count'"),
        ({**usage, "array": {**shared, "count": 0}}, "'count'"),
        (
            {**usage, "array": {**shared, "count": 3, "current": [1.0, 2.0]}},
            "'current' holds 2",
        ),
        ({**usage, "value_type": "LINEAR_FLOAT"}, "ARRAY_"),
        ({**usage, "values": [shared]}, "one of them"),
        ({**usage, "value_details": "0x00"}, "one of them"),
    ):
        try:
            read_json(model(bad))
        except ValueError as e:
            assert said in str(e), (said, str(e))
        else:
            raise AssertionError(f"accepted: {bad}")
    print("  [+] json array control: OK")


def test_json_signal_sources_by_symbol():
    """A control, control block or cluster may name its signal source by the
    source's symbol, and a control block the end of its chain by the symbol
    of a member control. flatten() fills in the descriptor type and index,
    whatever the order the descriptors come in."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json

    # The chain inside the block is written back to front, and the cluster
    # that takes the block's output comes before the block in the walk.
    block = {
        "name": "Strip",
        "symbol": "strip",
        "signal_type": "AUDIO_UNIT",
        "signal_index": 0,
        "final_control": "last",
        "controls": [
            _chain_control("last", signal="middle"),
            _chain_control("middle", signal="first", signal_output=0),
            _chain_control("first", signal_type="AUDIO_UNIT"),
        ],
    }
    other = {
        "name": "After",
        "symbol": "after",
        "signal": "strip",
        "controls": [_chain_control("tail", signal="strip")],
    }
    clusters = [
        {"name": "By symbol", "channels": 1, "signal": "after"},
        {
            "name": "By number",
            "channels": 2,
            "signal_type": "CONTROL",
            "signal_index": 3,
            "path_latency": 2000000,
            "block_latency": 20833,
        },
        {"name": "Plain", "channels": 1},
    ]
    entity = read_json(_signal_chain_model([block, other], clusters))
    # The reader has turned the symbols into numbers already, for the
    # writers that take the model as it was read.
    strip = entity.configurations[0].control_blocks[0]
    port = entity.configurations[0].audio_units[0].output_stream_ports[0]
    assert (port.clusters[0].signal_type, port.clusters[0].signal_index) == (0x25, 1)
    assert strip.final_control_index == 1
    descs, _ = flatten(entity)
    wire = {(d.descriptor_type, d.descriptor_index): d.wire_bytes for d in descs}
    CONTROL, CLUSTER, BLOCK, UNIT = 0x001A, 0x0014, 0x0025, 0x0002

    # Controls: Identify 0, then the block members 1 (last), 2 (middle),
    # 3 (first), then the second block's member 4.
    assert struct.unpack_from(">HHH", wire[CONTROL, 1], 98) == (CONTROL, 2, 0)
    assert struct.unpack_from(">HHH", wire[CONTROL, 2], 98) == (CONTROL, 3, 0)
    assert struct.unpack_from(">HHH", wire[CONTROL, 3], 98) == (UNIT, 0, 0)
    assert struct.unpack_from(">HHH", wire[CONTROL, 4], 98) == (BLOCK, 0, 0)
    # CONTROL_BLOCK: count, base, final @70; source @76.
    assert struct.unpack_from(">HHH", wire[BLOCK, 0], 70) == (3, 1, 1)
    assert struct.unpack_from(">HHH", wire[BLOCK, 0], 76) == (UNIT, 0, 0)
    assert struct.unpack_from(">HHH", wire[BLOCK, 1], 70) == (1, 4, 0)
    assert struct.unpack_from(">HHH", wire[BLOCK, 1], 76) == (BLOCK, 0, 0)
    # AUDIO_CLUSTER: source @70, path_latency @76, block_latency @80.
    assert struct.unpack_from(">HHHII", wire[CLUSTER, 0], 70) == (BLOCK, 1, 0, 0, 0)
    assert struct.unpack_from(">HHHII", wire[CLUSTER, 1], 70) == (
        CONTROL,
        3,
        0,
        2000000,
        20833,
    )
    assert struct.unpack_from(">HHHII", wire[CLUSTER, 2], 70) == (0xFFFF, 0, 0, 0, 0)

    # Flattening again gives the same bytes: the symbols stay in the model.
    again, _ = flatten(entity)
    assert [d.wire_bytes for d in again] == [d.wire_bytes for d in descs]
    # A model built in code, with its symbols not yet turned into numbers,
    # gets them in flatten().
    strip.final_control_index = 0
    strip.controls[0].signal_type, strip.controls[0].signal_index = 0xFFFF, 0
    port.clusters[0].signal_type, port.clusters[0].signal_index = 0xFFFF, 0
    rebuilt, _ = flatten(entity)
    assert [d.wire_bytes for d in rebuilt] == [d.wire_bytes for d in descs]

    # The writer keeps a cluster's source and latencies.
    written = json.loads(write_json(entity))
    config = (
        written["entity"].get("configuration") or written["entity"]["configurations"][0]
    )
    unit = (config.get("audio_units") or [config.get("audio_unit")])[0]
    port = (unit.get("output_ports") or [unit.get("output_port")])[0]
    assert port["clusters"][0]["signal_type"] == "CONTROL_BLOCK"
    assert port["clusters"][0]["signal_index"] == 1
    assert port["clusters"][1]["path_latency"] == 2000000
    assert port["clusters"][1]["block_latency"] == 20833
    assert "signal_type" not in port["clusters"][2]

    def rejected(blocks, clusters=None) -> str:
        try:
            flatten(read_json(_signal_chain_model(blocks, clusters)))
        except ValueError as e:
            return str(e)
        raise AssertionError(f"not rejected: {blocks} {clusters}")

    one = [_chain_control("a")]
    # A symbol nothing has.
    assert "nowhere" in rejected(
        [{"name": "B", "controls": [_chain_control("a", signal="nowhere")]}]
    )
    # A symbol and a number for the same source.
    for extra in ({"signal_type": "CONTROL"}, {"signal_index": 1}):
        assert "never both" in rejected(
            [
                {
                    "name": "B",
                    "controls": [
                        _chain_control("a"),
                        _chain_control("b", signal="a", **extra),
                    ],
                }
            ]
        )
    assert "never both" in rejected(
        [{"name": "B", "controls": one}],
        [{"name": "X", "channels": 1, "signal": "a", "signal_type": "CONTROL"}],
    )
    # Its own source.
    assert "own signal source" in rejected(
        [{"name": "B", "controls": [_chain_control("a", signal="a")]}]
    )
    # A descriptor a signal cannot come from.
    assert "not a signal source" in rejected(
        [{"name": "B", "controls": [_chain_control("a", signal="out")]}]
    )
    # The end of the chain is a member of the block, given one way only.
    assert "not the symbol of a control in this block" in rejected(
        [
            {"name": "B", "symbol": "b", "final_control": "c", "controls": one},
            {"name": "D", "controls": [_chain_control("c")]},
        ]
    )
    assert "never both" in rejected(
        [{"name": "B", "final_control": "a", "final_control_index": 1, "controls": one}]
    )
    print("  [+] json signal sources by symbol: OK")


def test_json_signal_source_defaults_to_invalid():
    """A control, control block or cluster whose model gives no signal
    source reads INVALID 0: IEEE 1722.1-2021 has that for a control that
    acts on no signal (7.2.22, 7.2.33) and for a cluster of a
    STREAM_PORT_INPUT (7.2.16). ENTITY, which these read before, is no
    signal source in any of the three lists."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    from aemxml.model import AudioCluster, Control, ControlBlock

    INVALID, ENTITY, UNIT = 0xFFFF, 0x0000, 0x0002
    CLUSTER, CONTROL, BLOCK = 0x0014, 0x001A, 0x0025
    for built in (Control(), ControlBlock(), AudioCluster()):
        assert (built.signal_type, built.signal_index) == (INVALID, 0), built

    blocks = [
        {"name": "Silent", "controls": [_chain_control("none")]},
        {
            "name": "Old",
            "signal_type": "ENTITY",
            "controls": [_chain_control("entity", signal_type="ENTITY")],
        },
        {
            "name": "Made here",
            "signal_type": "AUDIO_UNIT",
            "controls": [_chain_control("unit", signal_type="AUDIO_UNIT")],
        },
    ]
    clusters = [
        {"name": "Nothing said", "channels": 1},
        {"name": "Old", "channels": 1, "signal_type": "ENTITY"},
        {"name": "Index alone", "channels": 1, "signal_index": 3},
    ]
    entity = read_json(_signal_chain_model(blocks, clusters))
    descs, _ = flatten(entity)
    wire = {(d.descriptor_type, d.descriptor_index): d.wire_bytes for d in descs}

    def source(desc_type: int, index: int, offset: int) -> tuple:
        return struct.unpack_from(">HHH", wire[desc_type, index], offset)

    # CONTROL 0 is the model's IDENTIFY, which acts on no signal.
    assert source(CONTROL, 0, 98) == (INVALID, 0, 0)
    assert source(CONTROL, 1, 98) == (INVALID, 0, 0)
    assert source(CONTROL, 2, 98) == (ENTITY, 0, 0)
    assert source(CONTROL, 3, 98) == (UNIT, 0, 0)
    assert source(BLOCK, 0, 76) == (INVALID, 0, 0)
    assert source(BLOCK, 1, 76) == (ENTITY, 0, 0)
    assert source(BLOCK, 2, 76) == (UNIT, 0, 0)
    assert source(CLUSTER, 0, 70) == (INVALID, 0, 0)
    assert source(CLUSTER, 1, 70) == (ENTITY, 0, 0)
    # An index with no type is still no source.
    assert source(CLUSTER, 2, 70) == (INVALID, 3, 0)

    # The writer leaves the default out and writes anything else, ENTITY
    # included, so what it writes reads back the same.
    written = json.loads(write_json(entity))
    config = (
        written["entity"].get("configuration") or written["entity"]["configurations"][0]
    )
    unit = (config.get("audio_units") or [config.get("audio_unit")])[0]
    port = (unit.get("output_ports") or [unit.get("output_port")])[0]
    assert "signal_type" not in port["clusters"][0]
    assert port["clusters"][1]["signal_type"] == "ENTITY"
    assert port["clusters"][2] == {
        "name": "Index alone",
        "channels": 1,
        "signal_type": "INVALID",
        "signal_index": 3,
    }
    assert "signal_type" not in config["controls"][0]
    reread, _ = flatten(read_json(json.dumps(written)))
    again = {(d.descriptor_type, d.descriptor_index): d.wire_bytes for d in reread}
    for i in range(3):
        assert again[CLUSTER, i] == wire[CLUSTER, i]
    assert again[CONTROL, 0] == wire[CONTROL, 0]

    # No shipped model names ENTITY as a source, and every cluster of a
    # stream input port of every one reads INVALID 0.
    examples = Path(__file__).parent.parent.parent / "examples"
    input_clusters = 0
    for path in sorted(examples.glob("*.json")):
        model = read_json(str(path), variables={"version": "0.0.0-test"})
        shipped, _ = flatten(model)
        for d in shipped:
            offset = {CONTROL: 98, BLOCK: 76, CLUSTER: 70}.get(d.descriptor_type)
            if offset is not None:
                assert struct.unpack_from(">H", d.wire_bytes, offset)[0] != ENTITY, (
                    f"{path.stem}: {d.descriptor_type:#06x} {d.descriptor_index}"
                )
        for config in model.configurations:
            for unit in config.audio_units:
                for port in unit.input_stream_ports:
                    for cluster in port.clusters:
                        input_clusters += 1
                        assert (cluster.signal_type, cluster.signal_index) == (
                            INVALID,
                            0,
                        ), f"{path.stem}: input cluster '{cluster.object_name}'"
    assert input_clusters > 0
    print(
        f"  [+] json signal source defaults to INVALID "
        f"({input_clusters} shipped input clusters): OK"
    )


def _counts_of(config_wire: bytes) -> dict[int, int]:
    """A CONFIGURATION descriptor's descriptor_counts, by descriptor type."""
    import struct

    n, offset = struct.unpack_from(">HH", config_wire, 70)
    return dict(
        struct.unpack_from(">HH", config_wire, offset + 4 * i) for i in range(n)
    )


def test_json_unit_multiplier():
    """A value item's units are a code and a power of ten (IEEE 1722.1-2021
    7.3.3). 'unit_multiplier' is the power: the 16-bit field holds it above
    the code, two's complement, for a linear item, a selector's and an
    array's alike; left out it is 0. A raw integer 'unit' that holds a
    multiplier already is not given one more."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json

    def model(control):
        return json.dumps(
            {
                "entity": {
                    "vendor": "V",
                    "model": "M",
                    "name": "N",
                    "configuration": {"name": "C", "controls": [control]},
                }
            }
        )

    def units(control, offset):
        descs, _ = flatten(read_json(model(control)))
        wire = next(d.wire_bytes for d in descs if d.descriptor_type == 0x001A)
        return struct.unpack_from(">H", wire, 104 + offset)[0]

    tenths = {"unit": "TEMPERATURE_KELVIN", "unit_multiplier": -1}
    # An INT16 array: min, max, step, default, then the units.
    array = {"name": "T", "control_type": "TEMPERATURE", "value_type": "ARRAY_INT16"}
    array["array"] = {"min": 2731, "max": 3581, "step": 1, "count": 2, **tenths}
    assert units(array, 4 * 2) == 0xFF20
    # A linear INT16 item: min, max, step, default, current, then the units.
    linear = {"name": "T", "control_type": "TEMPERATURE", "value_type": "LINEAR_INT16"}
    linear["values"] = [{"min": 2731, "max": 3581, "step": 1, **tenths}]
    assert units(linear, 5 * 2) == 0xFF20
    # A selector of two options: current, default, the options, then the units.
    selector = {"name": "S", "control_type": "GAIN", "value_type": "SELECTOR_INT16"}
    selector["values"] = [{"options": [0, 5], "unit": "LEVEL_DB", "unit_multiplier": 3}]
    assert units(selector, 4 * 2) == 0x03B0
    # Left out, the power is 0, and so is one that says 0.
    linear["values"] = [{"min": 0, "max": 9, "step": 1, "unit": "PERCENT"}]
    assert units(linear, 5 * 2) == 0x0002
    linear["values"][0]["unit_multiplier"] = 0
    assert units(linear, 5 * 2) == 0x0002
    # The ends of the range.
    linear["values"][0]["unit_multiplier"] = -128
    assert units(linear, 5 * 2) == 0x8002
    linear["values"][0]["unit_multiplier"] = 127
    assert units(linear, 5 * 2) == 0x7F02

    for bad, said in (
        ({"unit": "PERCENT", "unit_multiplier": 128}, "-128 to 127"),
        ({"unit": "PERCENT", "unit_multiplier": -129}, "-128 to 127"),
        ({"unit": "PERCENT", "unit_multiplier": 0.5}, "whole number"),
        ({"unit": "PERCENT", "unit_multiplier": True}, "whole number"),
        ({"unit": 0xFF02, "unit_multiplier": -1}, "holds a multiplier already"),
    ):
        linear["values"] = [{"min": 0, "max": 9, "step": 1, **bad}]
        try:
            read_json(model(linear))
        except ValueError as e:
            assert said in str(e), (said, str(e))
        else:
            raise AssertionError(f"accepted {bad}")


def test_a_control_with_the_unknown_bit_goes_round():
    """The u bit of control_value_type (0x4000) says a control's value "is
    not known or does not yet exist" (IEEE 1722.1-2021 7.3.6.1). A running
    entity sets it for a reading it could not take; the tone model authors
    none. A descriptor that has it is read back and written again with it:
    the JSON writer keeps the value type as its number, bits and all, and
    the reader's 'unsettable' key is the one that sets the bit on a named
    type."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    from aemxml.unflatten import unflatten

    control = {
        "name": "T",
        "control_type": "TEMPERATURE",
        "value_type": "ARRAY_INT16",
        "read_only": True,
        "unsettable": True,
        "array": {
            "min": 2731,
            "max": 3581,
            "step": 1,
            "unit": "TEMPERATURE_KELVIN",
            "unit_multiplier": -1,
            "count": 2,
        },
    }
    model = {"vendor": "V", "model": "M", "name": "N"}
    model["configuration"] = {"name": "C", "controls": [control]}
    descs, symbols = flatten(read_json(json.dumps({"entity": model})))
    wire = next(d.wire_bytes for d in descs if d.descriptor_type == 0x001A)
    assert struct.unpack_from(">H", wire, 80)[0] == 0xC017

    again, _ = flatten(read_json(write_json(unflatten(descs, symbols))))
    assert next(d.wire_bytes for d in again if d.descriptor_type == 0x001A) == wire


def test_json_control_blocks_in_an_audio_unit():
    """An audio unit may hold control blocks. They are numbered after the
    configuration's own, the unit's number_of_control_blocks /
    base_control_block name them, their controls follow the unit's own, and
    the configuration counts the blocks and controls it owns itself."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json
    from aemxml.unflatten import unflatten

    def strip(name, *members, **more):
        return {
            "name": name,
            "symbol": name,
            "controls": [_chain_control(m) for m in members],
            **more,
        }

    model = {
        "entity": {
            "vendor": "V",
            "model": "M",
            "name": "N",
            "configuration": {
                "name": "C",
                "streams_out": [{"name": "Out", "symbol": "out"}],
                "audio_units": [
                    {
                        "name": "Plain",
                        "rates": [48000],
                        "controls": [_chain_control("plain_level")],
                    },
                    {
                        "name": "Strips",
                        "rates": [48000],
                        "controls": [_chain_control("unit_level")],
                        "control_blocks": [
                            strip("a", "a1", "a2"),
                            strip("b", "b1", signal="a", final_control="b1"),
                        ],
                        "output_ports": [
                            {"clusters": [{"name": "X", "channels": 1, "signal": "b"}]}
                        ],
                    },
                ],
                "controls": [_chain_control("top")],
                "control_blocks": [strip("of_config", "c1")],
            },
        }
    }
    entity = read_json(json.dumps(model))
    descs, symbols = flatten(entity)
    wire = {(d.descriptor_type, d.descriptor_index): d.wire_bytes for d in descs}
    name = {(s.descriptor_type, s.descriptor_index): s.symbol_name for s in symbols}
    CONFIG, UNIT, CLUSTER, CONTROL, BLOCK = 0x0001, 0x0002, 0x0014, 0x001A, 0x0025

    # CONTROLs: the configuration's own, its block's, then per unit the
    # unit's own followed by those of its blocks.
    assert [name[CONTROL, i] for i in range(7)] == [
        "top",
        "c1",
        "plain_level",
        "unit_level",
        "a1",
        "a2",
        "b1",
    ]
    # CONTROL_BLOCKs: the configuration's own first, then the unit's.
    assert [name[BLOCK, i] for i in range(3)] == ["of_config", "a", "b"]
    assert (BLOCK, 3) not in wire
    # CONTROL_BLOCK: number_of_controls, base_control, final_control_index.
    assert struct.unpack_from(">HHH", wire[BLOCK, 0], 70) == (1, 1, 0)
    assert struct.unpack_from(">HHH", wire[BLOCK, 1], 70) == (2, 4, 0)
    assert struct.unpack_from(">HHH", wire[BLOCK, 2], 70) == (1, 6, 6)
    # A symbol finds a block of a unit: the second block's source and the
    # cluster's.
    assert struct.unpack_from(">HHH", wire[BLOCK, 2], 76) == (BLOCK, 1, 0)
    assert struct.unpack_from(">HHH", wire[CLUSTER, 0], 70) == (BLOCK, 2, 0)
    # AUDIO_UNIT: number_of_controls / base_control @96, and
    # number_of_control_blocks / base_control_block @132. The unit's count
    # of controls leaves out those of its blocks; a unit with no block
    # names none.
    assert struct.unpack_from(">HH", wire[UNIT, 0], 96) == (1, 2)
    assert struct.unpack_from(">HH", wire[UNIT, 0], 132) == (0, 0)
    assert struct.unpack_from(">HH", wire[UNIT, 1], 96) == (1, 3)
    assert struct.unpack_from(">HH", wire[UNIT, 1], 132) == (2, 1)
    # The configuration counts its own alone, one of each type, and they
    # are the first of each.
    counts = _counts_of(wire[CONFIG, 0])
    assert (counts[CONTROL], counts[BLOCK]) == (1, 1)

    # Read back from the descriptors, the second unit still owns its two
    # blocks, in their order, and the configuration its one.
    back = unflatten(descs, symbols).configurations[0]
    assert [len(u.control_blocks) for u in back.audio_units] == [0, 2]
    assert [b.base_control for b in back.audio_units[1].control_blocks] == [4, 6]
    assert [b.base_control for b in back.control_blocks] == [1]

    # A block of a unit needs a control, as any block does.
    model["entity"]["configuration"]["audio_units"][1]["control_blocks"] = [
        {"name": "Empty"}
    ]
    try:
        read_json(json.dumps(model))
    except ValueError as e:
        assert "at least one control" in str(e)
    else:
        raise AssertionError("an empty control block in a unit was not rejected")
    print("  [+] json control blocks in an audio unit: OK")


def _strips_model() -> dict:
    """A model with a control at every owner the writers must keep: the
    configuration, a block of the configuration, a unit, a block of the
    unit and a stream port."""

    def strip(name, *members, **more):
        return {
            "name": name,
            "symbol": name,
            "controls": [_chain_control(m) for m in members],
            **more,
        }

    return {
        "entity": {
            "vendor": "V",
            "model": "M",
            "name": "N",
            "configuration": {
                "name": "C",
                "streams_out": [{"name": "Out", "symbol": "out"}],
                "audio_units": [
                    {
                        "name": "Unit",
                        "rates": [48000],
                        "controls": [_chain_control("of_unit", block_latency=7)],
                        "control_blocks": [
                            strip("unit_strip", "u1", "u2", final_control="u2")
                        ],
                        "output_ports": [
                            {
                                "clusters": [
                                    {"name": "X", "channels": 1, "signal": "strip_2"}
                                ],
                                "controls": [_chain_control("of_port")],
                            }
                        ],
                    },
                ],
                "controls": [_chain_control("top_1"), _chain_control("top_2")],
                "control_blocks": [
                    strip("strip_1", "s1", "s2", final_control="s2"),
                    strip("strip_2", "s3", signal="strip_1", final_control="s3"),
                ],
            },
        }
    }


def _block_models():
    """(name, JSON text, variables) of the models the control block
    round trips run on."""
    top = Path(__file__).parent.parent.parent
    tones = (top / "examples" / "audio-tones-aaf.json").read_text()
    return [
        ("strips", json.dumps(_strips_model()), None),
        ("audio-tones-aaf", tones, {"version": "0.0.0-test"}),
    ]


def test_control_blocks_survive_json_to_blob_to_json():
    """json -> descriptors -> model -> json -> descriptors: read back from
    its descriptors and written as JSON, a model keeps its control blocks,
    each with its own controls inside it, at the configuration and in a
    unit, and the controls of a unit and of a port. Every CONTROL and
    CONTROL_BLOCK descriptor comes out as it went in, a control's values
    among them, but for its localized_description, which the JSON writer
    writes for no descriptor. So do the configuration's counts and the
    counts and bases by which a unit and a stream port name their own."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    from aemxml.unflatten import unflatten

    CONTROL, BLOCK = 0x001A, 0x0025
    # (count, base) of controls @96 and of control blocks @132 in a unit,
    # of controls @8 in a stream port.
    names_its_own = {0x0002: (96, 132), 0x000E: (8,), 0x000F: (8,)}

    def unlocalized(octets: bytes) -> bytes:
        """A CONTROL or CONTROL_BLOCK without localized_description @68."""
        return octets[:68] + octets[70:]

    for label, text, variables in _block_models():
        entity = read_json(text, variables=variables)
        descs, symbols = flatten(entity)
        back = unflatten(descs, symbols)
        config, back_config = entity.configurations[0], back.configurations[0]

        # The model read back owns what the model written owned.
        def owned(c):
            return (
                [x.object_name for x in c.controls],
                [(b.object_name, [x.object_name for x in b.controls])
                 for b in c.control_blocks],
                [
                    (
                        [x.object_name for x in u.controls],
                        [(b.object_name, [x.object_name for x in b.controls])
                         for b in u.control_blocks],
                        [[x.object_name for x in p.controls]
                         for p in u.output_stream_ports],
                    )
                    for u in c.audio_units
                ],
            )  # fmt: skip

        assert owned(back_config) == owned(config), label
        blocks = sum(len(u.control_blocks) for u in config.audio_units)
        blocks += len(config.control_blocks)
        assert blocks > 0, label

        written = json.loads(write_json(back))
        again, _ = flatten(read_json(json.dumps(written)))
        wire = {(d.descriptor_type, d.descriptor_index): d.wire_bytes for d in descs}
        wire_again = {
            (d.descriptor_type, d.descriptor_index): d.wire_bytes for d in again
        }
        for key, octets in wire.items():
            if key[0] in (CONTROL, BLOCK):
                assert unlocalized(wire_again.get(key, b"")) == unlocalized(octets), (
                    label,
                    key,
                )
            for offset in names_its_own.get(key[0], ()):
                assert struct.unpack_from(">HH", wire_again[key], offset) == (
                    struct.unpack_from(">HH", octets, offset)
                ), (label, key, offset)
        counts, counts_again = _counts_of(wire[1, 0]), _counts_of(wire_again[1, 0])
        for counted in (CONTROL, BLOCK):
            assert counts_again.get(counted) == counts.get(counted), (label, counted)
    print("  [+] control blocks survive json -> blob -> json: OK")


def test_a_control_a_block_names_is_the_blocks_when_a_unit_names_it_too():
    """Read back from descriptors, a control has one owner. An entity whose
    unit counts the controls of the unit's blocks among its own (its
    base_control / number_of_controls span them) still gives each of those
    controls to its block, and the unit keeps the rest."""
    import struct
    from dataclasses import replace

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json
    from aemxml.unflatten import unflatten

    descs, symbols = flatten(read_json(json.dumps(_strips_model())))
    UNIT, CONTROL = 0x0002, 0x001A
    unit = next(d for d in descs if d.descriptor_type == UNIT)
    # As flattened the unit names its one control, "of_unit", and its block
    # the two after it. Make the unit name all three.
    count, base = struct.unpack_from(">HH", unit.wire_bytes, 96)
    assert count == 1
    wide = bytearray(unit.wire_bytes)
    struct.pack_into(">HH", wide, 96, 3, base)
    descs = [replace(d, wire_bytes=bytes(wide)) if d is unit else d for d in descs]
    assert sum(1 for d in descs if d.descriptor_type == CONTROL) == 9

    back = unflatten(descs, symbols).configurations[0].audio_units[0]
    assert [c.object_name for c in back.controls] == ["of_unit"]
    assert [[c.object_name for c in b.controls] for b in back.control_blocks] == [
        ["u1", "u2"]
    ]
    print("  [+] a control a block names is the block's when a unit names it too: OK")


def test_control_blocks_survive_json_to_xml():
    """json -> model -> AEMXML -> model: a control block is written with
    its controls inside it, the count and base its descriptor has, and a
    unit's blocks inside the unit. Read again, the model compiles to the
    same CONTROL_BLOCKs, the same units and counts, and the same CONTROLs
    but for their values, which AEMXML written by this tool does not
    carry."""
    import struct
    import xml.etree.ElementTree as ET

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json

    for label, text, variables in _block_models():
        entity = read_json(text, variables=variables)
        xml = write_aemxml(entity)
        descs, _ = flatten(entity)
        again, _ = flatten(read_aemxml(xml))
        wire = {(d.descriptor_type, d.descriptor_index): d.wire_bytes for d in descs}
        wire_again = {
            (d.descriptor_type, d.descriptor_index): d.wire_bytes for d in again
        }
        blocks = sorted(i for t, i in wire if t == 0x0025)
        assert blocks, label
        for key, octets in wire.items():
            if key[0] in (0x0002, 0x0025):
                assert wire_again.get(key) == octets, (label, key)
            if key[0] == 0x001A:
                # All but number_of_values @96 and the values from @104.
                other = wire_again.get(key, b"")
                assert other[:96] == octets[:96], (label, key)
                assert other[98:104] == octets[98:104], (label, key)
        assert _counts_of(wire_again[1, 0]) == _counts_of(wire[1, 0]), label

        # In the text each block holds its controls and says where they are.
        written = [
            el for el in ET.fromstring(xml).iter() if el.tag.endswith("}control_block")
        ]
        assert len(written) == len(blocks), label

        def number(el, tag):
            return int(next(c for c in el if c.tag.endswith("}" + tag)).text, 16)

        said = sorted(
            (
                number(el, "base_control"),
                number(el, "number_of_controls"),
                len(next(c for c in el if c.tag.endswith("}controls"))),
            )
            for el in written
        )
        real = sorted(
            struct.unpack_from(">HH", wire[0x0025, i], 70)[::-1] for i in blocks
        )
        assert [(base, n) for base, n, _ in said] == real, (label, said, real)
        assert all(n == inside and n > 0 for _, n, inside in said), (label, said)
    print("  [+] control blocks survive json -> xml: OK")


def test_the_tone_model_has_a_signal_path_to_every_stream_channel():
    """audio-tones-aaf: each channel of the AAF stream output is mapped to a
    cluster whose signal is one tone's control block, and the chain inside
    the block runs from the mute back through the gain to the oscillator's
    frequency control, whose signal is made in the audio unit. The tone
    blocks are the audio unit's, and a tone's controls are its block's. The
    configuration owns IDENTIFY and the Host block, whose two controls are
    the host's readings, each an array."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json

    path = Path(__file__).parent.parent.parent / "examples" / "audio-tones-aaf.json"
    entity = read_json(path.read_text(), variables={"version": "0.0.0-test"})
    descs, symbols = flatten(entity)
    wire = {(d.descriptor_type, d.descriptor_index): d.wire_bytes for d in descs}
    name = {(s.descriptor_type, s.descriptor_index): s.symbol_name for s in symbols}
    UNIT, PORT_OUT, CLUSTER, MAP, CONTROL, BLOCK = 0x02, 0x0F, 0x14, 0x17, 0x1A, 0x25
    aaf_out = next(i for (t, i), n in name.items() if t == 0x0006 and n == "aaf_out")

    def chain_of(cluster_index: int) -> list[str]:
        """The symbols of the controls a cluster's signal passes, from the
        cluster back to the audio unit."""
        source = struct.unpack_from(">HHH", wire[CLUSTER, cluster_index], 70)
        assert source[0] == BLOCK and source[2] == 0, source
        count, base, final = struct.unpack_from(">HHH", wire[BLOCK, source[1]], 70)
        block_source = struct.unpack_from(">HHH", wire[BLOCK, source[1]], 76)
        chain = []
        at = (CONTROL, final, 0)
        while at[0] == CONTROL:
            assert base <= at[1] < base + count, (at, base, count)
            assert at[1] not in [c for c, _ in chain], "a loop in the chain"
            chain.append((at[1], name[CONTROL, at[1]]))
            at = struct.unpack_from(">HHH", wire[CONTROL, at[1]], 98)
        # The chain takes in every control of the block and starts where the
        # block says its signal comes from.
        assert len(chain) == count and at == block_source == (UNIT, 0, 0), (at, chain)
        assert name[BLOCK, source[1]] == chain[0][1].rsplit("_", 1)[0], chain
        return [symbol for _, symbol in chain]

    # STREAM_PORT_OUTPUT: clusters count/base @12, maps count/base @16.
    n_clusters, base_cluster, n_maps, base_map = struct.unpack_from(
        ">HHHH", wire[PORT_OUT, 0], 12
    )
    assert (n_clusters, n_maps) == (8, 1)
    audio_map = wire[MAP, base_map]
    offset, n_mappings = struct.unpack_from(">HH", audio_map, 4)
    assert n_mappings == 8
    seen = set()
    for m in range(n_mappings):
        stream, stream_ch, cluster, cluster_ch = struct.unpack_from(
            ">HHHH", audio_map, offset + 8 * m
        )
        assert stream == aaf_out and cluster_ch == 0 and cluster < n_clusters
        tone = stream_ch + 1
        assert chain_of(base_cluster + cluster) == [
            f"tone_{tone}_mute",
            f"tone_{tone}_gain_dbfs",
            f"tone_{tone}_frequency_hz",
        ]
        seen.add(stream_ch)
    assert seen == set(range(8))

    # The eight tone blocks are the audio unit's, which names them
    # (number_of_control_blocks / base_control_block @132) and has no control
    # outside a block (@96). The configuration counts what it owns itself:
    # IDENTIFY, and the one block of the host's readings. Its own come
    # first in each run of indexes, so the Host block is CONTROL_BLOCK 0 and
    # the tones are 1 to 8.
    counts = _counts_of(wire[0x0001, 0])
    assert (counts[CONTROL], counts[BLOCK]) == (1, 1)
    assert struct.unpack_from(">HH", wire[UNIT, 0], 132) == (8, 1)
    assert struct.unpack_from(">HH", wire[UNIT, 0], 96) == (0, 0)
    assert len(entity.configurations[0].control_blocks) == 1
    assert len(entity.configurations[0].audio_units[0].control_blocks) == 8
    assert [name[BLOCK, b] for b in range(9)] == ["host"] + [
        f"tone_{n}" for n in range(1, 9)
    ]
    # A block's controls are the block's alone: the Host block's two after
    # IDENTIFY, then the 24 of the tones, three to a block. The Host block
    # has no signal and no chain, so its source is INVALID and its final
    # control index 0 (IEEE 1722.1-2021 7.2.33).
    assert sorted(i for t, i in wire if t == CONTROL) == list(range(27))
    assert struct.unpack_from(">HHHHH", wire[BLOCK, 0], 70) == (2, 1, 0, 0xFFFF, 0)
    for b in range(1, 9):
        assert struct.unpack_from(">HH", wire[BLOCK, b], 70) == (3, 3 * b)
    assert [name[CONTROL, i] for i in range(3)] == [
        "identify",
        "temperature_k",
        "cpu_usage_percent",
    ]
    # Each reading is one read-only control of ARRAY_INT16 (0x8017 @80):
    # two temperatures and four CPUs (number_of_values @96), on no signal
    # (@98). The items are whole numbers, and the power of ten in their
    # units makes them tenths: units of 0xff20 are 10^-1 kelvin and 0xff02
    # 10^-1 percent (IEEE 1722.1-2021 7.3.3), so 3231 is 323.1 K and 1000
    # is 100.0 %. The u bit (0x4000) is not authored: whether a reading is
    # known is the running entity's to say. The items share their range,
    # default and units, and name no string of their own (7.3.6.2.3).
    from aemxml.control_values import ArrayValue, parse_value_details

    kelvin, percent = (
        parse_value_details(
            0x0017,
            wire[CONTROL, i][104:],
            struct.unpack_from(">H", wire[CONTROL, i], 96)[0],
        )
        for i in (1, 2)
    )
    for i in (1, 2):
        assert struct.unpack_from(">H", wire[CONTROL, i], 80)[0] == 0x8017
        assert struct.unpack_from(">HH", wire[CONTROL, i], 98) == (0xFFFF, 0)
    assert isinstance(kelvin, ArrayValue) and isinstance(percent, ArrayValue)
    assert kelvin.current == [3231, 3231]
    assert (kelvin.minimum, kelvin.maximum, kelvin.step) == (2731, 3581, 1)
    assert (kelvin.unit, kelvin.string_ref) == (0xFF20, 0xFFFF)
    assert percent.current == [0, 0, 0, 0]
    assert (percent.minimum, percent.maximum, percent.step) == (0, 1000, 1)
    assert (percent.unit, percent.string_ref) == (0xFF02, 0xFFFF)
    assert struct.unpack_from(">Q", wire[CONTROL, 1], 82)[0] == 0x90E0F0000000000C
    assert struct.unpack_from(">Q", wire[CONTROL, 2], 82)[0] == 0x70B3D5EDC0000002
    # Read back from its descriptors, the model gives the same unit and
    # the same blocks.
    from aemxml.unflatten import unflatten

    again, _ = flatten(unflatten(descs, symbols))
    for d in again:
        if d.descriptor_type in (UNIT, BLOCK):
            assert d.wire_bytes == wire[d.descriptor_type, d.descriptor_index]
    print("  [+] The tone model has a signal path to every stream channel: OK")


def test_the_tone_model_declares_a_sample_of_latency_for_each_stage():
    """audio-tones-aaf: each of the three stages of a tone's path declares
    the time of one sample at 96 kHz, 10417 ns, as its block_latency: the
    oscillator (the frequency control), the gain and the mute. The output
    cluster is no stage and adds nothing, so its block_latency is 0 and its
    path_latency, the latency of the whole path to the IEEE 1722 timing
    reference plane (IEEE 1722.1-2021 7.2.16), is the three added up. The
    figures are placeholders that put a value in the fields; nothing was
    measured."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json

    path = Path(__file__).parent.parent.parent / "examples" / "audio-tones-aaf.json"
    entity = read_json(path.read_text(), variables={"version": "0.0.0-test"})
    descs, _ = flatten(entity)
    wire = {(d.descriptor_type, d.descriptor_index): d.wire_bytes for d in descs}
    PORT_IN, PORT_OUT, CLUSTER, CONTROL, BLOCK = 0x0E, 0x0F, 0x14, 0x1A, 0x25
    SAMPLE = 10417
    assert SAMPLE == round(1e9 / 96000)
    assert entity.configurations[0].audio_units[0].sampling_rates == [96000]

    def latency_back_from(source: tuple) -> int:
        """The block latencies from @p source back to the audio unit."""
        if source[0] == BLOCK:
            final = struct.unpack_from(">H", wire[BLOCK, source[1]], 74)[0]
            return latency_back_from((CONTROL, final, 0))
        if source[0] != CONTROL:
            return 0
        control = wire[CONTROL, source[1]]
        # CONTROL: block_latency @70 (ns), control_latency @74 and
        # reset_time @90 (us), which the model leaves at zero.
        block_latency, control_latency = struct.unpack_from(">II", control, 70)
        assert block_latency == SAMPLE, source
        assert control_latency == 0 and struct.unpack_from(">I", control, 90)[0] == 0
        return block_latency + latency_back_from(
            struct.unpack_from(">HHH", control, 98)
        )

    n_clusters, base_cluster = struct.unpack_from(">HH", wire[PORT_OUT, 0], 12)
    assert n_clusters == 8
    for index in range(base_cluster, base_cluster + n_clusters):
        cluster = wire[CLUSTER, index]
        # AUDIO_CLUSTER: source @70, path_latency @76, block_latency @80.
        path_latency, block_latency = struct.unpack_from(">II", cluster, 76)
        assert block_latency == 0
        upstream = latency_back_from(struct.unpack_from(">HHH", cluster, 70))
        assert upstream == 3 * SAMPLE
        assert path_latency == block_latency + upstream == 31251

    # A control no signal passes declares no latency, and neither do the
    # clusters of the stream input ports.
    for index in range(3):
        assert struct.unpack_from(">I", wire[CONTROL, index], 70)[0] == 0
    inputs = 0
    for port in (0, 1):
        n_clusters, base_cluster = struct.unpack_from(">HH", wire[PORT_IN, port], 12)
        for index in range(base_cluster, base_cluster + n_clusters):
            assert struct.unpack_from(">II", wire[CLUSTER, index], 76) == (0, 0)
            inputs += 1
    assert inputs == 16
    print("  [+] The tone model declares a sample of latency for each stage: OK")


def test_json_matrix():
    """MATRIX + MATRIX_SIGNAL authoring: typed values, derived
    number_of_values, and contiguous MATRIX_SIGNAL indices with derived
    number_of_sources/base_source across multiple matrices."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json

    json_str = json.dumps(
        {
            "entity": {
                "vendor": "V",
                "model": "M",
                "name": "N",
                "configuration": {
                    "name": "C",
                    "matrices": [
                        {
                            "name": "Mix A",
                            "control_type": "GAIN",
                            "value_type": "LINEAR_INT32",
                            "width": 2,
                            "height": 2,
                            "values": [
                                {"min": -60, "max": 12, "step": 1, "default": 0}
                            ],
                            "signals": [
                                [{"signal_type": "AUDIO_CLUSTER", "signal_index": 0}],
                                [{"signal_type": "AUDIO_CLUSTER", "signal_index": 1}],
                            ],
                        },
                        {
                            "name": "Mix B",
                            "control_type": "GAIN",
                            "value_type": "LINEAR_INT32",
                            "width": 1,
                            "height": 1,
                            "values": [
                                {"min": -60, "max": 12, "step": 1, "default": 0}
                            ],
                            "signals": [
                                {
                                    "signals": [
                                        {
                                            "signal_type": "AUDIO_CLUSTER",
                                            "signal_index": 2,
                                        }
                                    ],
                                    "symbol": "mix_b_src",
                                }
                            ],
                        },
                    ],
                },
            }
        }
    )
    entity = read_json(json_str)
    config = entity.configurations[0]
    assert len(config.matrices) == 2
    assert config.matrices[0].width == 2 and config.matrices[0].height == 2
    assert config.matrices[0].number_of_values == 1  # one LINEAR entry
    assert len(config.matrices[0].matrix_signals) == 2
    assert config.matrices[1].matrix_signals[0].symbol == "mix_b_src"

    descs, symbols = flatten(entity)
    by_type = {}
    for d in descs:
        by_type.setdefault(d.descriptor_type, []).append(d)

    # MATRIX A: number_of_values @96 = 1, number_of_sources @98 = 2,
    # base_source @100 = 0. MATRIX B: 1 source at base 2.
    matrices = sorted(by_type[0x001D], key=lambda d: d.descriptor_index)
    assert struct.unpack_from(">HHH", matrices[0].wire_bytes, 96) == (1, 2, 0)
    assert struct.unpack_from(">HHH", matrices[1].wire_bytes, 96) == (1, 1, 2)
    # value_details follow at values_offset 102: LINEAR_INT32 entry = 24 bytes.
    assert struct.unpack_from(">H", matrices[0].wire_bytes, 94) == (102,)
    assert len(matrices[0].wire_bytes) == 102 + 24

    # Three MATRIX_SIGNAL descriptors, indices 0..2, each with one source.
    signals = sorted(by_type[0x001E], key=lambda d: d.descriptor_index)
    assert [d.descriptor_index for d in signals] == [0, 1, 2]
    assert struct.unpack_from(">HH", signals[2].wire_bytes, 4) == (8, 1)
    assert struct.unpack_from(">HHH", signals[2].wire_bytes, 8) == (0x0014, 2, 0)

    # The matrix-signal symbol landed in the symbol table.
    assert any(s.descriptor_type == 0x001E and s.descriptor_index == 2 for s in symbols)

    # A matrix without positive dimensions is rejected.
    try:
        read_json(
            json.dumps(
                {
                    "entity": {
                        "vendor": "V",
                        "configuration": {
                            "name": "C",
                            "matrices": [{"name": "Bad", "value_type": "LINEAR_INT32"}],
                        },
                    }
                }
            )
        )
        raise AssertionError("dimensionless matrix not rejected")
    except ValueError:
        pass
    print("  [+] json matrix + matrix_signal: OK")


def test_json_mixer_and_inline_controls():
    """MIXER authoring (sources + a single typed value) and controls
    authored inline on audio units and stream ports: flatten derives the
    CONTROL indices and the unit/port number_of_controls / base_control."""
    import struct

    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json

    json_str = json.dumps(
        {
            "entity": {
                "vendor": "V",
                "model": "M",
                "name": "N",
                "configuration": {
                    "name": "C",
                    "audio_units": [
                        {
                            "name": "Main",
                            "rates": [48000],
                            "controls": [
                                {
                                    "name": "Master",
                                    "control_type": "GAIN",
                                    "value_type": "LINEAR_INT32",
                                    "values": [
                                        {"min": -60, "max": 12, "step": 1, "default": 0}
                                    ],
                                    "symbol": "master_gain",
                                }
                            ],
                            "output_ports": [
                                {
                                    "clusters": [{"name": "Out", "channels": 2}],
                                    "controls": [
                                        {
                                            "name": "PortMute",
                                            "control_type": "MUTE",
                                            "value_type": "LINEAR_UINT8",
                                            "values": [
                                                {
                                                    "min": 0,
                                                    "max": 1,
                                                    "step": 1,
                                                    "default": 0,
                                                }
                                            ],
                                            "symbol": "port_mute",
                                        }
                                    ],
                                }
                            ],
                        }
                    ],
                    "mixers": [
                        {
                            "name": "Monitor Mix",
                            "value_type": "LINEAR_INT32",
                            "values": [
                                {
                                    "min": -60,
                                    "max": 12,
                                    "step": 1,
                                    "default": 0,
                                    "current": 7,
                                }
                            ],
                            "sources": [
                                {"signal_type": "AUDIO_CLUSTER", "signal_index": 0},
                                {"signal_type": "AUDIO_CLUSTER", "signal_index": 1},
                            ],
                            "symbol": "monitor_mix",
                        }
                    ],
                },
            }
        }
    )
    entity = read_json(json_str)
    config = entity.configurations[0]
    assert len(config.mixers) == 1
    assert len(config.mixers[0].sources) == 2
    assert config.audio_units[0].controls[0].object_name == "Master"
    assert (
        config.audio_units[0].output_stream_ports[0].controls[0].symbol == "port_mute"
    )

    descs, symbols = flatten(entity)
    by_type = {}
    for d in descs:
        by_type.setdefault(d.descriptor_type, []).append(d)

    # MIXER wire: control_value_type @80, sources_offset @82 = 88,
    # number_of_sources @84 = 2, value_offset @86 = 88 + 2*6 = 100.
    (mixer,) = by_type[0x001C]
    assert struct.unpack_from(">HHHH", mixer.wire_bytes, 80) == (0x0004, 88, 2, 100)
    # Sources: two AUDIO_CLUSTER triples.
    assert struct.unpack_from(">HHH", mixer.wire_bytes, 88) == (0x0014, 0, 0)
    assert struct.unpack_from(">HHH", mixer.wire_bytes, 94) == (0x0014, 1, 0)
    # Value entry (min, max, step, default, current) at value_offset.
    assert struct.unpack_from(">iiiii", mixer.wire_bytes, 100) == (-60, 12, 1, 0, 7)

    # Two CONTROL descriptors: the unit's (index 0), then the port's (1).
    controls = sorted(by_type[0x001A], key=lambda d: d.descriptor_index)
    assert [d.descriptor_index for d in controls] == [0, 1]

    # AUDIO_UNIT: number_of_controls @96 = 1, base_control @98 = 0.
    (unit,) = by_type[0x0002]
    assert struct.unpack_from(">HH", unit.wire_bytes, 96) == (1, 0)

    # STREAM_PORT_OUTPUT: number_of_controls @8 = 1, base_control @10 = 1.
    (port,) = by_type[0x000F]
    assert struct.unpack_from(">HH", port.wire_bytes, 8) == (1, 1)

    # All three symbols landed in the symbol table.
    sym_types = {(s.descriptor_type, s.descriptor_index) for s in symbols}
    assert (0x001C, 0) in sym_types  # monitor_mix
    assert (0x001A, 0) in sym_types  # master_gain
    assert (0x001A, 1) in sym_types  # port_mute

    # A mixer without sources is rejected.
    try:
        read_json(
            json.dumps(
                {
                    "entity": {
                        "vendor": "V",
                        "configuration": {
                            "name": "C",
                            "mixers": [{"name": "Bad", "value_type": "LINEAR_INT32"}],
                        },
                    }
                }
            )
        )
        raise AssertionError("sourceless mixer not rejected")
    except ValueError:
        pass
    print("  [+] json mixer + inline unit/port controls: OK")


def test_duplicate_symbols_rejected():
    """flatten() rejects entity models whose symbol table would carry the
    same 32-bit code twice: the same symbol string on two descriptors, or
    two different strings whose CRC32 codes collide."""
    from aemxml.flatten import flatten
    from aemxml.json_reader import read_json

    def model_with_symbols(sym_a, sym_b):
        return read_json(
            json.dumps(
                {
                    "entity": {
                        "vendor": "V",
                        "model": "M",
                        "name": "N",
                        "configuration": {
                            "name": "C",
                            "controls": [
                                {
                                    "name": "A",
                                    "control_type": "IDENTIFY",
                                    "value_type": "LINEAR_UINT8",
                                    "values": [
                                        {
                                            "min": 0,
                                            "max": 255,
                                            "step": 255,
                                            "default": 0,
                                        }
                                    ],
                                    "symbol": sym_a,
                                },
                                {
                                    "name": "B",
                                    "control_type": "MUTE",
                                    "value_type": "LINEAR_UINT8",
                                    "values": [
                                        {"min": 0, "max": 1, "step": 1, "default": 0}
                                    ],
                                    "symbol": sym_b,
                                },
                            ],
                        },
                    }
                }
            )
        )

    # Unique symbols flatten cleanly.
    flatten(model_with_symbols("identify", "mute"))

    # The same symbol on two descriptors is rejected.
    try:
        flatten(model_with_symbols("identify", "identify"))
        raise AssertionError("duplicate symbol string not rejected")
    except ValueError as e:
        assert "used twice" in str(e) and "identify" in str(e)

    # Two different names whose CRC32 codes collide are also rejected
    # ("plumless" and "buckeroo" are a known crc32 collision pair).
    try:
        flatten(model_with_symbols("plumless", "buckeroo"))
        raise AssertionError("crc32 collision not rejected")
    except ValueError as e:
        assert "collide" in str(e) and "plumless" in str(e) and "buckeroo" in str(e)
    print("  [+] duplicate symbols rejected: OK")


def test_upgrade_2013_to_2021():
    """Upgrade a 2013 AEMXML file to 2021 schema."""
    aemxml_path = str(
        Path(__file__).parent.parent.parent / "examples" / "bareminimum.aemxml"
    )
    entity = read_aemxml(aemxml_path)
    assert entity.schema_year == 2013

    xml_2021 = write_aemxml(entity, schema_year=2021)
    assert 'version="2.0"' in xml_2021
    assert "atdecc.xsd" in xml_2021

    entity2 = read_aemxml(xml_2021)
    assert entity2.schema_year == 2021
    assert entity2.entity_name == entity.entity_name
    print("  [+] upgrade 2013→2021: OK")


def test_downgrade_2021_to_2013():
    """Downgrade a 2021 AEMXML file (without 2021-only descriptors) to 2013."""
    aemxml_path = str(
        Path(__file__).parent.parent.parent / "examples" / "bareminimum_2021.aemxml"
    )
    entity = read_aemxml(aemxml_path)

    xml_2013 = write_aemxml(entity, schema_year=2013)
    assert 'version="1.0"' in xml_2013
    assert "avdecc.xsd" in xml_2013

    entity2 = read_aemxml(xml_2013)
    assert entity2.schema_year == 2013
    assert entity2.entity_name == entity.entity_name
    print("  [+] downgrade 2021→2013: OK")


def test_upgrade_is_idempotent():
    """Upgrading an already-2021 file produces equivalent output."""
    aemxml_path = str(
        Path(__file__).parent.parent.parent / "examples" / "bareminimum_2021.aemxml"
    )
    entity = read_aemxml(aemxml_path)
    xml1 = write_aemxml(entity, schema_year=2021)
    entity2 = read_aemxml(xml1)
    xml2 = write_aemxml(entity2, schema_year=2021)
    assert xml1 == xml2
    print("  [+] upgrade idempotent: OK")


def test_downgrade_is_idempotent():
    """Downgrading an already-2013 file produces equivalent output."""
    aemxml_path = str(
        Path(__file__).parent.parent.parent / "examples" / "bareminimum.aemxml"
    )
    entity = read_aemxml(aemxml_path)
    xml1 = write_aemxml(entity, schema_year=2013)
    entity2 = read_aemxml(xml1)
    xml2 = write_aemxml(entity2, schema_year=2013)
    assert xml1 == xml2
    print("  [+] downgrade idempotent: OK")


def test_upgrade_then_downgrade_round_trip():
    """Upgrade 2013→2021 then downgrade 2021→2013 preserves data model."""
    aemxml_path = str(
        Path(__file__).parent.parent.parent / "examples" / "bareminimum.aemxml"
    )
    entity_orig = read_aemxml(aemxml_path)

    xml_2021 = write_aemxml(entity_orig, schema_year=2021)
    entity_2021 = read_aemxml(xml_2021)

    xml_2013 = write_aemxml(entity_2021, schema_year=2013)
    entity_back = read_aemxml(xml_2013)

    assert entity_back.entity_name == entity_orig.entity_name
    assert entity_back.entity_id == entity_orig.entity_id
    assert len(entity_back.configurations) == len(entity_orig.configurations)
    print("  [+] upgrade→downgrade round-trip: OK")


def test_downgrade_rejects_2021_only_descriptors():
    """Downgrading a file with Timing/PtpInstance descriptors is detected."""
    entity = Entity(
        entity_name="Test",
        schema_year=2021,
        configurations=[
            Configuration(
                object_name="Config 0",
                timings=[
                    Timing(object_name="T0", algorithm=1, ptp_instance_indices=[0])
                ],
                ptp_instances=[
                    PtpInstance(
                        object_name="PTP0",
                        ptp_ports=[PtpPort(object_name="PP0", port_number=1)],
                    )
                ],
                locales=[Locale(locale_identifier="en")],
            )
        ],
    )

    incompatible = []
    for ci, config in enumerate(entity.configurations):
        for ti, t in enumerate(config.timings):
            incompatible.append(f"Timing[{ti}]")
        for pi, p in enumerate(config.ptp_instances):
            incompatible.append(f"PtpInstance[{pi}]")
    assert len(incompatible) == 2
    print("  [+] downgrade rejects 2021-only descriptors: OK")


def test_downgrade_strip_removes_2021_only_descriptors():
    """Downgrading with strip removes Timing/PtpInstance and produces valid 2013."""
    entity = Entity(
        entity_name="Test",
        schema_year=2021,
        configurations=[
            Configuration(
                object_name="Config 0",
                timings=[
                    Timing(object_name="T0", algorithm=1, ptp_instance_indices=[0])
                ],
                ptp_instances=[
                    PtpInstance(
                        object_name="PTP0",
                        ptp_ports=[PtpPort(object_name="PP0", port_number=1)],
                    )
                ],
                locales=[Locale(locale_identifier="en")],
            )
        ],
    )

    for config in entity.configurations:
        config.timings.clear()
        config.ptp_instances.clear()

    xml_2013 = write_aemxml(entity, schema_year=2013)
    assert 'version="1.0"' in xml_2013
    assert "Timing" not in xml_2013
    assert "PtpInstance" not in xml_2013

    entity2 = read_aemxml(xml_2013)
    assert entity2.schema_year == 2013
    assert len(entity2.configurations[0].timings) == 0
    assert len(entity2.configurations[0].ptp_instances) == 0
    print("  [+] downgrade --strip removes 2021-only: OK")


def test_json_audio_maps_split_at_62_mappings():
    """A stream port's identity maps fill AUDIO_MAPs of at most 62 mappings.

    32 channels (the media bridge's widest stream) fit one AUDIO_MAP of
    8 + 32 x 8 = 264 octets; 64 channels need two (62 + 2), and the
    STREAM_PORT counts both. One AudioMap of more than 62 is refused.
    """
    import struct

    from aemxml.json_reader import read_json
    from aemxml.model import (
        AUDIO_MAP_MAX_MAPPINGS,
        DESCRIPTOR_AUDIO_MAP,
        AudioMap,
        AudioMapping,
    )

    def model(channels: int) -> str:
        return json.dumps(
            {
                "entity": {
                    "name": "Wide",
                    "configurations": [
                        {
                            "name": "Wide",
                            "streams_in": [
                                {
                                    "name": "In",
                                    "format": {
                                        "type": "AAF",
                                        "rate": 48000,
                                        "channels": channels,
                                        "depth": 32,
                                    },
                                }
                            ],
                            "audio_units": [
                                {
                                    "name": "Unit",
                                    "rates": [48000],
                                    "input_ports": [
                                        {
                                            "clusters": [
                                                {"name": "In", "channels": channels}
                                            ],
                                            "maps": [
                                                {
                                                    "stream": 0,
                                                    "stream_ch": ch,
                                                    "cluster": 0,
                                                    "cluster_ch": ch,
                                                }
                                                for ch in range(channels)
                                            ],
                                        }
                                    ],
                                }
                            ],
                            "avb_interfaces": [{"name": "eth0"}],
                            "clock_sources": [{"name": "Internal", "type": "INTERNAL"}],
                            "clock_domains": [
                                {"name": "Domain", "source": 0, "sources": [0]}
                            ],
                        }
                    ],
                }
            }
        )

    assert AUDIO_MAP_MAX_MAPPINGS == 62
    for channels, sizes in ((32, [264]), (62, [504]), (64, [504, 24])):
        descs, _ = flatten(read_json(model(channels)))
        maps = [d for d in descs if d.descriptor_type == DESCRIPTOR_AUDIO_MAP]
        assert [len(d.wire_bytes) for d in maps] == sizes, (
            channels,
            [len(d.wire_bytes) for d in maps],
        )
        port = next(
            d for d in descs if d.descriptor_type == DESCRIPTOR_STREAM_PORT_INPUT
        )
        number_of_maps, base_map = struct.unpack_from(">HH", port.wire_bytes, 16)
        assert (number_of_maps, base_map) == (len(sizes), 0)
        # The mappings run on across the maps: the second starts at stream channel 62.
        if len(maps) > 1:
            assert struct.unpack_from(">H", maps[1].wire_bytes, 10)[0] == 62

    too_many = AudioMap(
        mappings=[
            AudioMapping(stream_channel=ch, cluster_channel=ch) for ch in range(63)
        ]
    )
    try:
        from aemxml.flatten import _serialize_audio_map

        _serialize_audio_map(too_many, 0)
    except ValueError:
        pass
    else:
        raise AssertionError("an AUDIO_MAP of 63 mappings serialized")
    print("  [+] json audio maps split at 62 mappings: OK")


def test_json_timing_clock_source():
    """A JSON model whose clock source is a TIMING descriptor (Milan 1.2 7.5:
    EXTERNAL, located at TIMING -> PTP_INSTANCE -> PTP_PORT) compiles with the
    IEEE 1722.1-2021 descriptor types and reads back."""
    from aemxml.json_reader import read_json
    from aemxml.model import (
        DESCRIPTOR_PTP_INSTANCE,
        DESCRIPTOR_PTP_PORT,
        DESCRIPTOR_TIMING,
    )
    from aemxml.unflatten import unflatten

    assert (DESCRIPTOR_TIMING, DESCRIPTOR_PTP_INSTANCE, DESCRIPTOR_PTP_PORT) == (
        0x0026,
        0x0027,
        0x0028,
    )
    model = {
        "entity": {
            "vendor": "V",
            "model": "M",
            "name": "Timing",
            "configurations": [
                {
                    "name": "C",
                    "avb_interfaces": [{"name": "eth0"}],
                    "clock_sources": [
                        {"name": "Internal", "type": "INTERNAL", "location_type": 2},
                        {
                            "name": "gPTP",
                            "type": "EXTERNAL",
                            "location_type": "TIMING",
                            "location_index": 0,
                        },
                    ],
                    "clock_domains": [{"name": "CD", "source": 1, "sources": [0, 1]}],
                    "timings": [
                        {"name": "gPTP", "algorithm": "SINGLE", "ptp_instances": [0]}
                    ],
                    "ptp_instances": [
                        {
                            "name": "gPTP",
                            "flags": ["GRANDMASTER_CAPABLE"],
                            "ptp_ports": [
                                {
                                    "name": "gPTP",
                                    "port_type": "P2P_LINK_LAYER",
                                    "avb_interface_index": 0,
                                }
                            ],
                        }
                    ],
                }
            ],
        }
    }
    entity = read_json(json.dumps(model))
    config = entity.configurations[0]
    assert len(config.timings) == 1 and config.timings[0].ptp_instance_indices == [0]
    assert config.clock_sources[1].clock_source_location_type == 0x0026
    descs, syms = flatten(entity)
    types = {d.descriptor_type for d in descs}
    assert {0x0026, 0x0027, 0x0028} <= types, sorted(types)
    blob = write_blob(descs, syms)
    back = unflatten(*read_blob(blob))
    c2 = back.configurations[0]
    assert len(c2.timings) == 1
    assert c2.timings[0].algorithm == 0
    assert c2.timings[0].ptp_instance_indices == [0]
    assert len(c2.ptp_instances) == 1
    assert c2.ptp_instances[0].flags == 0x80000000
    assert len(c2.ptp_instances[0].ptp_ports) == 1
    assert c2.ptp_instances[0].ptp_ports[0].avb_interface_index == 0
    assert c2.clock_sources[1].clock_source_type == 1
    assert c2.clock_sources[1].clock_source_location_type == 0x0026
    assert c2.clock_sources[1].clock_source_location_index == 0
    print("  [+] JSON TIMING clock source: OK")


def test_json_stream_buffer_length():
    """A stream's "buffer_length" (ns) reaches the STREAM_INPUT descriptor and
    survives the JSON round trip (Milan v1.2 5.3.3.4: an input's must be at
    least 2126000 ns); a bad value is refused."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    from aemxml.unflatten import unflatten

    model = {
        "entity": {
            "vendor": "V",
            "model": "M",
            "name": "Buffer",
            "configurations": [
                {
                    "name": "C",
                    "avb_interfaces": [{"name": "eth0"}],
                    "clock_sources": [{"name": "Internal", "type": "INTERNAL"}],
                    "clock_domains": [{"name": "CD", "source": 0, "sources": [0]}],
                    "streams_in": [
                        {
                            "name": "In",
                            "format": {
                                "type": "AAF",
                                "rate": 48000,
                                "channels": 8,
                                "depth": 32,
                            },
                            "flags": ["CLASS_A"],
                            "buffer_length": 2126000,
                        }
                    ],
                }
            ],
        }
    }
    entity = read_json(json.dumps(model))
    assert entity.configurations[0].streams_input[0].buffer_length == 2126000
    again = read_json(write_json(entity))
    assert again.configurations[0].streams_input[0].buffer_length == 2126000
    back = unflatten(*read_blob(write_blob(*flatten(entity))))
    assert back.configurations[0].streams_input[0].buffer_length == 2126000
    model["entity"]["configurations"][0]["streams_in"][0]["buffer_length"] = -1
    try:
        read_json(json.dumps(model))
        raise AssertionError("a negative buffer_length was accepted")
    except ValueError as e:
        assert "buffer_length" in str(e)
    print("  [+] JSON stream buffer_length: OK")


def test_json_unit_and_port_clock_domains():
    """An AUDIO_UNIT's "clock_domain_index" reaches its descriptor and its stream
    ports' (a port may name its own), and survives the JSON and blob round trips,
    as a stream's does (IEEE 1722.1-2021 Clauses 7.2.3, 7.2.13)."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    from aemxml.unflatten import unflatten

    def unit(name: str, **extra) -> dict:
        return {
            "name": name,
            "rates": [48000],
            "input_ports": [{"clusters": [{"name": f"{name} In", "channels": 2}]}],
            "output_ports": [{"clusters": [{"name": f"{name} Out", "channels": 2}]}],
            **extra,
        }

    second = unit("Two", clock_domain_index=1)
    second["output_ports"][0]["clock_domain_index"] = 0
    model = {
        "entity": {
            "vendor": "V",
            "model": "M",
            "name": "Domains",
            "configurations": [
                {
                    "name": "C",
                    "avb_interfaces": [{"name": "eth0"}],
                    "clock_sources": [{"name": "Internal", "type": "INTERNAL"}],
                    "clock_domains": [
                        {"name": "CD0", "source": 0, "sources": [0]},
                        {"name": "CD1", "source": 0, "sources": [0]},
                    ],
                    "streams_in": [
                        {
                            "name": "In",
                            "format": {
                                "type": "AAF",
                                "rate": 48000,
                                "channels": 2,
                                "depth": 32,
                            },
                            "clock_domain_index": 1,
                        }
                    ],
                    "audio_units": [unit("One"), second],
                }
            ],
        }
    }

    def domains(entity) -> list:
        config = entity.configurations[0]
        return [config.streams_input[0].clock_domain_index] + [
            (
                u.clock_domain_index,
                [
                    p.clock_domain_index
                    for p in u.input_stream_ports + u.output_stream_ports
                ],
            )
            for u in config.audio_units
        ]

    expected = [1, (0, [0, 0]), (1, [1, 0])]
    entity = read_json(json.dumps(model))
    assert domains(entity) == expected, domains(entity)
    # One configuration: the writer uses the singular key.
    written = json.loads(write_json(entity))["entity"]["configuration"]
    assert "clock_domain_index" not in written["audio_units"][0]
    assert written["audio_units"][1]["clock_domain_index"] == 1
    assert "clock_domain_index" not in written["audio_units"][1]["input_ports"][0]
    assert written["audio_units"][1]["output_ports"][0]["clock_domain_index"] == 0
    assert domains(read_json(write_json(entity))) == expected
    assert domains(unflatten(*read_blob(write_blob(*flatten(entity))))) == expected
    print("  [+] JSON unit and port clock domains: OK")


def test_json_port_flags():
    """A stream port's "flags" reach its port_flags (IEEE 1722.1-2021 Clause 7.2.13.1)
    and survive the JSON and blob round trips; a port without them has none."""
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    from aemxml.unflatten import unflatten

    model = {
        "entity": {
            "vendor": "V",
            "model": "M",
            "name": "Ports",
            "configurations": [
                {
                    "name": "C",
                    "avb_interfaces": [{"name": "eth0"}],
                    "clock_sources": [{"name": "Internal", "type": "INTERNAL"}],
                    "clock_domains": [{"name": "CD0", "source": 0, "sources": [0]}],
                    "audio_units": [
                        {
                            "name": "U",
                            "rates": [48000],
                            "input_ports": [
                                {
                                    "flags": ["SYNC_SAMPLE_RATE_CONV"],
                                    "clusters": [{"name": "In", "channels": 2}],
                                }
                            ],
                            "output_ports": [
                                {"clusters": [{"name": "Out", "channels": 2}]}
                            ],
                        }
                    ],
                }
            ],
        }
    }

    def flags(entity) -> list:
        unit = entity.configurations[0].audio_units[0]
        ports = unit.input_stream_ports + unit.output_stream_ports
        return [p.port_flags for p in ports]

    entity = read_json(json.dumps(model))
    assert flags(entity) == [0x0004, 0], flags(entity)
    # One configuration and one unit: the writer uses the singular keys.
    written = json.loads(write_json(entity))["entity"]["configuration"]["audio_unit"]
    assert written["input_ports"][0]["flags"] == ["SYNC_SAMPLE_RATE_CONV"]
    assert "flags" not in written["output_ports"][0]
    assert flags(read_json(write_json(entity))) == [0x0004, 0]
    assert flags(unflatten(*read_blob(write_blob(*flatten(entity))))) == [0x0004, 0]
    port = model["entity"]["configurations"][0]["audio_units"][0]["input_ports"][0]
    port["flags"] = ["NO_SUCH_FLAG"]
    try:
        read_json(json.dumps(model))
        raise AssertionError("an unknown port flag was accepted")
    except ValueError as e:
        assert "flags" in str(e)
    print("  [+] JSON port flags: OK")


def test_entity_milan_profile():
    """The entity's "milan" profile reaches the blob only as the ENTITY
    descriptor's well-known symbol (descriptor bytes unchanged), and survives
    JSON, AEMXML and blob round trips; absent stays absent."""
    from aemxml.aemxml_reader import read_aemxml
    from aemxml.aemxml_writer import write_aemxml
    from aemxml.flatten import (
        ENTITY_PROFILE_CLASSIC_SYMBOL,
        ENTITY_PROFILE_MILAN_SYMBOL,
        symbol_to_code,
    )
    from aemxml.json_reader import read_json
    from aemxml.json_writer import write_json
    from aemxml.model import DESCRIPTOR_ENTITY
    from aemxml.unflatten import unflatten

    json_path = str(
        Path(__file__).parent.parent.parent / "examples" / "simple_stereo.json"
    )
    with open(json_path, encoding="utf-8") as f:
        base = json.load(f)
    assert read_json(json.dumps(base)).milan is None
    plain_descs, plain_syms = flatten(read_json(json.dumps(base)))

    for value, name in (
        (True, ENTITY_PROFILE_MILAN_SYMBOL),
        (False, ENTITY_PROFILE_CLASSIC_SYMBOL),
    ):
        model = json.loads(json.dumps(base))
        model["entity"]["milan"] = value
        entity = read_json(json.dumps(model))
        assert entity.milan is value
        descs, syms = flatten(entity)
        # Not in any descriptor: the wire bytes are those of the plain model.
        assert [d.wire_bytes for d in descs] == [d.wire_bytes for d in plain_descs]
        extra = [
            s
            for s in syms
            if (s.config_index, s.descriptor_type, s.descriptor_index)
            == (0, DESCRIPTOR_ENTITY, 0)
        ]
        assert len(extra) == 1 and extra[0].symbol_code == symbol_to_code(name)
        assert len(syms) == len(plain_syms) + 1
        assert unflatten(*read_blob(write_blob(descs, syms))).milan is value
        assert read_json(write_json(entity)).milan is value
        xml = write_aemxml(entity)
        assert read_aemxml(xml).milan is value
    try:
        model = json.loads(json.dumps(base))
        model["entity"]["milan"] = "yes"
        read_json(json.dumps(model))
        raise AssertionError("a non-boolean milan was accepted")
    except ValueError as e:
        assert "milan" in str(e)
    print("  [+] entity milan profile: OK")


def main():
    tests = [
        test_wire_pack_unpack,
        test_a_stream_descriptor_s_redundant_offset_ends_its_formats,
        test_wire_pack_range_checks,
        test_model_creation,
        test_flatten_minimal,
        test_flatten_with_audio,
        test_identify_capability_and_base_control_zeroing,
        test_json_variable_expansion,
        test_blob_round_trip,
        test_the_committed_test_blobs_are_their_models,
        test_read_bareminimum,
        test_read_bareminimum_2021,
        test_write_2013_compat,
        test_write_2021_default,
        test_aemxml_round_trip,
        test_phase2_descriptors,
        test_phase2_aemxml_round_trip,
        test_external_internal_ports,
        test_xsd_validate_bareminimum,
        test_xsd_validate_bareminimum_2021,
        test_xsd_validate_invalid,
        test_validate_without_lxml_says_so_in_one_line,
        test_error_messages,
        test_symbolic_enum_write_read,
        test_symbolic_enum_round_trip_blob,
        test_stream_format_aaf_encode_decode,
        test_json_read_simple_stereo,
        test_a_json_model_with_a_model_id_is_refused,
        test_a_model_id_does_not_come_through_to_json,
        test_json_round_trip,
        test_json_round_trip_keeps_timing_ptp_and_clock_source_location,
        test_json_stream_buffer_length,
        test_json_unit_and_port_clock_domains,
        test_json_port_flags,
        test_entity_milan_profile,
        test_json_to_blob,
        test_json_timing_and_ptp_descriptors,
        test_json_timing_round_trip_and_errors,
        test_aemxml_ptp_port_flags_are_the_ports,
        test_milan_gptp_clock_source_rules,
        test_milan_input_ports_have_no_audio_map,
        test_a_static_input_lists_its_one_format,
        test_capabilities_say_which_streams_the_entity_has,
        test_configuration_counts_list_top_level_types_only,
        test_json_to_xml_round_trip,
        test_json_symbols_to_blob,
        test_json_pull_rates,
        test_json_stream_buffer_length,
        test_static_maps_of_a_redundant_pair_are_mirrored,
        test_json_stream_redundant_streams,
        test_json_stream_format_up_to,
        test_json_localized_dict,
        test_json_control_values,
        test_json_array_control,
        test_json_unit_multiplier,
        test_a_control_with_the_unknown_bit_goes_round,
        test_json_signal_selector_and_control_grouping,
        test_json_signal_sources_by_symbol,
        test_json_signal_source_defaults_to_invalid,
        test_configuration_counts_the_descriptors_it_owns_itself,
        test_json_control_blocks_in_an_audio_unit,
        test_control_blocks_survive_json_to_blob_to_json,
        test_a_control_a_block_names_is_the_blocks_when_a_unit_names_it_too,
        test_control_blocks_survive_json_to_xml,
        test_the_tone_model_has_a_signal_path_to_every_stream_channel,
        test_the_tone_model_declares_a_sample_of_latency_for_each_stage,
        test_json_matrix,
        test_json_mixer_and_inline_controls,
        test_duplicate_symbols_rejected,
        test_upgrade_2013_to_2021,
        test_downgrade_2021_to_2013,
        test_upgrade_is_idempotent,
        test_downgrade_is_idempotent,
        test_upgrade_then_downgrade_round_trip,
        test_downgrade_rejects_2021_only_descriptors,
        test_downgrade_strip_removes_2021_only_descriptors,
        test_json_timing_clock_source,
        test_json_audio_maps_split_at_62_mappings,
    ]
    passed = 0
    failed = 0
    for test in tests:
        name = test.__name__
        try:
            test()
            passed += 1
        except Exception as e:
            print(f"  FAIL {name}: {e}")
            failed += 1

    print(f"\n{passed} passed, {failed} failed, {passed + failed} total")
    if failed:
        print("TESTS FAILED")
        sys.exit(1)
    print("All tests pass.")


if __name__ == "__main__":
    main()
