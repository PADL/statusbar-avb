#pragma once

// Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
// SPDX-License-Identifier: MIT

/// Shared tool harness for the kit entity tools (kit phase 5d).
///
/// Every entity tool used to hand-roll the same ~400 lines: the common CLI
/// argument specs, blob loading, PTP setup with the system-clock fallback
/// warning, the PTP media timer driving Entity::process_audio on its
/// SCHED_FIFO thread, the link monitor, gPTP grandmaster edge-detect, SPSC
/// log draining, TX-pcap flushing, periodic telemetry, shutdown and the
/// exit-time histogram CSV dumps. This header owns all of that once; a
/// tool keeps only its entity-specific arguments, banner and create()
/// call, plus optional hooks for extra log channels / telemetry / polling.
///
/// The Entity template parameter needs the kit entity surface:
/// process_audio(TimePoint), on_link_up/down, on_gptp_announce,
/// on_timeout, state_string, print_state, components(), net_handlers(),
/// ctl/media log channels, set_log_verbosity, tx_pcap_* accessors, and
/// optionally the per-interface forms of the events and queries
/// (avb_interface_count(), on_link_up(i, t), ..., state_string(i),
/// net_handlers(i); avb_entity_interface_watch.hpp), with which every AVB
/// interface gets a link monitor, a grandmaster watch and a lock timeout, and
/// optionally poll_timeout_ms(max_ms, now), which bounds each reactor
/// wait by the entity's next control-plane deadline, end_cycle(now),
/// called once each reactor cycle after it was served (its counters'
/// observation interval and its talker admission deadline), and
/// tell_cycle_time(now, raw_now), called by the reactor's clock
/// (entity_reactor_clock) so that the entity itself reads none. Each takes
/// the reactor's clock as an sm::TimePoint; an entity that has only the
/// older form of one, with a count of nanoseconds, is called with that.

#include "statusbar/avb_entity/avb_entity_audio_io_config.hpp"
#include "statusbar/avb_entity/avb_entity_blob_file.hpp"
#include "statusbar/avb_entity/avb_entity_gptp_offset.hpp"
#include "statusbar/avb_entity/avb_entity_histogram_csv.hpp"
#include "statusbar/avb_entity/avb_entity_interface_watch.hpp"
#include "statusbar/avb_entity/avb_entity_max_transit_times_file.hpp"
#include "statusbar/avb_entity/avb_entity_media_timer.hpp"
#include "statusbar/avb_entity/avb_entity_reactor_clock.hpp"
#include "statusbar/avb_entity/avb_entity_service_timer.hpp"
#include "statusbar/avb_entity/avb_entity_state_dir.hpp"
#include "statusbar/avb_entity/avb_entity_talker_streams.hpp"
#include "statusbar/buffer/stream_utils.hpp"
#include "statusbar/config/config.hpp"
#include "statusbar/gptp/gptp_format.hpp"
#include "statusbar/ieee/ieee.hpp"
#include "statusbar/itc/itc_published.hpp"
#include "statusbar/itc/itc_telemetry_counter.hpp"
#include "statusbar/logging/logging.hpp"
#include "statusbar/logging/logging_collector.hpp"
#include "statusbar/logging/logging_sink.hpp"
#include "statusbar/nanoavb/nanoavb.hpp"
#include "statusbar/net/net_ethernet_port.hpp"
#include "statusbar/net/net_link_monitor.hpp"
#include "statusbar/net/net_message_reactor.hpp"
#include "statusbar/ptpclient/ptpclient.hpp"
#include "statusbar/realtime/realtime.hpp"
#include "statusbar/sg14/inplace_function.h"
#include "statusbar/sm/sm.hpp"
#include "statusbar/stats/stats_atomic_histogram.hpp"
#include "statusbar/stats/stats_atomic_time_stats.hpp"
#include "statusbar/stats/stats_atomic_wake_stats.hpp"
#include "statusbar/status/status.hpp"

#include <algorithm>
#include <charconv>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <format>
#include <fstream>
#include <iterator>
#include <memory>
#include <optional>
#include <print>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

namespace statusbar::avb_entity {

/// Load a whole file (the descriptor blob) into memory; empty on failure, and for a file whose size
/// is not known or is more than a model's (blob_file_size()).
[[nodiscard]] inline auto load_blob_file(std::filesystem::path const& path) -> std::vector<uint8_t>
{
    std::ifstream file{path, std::ios::binary | std::ios::ate};
    auto const size = file ? blob_file_size(file.tellg()) : std::nullopt;
    if (!size.has_value()) {
        return {};
    }
    std::vector<uint8_t> data(*size);
    statusbar::stream_read(file.seekg(0), data);
    return data;
}

/// The tool-level knobs every entity tool shares (parsed alongside the
/// entity config by add_common_entity_arg_specs).
struct EntityToolOptions
{
    std::string descriptor_storage_path{};
    bool verbose{true};
    bool dump_stats_on_exit{true};
    bool require_ptp{false};
    std::string media_timer_wake_csv_path{};
    std::string media_timer_duration_csv_path{};
    /// Per-STREAM_INPUT presentation-margin histogram CSVs: "<stem>-in<index><ext>".
    std::string stream_input_margin_csv_path{};
    /// The PHC of AVB_INTERFACE 1 (interface_1): "auto" reads the one behind that interface.
    std::string ptp_device_1{"auto"};
    /// The media timer's timing contract.
    MediaTimerOptions media_timer{};
};

/// Who the entity is: its IDs, its interface, its name.
inline void add_identity_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<ieee::Eui64>("entity.id", "Entity ID (EUI-64)", entity.entity_id, [&entity](auto v) { entity.entity_id = v; });
    specs.add<ieee::Eui64>(
        "entity.model_id",
        "Entity Model ID (EUI-64). Not given, it is derived from the model: the same model has the same ID everywhere, "
        "and any change of the model gives another",
        entity.entity_model_id,
        [&entity](auto v) { entity.entity_model_id = v; });
    specs.add_device(
        "interface", "Network interface (required, e.g. eth0)", "", [&entity](auto v) { entity.interface_name = std::string{v}; });
    specs.add_device(
        "interface_1",
        "Network interface of AVB_INTERFACE 1, for an entity on two AVB networks (Milan v1.3 Section 8; not "
        "'interface.1', which a configuration file could not hold beside 'interface'): its own gPTP, "
        "ADP, MVRP, MSRP, MAAP and stream port, carrying the stream outputs the model puts on AVB_INTERFACE 1. Default "
        "empty: the entity is on 'interface' alone.",
        "",
        [&entity](auto v) {
            entity.further_interfaces.clear();
            if (!std::string_view{v}.empty()) {
                entity.further_interfaces.push_back({.name = std::string{v}});
            }
        });
    specs.add<std::string>("entity.name", "Entity name (shown in ATDECC controllers)", entity.entity_name, [&entity](auto v) {
        entity.entity_name = v;
    });
}

/// The local ATDECC socket for controllers on this host.
inline void add_local_atdecc_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<std::string>(
        "atdecc.socket",
        "Serve local ATDECC controllers on an AF_UNIX datagram socket at this path (one AVTPDU per datagram, as "
        "la_avdecc's local protocol interface): statusbar-atdecc-monitor --socket=PATH reaches the entity without raw "
        "sockets. Empty = off.",
        entity.atdecc_socket_path,
        [&entity](auto v) { entity.atdecc_socket_path = std::string{v}; });
    specs.add<std::string>(
        "atdecc.socket_mode", "File mode of the atdecc.socket socket, in octal (default 0660).", "0660", [&entity](auto v) {
            std::string_view const text{v};
            unsigned mode = 0;
            auto const [end, ec] = std::from_chars(text.data(), text.data() + text.size(), mode, 8);
            if (ec != std::errc{} || end != text.data() + text.size() || mode > 0777U) {
                std::println(
                    stderr,
                    "warning: atdecc.socket_mode '{}' is not an octal mode; keeping {:04o}",
                    text,
                    entity.atdecc_socket_mode);
                return;
            }
            entity.atdecc_socket_mode = static_cast<int>(mode);
        });
}

/// Where the host's own readings come from (avb_entity_host_sensors.hpp).
inline void add_sensor_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<std::string>(
        "sensors.hwmon",
        "The directory of the kernel's hardware monitors, where the temperature control (symbol temperature_k, a "
        "read-only TEMPERATURE control in kelvin with an array of values) finds its sensors: each monitor is a "
        "directory with a name file and a temp1_input file in thousandths of a degree Celsius. A model with no such "
        "control reads nothing",
        entity.sensors_hwmon,
        [&entity](auto v) { entity.sensors_hwmon = std::string{v}; });
    specs.add<std::string>(
        "sensors.temperatures",
        "The names of the hardware monitors the temperature control's values are of, in the values' order, with "
        "commas between them (the default is a Raspberry Pi 5's processor and I/O controller). A host with no "
        "monitor of a name leaves that value as it was, and the control marked as not known",
        entity.sensors_temperatures,
        [&entity](auto v) { entity.sensors_temperatures = std::string{v}; });
    specs.add<std::string>(
        "sensors.cpu_times",
        "The file the CPU usage control reads (symbol cpu_usage_percent, read-only, an array whose value n is "
        "cpu<n>): the per-CPU time counters in the form of /proc/stat. Each value is the share of the time since the "
        "last reading that its CPU was not idle",
        entity.sensors_cpu_times,
        [&entity](auto v) { entity.sensors_cpu_times = std::string{v}; });
    specs.add<uint32_t>(
        "sensors.period_ms",
        "Milliseconds between two readings of the host's sensors (default 1000). A reading that changed is told to "
        "the registered controllers",
        entity.sensors_period_ms,
        [&entity](auto v) { entity.sensors_period_ms = v; });
}

/// The ATDECC wire version and profile.
inline void add_atdecc_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<std::string>(
        "atdecc.version",
        "ATDECC wire version: '2016' truncates descriptors to their 1722.1-2013/2016 lengths; '2021' emits full "
        "2021 descriptors. Default empty: the profile decides, 2021 under milan13 and 2016 otherwise.",
        entity.atdecc_version,
        [&entity](auto v) { entity.atdecc_version = std::string{v}; });
    specs.add<bool>(
        "atdecc.identify_bypasses_lock",
        "Let any controller's SET_CONTROL of the IDENTIFY control through while another controller holds the "
        "entity acquired or locked. Default off: IEEE 1722.1-2021 7.4.25.2 and Milan v1.3 refuse it like any "
        "other SET_CONTROL (ENTITY_ACQUIRED / ENTITY_LOCKED).",
        entity.identify_bypasses_lock,
        [&entity](auto v) { entity.identify_bypasses_lock = v; });
    specs.add<std::string>(
        "identify.led",
        "The LED that blinks while the IDENTIFY control is on (Milan v1.3 5.3.12): a kernel LED class directory, "
        "e.g. /sys/class/leds/ACT. It goes back to what it did when identify is off. Empty: no LED, a log line only",
        entity.identify_led,
        [&entity](auto v) { entity.identify_led = std::string{v}; });
    specs.add<bool>(
        "atdecc.acquire_shared",
        "Grant an ACQUIRE_ENTITY without shutting the other controllers out: the acquirer is answered SUCCESS and "
        "reported as the owner, and any controller's SET and LOCK_ENTITY still goes through. For a controller that "
        "insists on acquiring the entity while another sets its controls. Default off: IEEE 1722.1-2021 7.4.1 "
        "answers the others ENTITY_ACQUIRED. No effect under the Milan profile, which grants no acquisition; its "
        "variant atdecc.profile = 'milan13-shared-acquire' grants every one, and shuts nobody out, whatever this says.",
        entity.acquire_shared,
        [&entity](auto v) { entity.acquire_shared = v; });
    specs.add<std::string>(
        "atdecc.profile",
        "Where IEEE 1722.1-2021 and Milan v1.3 differ: 'classic' reads 1722.1 as written (every SET answered SUCCESS "
        "is notified, 7.5.2); 'milan13' applies Milan v1.3 (a SET to the value already in force is not notified, "
        "5.4.5.3), and makes the entity a Milan device that answers the MVU commands, whatever entity.milan says; "
        "'milan13-shared-acquire' is milan13 with every ACQUIRE_ENTITY answered SUCCESS, which Milan v1.3 5.4.2.1 never "
        "answers: the acquisition keeps no other controller out and a second controller's is granted at once, for "
        "controllers that will not use an entity they cannot acquire. "
        "Default empty: the model decides, milan13 when entity.milan is set, classic otherwise.",
        entity.atdecc_profile,
        [&entity](auto v) { entity.atdecc_profile = std::string{v}; });
    add_local_atdecc_arg_specs(specs, entity);
}

/// Where the gPTP grandmaster the entity reports comes from.
inline void add_gptp_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<std::string>(
        "gptp.grandmaster_source",
        "Where the gPTP grandmaster in ADP, GET_AVB_INFO and AS_PATH comes from: 'ptp4l' asks ptp4l over "
        "its management socket which grandmaster it follows (IEEE 1722.1-2021 6.2.2.16, the primary PTP instance's); "
        "'announces' takes the one the gPTP Announces on the wire name, including those of other domains and of this "
        "host's own ptp4l.",
        entity.gptp_grandmaster_source,
        [&entity](auto v) { entity.gptp_grandmaster_source = std::string{v}; });
    specs.add<std::string>(
        "gptp.ptp4l_uds",
        "ptp4l's management socket (its uds_address; the read-only uds_ro_address works too, polled every 2 s). "
        "Default /var/run/ptp4l.",
        entity.gptp_ptp4l_uds,
        [&entity](auto v) { entity.gptp_ptp4l_uds = std::string{v}; });
    specs.add<std::string>(
        "gptp.ptp4l_uds_1",
        "AVB interface 1's ptp4l management socket (with interface_1 and gptp.grandmaster_source=ptp4l): each "
        "interface is its own gPTP end station with its own ptp4l. Default 'auto': /var/run/ptp4l-<interface_1>, the "
        "socket of linuxptp4avb's gptp@<interface_1> instance. Empty: interface 1's grandmaster comes from the "
        "Announces it sees.",
        entity.gptp_ptp4l_uds_1,
        [&entity](auto v) { entity.gptp_ptp4l_uds_1 = std::string{v}; });
    specs.add<uint8_t>(
        "gptp.ptp4l_domain",
        "ptp4l's domainNumber: it answers management only in its own domain. Default 0.",
        entity.gptp_ptp4l_domain,
        [&entity](auto v) { entity.gptp_ptp4l_domain = v; });
}

/// What a Milan model reports of itself.
inline void add_milan_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<bool>(
        "entity.milan",
        "The model is a Milan PAAD-AE: answer GET_MILAN_INFO (Milan v1.3 5.4.4.1) and the other MVU commands, and "
        "take milan13 as the profile unless atdecc.profile says otherwise. Default off: a plain 1722.1 entity, which "
        "leaves every MVU command unanswered, unless atdecc.profile is milan13.",
        entity.milan,
        [&entity](auto v) { entity.milan = v; });
    specs.add<uint32_t>(
        "milan.features_flags",
        "GET_MILAN_INFO features_flags (Milan v1.3 Table 5.17): TALKER_DYNAMIC_MAPPINGS_WHILE_RUNNING 2, "
        "TALKER_SIGNAL_PRESENCE 8. Default 0. MVU_BINDING (4) is set by the entity under the Milan profile and cleared "
        "under any other, REDUNDANCY (1) while it runs a redundant pair of streams on two AVB interfaces, whatever is "
        "given here.",
        entity.milan_features_flags,
        [&entity](auto v) { entity.milan_features_flags = v; });
    specs.add<bool>(
        "milan.recheck_adp_on_grandmaster_change",
        "Under the Milan profile: when this entity's gPTP grandmaster changes, look again at the last advertisement heard "
        "from the talker of each stream input that waits for one. Milan v1.3 5.6.4.5.1 ignores an advertisement that names "
        "another grandmaster and waits for the next, some seconds later. Default off: the clause as written.",
        entity.milan_recheck_adp_on_grandmaster_change,
        [&entity](auto v) { entity.milan_recheck_adp_on_grandmaster_change = v; });
    specs.add<std::string>(
        "milan.certification_version",
        "The Milan certification passed, as dotted numbers ('1.2', '1.3.0.0'). Default 0.0.0.0: none.",
        entity.milan_certification_version,
        [&entity](auto v) { entity.milan_certification_version = std::string{v}; });
    specs.add<std::string>(
        "milan.specification_version",
        "The Milan specification supported, as dotted numbers. Default 1.3.0.0.",
        entity.milan_specification_version,
        [&entity](auto v) { entity.milan_specification_version = std::string{v}; });
    specs.add<std::string>(
        "mcr.default_priority",
        "Default Media Clock Reference Priority of each CLOCK_DOMAIN by index, 0-255, comma-separated; the last also "
        "serves the domains after it (Milan v1.3 Section 7.6.1.1: 192 audio interfaces, 224 signal routers). Empty = "
        "128.",
        "",
        [&entity](auto v) {
            if (auto parsed = parse_default_mcr_priorities(v)) {
                entity.default_mcr_priorities = std::move(*parsed);
                return;
            }
            std::println(stderr, "warning: mcr.default_priority '{}' is not a list of 0-255; keeping 128", std::string_view{v});
        });
}

/// The xdp backend's options beyond its queue: bind and attach modes, pin
/// path and launch time.
/// AVB interface 1's XDP queue, pin directory and launch time. Bound after interface_1 (add_identity_arg_specs), which
/// they amend.
inline void add_xdp_interface_1_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<std::string>(
        "net.xdp_queue_1", "NIC queue of interface_1 for net.backend=xdp (default empty: net.xdp_queue)", "", [&entity](auto v) {
            std::string_view const text{v};
            if (text.empty() || entity.further_interfaces.empty()) {
                return;
            }
            uint32_t queue = 0;
            auto const [end, ec] = std::from_chars(text.data(), text.data() + text.size(), queue);
            if (ec != std::errc{} || end != text.data() + text.size()) {
                std::println(stderr, "warning: net.xdp_queue_1 '{}' is not a queue number; keeping net.xdp_queue", text);
                return;
            }
            entity.further_interfaces.front().xdp_queue = queue;
        });
    specs.add<std::string>(
        "net.xdp_pin_path_1",
        "bpffs directory to pin interface_1's XDP program and maps in (default empty: its NIC's own directory when "
        "net.xdp_pin_path is set, else not pinned)",
        "",
        [&entity](auto v) {
            if (!std::string_view{v}.empty() && !entity.further_interfaces.empty()) {
                entity.further_interfaces.front().xdp_pin_path = std::string{v};
            }
        });
    specs.add<std::string>(
        "net.stream_launch_time_1",
        "Whether interface_1's stream port carries launch times, true or false, as its own NIC allows (default empty: "
        "stream.launch_time)",
        "",
        [&entity](auto v) {
            std::string_view const text{v};
            if (text.empty() || entity.further_interfaces.empty()) {
                return;
            }
            if (text != "true" && text != "false") {
                std::println(
                    stderr, "warning: net.stream_launch_time_1 '{}' is not true or false; keeping stream.launch_time", text);
                return;
            }
            entity.further_interfaces.front().stream_launch_time = text == "true";
        });
}

inline void add_xdp_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add_choice(
        "net.xdp_bind",
        "AF_XDP bind: auto, zero_copy or copy",
        {"auto", "zero_copy", "copy"},
        "auto",
        [&entity](std::string_view v) {
            entity.net_xdp_bind_mode = v == "zero_copy" ? net::XdpBindMode::zero_copy
                : v == "copy"                           ? net::XdpBindMode::copy
                                                        : net::XdpBindMode::auto_;
        });
    specs.add_choice(
        "net.xdp_attach",
        "XDP program attach: native (driver) or generic",
        {"native", "generic"},
        "native",
        [&entity](std::string_view v) {
            entity.net_xdp_attach_mode = v == "generic" ? net::XdpAttachMode::generic : net::XdpAttachMode::native;
        });
    specs.add<std::string>(
        "net.xdp_pin_path",
        "bpffs directory to pin the XDP program and maps in (empty: not pinned)",
        entity.net_xdp_pin_path,
        [&entity](auto v) { entity.net_xdp_pin_path = std::string{v}; });
    add_xdp_interface_1_arg_specs(specs, entity);
    specs.add<bool>(
        "stream.launch_time",
        "Open the xdp socket with TX metadata for launch times (net.backend=xdp); frames are timed once the host "
        "sets the PHC (StreamPort::set_phc_clock)",
        entity.stream_launch_time,
        [&entity](auto v) { entity.stream_launch_time = v; });
}

/// The VLAN, the stream packet backend and where the stream addresses come from.
inline void add_network_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{  // NOLINT(statusbar-block-statements) one argument table, read top to bottom
    specs.add<uint16_t>("vlan_id", "VLAN ID for AVB streams", entity.vlan_id, [&entity](auto v) { entity.vlan_id = v; });
    specs.add<std::string>(
        "net.backend",
        "Stream packet I/O: rawnet (default; AF_PACKET, any platform), mmap (PACKET_MMAP rings, Linux), xdp "
        "(AF_XDP on one NIC queue, Linux) or auto (xdp, else rawnet). The ATDECC control plane keeps its own raw "
        "socket regardless.",
        entity.net_backend,
        [&entity](auto v) { entity.net_backend = std::string{v}; });
    specs.add<uint32_t>("net.xdp_queue", "NIC queue for net.backend=xdp (default 0)", entity.net_xdp_queue, [&entity](auto v) {
        entity.net_xdp_queue = v;
    });
    add_xdp_arg_specs(specs, entity);
    specs.add<std::string>(
        "stream.address_mode",
        "Talker stream dest-address source: 'static' (the configured *_dest_mac) or 'maap' (acquire a block from "
        "the 1722 dynamic pool via MAAP at startup). Default empty: maap, under either profile.",
        entity.stream_address_mode,
        [&entity](auto v) { entity.stream_address_mode = std::string{v}; });
    specs.add<std::string>(
        "stream.shaping",
        "How stream frames are shaped (Milan v1.3 4.3.4): 'spread' spreads each wake's frames on each AVB "
        "interface evenly across the wake, each held until its departure and sent by the TX kicker timer "
        "(stream_tx.kicker); 'none' sends them back to back.",
        entity.stream_shaping,
        [&entity](auto v) { entity.stream_shaping = std::string{v}; });
    specs.add<std::string>(
        "stream.maap_range_file",
        "Under stream.address_mode=maap: a file the defended MAAP block is saved to and probed first from at the next "
        "start, so a restart keeps its stream destination addresses. Default empty: every start draws afresh.",
        entity.stream_maap_range_file,
        [&entity](auto v) { entity.stream_maap_range_file = std::string{v}; });
}

/// The SRP workarounds and the talker gate.
inline void add_srp_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<bool>(
        "srp.redeclare_registered_listeners",
        "Sticky-Listener MSRP workaround: re-declare REGISTERED Listener attributes every LeaveAll pass. "
        "Needed when feeding a downstream listener through some AVB switches. Default off.",
        entity.redeclare_registered_listeners,
        [&entity](auto v) { entity.redeclare_registered_listeners = v; });
    specs.add<bool>(
        "srp.suppress_leaveall",
        "Suppress-LeaveAll MSRP workaround: never originate a periodic LeaveAll. Default off.",
        entity.suppress_leaveall,
        [&entity](auto v) { entity.suppress_leaveall = v; });
    specs.add<bool>(
        "gate.talker_on_listener",
        "Transmit a talker stream only while an MSRP Listener Ready or Ready Failed is registered for it (with "
        "grace); stay silent otherwise (IEEE 802.1Q SRP, Milan 1.2 5.3.7.3). Each stream gates "
        "independently -- the CRF media clock on its own reservation, not on the audio talkers. "
        "Default true (false = stream unconditionally from link-up; non-spec, bench only).",
        entity.gate_talker_on_listener,
        [&entity](auto v) { entity.gate_talker_on_listener = v; });
}

/// The stream destination addresses and the media pacing.
inline void add_stream_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<ieee::Eui48>(
        "am824.dest_mac", "AM824 talker destination multicast MAC (stream 0)", entity.am824_talker_dest_mac, [&entity](auto v) {
            entity.am824_talker_dest_mac = v;
        });
    specs.add<ieee::Eui48>(
        "aaf.dest_mac", "AAF talker destination multicast MAC (stream 1)", entity.aaf_talker_dest_mac, [&entity](auto v) {
            entity.aaf_talker_dest_mac = v;
        });
    specs.add<ieee::Eui48>(
        "crf.dest_mac",
        "CRF media-clock talker destination multicast MAC (stream 2)",
        entity.crf_talker_dest_mac,
        [&entity](auto v) { entity.crf_talker_dest_mac = v; });
    specs.add<uint64_t>(
        "presentation_offset_ns",
        "AVTP presentation-time offset added to gPTP time to form the stream timestamp (ns). 0 = the profile's default: "
        "2000000 under the Milan profile, 1000000 otherwise",
        entity.presentation_offset_ns,
        [&entity](auto v) {
            entity.presentation_offset_ns =
                option_in_range(entity.option_range, "presentation_offset_ns", v, 0, MAX_PRESENTATION_OFFSET_NS);
        });
    specs.add<uint32_t>(
        "talker_internal_latency_ns",
        "The entity's own share of the MSRP AccumulatedLatency its stream outputs declare (ns): the worst-case time from "
        "handing a frame over for sending to the frame standing in the output queue. The frames queued ahead, one frame "
        "of other traffic and the link are added from the link's speed",
        entity.talker_internal_latency_ns,
        [&entity](auto v) { entity.talker_internal_latency_ns = v; });
    specs.add<uint64_t>(
        "media.packets_per_wake",
        "Stream packets per stream per media-timer wake (default 1 = strict Class A shaping).",
        static_cast<uint64_t>(entity.packets_per_wake),
        [&entity](auto v) { entity.packets_per_wake = static_cast<size_t>((v < 1) ? 1 : ((v > 16) ? 16 : v)); });
}

/// Where what must outlast a restart is saved.
inline void add_saved_state_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<std::string>(
        "listener.bindings",
        "The file the stream inputs' connections are saved in; empty = the listener-bindings file of the entity's state "
        "directory (state.dir), and with no state directory nothing is saved. IEEE 1722.1 ACMP: each successful connect "
        "is remembered and made again after an entity or talker restart, the listener as its own controller (the Fast "
        "Connect mode of IEEE 1722.1-2013; IEEE 1722.1-2021 Table 8-4). Milan: the binding parameters of Milan v1.3 "
        "5.3.8.3, written at every bind and unbind.",
        entity.listener_bindings_path,
        [&entity](auto v) { entity.listener_bindings_path = std::string{v}; });
    specs.add<std::string>(
        "stream.talker_advertises_file",
        "The file the Talker Advertise each stream output last declared is kept in, so that a start with other "
        "parameters under a StreamID holds that stream back two LeaveAll periods (IEEE 802.1Q-2022 35.2.2.8); empty = "
        "the talker-advertises file of the entity's state directory (state.dir).",
        entity.talker_advertises_file,
        [&entity](auto v) { entity.talker_advertises_file = std::string{v}; });
    // The installed tools save under the directory the package creates; an entity built from a bare
    // configuration (a test, an embedding program) saves nothing it was not told to.
    if (entity.state_dir.empty()) {
        entity.state_dir = std::string{DEFAULT_ENTITY_STATE_DIR};
    }
    specs.add<std::string>(
        "state.dir",
        "Directory for saved power-on state. An entity keeps its own in <state.dir>/<entity ID as 16 hex digits>/, one "
        "file per kind: listener-bindings under either profile, maap-range under stream.address_mode=maap. A key "
        "that names a file (listener.bindings, stream.maap_range_file, stream.talker_advertises_file) is used as "
        "given. Where the directory is not there, or with an empty value, nothing is saved that no key names. The "
        "package creates the default.",
        entity.state_dir,
        [&entity](auto v) { entity.state_dir = std::string{v}; });
}

/// The TX capture and the histogram files.
inline void add_capture_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity, EntityToolOptions& tool)
{
    specs.add<std::string>(
        "tx_pcap.path",
        "Diagnostic: record our OWN transmitted stream frames (AAF/AM824/CRF, normally invisible because the TX "
        "socket is PACKET_QDISC_BYPASS) to this libpcap file, gPTP-timestamped, for tx_pcap.seconds. Empty = off.",
        entity.tx_pcap_path,
        [&entity](auto v) { entity.tx_pcap_path = std::string{v}; });
    specs.add<uint32_t>(
        "tx_pcap.seconds",
        "Capture window in seconds for tx_pcap.path, from the first transmitted frame (default 10).",
        entity.tx_pcap_seconds,
        [&entity](auto v) { entity.tx_pcap_seconds = v; });
    specs.add<std::string>(
        "media-timer-wake-csv",
        "Dump the 8 kHz media-timer wake-error histogram to this CSV at exit. Empty = off",
        tool.media_timer_wake_csv_path,
        [&tool](auto v) { tool.media_timer_wake_csv_path = v; });
    specs.add<std::string>(
        "media-timer-duration-csv",
        "Dump the media-timer callback-DURATION histogram to this CSV at exit",
        tool.media_timer_duration_csv_path,
        [&tool](auto v) { tool.media_timer_duration_csv_path = v; });
    specs.add<std::string>(
        "stream-input-margin-csv",
        "Dump each STREAM_INPUT's presentation-margin histogram (avtp_timestamp - gPTP now) to <stem>-in<index><ext> "
        "of this path at exit. Empty = off",
        tool.stream_input_margin_csv_path,
        [&tool](auto v) { tool.stream_input_margin_csv_path = v; });
    specs.add<std::string>(
        "descriptor-storage",
        "Path to the AEM descriptor storage .bin blob (build with statusbar-aemxml json2bin)",
        tool.descriptor_storage_path,
        [&tool](auto v) { tool.descriptor_storage_path = v; });
}

/// The options of a tool's SCHED_FIFO stream RX timer, for a tool that runs one on a core of its own:
/// whether it runs, its core and its period.
inline void add_stream_rx_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    specs.add<bool>(
        "stream_rx.rt_timer",
        "Drain the stream inputs on a dedicated SCHED_FIFO timer (its own isolated core) instead of the shared "
        "reactor, so that the reactor cannot hold a received packet past its presentation time. Default true",
        entity.stream_rx_rt_timer,
        [&entity](auto v) { entity.stream_rx_rt_timer = v; });
    specs.add<int64_t>(
        "stream_rx.cpu",
        "CPU core for the RX timer thread (stream_rx.rt_timer); isolated, and not the media timer's",
        static_cast<int64_t>(entity.stream_rx_cpu_affinity),
        [&entity](auto v) { entity.stream_rx_cpu_affinity = option_as<int>(entity.option_range, "stream_rx.cpu", v); });
    specs.add<uint64_t>(
        "stream_rx.period_us",
        "RX timer period in microseconds, 5 to 1000 (stream_rx.rt_timer). With stream.shaping=spread its wake also "
        "sends the stream frames that are due, so a held frame leaves within one period of its departure. Default 50",
        static_cast<uint64_t>(entity.stream_rx_period_us),
        [&entity](auto v) { entity.stream_rx_period_us = static_cast<uint32_t>(std::clamp<uint64_t>(v, 5, 1000)); });
}

/// Verbosity, statistics and PTP strictness.
inline void add_tool_arg_specs(args::ArgumentSpecs& specs, EntityToolOptions& tool)
{
    specs.add<bool>("verbose", "Enable verbose output", tool.verbose, [&tool](auto v) { tool.verbose = v; });
    specs.add<bool>("dump_stats_on_exit", "Dump timer statistics on exit", tool.dump_stats_on_exit, [&tool](auto v) {
        tool.dump_stats_on_exit = v;
    });
    specs.add<bool>(
        "ptp.require",
        "Refuse to run if PTP falls back to the system clock (talker timestamps would not be gPTP)",
        tool.require_ptp,
        [&tool](auto v) { tool.require_ptp = v; });
    specs.add<std::string>(
        "ptp.device_1",
        "PHC of AVB_INTERFACE 1 (with interface_1): its gPTP time, against the media clock's, puts the timestamps of "
        "the streams on AVB_INTERFACE 1 on that network's gPTP time (Milan v1.3 8.3.4). Default 'auto': the PHC "
        "behind interface_1. No fall back to the system clock: a PHC that does not open leaves those streams on the "
        "media clock's time.",
        tool.ptp_device_1,
        [&tool](auto v) { tool.ptp_device_1 = std::string{v}; });
    add_media_timer_arg_specs(specs, tool.media_timer);
}

/// The ATDECC, Milan and gPTP grandmaster options together.
inline void add_profile_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    add_atdecc_arg_specs(specs, entity);
    add_milan_arg_specs(specs, entity);
    add_gptp_arg_specs(specs, entity);
    add_sensor_arg_specs(specs, entity);
}

/// The network, SRP and stream options together.
inline void add_streaming_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity)
{
    add_network_arg_specs(specs, entity);
    add_srp_arg_specs(specs, entity);
    add_stream_arg_specs(specs, entity);
}

/// Register the CLI arguments every entity tool shares: entity identity,
/// interface, ATDECC wire version, VLAN, stream addressing, SRP
/// workarounds, the talker gate, stream destination MACs, presentation
/// offset, media pacing, listener bindings, TX pcap, histogram CSVs and
/// the verbosity/stats/PTP-strictness flags. Tools add their own specs
/// (and the PTP specs) around this.
inline void add_common_entity_arg_specs(args::ArgumentSpecs& specs, AvbEntityAudioIOConfig& entity, EntityToolOptions& tool)
{
    add_identity_arg_specs(specs, entity);
    add_profile_arg_specs(specs, entity);
    add_streaming_arg_specs(specs, entity);
    add_saved_state_arg_specs(specs, entity);
    add_capture_arg_specs(specs, entity, tool);
    add_tool_arg_specs(specs, tool);
}

/// Set up the PTP app with the standard fallback flow: on a silent fall
/// back to the system clock, print the loud LATE_TIMESTAMP warning and —
/// when @p require_ptp — refuse to run. A failure return with shutdown
/// already requested means Ctrl-C during setup, not an error.
[[nodiscard]] inline auto setup_entity_ptp(ptpclient::PtpAppConfig& ptp_app, bool const require_ptp)
    -> StatusValue<ptpclient::PtpAppContext>
{
    std::string const requested_driver = ptp_app.driver_name;
    std::string const requested_device = ptp_app.device_path;
    auto ctx_result = ptpclient::setup_ptp_app_with_fallback(ptp_app, [] { return realtime::is_shutdown_requested(); });
    if (!ctx_result) {
        return ctx_result;
    }
    if ((requested_driver != "system") && (ptp_app.driver_name == "system")) {
        auto log = logging::console();
        log.warning(
            "*** WARNING: PTP fell back to the SYSTEM clock -- could not open the gPTP PHC ({}).",
            logging::embed<40>(requested_device));
        log.warning("***          AVTP timestamps will be in the local clock domain, NOT gPTP, so listeners");
        log.warning("***          will report LATE_TIMESTAMP and the stream will not lock. Run as root or");
        log.warning("***          grant read access to the PHC (udev rule).");
        if (require_ptp) {
            log.error("Error: --ptp.require is set; refusing to stream without a gPTP clock.");
            return failure(std::errc::state_not_recoverable);
        }
    }
    return ctx_result;
}

/// What the shared loop reports back for the exit banner / CSVs.
struct MainLoopResult
{
    int exit_code{EXIT_SUCCESS};
    stats::AtomicWakeStats::Snapshot wake_stats{};
    /// process_audio() per wake: how long the media thread's work took.
    stats::AtomicTimeStats::Snapshot media_duration{};
    stats::AtomicHistogram<128>::Snapshot media_duration_histogram{};
    int64_t compensation_ns{0};
    int64_t recovery_count{0};
    int64_t missed_cycles{0};
    /// What the media timer went through under its contract; empty when it had none.
    std::optional<realtime::LateRecord> media_record{};
    /// The entity's state and each AVB interface's as the loop ended: read before the stop that follows the
    /// loop takes the links down.
    EntityStates states{};
};

/// Optional tool-specific extensions to run_entity_main_loop. All run on
/// the reactor/main thread.
struct EntityRunnerHooks
{
    /// Register extra SPSC log channels (beyond ctl + media).
    /// Allocation-free inplace_function; captures must fit in 128 bytes
    /// (the tools bind by-reference lambdas over several telemetry locals).
    statusbar::sg14::inplace_function<void(logging::LogCollector<4>&), 128> add_log_channels{};
    /// Called once per loop iteration, after the reactor poll.
    statusbar::sg14::inplace_function<void(), 128> poll{};
    /// Called once per verbose telemetry tick, after the bridge line.
    statusbar::sg14::inplace_function<void(), 128> extra_telemetry{};
    /// Called at shutdown after the media timer has stopped and BEFORE the
    /// PTP bridge's sampling stops: a tool stops its own PTP timers here. A
    /// timer left running on a stopped bridge has nothing to sleep on.
    statusbar::sg14::inplace_function<void(), 128> stop_timers{};
};

/// The PTP set-up of interface 1's clock: linuxptp on @p device (DEVICE_AUTO: the PHC behind
/// @p interface_name), quiet, its sampler on no realtime core and its memory left as it is.
[[nodiscard]] inline auto interface_1_ptp_config(std::string_view const interface_name, std::string_view const device)
    -> ptpclient::PtpAppConfig
{
    return ptpclient::PtpAppConfig{
        .driver_name = "linuxptp",
        .device_path = std::string{device},
        .enable_realtime = false,
        .verbose = false,
        .lock_memory = false,
        .interface_name = std::string{interface_name},
    };
}

/// Interface 1's PTP clock, for an entity on two AVB interfaces: the PHC @p tool names (ptp.device_1, by
/// default the one behind interface_1), sampled as the media clock's PHC is, with no fall back to the system
/// clock, and its sampler kept off the realtime cores. nullopt, with a line that says why, for an entity
/// on one interface, for one whose media clock is the system clock (no gPTP time to compare), and for a PHC
/// that does not open: the streams of interface 1 then carry the media clock's time.
template <typename Entity>
[[nodiscard]] auto setup_interface_1_ptp(Entity const& entity, EntityToolOptions const& tool, ptpclient::PtpAppContext const& ctx)
    -> std::optional<ptpclient::PtpAppContext>
{
    if ((avb_interfaces_of(entity) < 2) || (!ctx.client) || (ctx.client->device_path() == "system_clock")) {
        return std::nullopt;
    }
    auto const config = interface_1_ptp_config(entity_interface_name(entity, 1), tool.ptp_device_1);
    auto clock = ptpclient::setup_ptp_app(config, [] { return realtime::is_shutdown_requested(); });
    if (!clock) {
        logging::console().warning(
            "ptp.device_1: the PHC of {} did not open ({}); its streams carry the media clock's time",
            logging::embed<16>(config.interface_name),
            logging::embed<40>(clock.error().message()));
        return std::nullopt;
    }
    return std::optional<ptpclient::PtpAppContext>{std::move(*clock)};
}

/// A kick off the media tick is wanted when the stream frames are spread (stream.shaping): they wait in the
/// talker's hold for it. The shared realtime core runs one timer: where the tool runs the RX timer
/// (stream_rx.rt_timer) that timer's wake kicks after its drain, and only a tool with no RX timer gets
/// the TX kicker timer. Two spinning timers on one core would each wake late by the other's spin. For a
/// tool that otherwise kicks in the media tick; before the entity is made from @p entity.
inline void kick_for_shaping(AvbEntityAudioIOConfig& entity) noexcept
{
    bool const spread = entity.stream_shaping != "none";
    entity.stream_tx_kick_in_rx_timer = spread && entity.stream_rx_rt_timer;
    entity.stream_tx_kicker = spread && (!entity.stream_rx_rt_timer);
}

/// What the log calls the two service timers.
inline constexpr std::string_view RX_TIMER_NAME{"stream RX timer"};
inline constexpr std::string_view TX_KICKER_NAME{"stream TX kicker"};

/// The TX kicker (stream_tx.kicker): a PTP timer on core stream_tx.cpu, every stream_tx.period_us, that
/// kicks the entity's stream transmit, sending the held frames due by its wake. Its wakes need no
/// accuracy: a frame leaves at the first wake at or after its departure, and a late wake sends what is
/// due back to back, the limit of the hardware and the CPU it shares.
template <typename Entity>
[[nodiscard]] auto make_tx_kicker(Entity& entity, ptpclient::PtpAppContext const& ctx)
{
    return make_service_timer(
        ctx,
        {.name = TX_KICKER_NAME,
         .period = std::chrono::microseconds{entity.config().stream_tx_period_us},
         .presentation_offset_ns = effective_presentation_offset_ns(entity.config()),
         .cpu = entity.config().stream_tx_cpu_affinity},
        [&entity](StatusValue<ptpclient::TimerWakeInfo> const& wake) {
            if (wake) {
                entity.kick_stream_tx(wake->actual_raw);
            }
        });
}

/// @p kicker started when stream_tx.kicker asks for it; one that will not start leaves the kick in the
/// media tick, the frames back to back and none held.
template <typename Timer, typename Entity>
void start_tx_kicker(Timer& kicker, Entity& entity, ptpclient::PtpAppContext const& ctx)
{
    if (!entity.config().stream_tx_kicker) {
        return;
    }
    kicker.set_lock_memory(ctx.lock_memory);
    if (auto const started = kicker.start(); !started) {
        entity.kick_from_media_tick();
        std::print(stderr, "Warning: stream TX kicker failed to start ({}); the media tick kicks\n", started.error().message());
        return;
    }
    std::print(
        "Stream TX: SCHED_FIFO kicker on core {} @ {} us tick\n",
        entity.config().stream_tx_cpu_affinity,
        entity.config().stream_tx_period_us);
}

/// The longest the main loop waits in one reactor cycle.
constexpr int REACTOR_POLL_MS = 100;

/// @p max_ms, or the entity's own bound when it has one: a MAAP probe or
/// announce due sooner than that must not wait for the whole period.
template <typename Entity>
[[nodiscard]] auto entity_poll_timeout_ms(Entity const& entity, int const max_ms) -> int
{
    return entity_poll_timeout_ms(entity, max_ms, net::monotonic_ns());
}

/// The end of a reactor cycle to @p entity, for an entity that asks for it
/// (AvbEntityKit::end_cycle: its counters' interval and its admission deadline).
template <typename Entity>
void entity_end_cycle(Entity& entity)
{
    entity_end_cycle(entity, net::monotonic_ns());
}

/// Tell @p entity how well the media timer's clock link is known, when it
/// asks to be told (on_link_quality). One seqlock read; media thread.
template <typename Entity>
auto tell_link_quality(Entity& entity, ptpclient::PtpTimeBridge const& bridge) -> void
{
    if constexpr (requires { entity.on_link_quality(realtime::ClockQuality{}); }) {
        entity.on_link_quality(bridge.phc_line().load().quality);
    }
}

/// Tell @p entity how late its media tick began, when it asks to be told (on_tick_lateness). Media thread.
template <typename Entity>
void tell_tick_lateness(Entity& entity, realtime::Nanoseconds const lateness)
{
    if constexpr (requires { entity.on_tick_lateness(lateness); }) {
        entity.on_tick_lateness(lateness);
    }
}

/// One run of the shared main loop, as the steps run_entity_main_loop() takes in order. What the steps share
/// (the result, the media timer's telemetry, what the loop last saw of the entity) are its members; the media
/// timer is run()'s own, handed to the steps that read it. The media thread enters through on_wake() alone.
template <typename Entity>
class EntityMainLoop
{
  public:
    using TimePoint = sm::TimePoint;

    EntityMainLoop(
        net::MessageReactor& reactor_,
        ptpclient::PtpAppContext& ctx_,
        Entity& entity_,
        EntityToolOptions const& tool_,
        int64_t const packet_period_ns_,
        EntityRunnerHooks const& hooks_)
        : reactor{reactor_}
        , ctx{ctx_}
        , entity{entity_}
        , tool{tool_}
        , packet_period_ns{packet_period_ns_}
        , hooks{hooks_}
    {
        result.compensation_ns = ctx.compensation_ns;
        contract = take_media_contract(
            {.period = realtime::Nanoseconds{packet_period_ns},
             .presentation_offset_ns = effective_presentation_offset_ns(entity.config()),
             .compensation = realtime::Nanoseconds{ctx.compensation_ns}},
            tool.media_timer);
    }

    /// The whole run: the media timer, the monitors, the cycles until shutdown is asked, the orderly stop.
    [[nodiscard]] auto run() -> MainLoopResult
    {
        auto timer = make_timer();
        if (!start_timer(timer)) {
            return result;
        }
        begin_monitoring();
        while (!realtime::is_shutdown_requested()) {
            cycle(timer);
        }
        finish(timer);
        return result;
    }

  private:
    /// After process_audio: its duration into the stats, the wake into the channels.
    void note_wake(std::chrono::steady_clock::time_point const cb_t0, ptpclient::TimerWakeInfo const& wake_info)
    {
        auto const dur_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - cb_t0).count();
        media_dur_hist.update(dur_ns);
        media_dur_stats.update(dur_ns);
        last_wake_count.publish(wake_info.wake_count);
        last_wake_error_ns.publish(wake_info.error_ns());
    }

    /// What the entity is told of the tick @p wake is for, and the tick.
    auto begin_tick(ptpclient::TimerWakeInfo const& wake) -> MediaTick
    {
        tell_link_quality(entity, *ctx.bridge);
        if (contract) {
            tell_tick_lateness(entity, wake.error);
        }
        return media_tick(wake, contract.has_value());
    }

    /// One wake of the media timer, on its SCHED_FIFO thread: it must NOT std::print (alloc/throw/block). It
    /// publishes to the lock-free itc channels and the control loop surfaces them off-thread.
    void on_wake(StatusValue<ptpclient::TimerWakeInfo> const& wake_info)
    {
        if (!wake_info) {
            timer_error_count.add(1);
            return;
        }
        auto const cb_t0 = std::chrono::steady_clock::now();
        auto const tick = begin_tick(*wake_info);
        entity.process_audio(TimePoint{tick.gptp.time_since_epoch()}, tick.raw);
        note_wake(cb_t0, *wake_info);
    }

    [[nodiscard]] auto make_timer()
    {
        return make_entity_timer(
            ctx,
            {.contract = contract, .period = realtime::Nanoseconds{packet_period_ns}, .cpu = ctx.cpu_affinity},
            [this](StatusValue<ptpclient::TimerWakeInfo> const& wake_info) { on_wake(wake_info); });
    }

    /// Start the media timer; false, with the exit code set, when it will not start.
    template <typename Timer>
    [[nodiscard]] auto start_timer(Timer& timer) -> bool
    {
        timer.set_lock_memory(ctx.lock_memory);
        auto start_result = timer.start();
        if (!start_result) {
            logging::console().error("Error: Failed to start timer: {}", logging::embed<48>(start_result.error().message()));
            result.exit_code = EXIT_FAILURE;
            result.states = entity_states_of(entity);  // no loop runs: the states it would have started from
        }
        return start_result.has_value();
    }

    /// What runs between the timer's start and the first cycle, in this order.
    void begin_monitoring()
    {
        bring_link_up();
        watch_interfaces();
        last_states = entity_states_of(entity);
        last_telemetry_time = std::chrono::steady_clock::now();
        watch_grandmaster();
        collect_logs();
    }

    /// Each interface's grandmaster and lock timeout from now on, and interface 1's clock when there is one.
    void watch_interfaces()
    {
        interface_watch.emplace(entity, std::chrono::steady_clock::now());
        interface_1_clock = setup_interface_1_ptp(entity, tool, ctx);
    }

    /// Interface 1's gPTP time against the media clock's, read on both PHCs' lines at one CLOCK_MONOTONIC_RAW
    /// instant, smoothed (GptpOffsetTracker) and told to the entity for its streams on interface 1; then
    /// whether interface 1's inputs may be rendered by their redundant pairs (gate_interface_1). Nothing
    /// without the clock: both interfaces are then on one clock, with no offset to measure or to doubt.
    /// While either line is not healthy the offset in force is held, and so is interface 1.
    void follow_interface_1_clock(std::chrono::steady_clock::time_point const now)
    {
        auto const* const clock = interface_1_clock ? interface_1_clock->bridge.get() : nullptr;
        if ((clock == nullptr) || (!ctx.bridge)) {
            return;
        }
        bool const measured = clock->is_healthy() && ctx.bridge->is_healthy();
        if (measured) {
            measure_interface_1_offset(*clock);
        }
        gate_interface_1(now, measured);
    }

    /// One reading of interface 1's offset, on @p clock's PHC line and the media clock's.
    template <typename Clock>
    void measure_interface_1_offset(Clock const& clock)
    {
        realtime::MonotonicRawClock::time_point const raw = realtime::read_monotonic_raw();
        realtime::GptpClock0::time_point const media = ctx.bridge->phc_line().load().to_other(raw).time;
        realtime::GptpClock0::time_point const interface_1 = clock.phc_line().load().to_other(raw).time;
        if (auto const offset = interface_1_offset.tell(media, interface_1)) {
            tell_interface_1_offset(*offset);
        }
    }

    /// The offset in force to the entity's streams on interface 1, and a line for what is new of it.
    void tell_interface_1_offset(realtime::Nanoseconds const offset)
    {
        Status const told = entity_set_interface_time_offset(entity, 1, offset);
        note_interface_1_refusal(!told);
        note_interface_1_offset(offset.count());
    }

    /// A line each time the entity begins to refuse interface 1's offset, or takes it again.
    void note_interface_1_refusal(bool const refused)
    {
        if (interface_1_offset_refused == refused) {
            return;
        }
        interface_1_offset_refused = refused;
        logging::console().status(
            "gPTP on AVB interface 1: the entity {} its offset", logging::static_str(refused ? "refuses" : "takes"));
    }

    /// Interface 1's inputs are kept from their redundant pairs until its offset can be trusted
    /// (GptpOffsetGate): measured, with a grandmaster on interface 1, and on one basis for the gate's hold,
    /// with no step followed and no grandmaster come into force on either network. Interface 0 losing
    /// its grandmaster holds nothing: interface 1's leg may then be the only one a pair has.
    void gate_interface_1(std::chrono::steady_clock::time_point const now, bool const measured)
    {
        GptpOffsetGate::Basis const basis{
            .steps = interface_1_offset.steps(),
            .grandmaster_0 = entity_grandmaster(entity, 0),
            .grandmaster = entity_grandmaster(entity, 1)};
        int64_t const now_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(now.time_since_epoch()).count();
        bool const usable = interface_1_gate.tell(now_ns, measured && (basis.grandmaster != 0), basis);
        entity_set_interface_usable(entity, 1, usable);
        note_interface_1_usable(usable);
    }

    /// A line each time interface 1's inputs join or leave their redundant pairs.
    void note_interface_1_usable(bool const usable)
    {
        if (interface_1_usable_told == usable) {
            return;
        }
        interface_1_usable_told = usable;
        logging::console().status(
            "AVB interface 1: its inputs are {} their redundant pairs", logging::static_str(usable ? "rendered by" : "kept from"));
    }

    /// A line for the first offset and for each step.
    void note_interface_1_offset(int64_t const offset_ns)
    {
        if ((interface_1_offset.steps() == interface_1_steps_told) && interface_1_offset_told) {
            return;
        }
        interface_1_offset_told = true;
        interface_1_steps_told = interface_1_offset.steps();
        logging::console().status("gPTP on AVB interface 1: {:+} ns from the media clock's time", offset_ns);
    }

    // Drive the initial link-up synchronously (before the reactor runs) so the
    // supervisor leaves Down -> Init before any gPTP announce is processed,
    // then track each AVB interface's link state continuously.
    void bring_link_up()
    {
        auto const startup_time = statusbar::net::read_told_time();
        for (uint16_t i = 0; i < avb_interfaces_of(entity); ++i) {
            tell_link_speed_of(entity, i);
            entity_link_up(entity, i, startup_time);
            reactor.add(make_link_monitor(i));
        }
    }

    /// The link monitor of AVB interface @p i. It outlives this object in the reactor: it holds the
    /// entity, as the grandmaster callbacks do.
    [[nodiscard]] auto make_link_monitor(uint16_t const i) -> std::unique_ptr<net::LinkMonitor>
    {
        return std::make_unique<net::LinkMonitor>(entity_interface_name(entity, i), [&entity = entity, i](bool up, int64_t now_ns) {
            auto const tp = TimePoint{std::chrono::nanoseconds{now_ns}};
            if (!up) {
                entity_link_down(entity, i, tp);
                return;
            }
            tell_link_speed_of(entity, i);
            entity_link_up(entity, i, tp);
        });
    }

    void watch_grandmaster()
    {
        for (uint16_t i = 0; i < avb_interfaces_of(entity); ++i) {
            if (auto* const handlers = entity_net_handlers(entity, i); handlers != nullptr) {
                handlers->gptp_handler().set_callbacks(grandmaster_callbacks(i, handlers));
            }
        }
    }

    /// What AVB interface @p i's Announce handler (of @p handlers) tells: a grandmaster changed, logged and
    /// reported to the entity at once; a grandmaster lost, logged and reported (the main loop's watch tells
    /// the entity, InterfaceWatch). Interface 0's lines are as they were; a further one's name it.
    [[nodiscard]] auto grandmaster_callbacks(uint16_t const i, nanoavb::NanoAvbNetHandlers* const handlers)
        -> nanoavb::GptpAnnounceCallbacks
    {
        return nanoavb::GptpAnnounceCallbacks{
            .grandmaster_id_changed =
                [&entity = entity,
                 i](int64_t const now_ns, gptp::ClockIdentity const& grandmaster_id, gptp::AnnounceMessage const& announce) {
                    log_grandmaster_changed(i, grandmaster_id, announce);
                    nanoavb::report_grandmaster(entity.components(), grandmaster_id, announce.header.domain_number.get(), i);
                    entity_gptp_announce(entity, i, sm::TimePoint{std::chrono::nanoseconds{now_ns}}, true);
                },
            .grandmaster_lost =
                [&entity = entity, handlers, i](int64_t /*now_ns*/) {
                    logging::console().status(
                        "gPTP{}: Grandmaster lost ({})",
                        interface_tag(i),
                        logging::static_str(handlers->gptp_handler().grandmaster_lost_reason()));
                    nanoavb::report_grandmaster(entity.components(), gptp::ClockIdentity{}, 0, i);
                }};
    }

    /// "" for interface 0, " on AVB interface 1" for the next: what a log line about one says.
    [[nodiscard]] static auto interface_tag(uint16_t const i) noexcept -> logging::StrLit
    {
        static_assert(nanoavb::MAX_AVB_INTERFACES <= 2, "interface_tag names interface 1 alone");
        return i == 0 ? logging::lit("") : logging::lit(" on AVB interface 1");
    }

    static void log_grandmaster_changed(
        uint16_t const i, gptp::ClockIdentity const& grandmaster_id, gptp::AnnounceMessage const& announce)
    {
        auto const id = grandmaster_id.span();
        logging::console().status(
            "gPTP{}: Grandmaster changed to {:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x}:{:02x} "
            "(priority1={}, priority2={})",
            interface_tag(i),
            id[0],
            id[1],
            id[2],
            id[3],
            id[4],
            id[5],
            id[6],
            id[7],
            announce.grandmaster_priority1.get(),
            announce.grandmaster_priority2.get());
    }

    // Drain the entity's SPSC log channels (ctl = reactor thread, media = RT
    // media timer) here on the main thread — the entities/libraries only ever
    // enqueue; formatting and stderr I/O happen in this loop.
    void collect_logs()
    {
        (void)log_collector.add(entity.ctl_log_channel());
        (void)log_collector.add(entity.media_log_channel());
        if (hooks.add_log_channels) {
            hooks.add_log_channels(log_collector);
        }
        entity.set_log_verbosity(tool.verbose ? logging::LogLevel::Debug : logging::LogLevel::Status);
    }

    // One reactor cycle: drain the logs, wait (no longer than the entity's
    // next deadline), then the tool's own poll and any finished TX capture.
    void reactor_cycle()
    {
        (void)log_collector.poll(log_sink);
        (void)reactor.poll_once(entity_poll_timeout_ms(entity, REACTOR_POLL_MS));
        entity_end_cycle(entity);
        if (hooks.poll) {
            hooks.poll();
        }
        // TX pcap capture finished (window elapsed / ring full): write the file
        // here, off the media RT thread.
        if (entity.tx_pcap_ready_to_write()) {
            auto const wr = entity.flush_tx_pcap();
            if (wr) {
                logging::console().status(
                    "TX pcap: wrote {} frames to {}",
                    entity.tx_pcap_frame_count(),
                    logging::embed<48>(entity.config().tx_pcap_path));
            } else {
                logging::console().error("TX pcap: write failed: {}", logging::embed<48>(wr.error().message()));
            }
        }
    }

    // The entity's state this cycle and each AVB interface's, their changes logged.
    void watch_state()
    {
        auto const states = entity_states_of(entity);
        if (tool.verbose) {
            for_each_state_change(last_states, states, log_state_change);
        }
        last_states = states;
    }

    /// One changed state said: the entity's, or AVB interface @p avb_interface's.
    static void log_state_change(
        std::optional<uint16_t> const avb_interface, std::string_view const from, std::string_view const to)
    {
        auto log = logging::console();
        if (avb_interface.has_value()) {
            log.status("Interface {} State: {} -> {}", *avb_interface, logging::static_str(from), logging::static_str(to));
        } else {
            log.status("State: {} -> {}", logging::static_str(from), logging::static_str(to));
        }
    }

    template <typename Timer>
    void print_telemetry(Timer& timer, std::chrono::steady_clock::time_point const now)
    {
        if (auto const evidence = timer.take_evidence()) {
            log_media_evidence(logging::console(), *evidence);
        }
        if (tool.verbose && ctx.bridge && ((now - last_telemetry_time) >= std::chrono::seconds(1))) {
            last_telemetry_time = now;
            print_bridge_telemetry(timer);
            if (contract) {
                log_media_record(logging::console(), timer.late_record());
            }
            // What the stream ports refused on the real-time path is counted there and said here.
            log_port_refusals(logging::console(), PORT_REFUSALS_IN_TELEMETRY, entity.port_refusals());
            if (hooks.extra_telemetry) {
                hooks.extra_telemetry();
            }
        }
    }

    /// The PTP bridge's health, the media timer's wakes and the PHC read, one status line each.
    template <typename Timer>
    void print_bridge_telemetry(Timer& timer)
    {
        auto const bt = ctx.bridge->telemetry();
        logging::console().status(
            "[bridge] healthy={} epoch={} rms={}ns reject={} step={} overruns={}",
            bt.healthy,
            bt.epoch,
            bt.rms_residual_ns,
            bt.reject_count,
            bt.step_count,
            bt.regression_overruns);
        logging::console().status(
            "[bridge] timer recovery={} missed={} wake={} err={:+}ns state={} timer_errors={}",
            timer.recovery_count(),
            timer.missed_cycles(),
            last_wake_count.load(),
            last_wake_error_ns.load(),
            logging::static_str(entity.state_string()),
            timer_error_count.load());
        logging::console().status(
            "[bridge] phc read mean={}ns max={}ns long={} preempted={} slow={} again={}",
            bt.bracket_mean_ns,
            bt.bracket_max_ns,
            bt.long_read_count,
            bt.long_read_preempted,
            bt.long_read_slow,
            bt.read_again_count);
    }

    /// One pass of the loop: the reactor, then what the main thread watches.
    template <typename Timer>
    void cycle(Timer& timer)
    {
        reactor_cycle();
        auto const now = std::chrono::steady_clock::now();
        watch_state();
        // Each interface's grandmaster edge and lock timeout, here on the reactor/main thread (NOT the
        // SCHED_FIFO media-timer callback) so the non-atomic SM/MSRP stack is only ever driven from one
        // thread. First-acquire is also handled promptly by the grandmaster_id_changed callback.
        interface_watch->cycle(now);
        follow_interface_1_clock(now);
        print_telemetry(timer, now);
    }

    /// The orderly stop, in this order: the media timer, its results, the tool's timers and the bridge, the files.
    template <typename Timer>
    void finish(Timer& timer)
    {
        stop_timer(timer);
        collect_results(timer);
        if (contract) {
            result.media_record = timer.late_record();
        }
        stop_bridge();
        write_csvs();
    }

    template <typename Timer>
    void stop_timer(Timer& timer)
    {
        // Final drain: flush log entries produced during shutdown.
        (void)log_collector.poll(log_sink);

        timer.stop();
        if (auto const errs = timer_error_count.load(); errs > 0) {
            logging::console().warning("Warning: media timer had {} wake error(s) (likely gPTP sync loss)", errs);
        }
    }

    template <typename Timer>
    void collect_results(Timer& timer)
    {
        result.states = entity_states_of(entity);
        result.wake_stats = timer.stats();
        result.media_duration = media_dur_stats.snapshot();
        result.media_duration_histogram = media_dur_hist.snapshot();
        result.recovery_count = timer.recovery_count();
        result.missed_cycles = timer.missed_cycles();
    }

    void stop_bridge()
    {
        if (hooks.stop_timers) {
            hooks.stop_timers();
        }
        if (ctx.bridge) {
            std::print("{}", ptpclient::format_bracket_report(ctx.bridge->telemetry()));  // how long the PHC reads took
        }
        ctx.guard.stop();
        interface_1_clock.reset();  // its sampling stops with it
    }

    void write_csvs()
    {
        if (!tool.media_timer_wake_csv_path.empty()) {
            (void)write_histogram_csv(tool.media_timer_wake_csv_path, result.wake_stats.error_histogram);
        }
        if (!tool.media_timer_duration_csv_path.empty()) {
            (void)write_histogram_csv(tool.media_timer_duration_csv_path, media_dur_hist.snapshot());
        }
    }

    net::MessageReactor& reactor;
    ptpclient::PtpAppContext& ctx;
    Entity& entity;
    EntityToolOptions const& tool;
    int64_t packet_period_ns;
    EntityRunnerHooks const& hooks;

    MainLoopResult result{};
    /// The media timer's contract; empty when it runs without one. Set before the timer is made.
    std::optional<realtime::CheckedContract> contract{};
    /// Each AVB interface's grandmaster edge and lock timeout; made by begin_monitoring() once the links are up.
    std::optional<InterfaceWatch<Entity>> interface_watch{};
    /// Interface 1's PTP clock (setup_interface_1_ptp), its offset from the media clock's, and what was last said of it.
    std::optional<ptpclient::PtpAppContext> interface_1_clock{};
    GptpOffsetTracker interface_1_offset{};
    GptpOffsetGate interface_1_gate{};
    std::optional<bool> interface_1_usable_told{};
    uint64_t interface_1_steps_told{0};
    bool interface_1_offset_told{false};
    bool interface_1_offset_refused{false};

    // Callback-duration histogram for the media timer: how long
    // process_audio() takes per wake (the timer's own stats() track only
    // wake-error). Dumped to --media-timer-duration-csv at exit.
    stats::AtomicHistogram<128> media_dur_hist{stats::AtomicHistogramConfig{.low_ns = 0, .high_ns = 100'000, .bin_width_ns = 1000}};
    stats::AtomicTimeStats media_dur_stats{};

    // Written by the media thread (on_wake), read by the control loop.
    itc::TelemetryCounter<int64_t> timer_error_count;
    itc::Published<int64_t> last_wake_count;
    itc::Published<int64_t> last_wake_error_ns;

    // What the loop last saw of the entity; set by begin_monitoring() after the link is up.
    EntityStates last_states{};
    std::chrono::steady_clock::time_point last_telemetry_time{};

    logging::LogCollector<4> log_collector;
    logging::StderrSink log_sink;
};

/// The shared main loop: PTP media timer -> Entity::process_audio on the
/// SCHED_FIFO thread; link monitor, grandmaster edge-detect, Init
/// timeout, log draining, TX-pcap flushing and telemetry on this thread.
/// Returns when shutdown is requested (Ctrl-C).
template <typename Entity>
auto run_entity_main_loop(
    net::MessageReactor& reactor,
    ptpclient::PtpAppContext& ctx,
    Entity& entity,
    EntityToolOptions const& tool,
    int64_t const packet_period_ns,
    EntityRunnerHooks const& hooks = {}) -> MainLoopResult
{
    return EntityMainLoop<Entity>{reactor, ctx, entity, tool, packet_period_ns, hooks}.run();
}

/// The media thread's per-wake work (process_audio: fill, flush, kick) as
/// avg/min/max/sd and a histogram, appended to @p out. Nothing without samples.
inline void format_media_duration_to(std::string& out, MainLoopResult const& result)
{
    auto const& d = result.media_duration;
    if (!d.has_samples()) {
        return;
    }
    std::format_to(
        std::back_inserter(out),
        "=== Media Timer Callback Duration ===\n"
        "  Wakes:           {}\n"
        "  Average:         {:.1f} ns ({:.3f} us)\n"
        "  Minimum:         {} ns ({:.3f} us)\n"
        "  Maximum:         {} ns ({:.3f} us)\n"
        "  Std deviation:   {:.1f} ns ({:.3f} us)\n"
        "  --- Duration Distribution ({} ns bins) ---\n",
        d.count,
        d.average_ns(),
        d.average_ns() / 1000.0,
        d.min_ns,
        static_cast<double>(d.min_ns) / 1000.0,
        d.max_ns,
        static_cast<double>(d.max_ns) / 1000.0,
        d.stddev_ns(),
        d.stddev_ns() / 1000.0,
        result.media_duration_histogram.config.bin_width_ns);
    result.media_duration_histogram.format_to(std::back_inserter(out));
    std::format_to(std::back_inserter(out), "=====================================\n");
}

/// The shared exit banner: entity state + timer counters + entity
/// print_state(), plus the wake-stats report when requested.
template <typename Entity>
void print_final_entity_and_stats(Entity const& entity, MainLoopResult const& result, bool dump_stats);

/// The entity's state and, for an entity on more than one AVB interface, each interface's.
inline void print_entity_states(EntityStates const& states)
{
    auto log = logging::console();
    log.status("  Entity State:    {}", logging::static_str(states.entity));
    for (uint16_t i = 0; (states.interface_count > 1) && (i < states.interface_count); ++i) {
        log.status("  Interface {} State: {}", i, logging::static_str(states.interfaces.at(i)));
    }
}

template <typename Entity>
void print_final_status(Entity const& entity, MainLoopResult const& result, bool const dump_stats)
{
    auto log = logging::console();
    log.status("=== Final Status ===");
    print_entity_states(result.states);  // as the loop ended: @p entity is stopped by now, its links taken down
    log.status("  Timer Recovery:  {}", result.recovery_count);
    log.status("  Missed Cycles:   {}", result.missed_cycles);
    print_final_entity_and_stats(entity, result, dump_stats);
}

/// print_final_status()'s entity state, the banner's end and the wake-stats report.
template <typename Entity>
void print_final_entity_and_stats(Entity const& entity, MainLoopResult const& result, bool const dump_stats)
{
    if (result.media_record) {
        log_media_record(logging::console(), *result.media_record);
    }
    entity.print_state();
    logging::console().status("====================");

    if (dump_stats) {
        std::string stats_report;
        result.wake_stats.format_report_to(std::back_inserter(stats_report), result.compensation_ns);
        format_media_duration_to(stats_report, result);
        std::print("{}", stats_report);
    }
}

}  // namespace statusbar::avb_entity
