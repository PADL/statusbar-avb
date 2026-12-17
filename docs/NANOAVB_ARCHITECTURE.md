<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->


# NanoAVB Architecture

NanoAVB (`statusbar/nanoavb/`) is the entity side of AVB in this repo: ADP,
AECP AEM, ACMP (IEEE 1722.1-2021 or Milan v1.3), MVRP and MSRP, plus a small
set of state machines that decide when an entity may reserve and stream.

## TL;DR

- **Protocol handlers do the protocol work.** `NanoAvbComponents` holds the
  ADP advertiser, the AEM command handler, both ACMP implementations and the
  MVRP and MSRP handlers. `NanoAvbNetHandlers` puts one raw socket per protocol
  on a `net::MessageReactor`.
- **State machines gate the lifecycle.** The supervisor has five states:
  `Start`, `Down`, `Init`, `Ready`, `Degraded`. gPTP lock alone takes it from
  `Init` to `Ready`. There is no VLAN-registration gate. A lost grandmaster
  takes it to `Degraded`, which stops nothing: streams and SRP hold over
  (Milan v1.3 Annex B.1).
- **ADP, AECP and ACMP run from Link Up.** The supervisor gates only SRP and
  streaming.
- **Milan or IEEE 1722.1 ACMP is chosen once, at start-up**, with
  `NanoAvbComponents::use_milan_acmp()`, before the net handlers exist.
- **Everything is told the time.** The reactor reads the clock once per cycle
  and hands `now` down. Nothing in NanoAVB reads a clock on the hot path.
- **One thread.** All of NanoAVB runs on the thread that polls the reactor.
  The real-time media thread never touches it.
- Real entities do not wire the state machines themselves.
  `avb_entity::AvbEntityHost` owns them and the components, and the entity
  construction kit (`avb_entity::AvbEntityKit`) owns a host.

The generated state and transition tables are in [`sm/nanoavb/`](sm/nanoavb/).
This page explains how the pieces fit and links to those tables.

## Contents

- [The layers](#the-layers)
- [What is in the module](#what-is-in-the-module)
- [How an entity is wired](#how-an-entity-is-wired)
- [IEEE 1722.1 or Milan ACMP](#ieee-17221-or-milan-acmp)
- [The state machines](#the-state-machines)
- [The supervisor](#the-supervisor)
- [Start-up and Link Down, step by step](#start-up-and-link-down-step-by-step)
- [Time](#time)
- [Threading](#threading)
- [Callbacks and errors](#callbacks-and-errors)
- [Regenerating the state machine pages](#regenerating-the-state-machine-pages)
- [Files](#files)
- [See also](#see-also)

## The layers

```
  entity (tool)        AvbEntityKit + the entity's streams and media path
        |              (statusbar/avb_entity/)
        v
  AvbEntityHost        owns the NanoAVB state machines, NanoAvbComponents,
        |              NanoAvbNetHandlers; wires every SM callback once
        v
  NanoAvbComponents    AemCommandHandler, NanoAvbAdpAdvertiser,
        |              NanoAvbAcmpTalker/Listener (+ the Milan pair),
        |              MvrpHandler, MsrpHandler<>
        v
  NanoAvbNetHandlers   MvrpNetHandler, MsrpNetHandler, AtdeccNetHandler,
        |              GptpAnnounceHandler: one net::Pollable each
        v
  net::MessageReactor  polls the sockets, ticks every handler with now_ns
```

The state machines sit beside the components inside the host. They do not own
sockets or PDUs; their actions are callbacks that the host wires to the
components.

## What is in the module

| Header | What it holds |
|--------|---------------|
| `nanoavb.hpp` | Includes every public header below in one go. |
| `nanoavb_base.hpp` | `NanoAvbError` and its `std::error_category`, entity capability bits (`entity_capabilities::`), common types. |
| `nanoavb_entity_model.hpp` | `EntityModel` and `EntityModelBuilder`: the older vector-backed descriptor model. |
| `nanoavb_aem_entity_handler.hpp` | `AemEntityHandler`: the interface an entity implements to serve descriptors on demand. |
| `nanoavb_aem_descriptor_storage_handler.hpp` | `DescriptorStorageHandler`: an `AemEntityHandler` that serves a compiled-in `.aem` blob. |
| `nanoavb_entity_model_adapter.hpp` | `EntityModelAdapter`: lets the old `EntityModel` stand behind `AemEntityHandler`. |
| `nanoavb_aem_entity_model.hpp` | `AemEntityModel`: formats descriptors for the wire from a handler. |
| `nanoavb_entity.hpp` | `AemCommandHandler` (AECP AEM commands, unsolicited notifications), `AvbInfo` for GET_AVB_INFO. |
| `nanoavb_dynamic_audio_maps.hpp` | `DynamicAudioMaps`: the store behind GET_AUDIO_MAP, ADD_AUDIO_MAPPINGS and REMOVE_AUDIO_MAPPINGS. |
| `nanoavb_aem_symbols.hpp`, `nanoavb_aem_fingerprint.hpp`, `nanoavb_aem_model_store.hpp`, `nanoavb_aem_blob_writer.hpp` | Symbol tables, model fingerprints, the model store and the `.aem` writer. See [AEM_ENTITY_MODEL.md](AEM_ENTITY_MODEL.md). |
| `nanoavb_adp.hpp` | `NanoAvbAdpAdvertiser` (ENTITY_AVAILABLE / DEPARTING, Milan advertise rules) and `NanoAvbAdpDiscovery` (the passive table of entities heard). |
| `nanoavb_acmp.hpp` | IEEE 1722.1-2021 ACMP: `NanoAvbAcmpTalker`, `NanoAvbAcmpListener`, `NanoAvbAcmpController`. |
| `nanoavb_milan_acmp.hpp` | Milan v1.3 ACMP: `NanoAvbMilanAcmpTalker`, `NanoAvbMilanAcmpListener`. |
| `nanoavb_srp.hpp` | `MvrpHandler` and `MsrpHandler<>` over the MRP participants in `statusbar/srp/`. |
| `nanoavb_controller.hpp` | `NanoAvbAemController`: an ATDECC controller (ADP discovery, ACMP connection management, AEM commands). |
| `nanoavb_components.hpp` | `NanoAvbComponents`, `NanoAvbComponentsBuilder`, the four net handlers, `MaapNetHandler`, `NanoAvbNetHandlers`, `setup_nanoavb_callbacks()`, `report_grandmaster()`. |
| `nanoavb_*_sm.hpp` | The ten state machines (next sections). |

Two programs are built from this directory: `statusbar-nanoavb`
(`nanoavb_example.cpp`, a self-contained example entity) and
`statusbar-nanoavb-sm` (`nanoavb_supervisor_sm_tool.cpp`, the state machine
page generator).

## How an entity is wired

### NanoAvbComponents

`NanoAvbComponents` holds every protocol handler and no sockets:

```cpp
struct NanoAvbComponents
{
    EntityModel entity_model;
    AemCommandHandler aem_handler;
    NanoAvbAdpAdvertiser adp_advertiser;
    NanoAvbAcmpTalker acmp_talker;          // IEEE 1722.1-2021, always present
    NanoAvbAcmpListener acmp_listener;      // IEEE 1722.1-2021, always present
    MvrpHandler mvrp_handler;
    MsrpHandler<> msrp_handler;
    std::unique_ptr<NanoAvbMilanAcmpTalker> milan_acmp_talker;     // null until use_milan_acmp()
    std::unique_ptr<NanoAvbMilanAcmpListener> milan_acmp_listener; // null until use_milan_acmp()
    // ...
};
```

The handlers keep references into `entity_model` and into each other, so the
type is non-copyable and non-movable. Build it in place (a value member, as
`AvbEntityHost` does) or on the heap with `NanoAvbComponentsBuilder`, whose
`build()` returns a `std::unique_ptr`.

There are two constructors:

- `NanoAvbComponents(EntityModel, AdpAdvertiserConfig, talker_max_streams,
  talker_max_listeners, listener_max_streams)`: the older path, a parsed
  descriptor model.
- `NanoAvbComponents(AemEntityHandler&, AdpAdvertiserConfig, ...)`: the
  symbol-aware path. Descriptors come from a caller-owned handler (usually a
  `DescriptorStorageHandler` over an `.aem` blob), which must outlive the
  components. `entity_model` stays empty.

The builder covers the first path:

```cpp
auto result = NanoAvbComponentsBuilder{}
                  .with_entity_model(std::move(model))
                  .with_adp_config(adp_config)
                  .with_acmp_talker_streams(2, 4)
                  .with_acmp_listener_streams(2)
                  .with_default_vlan(2)
                  .with_sr_class(DomainInfo{6, 3, 2})
                  .build(now);
if (!result) { /* result.error() */ }
NanoAvbComponents& components = **result;
```

### NanoAvbNetHandlers

`NanoAvbNetHandlers(interface_name, components)` makes, in `add_to_reactor()`,
one `net::Pollable` per protocol and hands each to the reactor:

| Handler | Socket | Feeds |
|---------|--------|-------|
| `MvrpNetHandler` | MVRP ethertype | `MvrpHandler` |
| `MsrpNetHandler` | MSRP ethertype | `MsrpHandler<>` |
| `AtdeccNetHandler` | AVTP ethertype, ATDECC multicast | ADP, AECP, ACMP (whichever pair runs), `NanoAvbAdpDiscovery` |
| `GptpAnnounceHandler` | gPTP ethertype | Announce watching: the grandmaster in force, the path trace, the announce receipt timeout |

A handler whose socket does not open is kept aside, so its accessor still
works. `print_warnings()` logs which ones failed. `MaapNetHandler` lives in the
same header but is not one of the four: an entity that acquires addresses with
MAAP adds it to the reactor itself (`avb_entity_maap.hpp` does).

`NanoAvbAdpDiscovery` belongs to `NanoAvbNetHandlers`. When it ages out a
talker that vanished without ENTITY_DEPARTING, it tears down any IEEE 1722.1
listener sink still connected to it and drops that controller's unsolicited
registrations.

### Local ATDECC socket

`AtdeccLocalPort` (`nanoavb_local_port.hpp`) lets controllers on the same
host reach the entity without raw sockets: an AF_UNIX `SOCK_DGRAM` socket
at a configured path (`set_local_port_config()` before `add_to_reactor()`;
`AvbEntityHost::set_local_atdecc_socket()`; the kit's
`AvbEntityAudioIOConfig::atdecc_socket_path`, `--atdecc.socket` on the
entity tools). The wire protocol is la_avdecc's local protocol interface:
one bare AVTPDU per datagram (AVTP control header and ADP/AECP/ACMP data;
no Ethernet header, padding or COBS), at most 1500 octets. Empty, short (< 12) and oversize datagrams
are dropped. Controllers bind an address of their own (an autobound
abstract one on Linux) and connect to the path; `AtdeccLocalClient` is that
end, shaped like `RawnetContext`.

- **Clients.** A controller exists from its first datagram, keyed by the
  address it came from (an entity that restarts learns it again from its
  next one). It is forgotten when a send to it fails with
  ECONNREFUSED/ENOENT (its socket closed), when the table (16) is full and
  it is the one least recently received from, or after an optional idle timeout (off by
  default: local controllers need not send anything
  while idle). Forgetting is deferred to the next reactor point outside
  the entity's own processing, and drops the unsolicited-notification
  registration made from that controller and any acquisition it holds
  (its MAC never comes back to release it).
- **A controller that stops reading** is not expected on a dedicated
  device. What it has not read stays charged to the entity's socket (send
  buffer raised to 1 MiB); after 64 consecutive sends to it fail for want
  of buffer it is forgotten. (A full buffer fails every controller's
  sends, so others may be forgotten too; each rejoins with its next
  datagram.)
- **The path.** `<path>.lock` is flocked for the port's lifetime (left in
  place on exit), so one entity serves a path. A socket file that a
  probe connect finds refused is stale and replaced; a live one is
  EADDRINUSE, and anything else (another error, a non-socket) is left
  alone. The socket is bound and given its mode inside a private (0700)
  directory beside the path and renamed into place, so the mode never
  reaches a symlink's target. The directory must not be writable by
  others.
- **Identity.** Each controller gets a synthetic source MAC:
  `0A:E9:1B:01:01:01` (the protocol's well-known controller MAC) for the
  first, then `0A:E9:1B:01:xx:xx` in turn. The entity handles its frames
  exactly as frames from the network, so AECP responses and unsolicited
  notifications (registered from that MAC) reach only that controller.
  Two controllers must still use distinct controller entity IDs, as on
  the network: a registration is keyed by entity ID (a repeated
  REGISTER_UNSOLICITED_NOTIFICATION moves it to the new MAC). Controllers
  see the entity as `0A:E9:1B:FF:FF:FF`.
- **Fan-out.** `AtdeccNetHandler::send()` routes: a unicast to a local
  controller's MAC (the 0A:E9:1B:01 prefix) goes to that controller only,
  or nowhere if it has been forgotten, and never to the network; every multicast
  (ADP, ACMP, the IDENTIFY notification) goes to the network and to every
  controller. The one exception: a local ENTITY_DISCOVER is answered to
  that controller alone, so local discovery adds no network traffic.
- **Not a proxy.** This is a port into the entity. Frames from local
  controllers are never forwarded onto the AVB network, and network
  traffic not sent by the entity itself never reaches them: a local
  controller sees and controls this entity only. (A proxy bridging the
  two would be a later extension.)
- **Threading.** The port is a reactor `Pollable`: control-plane thread
  only, non-blocking socket, at most 32 datagrams per readiness, and a
  controller whose queue is full loses frames instead of blocking the
  reactor. The ATDECC handler now joins the reactor even when its raw
  socket would not open (tick-only), so a local port still reaches the
  entity and its ADP/ACMP/AEM timers run.

### setup_nanoavb_callbacks()

`setup_nanoavb_callbacks(components, handlers)` connects the components'
send hooks to the net handlers: ADP and ACMP to multicast (ACMP in the 56-byte
L2 form), AECP AEM responses unicast to the controller, MVRP and MSRP to their
multicast addresses. It also wires the gPTP Announce callbacks to
`report_grandmaster()`, so ADP's `gptp_grandmaster_id` and an unsolicited
GET_AVB_INFO follow every grandmaster change or loss, and a path-trace change
sends an unsolicited GET_AS_PATH.

It uses field setters (`set_send_packet()`, `set_send_response()`) where a
whole-struct `set_callbacks()` would wipe hooks the entity installed before
start.

### AvbEntityHost and the kit

`avb_entity::AvbEntityHost` (`statusbar/avb_entity/avb_entity_host.hpp`) is
where the state machines meet the components. It owns:

- `NanoAvbComponents` and, while running, `NanoAvbNetHandlers`;
- four state machines: supervisor, gPTP, MVRP and MSRP talker;
- two log channels, `ctl` (reactor thread) and `media` (media thread).

`start_control_plane(reactor, interface_name, now)` makes the net handlers,
calls `setup_nanoavb_callbacks()`, wires every state machine callback
(`wire_supervisor_callbacks()`, `wire_grandmaster_callbacks()`,
`wire_gptp_callbacks()`, `wire_mvrp_callbacks()`, `wire_srp_callbacks()`)
and joins the reactor. `stop_control_plane(now)` withdraws the MSRP
reservations and the MVRP VID with their Leaves sent at once, sends
ENTITY_DEPARTING, and releases the net handlers.

What the host takes from the entity (or the kit that owns it):

| Input | Meaning |
|-------|---------|
| `on_link_up(now)`, `on_link_down(now)` | Link state, from the runner's `net::LinkMonitor` and one synthetic Link Up at start. |
| `on_gptp_announce(now, has_grandmaster)` | A grandmaster is in force. Raises `LockedStable` on the gPTP machine when not locked yet. |
| `on_timeout(now)` | The gPTP-lock watchdog fired. Acts only in `Init`. |
| `hold_adp(on)`, `release_adp(now)` | Hold the first ENTITY_AVAILABLE after a Link Up until MAAP has defended the talker addresses. |
| `set_advertise_streams(fn)`, `set_withdraw_streams(fn)` | Declare and withdraw the entity's own talker reservations. |
| `set_on_listener_ready(fn)` | Each MSRP Listener Ready register or leave on one of our talker streams. The kit feeds its transmit gate from it. |
| `follow_ptp4l_grandmaster(config)`, `mirror_avb_info_from(...)` | Where the reported grandmaster and AVB interface state come from. |

What it gives back: `is_ready()` (supervisor in `Ready`), `state_string()`,
`gptp_locked()`, `components()`, `net_handlers()`, `avb_info()`, `as_path()`.
Entity code never touches the state machines directly.

`AvbEntityKit` (`avb_entity_kit.hpp`) owns a host, MAAP, the transmit gate and
the stream sets, and picks the profile. The runner
(`avb_entity_runner.hpp`) drives the loop: it polls the reactor, raises the
synthetic Link Up, watches the grandmaster, and calls `on_timeout()` when the
supervisor has sat in `Init` for 10 s (`GPTP_LOCK_TIMEOUT`).

## IEEE 1722.1 or Milan ACMP

ACMP has two implementations, chosen once for the life of the entity:

- **IEEE 1722.1-2021 clause 8**: `acmp_talker` and `acmp_listener`. Always
  constructed. Talker-side connections, CONNECT_TX and fast connect.
- **Milan v1.3 section 5.5**: `milan_acmp_talker` and `milan_acmp_listener`.
  Made by `NanoAvbComponents::use_milan_acmp()`. A controller binds a sink;
  the listener probes the talker and reserves the stream itself. There are no
  talker-side connections.

`use_milan_acmp()` must run before the stream outputs are configured and
before the net handlers are made. It:

1. makes the Milan pair, sized like the IEEE 1722.1 pair;
2. points the Milan listener's settled-sink VLANs at
   `MvrpHandler::set_sink_vlans()` (Milan v1.3 4.4.1);
3. switches the ADP advertiser to Milan's rules with
   `NanoAvbAdpAdvertiser::use_milan_advertise()` (valid_time 10, Milan's
   advertise state machine).

Calling it twice does nothing. `acmp_is_milan()` says which pair runs.

When `NanoAvbNetHandlers` makes the `AtdeccNetHandler`, it calls
`set_milan_acmp()` with the two pointers. Null pointers leave ACMP with the
IEEE 1722.1 pair. Non-null ones send every ACMP PDU to the Milan pair, let the
Milan listener hear ADP and tick, and give the AEM handler the sinks it needs
to answer BIND_STREAM, UNBIND_STREAM and GET_STREAM_INPUT_INFO_EX. Without the
Milan pair those three commands answer NOT_IMPLEMENTED.

Code that only wants ACMP's view of a stream asks
`configure_talker_stream()`, `talker_stream()` and `listener_sink()`, which
answer from whichever pair runs.

In the kit the choice is `AvbEntityKit::apply_acmp_profile(milan)`, called
from the constructor. `milan` comes from the configuration's
`atdecc_profile` (`"milan13"`), or, when that is empty, from the model being
a Milan model. Under Milan the kit also tells its transmit gate not to wait
for an ACMP connection, and `apply_srp_profile()` turns on Milan's SRP
behaviour (Domain adoption, instant leave, talker waits for a listener, the
Milan MRP timers).

The two ACMP implementations are described in
[ACMP_STATE_MACHINES.md](ACMP_STATE_MACHINES.md) and
[MILAN_ACMP.md](MILAN_ACMP.md).

## Entity profile: Milan or classic

The AEM handler's profile (`AemCommandHandler::Profile`, `classic` or `milan13`,
`set_profile`) is the one answer: the AEM and MVU commands answered, the GET_STREAM_INFO
layout, and with it which ACMP runs (`NanoAvbComponents::use_milan_acmp`). An entity built
with the kit is Milan when its configuration says so (`atdecc.profile`, else `entity.milan`,
`AvbEntityAudioIOConfig::milan`; ENTITY_CONSTRUCTION_KIT.md, "Profiles"); the kit then also
sets the MRP timers, the adopted Class A Domain, the instant leave and the talker that waits
for a listener (MILAN_TALKER.md). Interoperable Milan behaviour (TSpec, the AVTP `tu` bit,
ADP valid_time) is unconditional.

Under the Milan profile:

- ACQUIRE_ENTITY answers NOT_SUPPORTED (Milan v1.3 Section 5.4.2.1; Milan
  controllers use LOCK_ENTITY).
- MVU commands are answered (see `docs/MVU.md`).
- ACMP is Milan's: `NanoAvbMilanAcmpTalker` and `NanoAvbMilanAcmpListener`
  (see `docs/MILAN_ACMP.md`); the components' `talker_stream()` and `listener_sink()`
  read the one that runs.

## AEM command handling

- **Response size.** `MAX_AEM_RESPONSE_SIZE` is what one Ethernet frame
  carries after the AEM header (1500 - 24 octets): Milan v1.3 Section 5.4.1
  lets a response exceed control_data_length 524, and GET_AUDIO_MAP with 176
  mappings is 1420 octets.
- **Other AECP types.** Any AECP command type other than AEM (ADDRESS_ACCESS,
  AVC, VENDOR_UNIQUE, HDCP_APM, EXTENDED) addressed to the entity is answered
  NOT_IMPLEMENTED, the command echoed as the response type, rather than
  dropped, so the controller does not time out (IEEE 1722.1-2021 Clause
  9.2.1.1.6). `dispatch_aecp` routes MVU commands to the MVU handler first,
  so this covers other vendor unique protocols.
- **Counters notifications.** Milan v1.2 Table 5.22 allows no more than one
  GET_COUNTERS notification per descriptor per second. `tick()` sends them,
  each stamped with the time it is made: the next tick for a descriptor quiet
  for a second, else the tick a second after its last one.
- **Stream state table.** STREAM_INPUT and STREAM_OUTPUT descriptors with
  runtime state (a SET_STREAM_FORMAT or a latched START/STOP_STREAMING) share
  one table of 2 x 32 entries, the 32 streams the ACMP talker and listener
  contexts each hold (`atdecc::TalkerContext` / `ListenerContext`
  `MAX_STREAMS`).
- **Managed object names** (IEEE 1722.1-2021 Clauses 7.4.17-18). Opt-in like
  the entity name: after `manage_object_names()` the storage handler serves
  GET_NAME and applies SET_NAME (name_index 0) for the renameable
  descriptors: CONTROL (the IDENTIFY control among them), SIGNAL_SELECTOR,
  MATRIX, CONTROL_BLOCK and every object_name Milan v1.2 Section 5.3.13 has
  the entity keep (CONFIGURATION, AUDIO_UNIT, STREAM_INPUT, STREAM_OUTPUT,
  AVB_INTERFACE, CLOCK_SOURCE, AUDIO_CLUSTER, CLOCK_DOMAIN, and v1.3's
  TIMING, PTP_INSTANCE and PTP_PORT), plus the ENTITY's group_name
  (name_index 1), with READ_DESCRIPTOR reflecting the override. Overrides
  live in RAM and reset to the authored name on restart; an entity that keeps
  them reads them with `for_each_object_name_override` /
  `group_name_override` and restores them through `on_set_name`. SET_NAME
  with an empty name clears back to the authored name.
- **Runtime settings.** The storage handler visits each setting controllers
  changed from the blob's authored values, so an entity that keeps them
  across restarts (Milan v1.2 Section 5.3) can save them and restore them
  through `on_set_descriptor_value` and `on_set_name`, which validate them as
  a controller's command would be. `set_runtime_stream_format` changes a
  stream's format without the stream-format callback (the application
  re-timing streams on SET_SAMPLING_RATE notifies controllers itself, Milan
  v1.2 Section 5.4.5.2).
- **Persistent settings.** `is_persistent_setting_command` lists the commands
  whose effect Milan v1.2 has the entity keep in non-volatile memory and that
  nanoavb implements: SET_NAME, SET_STREAM_FORMAT, SET_SAMPLING_RATE,
  SET_CLOCK_SOURCE, the presentation time offset (SET_STREAM_INFO,
  SET_MAX_TRANSIT_TIME) and ADD/REMOVE_AUDIO_MAPPINGS. After such a command
  succeeds, its response and notification have gone, `on_settings_changed`
  is told and the entity re-reads and saves its settings.
- **Presentation time offset.** SET_STREAM_INFO follows Milan v1.2 Section
  5.4.2.9: NOT_SUPPORTED on a STREAM_INPUT, and on a STREAM_OUTPUT only
  MSRP_ACC_LAT_VALID (BAD_ARGUMENTS past 0x7FFFFFFF ns; any other
  sub-command refuses the whole command NOT_SUPPORTED). SET/GET_MAX_TRANSIT_TIME
  (IEEE 1722.1-2021 Clauses 7.4.77-78, Milan v1.3 Sections 5.4.2.30-31) set
  the same offset. A change through either is notified as that command's
  response, to every registered controller but the requester in Milan
  (v1.2 Section 5.4.5.2, v1.3 Section 5.4.5.3; Table 5.22 lists no
  GET_STREAM_INFO for an output's offset). In the IEEE 1722.1-2021
  GET_STREAM_INFO layout (the milan13 profile's `stream_info_length()`) SET_STREAM_INFO's
  MSRP_ACC_LAT_VALID is BAD_ARGUMENTS (Milan v1.3 Section 5.4.2.9) and only
  SET_MAX_TRANSIT_TIME sets the offset.
- **Notifications.** Each registration has its own MVU sequence id, a space
  apart from the AEM one (Milan v1.2 Section 5.3.4.2, as v1.3 Section 5.4.5.1
  and controllers have it), incremented whether or not the send succeeds.
  `notify_controller_command` restarts a controller's monitor timer for MVU
  commands, which the AEM handler does not see (Milan v1.2 Section 5.4.5.3).
  `forget_controller_at` drops a controller whose MAC will not come back (a
  local controller whose socket closed): otherwise a dead acquirer would
  hold the entity until it restarts.

### Dynamic audio mappings

A STREAM_PORT_INPUT with no static AUDIO_MAP keeps dynamic mappings (Milan
v1.2 Sections 5.3.10, 5.4.2.26-28; the store is `nanoavb_dynamic_audio_maps.hpp`).
Each channel of each of its clusters maps from at most one channel of a
STREAM_INPUT; a stream channel may feed several.

- ADD_AUDIO_MAPPINGS accepts a command whose every mapping names an existing
  cluster channel of the port and an existing channel of the stream's current
  format at the audio unit's rate (unless the port converts rates), no two
  naming one cluster channel from different stream channels, and none mapping
  an already mapped cluster channel from another stream channel (Milan allows
  refusing it: the controller removes the old one first). Anything else is
  BAD_ARGUMENTS with nothing added.
- REMOVE_AUDIO_MAPPINGS removes what it lists; a mapping listed twice is
  ignored, and one the port does not hold, or naming no cluster channel or
  stream of the model, is BAD_ARGUMENTS with nothing removed (IEEE
  1722.1-2021 Clause 7.4.46.1). The entity's own changes
  (`apply_local_audio_mappings()`) ignore a mapping not held.
- Each change goes through `on_audio_mappings_changed` before it is kept (all
  or nothing; the data plane may refuse with BAD_ARGUMENTS), is answered with
  the command echoed, notified to the other registered controllers, and
  reported to `on_settings_changed`. `set_audio_mappings` seeds default or
  saved mappings without notification or settings report;
  `apply_local_audio_mappings` is the entity's own REMOVE-then-ADD (the lock is
  its caller's to honour), notified in AECPDUs of at most 63 mappings.
- GET_AUDIO_MAP partitions the port's cluster channels, in cluster order,
  into maps of `MAX_AUDIO_MAP_MAPPINGS` (fixed for the model) and answers
  map_index P with the mappings of partition P. A port with static maps
  answers NOT_SUPPORTED (its AUDIO_MAP descriptors say them). A dynamic
  STREAM_PORT_OUTPUT answers GET_AUDIO_MAP with the entity's own mappings
  (`set_output_mappings`, a store apart from the inputs', validated as an ADD
  but for the unit's rate, which the entity keeps; a change notified as
  REMOVE then ADD) and ADD/REMOVE NOT_SUPPORTED: controller mappings on it are
  not implemented, which Milan v1.2 Sections 5.4.2.27-28 require of a port
  without AUDIO_MAP; a Milan model gives its output ports static AUDIO_MAPs.

### SrpPort

`SrpPort` (`nanoavb_srp_port.hpp`) is MSRP and MVRP on one interface without
an ATDECC entity: the two handlers, their net handlers (`nanoavb_srp_net.hpp`,
the same ones `NanoAvbNetHandlers` adds) and one SR class's Domain
(`SrpPortConfig::domain`: Class A by default, `CLASS_B_DOMAIN` for Class B; the
handler's `set_single_sr_class`, so that class alone is declared). It serves an
end station that only declares Talker Advertise and Listener attributes (IEEE
802.1Q-2022 Clause 35.2.4) and adopts the bridge's Domain as below:

1. `add_to_reactor()` opens the sockets (or `set_senders()` and the
   `receive_*()` / `tick()` calls stand in for them);
2. `declare_domain()` declares the configured Domain and joins its VID,
   at start and on each link up;
3. `declare_talker()` advertises a stream on the Domain's VID and priority;
   `attach_listener()` declares a Listener for a StreamID, found from a
   stream's destination with `find_registered_talker_advertise(destination,
   vid)` (Clause 35.2.2.8.3: one stream per destination);
4. `SrpPortObserver` reports peers' registrations as they happen: the Domain
   (SRP is in force while the peer's is registered), Talker Advertise, Talker
   Failed and their leaving, the Listener declaration for each of our talker
   streams, and an attached listener following its talker. A Domain of the
   port's SR class adopted from the bridge (`MsrpHandler::set_adopt_domain`,
   Milan v1.3 Section 4.2.7.2.1: priority and VID) moves the MVRP join and
   re-advertises the talkers, each new Talker Advertise two LeaveAll periods
   after the old one leaves (IEEE 802.1Q-2022 Clause 35.2.2.8). The Domain and a talker's leaving are reported
   once the received PDU is done, with their final state: a peer's Domain
   counts only at the SRclassPriority in use (Clause 35.2.1.4), and a talker
   whose Advertise turns into a Talker Failed has not left.
5. `restart_port()`, after a link down and up, as the AVB entity's Link Up:
   every peer registration is flushed and reported gone, and ours go out
   again at once with a LeaveAll that asks the peer to re-declare its own
   (`MsrpHandler::restart_port()`, `MvrpHandler::restart_port()`; IEEE
   802.1Q-2022 Clauses 10.7.5.2, 10.7.5.3).
6. `withdraw_all()` withdraws every talker, listener, the Domain and its VID
   and sends the Leaves at once (`MsrpHandler::withdraw_all()`,
   `MvrpHandler::withdraw_all()`), before the port closes: its peer drops the
   registrations at its leave timer instead of its next LeaveAll.

The participant is `DiscoveryMsrpLimits`: matching by destination needs every
Talker attribute the bridge propagates (it does not prune, Clause 35.2.1.4 b),
so it holds 256 of each, with records kept for the port's own 16 talker
streams and the talkers of its 16 listener streams
(`SrpPortConfig::talker_streams`, `listener_streams`). A withdrawn stream's
entry in the handler's tables is reused by the next new StreamID.

The listener behaves as the Milan listener below (nothing declared until the
talker's attribute is registered).

## MSRP: domain, listener and table sizing

- **Domain declaration.** Without an explicit MSRP Domain declaration a
  bridge treats the port as an SRP domain boundary for every SR class it
  supports (IEEE 802.1Q Clauses 35.2.1.4, 35.2.2.9) and converts inbound
  Talker Advertise declarations into Talker Failed with failure_code 8
  ("Egress port is not AVB-capable"), so a remote talker's stream can never
  reserve a path to the entity. `declare_domain()` declares Class B
  (SRclassID 5, priority 2) and Class A (SRclassID 6, the Domain's priority)
  on the VID in use, the default Domain vector a bridge declares, from the
  talker advertise hook and at a restart, whether or not gPTP is up. A port
  that runs one SR class (`set_single_sr_class(true)`, as `SrpPort` does)
  declares the configured Domain's class alone (Clause 35.2.1.4).
- **Domain adoption.** With `set_adopt_domain(true)` (`atdecc.profile =
  "milan13"`) a peer's Class A Domain (the port's own class under
  `set_single_sr_class`) with other parameters is adopted, its
  SRclassPriority and SRclassVID both (Milan v1.3 Section 4.2.7.2.1), and
  `on_domain_adopted` moves the MVRP join, the ACMP stream_vlan_id and the
  stream frames. A talker's priority is its SR class's (IEEE 802.1Q-2022
  Clause 35.2.2.8.5): `talker_advertise()` declares the priority its caller
  gives, and the kit and `SrpPort` give the Domain's, re-advertising at an
  adoption two LeaveAll periods after the Talker Advertise at the old
  priority or VID leaves (Clause 35.2.2.8). The VID is the same at every position
  of a Domain vector (a bridge's default `{5,2,VID},{6,3,VID}`); the
  participant hands over the per-position value.
- **Waiting listener.** Under every profile
  (`set_listener_waits_for_talker`, on by default; Milan v1.2 Section
  5.3.8.5) an attached listener declares Listener Ready while the talker's
  Advertise is registered, Asking Failed while its Talker Failed is, and
  nothing otherwise (rather than Asking Failed); never Ready Failed. Only a
  peer's live registration counts (`peer_talker_advertise`: never one the
  peer has left, whose record lingers until reclaimed, nor our own
  declaration). The remote-talker hook is the Milan listener's
  EVT_TK_REGISTERED / UNREGISTERED source.
- **Talker permission.** `on_talker_listener` reports "may transmit" per
  Milan v1.2 Section 5.3.7.3: a talker streams while it registers a Listener
  Ready or Listener Ready Failed, not Asking Failed.
- **Full tables.** A declaration refused with `attribute_table_full` is the
  caller's to see, and the reservation entry is put back as it was (a new one
  removed, an existing one restored), so the table never claims a
  declaration that was never sent.
- **Table sizing.** `entity_msrp_config` gives the participant the full
  compile-time capacity (`srp::msrp::DefaultMsrpLimits`), since each table
  holds both what the entity declares and what its peers declare to it.
  Without pruning, a bridge propagates every Talker Advertise on the network,
  so the handler keeps records for the streams the entity is party to: a
  Talker Advertise for each talker stream (`keep_talker_records()`) and a
  Talker Advertise and Talker Failed for the talker of each input
  (`keep_input_records()`, and `follow_talker()` from an input's attach).
  No Listener records are kept (IEEE 802.1Q-2022 Clause 35.2.4.4 b). Other
  stations' advertises get what is left.

## gPTP Announce tracking

The Announce handler's grandmaster expires when Announce messages stop for
the announce receipt timeout (IEEE 802.1AS Clause 10.7.3.2:
announceReceiptTimeout, 3, times the sender's announce interval), which
reports `grandmaster_lost`; the next Announce reports a grandmaster again.
The timeout uses the slow end of Milan v1.2's tolerance: Table 4.1 allows an
Announce interval +50% (1 s nominal, 1.5 s max) and Table 4.2 an
announceReceiptTimeout up to 4.5 s, so a compliant but slow sender is not
declared lost. The log interval is clamped to [-3, 4] (125 ms to 16 s). The
grandmaster state feeds the talker's AVTP `tu` bit (Milan v1.2 Section
4.3.5.2, Annex B.1.1). The socket receives the host's own transmissions, so a
local ptp4l that is grandmaster keeps `has_grandmaster()` true with its own
Announces. Told the host's clock identity (`set_own_clock_identity`), the
handler keeps the better of the host's grandmaster and another in force (IEEE
802.1AS-2020 Clauses 10.3.5, 10.3.11.2.1 (a)): an own Announce under a better
grandmaster, and another's naming one worse than the host's own, change
nothing, so the two do not flip. Between two other grandmasters the latest
Announce stands, as without the identity. Under
`use_followed_grandmaster()` the host's gPTP stack names the grandmaster
(`follow_grandmaster`, `AvbEntityHost::tell_gptp`), and a path it tells
(`FollowedGrandmaster::path_trace`) stands over the Announces'.
`path_trace()` is the last Announce's path trace TLV (IEEE
802.1AS-2020 Clause 10.6.3.3), served by GET_AS_PATH (IEEE 1722.1-2021 Clause
7.4.41, Milan v1.2 Section 5.4.2.24) and notified when it changes (Table
5.22).

## The state machines

All ten are tables built at compile time with core's `statusbar/sm` module
([SM_MODULE.md](../../core/docs/SM_MODULE.md)). Each has a `Def` (the
`State` and `Event` enums), a `Context` (a `Callbacks` struct of
`inplace_function<void(Context&, TimePoint)>` plus a few flags), a
`table`, and `Machine = StateMachine<Def, table>`. Entry and exit hooks
(`t.on_entry()`, `t.on_exit()`) run an action on every arrival in or
departure from a state. An event with no row in the table is ignored.
`handle_event()` runs the `UCT` chain before and after the event, so the
first event a fresh machine sees first takes it from `Start` through its
`init` action. `reset()` puts a machine back in `Start` without running any
hook.

| Machine | Header | Generated page | Driven by `AvbEntityHost` |
|---------|--------|----------------|---------------------------|
| `supervisor_sm` | `nanoavb_supervisor_sm.hpp` | [supervisor_sm.md](sm/nanoavb/supervisor_sm.md) | yes |
| `gptp_sm` | `nanoavb_gptp_sm.hpp` | [gptp_sm.md](sm/nanoavb/gptp_sm.md) | yes |
| `mvrp_sm` | `nanoavb_mvrp_sm.hpp` | [mvrp_sm.md](sm/nanoavb/mvrp_sm.md) | yes |
| `msrp_talker_sm` | `nanoavb_msrp_talker_sm.hpp` | [msrp_talker_sm.md](sm/nanoavb/msrp_talker_sm.md) | yes |
| `adp_adv_sm` | `nanoavb_adp_adv_sm.hpp` | [adp_adv_sm.md](sm/nanoavb/adp_adv_sm.md) | no |
| `acmp_talker_sm` | `nanoavb_acmp_talker_sm.hpp` | [acmp_talker_sm.md](sm/nanoavb/acmp_talker_sm.md) | no |
| `acmp_listener_sm` | `nanoavb_acmp_listener_sm.hpp` | [acmp_listener_sm.md](sm/nanoavb/acmp_listener_sm.md) | no |

The last three are small connection and advertise trackers kept for the
generator and the unit tests. In a running entity, ADP is driven by
`NanoAvbAdpAdvertiser` directly and ACMP by the ACMP classes and their own
state machines; nothing raises events on these three.

There is no MSRP listener machine and no talker or listener engine machine.
Each entity runs several streams, and the per-stream work (listener
declarations, the transmit gate, receive sync, underruns) belongs to the kit's
`TalkerStreams` and `ListenerStreams`, `MsrpHandler` and the ACMP classes.

### What each machine does in the host

**gptp_sm** (`Start`, `Unlocked`, `Acquiring`, `Locked`). The supervisor's
`start_protocols` raises `AsCapableUp` (to `Acquiring`).
`on_gptp_announce()` raises `LockedStable` (to `Locked`), whose action
`report_locked` raises `GptpLocked` on the supervisor.
`on_gptp_announce(time, false)`, called when the grandmaster is lost, raises
`LockLost` (to `Acquiring`), whose action `report_unlocked` raises `GptpLost`.
`AsCapableDown` also runs `report_unlocked`, but nothing raises it in the
host. The servo itself lives outside NanoAVB, so `start_servo` is a no-op in
the host.

**mvrp_sm** (`NotJoined`, `Joining`, `Joined`, `Leaving`, `Error`). The
supervisor's `enter_ready` raises `Acquire`. The VLAN registration itself is
`MvrpHandler`'s work, and nothing raises `JoinOk` in the host, so the machine
stays in `Joining`. It is a lifecycle marker; do not read it as the MVRP
state. That comes from `MvrpHandler`: `declares_vlan(vid)` says this end
declares the VLAN, and `peer_declares_vlan(vid)` that the peer declares it to
this port (its Registrar is IN). The host passes them on as `mvrp_declares()`
and `mvrp_peer_declares()`, and the entities' status lines print
`mvrp[vlan=<vid> declared=yes|no registered=yes|no]`.

**msrp_talker_sm** (`Idle`, `Advertising`, `Ready`, `Failed`,
`Withdrawing`). The one SRP machine with real work behind it. `enter_ready`
raises `StartAdvertise`. The `Advertising` entry hook
`msrp_talker_advertise` declares the SR class Domain
(`MsrpHandler::declare_domain()`) and then calls the hook the entity
set with `set_advertise_streams()`. `MsrpHandler`'s `on_talker_listener` callback raises
`Ready` or `Lost` for each listener register or leave, and the entity's
`set_on_listener_ready()` hook opens or closes that stream's transmit gate.
The `Withdrawing` entry hook calls the `set_withdraw_streams()` hook.

## The supervisor

![supervisor_sm](sm/nanoavb/supervisor_sm.svg)

| State | Meaning |
|-------|---------|
| `Start` | Before the first event. |
| `Down` | Link down. SRP and streaming stopped. |
| `Init` | Link up. ADP, AECP and ACMP run; waiting for gPTP lock, through any lock timeout. |
| `Ready` | gPTP locked. SRP declarations and streaming allowed. |
| `Degraded` | The grandmaster was lost after `Ready`. Streams and SRP stay up (Milan v1.3 Annex B.1); waiting for a grandmaster. |

| Event | Raised by (in `AvbEntityHost`) |
|-------|--------------------------------|
| `UCT` | The state machine core, on the first event. |
| `LinkUp` | `on_link_up()` |
| `LinkDown` | `on_link_down()` |
| `GptpLocked` | `gptp_sm`'s `report_locked` |
| `GptpLost` | `gptp_sm`'s `report_unlocked` |
| `Timeout` | `on_timeout()`, only while in `Init` |

Transitions:

```
Start --UCT/init_iface--> Down
Down  --LinkUp/start_protocols--> Init
Init  --GptpLocked/enter_ready--> Ready
Init  --Timeout/timeout_gptp--> Init
Ready --GptpLost/report_degraded--> Degraded
Degraded --GptpLocked/report_relocked--> Ready
Init, Ready, Degraded --LinkDown--> Down

entry Down:  stop_all       (every arrival)
```

`enter_ready` runs only on the way from `Init`; the return from `Degraded`
brings nothing up again, since nothing went down.

A `LinkDown` while already `Down` has no row and is ignored, so `stop_all`
does not run again on a repeat.

What each action does in `AvbEntityHost::wire_supervisor_callbacks()`:

| Action | What the host does |
|--------|--------------------|
| `init_iface` | Resets the gPTP and MVRP machines. |
| `start_protocols` | `AsCapableUp` to gPTP; `restart_srp()` (MSRP and MVRP forget the old registrations, the configured Class A Domain comes back and is declared at once, Milan v1.3 4.2.7.2.1); ADP started, held if `hold_adp(true)` was set. |
| `enter_ready` | `Acquire` to MVRP, `StartAdvertise` to the MSRP talker machine. |
| `report_degraded` | Logs "supervisor: grandmaster lost; streams and SRP held over (Degraded)". Nothing stops. |
| `report_relocked` | Logs "supervisor: grandmaster back; Ready". |
| `stop_all` | `leave_adp()` (pause ADP if the link went down, keeping `available_index`; send ENTITY_DEPARTING if the link is still up), then the gPTP, MVRP and MSRP talker machines reset. |
| `timeout_gptp` | Logs "supervisor: gPTP lock timeout". Nothing stops: ADP keeps advertising and a later lock still brings the entity to `Ready` (Milan v1.3 Section 5.6.3, IEEE 1722.1-2021 Clause 6.2.2.16). |

How a lost grandmaster reaches `Degraded`: `GptpAnnounceHandler` notices it
(the Announces' silence for the receipt timeout, or, when it follows the
host's gPTP instance, that instance following none). The runner polls
`has_grandmaster()` on the reactor thread and calls `on_gptp_announce()` on
both edges; the falling edge raises `LockLost`, and the gPTP machine raises
`GptpLost`. The loss is also reported to the network: `report_grandmaster()`
clears ADP's `gptp_grandmaster_id` and sends an unsolicited GET_AVB_INFO, and
the talker sets the AVTP `tu` bit. When a grandmaster is in force again, the
rising edge raises `LockedStable` and the supervisor returns to `Ready`.
`AvbEntityHost::streams_up()` is true in both `Ready` and `Degraded`.

## Start-up and Link Down, step by step

What a kit entity does from start to streaming:

1. The kit's constructor picks the profile (`apply_acmp_profile()`,
   `apply_srp_profile()`), so `use_milan_acmp()` has run, if it will, before
   anything else.
2. `start_control_plane()` makes the net handlers, wires the callbacks, and
   joins the reactor.
3. The runner raises a synthetic Link Up before the reactor runs.
   `handle_event()` runs `UCT` first (`Start` to `Down`, `init_iface`, then
   the `Down` entry hook `stop_all`, which finds nothing running), then `LinkUp` (`Down` to `Init`,
   `start_protocols`). ADP starts; SRP declares the Domain.
4. ADP, AECP and ACMP answer controllers from here on, whatever the
   supervisor state.
5. The first Announce names a grandmaster. The runner's
   `grandmaster_id_changed` callback calls `report_grandmaster()` and
   `on_gptp_announce()`. The gPTP machine goes to `Locked` and raises
   `GptpLocked`; the supervisor goes to `Ready`, and `enter_ready` starts the
   MSRP talker machine, which declares the Domain and calls the entity's
   advertise hook.
6. A listener registers for one of our streams. `MsrpHandler` reports it;
   the MSRP talker machine goes to `Ready`, and the entity's
   `set_on_listener_ready()` hook opens the transmit gate for that stream.
7. If no grandmaster appears within 10 s of entering `Init`, the runner calls
   `on_timeout()`: the supervisor logs it and stays in `Init`. ADP keeps
   advertising, and a later lock still brings it to `Ready`.

On a Link Down, from any state but `Start` and `Down`, `stop_all` pauses ADP
and resets the protocol machines. The next Link Up runs
`start_protocols` again, which restarts MSRP and MVRP on the port so the
reservations come back at once.

## Time

NanoAVB runs on the control-plane clock, `sm::Clock`
(`std::chrono::steady_clock`), and is told its time. The reactor reads the
clock once per cycle and hands it to every handler (`on_ready(now_ns)` /
`tick(now_ns)`). The handler wraps it into an `sm::TimePoint` at its entry
and passes it to the protocol handler and the state machines, and every hook a
machine fires from its actions carries that same time. Edges with no tick of
their own take `now` as a parameter: `stop_control_plane(now)`,
`on_link_up(now)`, and `NanoAvbComponentsBuilder::build(now)`. None of them
has a default: a caller that holds no time reads its clock at the call, and
a test names a fixed instant. A destructor is told no time, so an entity
destroyed while it runs is stopped at the latest time its control plane was
told (`AvbEntityHost::last_told()`: its start, then each tick).

Media-side stamps and deadlines live on `CLOCK_MONOTONIC_RAW` and are told
separately, typed; the two never mix. The policy, with its forms and
contracts, is core's [`TIME_POLICY.md`](../../core/docs/TIME_POLICY.md).

The gPTP-lock watchdog follows the same rule. The library has no timer of its
own; the loop that owns the clock decides a timeout has passed and tells the
supervisor:

```cpp
// In the loop that polls the reactor (avb_entity_runner.hpp):
auto const now = std::chrono::steady_clock::now();
if (current_state == "Init" && now - last_state_change_time > GPTP_LOCK_TIMEOUT) {
    entity.on_timeout(TimePoint{now.time_since_epoch()});
    last_state_change_time = now;
}
```

## Threading

All of NanoAVB runs on one thread: the one that polls the
`net::MessageReactor`. That covers every net handler's `on_ready()` and
`tick()`, every protocol handler, every state machine transition and every
callback a transition fires. Callbacks run synchronously inside
`handle_event()`. None of these types lock anything, so:

- call `handle_event()`, the host's `on_*()` methods and the components'
  methods from the reactor thread only;
- set callbacks before the control plane starts, or from the reactor thread;
- a net handler's `on_ready()` and `tick()` must not block or throw.

The entity's media path (`process_audio()`) runs on a separate `SCHED_FIFO`
media-timer thread. It never calls into NanoAVB. It talks to the control
plane through atomics and lock-free channels, and logs through the host's
`media` channel. The runner's grandmaster edge check runs on the reactor
thread for this reason: `on_gptp_announce()` must never be driven from the
media thread.

## Callbacks and errors

### Callback forms

| Form | Signature | Used for |
|------|-----------|----------|
| State machine action | `void(Context&, TimePoint)` | Transition actions and entry/exit hooks. The `TimePoint` is the time the machine was told. |
| Network send | `bool(...)` | Sending a PDU; returns whether the send worked. Example: `AdpAdvertiserCallbacks::send_adpdu`, `bool(AdpDu const&)`. |
| Notification | `void(..., TimePoint now)` | Observers such as the ACMP listener's `on_connect`, MSRP `on_talker_listener`, `AdpDiscoveryCallbacks::on_entity_departing`. `now` is the receive or tick that caused it. A few older observers (the IEEE 1722.1 talker's `on_connect`) carry no time. |

Callbacks are `statusbar::sg14::inplace_function`, so storing one never
allocates.

### Error codes

`NanoAvbError` (`nanoavb_base.hpp`), with `nanoavb_error_category()` and
`nanoavb_error_name()`:

| Error | Meaning |
|-------|---------|
| `InvalidDescriptorType` | Unknown descriptor type. |
| `InvalidDescriptorIndex` | Index out of range for the type. |
| `DescriptorNotFound` | The requested descriptor does not exist. |
| `DescriptorStorageFull` | No room for another descriptor. |
| `DescriptorTooLarge` | The descriptor does not fit an AEM response. |
| `InvalidConfiguration` | The configuration is not valid. |
| `EntityNotInitialized` | The entity has not been set up yet. |
| `CommandNotSupported` | The command is not implemented. |
| `InvalidStreamIndex` | Stream index out of range. |
| `StreamNotConnected` | The operation needs a connected stream. |
| `StreamAlreadyConnected` | The stream is already connected. |
| `SrpRegistrationFailed` | An SRP registration failed. |
| `InvalidVlanId` | VLAN ID 0 or 4095 (reserved). |
| `VlanTableFull` | Every VLAN slot holds an active registration. |

### ADP send failures

The ADP advertiser raises `available_index` only after a send that worked,
and counts the failures in a row:

```cpp
uint32_t failures = components.adp_advertiser.consecutive_send_failures();
```

A successful send sets the count back to zero.

## Regenerating the state machine pages

`statusbar-nanoavb-sm` (target `nanoavb_supervisor_sm_tool`) prints any of the
ten machines as Graphviz DOT or as a Markdown table, straight from the
compiled tables, so the pages under [`sm/nanoavb/`](sm/nanoavb/) cannot drift
from the code.

```bash
statusbar-nanoavb-sm --help                                   # options and machine names
statusbar-nanoavb-sm --format=markdown --machine=supervisor_sm
statusbar-nanoavb-sm --format=dot --machine=gptp_sm | dot -Tsvg -o gptp_sm.svg
statusbar-nanoavb-sm --output-dir=out --format=markdown       # one file per machine
```

`--machine` may be given more than once; the default is all of them. The
build's `docs-sm` target runs the tool and regenerates every `.md` and `.svg`
in `docs/sm/nanoavb/` (Graphviz needed). To add a machine to the tool, add a
`make_sm_info<...::Machine>()` entry to the array in
`nanoavb_supervisor_sm_tool.cpp`.

## Files

| File | Description |
|------|-------------|
| `statusbar/nanoavb/nanoavb_supervisor_sm.hpp` | Supervisor: the gPTP gate over SRP and streaming. |
| `statusbar/nanoavb/nanoavb_gptp_sm.hpp` | gPTP lock lifecycle. |
| `statusbar/nanoavb/nanoavb_mvrp_sm.hpp` | MVRP lifecycle marker. |
| `statusbar/nanoavb/nanoavb_msrp_talker_sm.hpp` | MSRP talker advertise/withdraw cycle. |
| `statusbar/nanoavb/nanoavb_adp_adv_sm.hpp` | ADP advertise tracker (not driven by the host). |
| `statusbar/nanoavb/nanoavb_acmp_talker_sm.hpp` | ACMP talker tracker (not driven by the host). |
| `statusbar/nanoavb/nanoavb_acmp_listener_sm.hpp` | ACMP listener tracker (not driven by the host). |
| `statusbar/nanoavb/nanoavb_components.hpp` | Components, net handlers, `setup_nanoavb_callbacks()`. |
| `statusbar/nanoavb/nanoavb_example.cpp` | `statusbar-nanoavb`: a standalone example with its own `SupervisedNanoAvb` wiring. |
| `statusbar/nanoavb/nanoavb_supervisor_sm_tool.cpp` | `statusbar-nanoavb-sm`: the page generator. |
| `statusbar/nanoavb/nanoavb_sm_test.cpp` | Unit tests of the state machine tables. |
| `statusbar/avb_entity/avb_entity_host.hpp` | `AvbEntityHost`: the production wiring of all of the above. |

## See also

- [ACMP_STATE_MACHINES.md](ACMP_STATE_MACHINES.md): IEEE 1722.1-2021 ACMP.
- [MILAN_ACMP.md](MILAN_ACMP.md): Milan v1.3 connection management.
- [MVU.md](MVU.md): Milan Vendor Unique commands.
- [AEM_ENTITY_MODEL.md](AEM_ENTITY_MODEL.md): descriptors, `.aem` blobs,
  symbols.
- [MRP_STATE_MACHINES.md](MRP_STATE_MACHINES.md): the MRP participants
  under `MvrpHandler` and `MsrpHandler<>`.
- [GPTP_STATE_MACHINES.md](GPTP_STATE_MACHINES.md): the gPTP follower in
  `statusbar/gptp/`.
- Core's [SM_MODULE.md](../../core/docs/SM_MODULE.md) and
  [TIME_POLICY.md](../../core/docs/TIME_POLICY.md).
