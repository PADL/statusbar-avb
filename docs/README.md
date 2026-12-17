<!-- SPDX-License-Identifier: MIT -->
# statusbar-avb documentation

Start with [TOOLS.md](TOOLS.md) to run something, or with
[ENTITY_CONSTRUCTION_KIT.md](ENTITY_CONSTRUCTION_KIT.md) to build an entity.
Release notes are in the statusbar umbrella repository, under
`docs/releases/` (`../docs/releases/` in an umbrella checkout).

## Using the package

| Guide | What it covers |
|---|---|
| [TOOLS.md](TOOLS.md) | Every installed program and its options, the systemd units, conffiles and packaged models, and choosing the entity a node runs |
| [../examples/README.md](../examples/README.md) | The JSON entity models, the Milan rules they keep, and how they compile to blobs |
| [OWLM.md](OWLM.md) | One-way latency measurement: `statusbar-owlm-tool` and the `statusbar-owlm-analyze` subcommands |
| [UDPTUN.md](UDPTUN.md) | The gPTP-timestamped UDP framework behind the tunnel and owlm |
| [LINUXPTP.md](LINUXPTP.md) | The gPTP profile ptp4l runs on a node, and the `ptpclient` library that reads it |
| [RADXA_ZERO_3E.md](RADXA_ZERO_3E.md) | Running an entity on a Radxa ZERO 3E: the settings that differ from a Raspberry Pi 5, a PREEMPT_RT kernel built with Armbian, cooling, and what was measured |
| [AVB_PORT_TRAFFIC.md](AVB_PORT_TRAFFIC.md) | Why downloads and logins on a Raspberry Pi's AVB port can make streams late, how to tell, and how to send them over WiFi |
| [GPS_MEDIA_CLOCK.md](GPS_MEDIA_CLOCK.md) | A media clock locked to GPS frequency at several sites over a WAN |
| [YUBIKEY_AVB_KEY_SETUP.md](YUBIKEY_AVB_KEY_SETUP.md) | Setting up a YubiKey for the AVB crypto keys |
| [pcap-analysis/README.md](pcap-analysis/README.md) | Analyzers for AVTP stream captures |
| [../wireshark/README.md](../wireshark/README.md) | The Lua dissectors for IEEE 1722 and IEEE 1722.1 |

## Building entities

| Guide | What it covers |
|---|---|
| [ENTITY_CONSTRUCTION_KIT.md](ENTITY_CONSTRUCTION_KIT.md) | The entity kit: profiles, counters, the talker gate, clock sources and media clock recovery (CRF and AM824), the AM824 <-> AAF bridge, saved state |
| [MEMORY_BUDGET.md](MEMORY_BUDGET.md) | What an entity holds once it is made, part by part, its budget test, and where the room goes |
| [AEM_ENTITY_MODEL.md](AEM_ENTITY_MODEL.md) | The AEM entity model in C++ and where the descriptor blobs come from |
| [AVB_ENTITY_KIT.md](AVB_ENTITY_KIT.md) | The `avb_entity` kit at run time |
| [SHAPER.md](SHAPER.md) | Talker traffic shaping and the listener VLAN |
| [STREAM_PORTS.md](STREAM_PORTS.md) | The AVTP frame transport (rawnet, mmap, AF_XDP; launch time) |
| [NANOAVB_ARCHITECTURE.md](NANOAVB_ARCHITECTURE.md) | The nanoavb stack under every entity: its components, the supervisor, start-up and threading |
| [ATDECC_DESCRIPTOR_2013_COMPAT.md](ATDECC_DESCRIPTOR_2013_COMPAT.md) | IEEE 1722.1-2013 and -2021 descriptor lengths, and the zero-copy cast |
| [PTP_WAKE_TIMING.md](PTP_WAKE_TIMING.md) | Sleeping to a PTP deadline: the wake, the spin and the clocks involved |

## Protocols

| Guide | What it covers |
|---|---|
| [ACMP_STATE_MACHINES.md](ACMP_STATE_MACHINES.md) | IEEE 1722.1-2021 connection management: controller, talker and listener machines |
| [MILAN_ACMP.md](MILAN_ACMP.md) | Milan v1.3 connection management, the second implementation beside IEEE 1722.1 |
| [MILAN_TALKER.md](MILAN_TALKER.md) | The Milan talker: ACMP, declarations and the transmit gate |
| [MVU.md](MVU.md) | Milan Vendor Unique commands |
| [MRP_STATE_MACHINES.md](MRP_STATE_MACHINES.md) | MRP, MSRP and MVRP |
| [GPTP_STATE_MACHINES.md](GPTP_STATE_MACHINES.md) | The IEEE 802.1AS follower |
| [GPTP_LINUX_PHC.md](GPTP_LINUX_PHC.md) | The gPTP follower on Linux: raw sockets, the PHC and `statusbar-gptp-slave` |
| [IEEE_1722_CRYPTO_AMENDMENT.md](IEEE_1722_CRYPTO_AMENDMENT.md) | The security options: which are in the standards, and which are experimental and not approved |
| [sm/](sm/) | Generated pages and diagrams of every state machine (`docs-sm` target) |

## History

Finished surveys, reports and lab notes, kept for the record. They describe
the code as it was when they were written.

| File | What it was |
|---|---|
| [history/ENTITY_CONSTRUCTION_KIT_SURVEY_2026-07.md](history/ENTITY_CONSTRUCTION_KIT_SURVEY_2026-07.md) | The July 2026 survey that started the entity kit |
| [history/IEEE17221_GAP_ANALYSIS.md](history/IEEE17221_GAP_ANALYSIS.md) | The IEEE 1722.1 gap analysis of March 2026 |
| [history/LINUXPTP_LAB_NOTE_2026-06.md](history/LINUXPTP_LAB_NOTE_2026-06.md) | A June 2026 lab note on grandmaster sync quality with a GPS grandmaster |
| [history/REPORT_2_3_0_PI5.md](history/REPORT_2_3_0_PI5.md) | The 2.3.0 entity data path and how it measured on a Raspberry Pi 5 |
