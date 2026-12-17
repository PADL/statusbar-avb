# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT
"""Write Entity data model to simplified JSON format."""

from __future__ import annotations

import json

from .model import (
    AudioCluster,
    AudioMap,
    AudioStreamPort,
    AudioUnit,
    AvbInterface,
    ClockDomain,
    ClockSource,
    Configuration,
    Control,
    ControlBlock,
    Entity,
    ExternalPort,
    Jack,
    PtpInstance,
    PtpPort,
    Stream,
    Timing,
    DESCRIPTOR_INVALID,
    DESCRIPTOR_TYPE_VALUES,
    ENTITY_CAPABILITIES_NAMES,
    TALKER_CAPABILITIES_NAMES,
    LISTENER_CAPABILITIES_NAMES,
    STREAM_FLAGS_NAMES,
    JACK_FLAGS_NAMES,
    PORT_FLAGS_NAMES,
    JACK_TYPE_VALUES,
    CLOCK_SOURCE_TYPE_VALUES,
    INTERFACE_FLAGS_NAMES,
    PTP_INSTANCE_FLAGS_NAMES,
    PTP_PORT_FLAGS_NAMES,
    PTP_PORT_TYPE_VALUES,
    TIMING_ALGORITHM_VALUES,
)
from .stream_formats import format_stream_format


def _flags_to_names(value: int, name_map: dict[str, int]) -> list[str]:
    """Convert a bitmask integer to a list of flag name strings."""
    names = []
    remaining = value
    for name, bit in name_map.items():
        if remaining & bit:
            names.append(name)
            remaining &= ~bit
    return names


PULL_VALUES: dict[int, str] = {
    0: "1.0",
    1: "1/1.001",
    2: "1.001",
    3: "24/25",
    4: "25/24",
}


def _decode_sampling_rate(rate: int) -> int | dict:
    """Decode a 4-byte sampling rate.

    Returns:
      - int: plain Hz if pull=0
      - dict: {"base": Hz, "pull": "1/1.001"} if pull != 0
    """
    pull = (rate >> 29) & 0x07
    base = rate & 0x1FFFFFFF
    if pull == 0:
        return base
    pull_name = PULL_VALUES.get(pull, f"0x{pull:02x}")
    return {"base": base, "pull": pull_name}


def _write_signal(obj) -> dict:
    """The signal source of a control or cluster as the reader takes it.
    The reader's default, INVALID 0, is left out. A type that has no name
    is no descriptor a signal comes from, and is written INVALID."""
    result: dict = {}
    if obj.signal_type != DESCRIPTOR_INVALID or obj.signal_index:
        result["signal_type"] = DESCRIPTOR_TYPE_VALUES.get(obj.signal_type, "INVALID")
        if obj.signal_index:
            result["signal_index"] = obj.signal_index
    if obj.signal_output:
        result["signal_output"] = obj.signal_output
    return result


def _write_cluster(cluster: AudioCluster) -> dict:
    """Write an audio cluster to JSON dict."""
    result: dict = {}
    if cluster.object_name:
        result["name"] = cluster.object_name
    if cluster.channel_count:
        result["channels"] = cluster.channel_count
    result.update(_write_signal(cluster))
    if cluster.path_latency:
        result["path_latency"] = cluster.path_latency
    if cluster.block_latency:
        result["block_latency"] = cluster.block_latency
    if cluster.symbol:
        result["symbol"] = cluster.symbol
    return result


def _write_mapping(m) -> dict:
    """Write an audio mapping to JSON dict."""
    return {
        "stream": m.stream_index,
        "stream_ch": m.stream_channel,
        "cluster": m.cluster_offset,
        "cluster_ch": m.cluster_channel,
    }


def _write_port(port: AudioStreamPort, unit_clock_domain_index: int = 0) -> dict:
    """Write a stream port to JSON dict; its clock domain only where it is not its unit's."""
    result: dict = {}
    if port.clock_domain_index != unit_clock_domain_index:
        result["clock_domain_index"] = port.clock_domain_index
    if port.port_flags:
        result["flags"] = _flags_to_names(port.port_flags, PORT_FLAGS_NAMES)
    if port.clusters:
        result["clusters"] = [_write_cluster(c) for c in port.clusters]
    if port.maps:
        # Flatten all mappings from all AudioMap descriptors
        all_maps = []
        for am in port.maps:
            all_maps.extend([_write_mapping(m) for m in am.mappings])
        if all_maps:
            result["maps"] = all_maps
    if port.controls:
        result["controls"] = [_write_control(c) for c in port.controls]
    if port.symbol:
        result["symbol"] = port.symbol
    return result


def _write_stream(stream: Stream) -> dict:
    """Write a stream descriptor to JSON dict."""
    result: dict = {}
    if stream.object_name:
        result["name"] = stream.object_name
    if stream.current_format:
        result["format"] = format_stream_format(stream.current_format)
    if stream.formats:
        fmt_list = [format_stream_format(f) for f in stream.formats]
        # Only include formats if different from [format]
        if len(fmt_list) > 1 or (
            len(fmt_list) == 1
            and stream.current_format
            and fmt_list[0] != format_stream_format(stream.current_format)
        ):
            result["formats"] = fmt_list
    flags = _flags_to_names(stream.stream_flags, STREAM_FLAGS_NAMES)
    if flags:
        result["flags"] = flags
    if stream.avb_interface_index:
        result["avb_interface_index"] = stream.avb_interface_index
    if stream.clock_domain_index:
        result["clock_domain_index"] = stream.clock_domain_index
    if stream.buffer_length:
        result["buffer_length"] = stream.buffer_length
    if stream.redundant_streams:
        result["redundant_streams"] = list(stream.redundant_streams)
    if stream.symbol:
        result["symbol"] = stream.symbol
    return result


def _write_external_port(ep: ExternalPort) -> dict:
    """Write an external port to JSON dict."""
    result: dict = {}
    sig_type = DESCRIPTOR_TYPE_VALUES.get(ep.signal_type, "AUDIO_CLUSTER")
    result["signal_type"] = sig_type
    if ep.signal_index:
        result["signal_index"] = ep.signal_index
    if ep.signal_output:
        result["signal_output"] = ep.signal_output
    if ep.jack_index:
        result["jack_index"] = ep.jack_index
    if ep.symbol:
        result["symbol"] = ep.symbol
    return result


def _write_control(ctrl: Control) -> dict:
    """Write a control descriptor to JSON dict."""
    result: dict = {}
    if ctrl.object_name:
        result["name"] = ctrl.object_name
    if ctrl.control_type:
        result["control_type"] = f"0x{ctrl.control_type:016x}"
    if ctrl.control_value_type:
        result["value_type"] = ctrl.control_value_type
    result.update(_write_signal(ctrl))
    for key in ("block_latency", "control_latency", "control_domain", "reset_time"):
        if getattr(ctrl, key):
            result[key] = getattr(ctrl, key)
    if ctrl.value_details:
        result["value_details"] = f"0x{ctrl.value_details.hex()}"
    if ctrl.symbol:
        result["symbol"] = ctrl.symbol
    return result


def _write_control_block(cb: ControlBlock) -> dict:
    """Write a control block to JSON dict, its controls inside it: they are
    the block's alone. The end of its chain is written as the number the
    model holds, final_control_index."""
    result: dict = {}
    if cb.object_name:
        result["name"] = cb.object_name
    result.update(_write_signal(cb))
    if cb.final_control_index:
        result["final_control_index"] = cb.final_control_index
    result["controls"] = [_write_control(c) for c in cb.controls]
    if cb.symbol:
        result["symbol"] = cb.symbol
    return result


def _write_audio_unit(au: AudioUnit) -> dict:
    """Write an audio unit to JSON dict."""
    result: dict = {}
    if au.object_name:
        result["name"] = au.object_name
    if au.sampling_rates:
        result["rates"] = [_decode_sampling_rate(r) for r in au.sampling_rates]
    if au.clock_domain_index:
        result["clock_domain_index"] = au.clock_domain_index
    if au.input_stream_ports:
        result["input_ports"] = [
            _write_port(p, au.clock_domain_index) for p in au.input_stream_ports
        ]
    if au.output_stream_ports:
        result["output_ports"] = [
            _write_port(p, au.clock_domain_index) for p in au.output_stream_ports
        ]
    if au.input_external_ports:
        result["external_ports_in"] = [
            _write_external_port(ep) for ep in au.input_external_ports
        ]
    if au.output_external_ports:
        result["external_ports_out"] = [
            _write_external_port(ep) for ep in au.output_external_ports
        ]
    if au.controls:
        result["controls"] = [_write_control(c) for c in au.controls]
    if au.control_blocks:
        result["control_blocks"] = [
            _write_control_block(cb) for cb in au.control_blocks
        ]
    if au.symbol:
        result["symbol"] = au.symbol
    return result


def _write_avb_interface(iface: AvbInterface) -> dict:
    """Write an AVB interface to JSON dict."""
    result: dict = {}
    if iface.object_name:
        result["name"] = iface.object_name
    flags = _flags_to_names(iface.interface_flags, INTERFACE_FLAGS_NAMES)
    if flags:
        result["flags"] = flags
    if iface.symbol:
        result["symbol"] = iface.symbol
    return result


def _write_clock_source(cs: ClockSource) -> dict:
    """Write a clock source to JSON dict."""
    result: dict = {}
    if cs.object_name:
        result["name"] = cs.object_name
    cs_type = CLOCK_SOURCE_TYPE_VALUES.get(cs.clock_source_type, "INTERNAL")
    result["type"] = cs_type
    if cs.clock_source_flags:
        result["flags"] = cs.clock_source_flags
    if cs.clock_source_identifier:
        result["identifier"] = f"0x{cs.clock_source_identifier:016x}"
    if cs.clock_source_location_type or cs.clock_source_location_index:
        result["location_type"] = DESCRIPTOR_TYPE_VALUES.get(
            cs.clock_source_location_type, cs.clock_source_location_type
        )
        result["location_index"] = cs.clock_source_location_index
    if cs.symbol:
        result["symbol"] = cs.symbol
    return result


def _write_timing(timing: Timing) -> dict:
    """Write a TIMING descriptor to JSON dict."""
    result: dict = {}
    if timing.object_name:
        result["name"] = timing.object_name
    result["algorithm"] = TIMING_ALGORITHM_VALUES.get(timing.algorithm, "SINGLE")
    result["ptp_instances"] = list(timing.ptp_instance_indices)
    if timing.symbol:
        result["symbol"] = timing.symbol
    return result


def _write_ptp_port(pp: PtpPort) -> dict:
    """Write a PTP_PORT descriptor to JSON dict."""
    result: dict = {}
    if pp.object_name:
        result["name"] = pp.object_name
    result["port_number"] = pp.port_number
    result["type"] = PTP_PORT_TYPE_VALUES.get(pp.port_type, "P2P_LINK_LAYER")
    flags = _flags_to_names(pp.flags, PTP_PORT_FLAGS_NAMES)
    if flags:
        result["flags"] = flags
    result["avb_interface"] = pp.avb_interface_index
    if pp.profile_identifier:
        octets = pp.profile_identifier.to_bytes(6, "big")
        result["profile_identifier"] = "-".join(f"{b:02X}" for b in octets)
    if pp.symbol:
        result["symbol"] = pp.symbol
    return result


def _write_ptp_instance(pi: PtpInstance) -> dict:
    """Write a PTP_INSTANCE descriptor and its PTP_PORTs to JSON dict."""
    result: dict = {}
    if pi.object_name:
        result["name"] = pi.object_name
    if pi.clock_identity:
        result["clock_identity"] = f"0x{pi.clock_identity:016x}"
    flags = _flags_to_names(pi.flags, PTP_INSTANCE_FLAGS_NAMES)
    if flags:
        result["flags"] = flags
    if pi.number_of_controls:
        result["number_of_controls"] = pi.number_of_controls
        result["base_control"] = pi.base_control
    result["ptp_ports"] = [_write_ptp_port(pp) for pp in pi.ptp_ports]
    if pi.symbol:
        result["symbol"] = pi.symbol
    return result


def _write_clock_domain(cd: ClockDomain) -> dict:
    """Write a clock domain to JSON dict."""
    result: dict = {}
    if cd.object_name:
        result["name"] = cd.object_name
    result["source"] = cd.clock_source_index
    if cd.clock_sources:
        result["sources"] = cd.clock_sources
    if cd.symbol:
        result["symbol"] = cd.symbol
    return result


def _write_jack(j: Jack) -> dict:
    """Write a jack descriptor to JSON dict."""
    result: dict = {}
    if j.object_name:
        result["name"] = j.object_name
    jack_type = JACK_TYPE_VALUES.get(j.jack_type, "BALANCED_ANALOG")
    result["type"] = jack_type
    flags = _flags_to_names(j.jack_flags, JACK_FLAGS_NAMES)
    if flags:
        result["flags"] = flags
    if j.symbol:
        result["symbol"] = j.symbol
    return result


def _singular_or_plural(
    items: list, singular: str, plural: str, writer
) -> tuple[str, any]:
    """Return (key, value) using singular form for single item, plural for multiple."""
    written = [writer(item) for item in items]
    if len(written) == 1:
        return singular, written[0]
    return plural, written


def _collect_strings_from_locales(config: Configuration) -> list[str]:
    """Collect all strings from locale/strings descriptors."""
    strings = []
    for locale in config.locales:
        for sd in locale.strings_descriptors:
            strings.extend(sd.strings)
    return strings


def _write_configuration(config: Configuration, entity: Entity) -> dict:
    """Write a configuration to JSON dict."""
    result: dict = {}
    if config.object_name:
        result["name"] = config.object_name
    if config.symbol:
        result["symbol"] = config.symbol

    # Streams (always plural)
    if config.streams_input:
        result["streams_in"] = [_write_stream(s) for s in config.streams_input]
    if config.streams_output:
        result["streams_out"] = [_write_stream(s) for s in config.streams_output]

    # Audio units (singular/plural)
    if config.audio_units:
        key, val = _singular_or_plural(
            config.audio_units, "audio_unit", "audio_units", _write_audio_unit
        )
        result[key] = val

    # AVB interfaces (singular/plural)
    if config.avb_interfaces:
        key, val = _singular_or_plural(
            config.avb_interfaces,
            "avb_interface",
            "avb_interfaces",
            _write_avb_interface,
        )
        result[key] = val

    # Clock sources (singular/plural)
    if config.clock_sources:
        key, val = _singular_or_plural(
            config.clock_sources,
            "clock_source",
            "clock_sources",
            _write_clock_source,
        )
        result[key] = val

    # Clock domains (singular/plural)
    if config.clock_domains:
        key, val = _singular_or_plural(
            config.clock_domains,
            "clock_domain",
            "clock_domains",
            _write_clock_domain,
        )
        result[key] = val

    # Timings and PTP instances (always plural)
    if config.timings:
        result["timings"] = [_write_timing(t) for t in config.timings]
    if config.ptp_instances:
        result["ptp_instances"] = [
            _write_ptp_instance(pi) for pi in config.ptp_instances
        ]

    # Jacks
    if config.jacks_input:
        result["jacks_in"] = [_write_jack(j) for j in config.jacks_input]
    if config.jacks_output:
        result["jacks_out"] = [_write_jack(j) for j in config.jacks_output]

    # Controls
    if config.controls:
        result["controls"] = [_write_control(c) for c in config.controls]
    if config.control_blocks:
        result["control_blocks"] = [
            _write_control_block(cb) for cb in config.control_blocks
        ]

    # Strings
    strings = _collect_strings_from_locales(config)
    if strings:
        result["strings"] = strings

    return result


def write_json(entity: Entity, path: str | None = None) -> str:
    """Write entity to simplified JSON. Returns JSON string.

    Args:
        entity: The Entity data model to serialize.
        path: Optional file path to write to.

    Returns:
        The JSON string.
    """
    entity_obj: dict = {}

    if entity.entity_name:
        entity_obj["name"] = entity.entity_name
    entity_obj["entity_id"] = f"0x{entity.entity_id:016X}"
    # No model_id: json2bin refuses one (the entity's configuration gives the
    # model ID, else the entity derives it), so a blob's or an AEMXML file's
    # entity_model_id does not come through to JSON.

    caps = _flags_to_names(entity.entity_capabilities, ENTITY_CAPABILITIES_NAMES)
    if caps:
        entity_obj["capabilities"] = caps

    # Talker
    talker_caps = _flags_to_names(entity.talker_capabilities, TALKER_CAPABILITIES_NAMES)
    if talker_caps or entity.talker_stream_sources:
        talker: dict = {}
        if talker_caps:
            talker["capabilities"] = talker_caps
        if entity.talker_stream_sources:
            talker["stream_sources"] = entity.talker_stream_sources
        entity_obj["talker"] = talker

    # Listener
    listener_caps = _flags_to_names(
        entity.listener_capabilities, LISTENER_CAPABILITIES_NAMES
    )
    if listener_caps or entity.listener_stream_sinks:
        listener: dict = {}
        if listener_caps:
            listener["capabilities"] = listener_caps
        if entity.listener_stream_sinks:
            listener["stream_sinks"] = entity.listener_stream_sinks
        entity_obj["listener"] = listener

    # Vendor/model from strings
    vendor = ""
    model_name = ""
    if entity.configurations:
        strings = _collect_strings_from_locales(entity.configurations[0])
        if len(strings) > 0:
            vendor = strings[0]
        if len(strings) > 1:
            model_name = strings[1]

    if vendor:
        entity_obj["vendor"] = vendor
    if model_name:
        entity_obj["model"] = model_name
    if entity.firmware_version:
        entity_obj["firmware"] = entity.firmware_version
    if entity.group_name:
        entity_obj["group"] = entity.group_name
    if entity.serial_number:
        entity_obj["serial"] = entity.serial_number
    if entity.milan is not None:
        entity_obj["milan"] = entity.milan

    # Configurations (singular/plural)
    if entity.configurations:
        configs = [_write_configuration(c, entity) for c in entity.configurations]
        if len(configs) == 1:
            entity_obj["configuration"] = configs[0]
        else:
            entity_obj["configurations"] = configs

    data = {"entity": entity_obj}
    json_str = json.dumps(data, indent=2, ensure_ascii=False)

    if path is not None:
        with open(path, "w") as f:
            f.write(json_str)
            f.write("\n")

    return json_str
