<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->
<!-- SPDX-License-Identifier: MIT -->

# statusbar 3.1.0

Released 2026-11-30. What the release contains, what changed on the wire and
in the defaults, how it was built and verified, and where the detail is.

3.1.0 is a minor release: it adds and changes behaviour, and every public
call of 3.0.0 is still there. Almost all of it is in avb, which takes the
Milan v1.3 work of the last week to a device that a Milan controller
accepts: Milan connection management beside the IEEE 1722.1 one, the
vendor-unique commands, dynamic audio mappings, the names, rates, formats
and settings a controller sets kept across a restart, the counters of
every descriptor Milan names, ADP as Milan has it, and a CRF media clock
input that follows its stream in rate and phase. The entity tools find
their PHC from the interface. core carries fixes and test seams. crypto,
audio and atdecc-control carry only the version bump.

Things that change what goes on the wire, or what a default does:

- **Milan connection management.** Under the `milan13` profile an entity
  runs Milan's ACMP state machines (binding, probing, the saved bound
  state), beside the IEEE 1722.1 ones that every other profile keeps.
- **A Milan talker declares a stream only while a listener wants it**
  (v1.3 4.3.3.1): a PROBE_TX_COMMAND in the last 15 s, or a Listener
  attribute registered for its StreamID. 3.0.0 declared every output.
- **A Milan entity's defaults.** `atdecc.version` and `stream.address_mode`
  default to the profile's: under Milan the IEEE 1722.1-2021 descriptor
  lengths and MAAP addresses, kept across restarts. Given outright, a
  value is used under either profile.
- **ADP.** A Milan entity advertises as v1.3 5.6 asks, and its first
  ENTITY_AVAILABLE after a Link Up waits for its talker addresses
  (TMR_DELAY runs while MAAP probes).
- **MRP.** A transmit opportunity that owes nothing sends no PDU, which
  cut one node's MRP traffic from 12 to about 3 PDUs a second. The MVRP
  decoder stops at the first invalid field, as MSRP's does.
- **STREAM descriptors** of the 2021 layout carry `redundant_offset` at
  the end of the formats (138 + 8 × N), as IEEE 1722.1-2021 Table 7-8
  has it; 3.0.0 served 0 with no redundant streams, which a controller
  that reads to that offset rejects.
- **Stream inputs** ignore an AVTPDU with `sv` clear (IEEE 1722-2025
  4.7.4.2, 10.4.2) and count nothing of it.
- **AVTP `tu` and `mr`.** A talker sets `tu` while no grandmaster is in
  force and for a quarter second after a change, and toggles `mr` when
  its media clock restarts, its clock source or rate changes, or the
  CRF stream it follows restarts.
- **`ptp.device`** defaults to `auto`: the PHC behind the entity's
  interface, opened again under its new number when a link bounce has
  renumbered it. 3.0.0 opened `/dev/ptp0`, which after a link bounce on
  some drivers does not exist, and fell back to the system clock.

## The tags

| Repository       | Tag(s)                        | Commit    | Previous |
|------------------|-------------------------------|-----------|----------|
| core             | `3.1.0`                       | `505505c` | `87c8e8a` (3.0.0) |
| crypto           | `3.1.0`                       | `f68fd8c` | `7149f1f` (3.0.0) |
| audio            | `3.1.0`                       | `91c4e87` | `20a66fe` (3.0.0) |
| avb              | `3.1.0`, `wireshark-v3.1.0`   | `9fb68b7` | `55eb799` (3.0.0) |
| atdecc-control   | `3.1.0`                       | `4ea95cb` | `9d614c6` (3.0.0) |
| umbrella         | `3.1.0`                       | `c4f4dc0` | `b727829` (3.0.0) |

The mains and the tags are on the staging remote and on all three public
mirrors (opensource, Codeberg, GitHub), verified ref-for-ref after the
push.

## What changed

Each item names commits on main. Every commit carries the tests that pin
it.

### core (3.0.0 to 3.1.0, 11 commits including the version bump)

- **The block-statement gate proves its check fires** (`fb56da7`, `c6d48c8`).
  It runs the plugin on a block over the limit before it looks at any
  file, and fails, strict or not, when that block is not reported (a
  plugin built for another LLVM lists its check and reports nothing). A
  gate that cannot run says `NOT CHECKED`.
- **Network test seams** (`616846e`, `d092554`, `c885098`, `a1a751b`).
  `AnyEthernetPort` opens an in-process test port; the test port's
  `close()` and `tx_commit()` need no gate mark; the mmap port accepts a
  launch time, ignores it and says so.
- **dpll**: the live pin test expects what the kernel answers for a
  pin's own frequency (`ad0f590`).
- **pcap**: the classic reader takes a nanosecond pcap (`ef1bb07`).
- **cmake**: a static C++ runtime under clang names its unwinder
  (`9ccabf7`).

### crypto, audio, atdecc-control (3.0.0 to 3.1.0)

The version bump.

### avb (3.0.0 to 3.1.0, 195 commits including the version bump)

**Milan connection management**

- The Milan connection machines beside the IEEE 1722.1 ones, chosen at
  start-up by the profile (`2ad912d`, `b7b3f6b`, `289ef07`); a sink
  bound to a talker already heard has it discovered (`3b51076`), and
  its Listener follows the Talker attribute it probed (`277a2b4`).
- BIND_STREAM, UNBIND_STREAM and GET_STREAM_INPUT_INFO_EX (`8ad7c76`,
  `6dd6277`), MVU_BINDING by profile (`36fbd82`), start and stop of a
  bound sink with the state saved (`1574a20`), and the MVU
  notifications (`5252bce`). `statusbar-atdecc-mvu` sends one Milan
  vendor-unique command (`7b4da4a`).
- A listener declares the VLANs of its settled sinks (`58b44ed`), and
  one already on a stream follows its last connection (`e9f7b58`).
- A settled Milan sink reads its talker's presentation offset with
  GET_MAX_TRANSIT_TIME, or GET_STREAM_INFO from a talker before v1.3
  (`709f9bc`, `09a8ddd`, `d1c53a0`, `56e1699`).

**AEM commands and what a controller sets**

- SET and GET_MAX_TRANSIT_TIME (`e3a393a`), SET and
  GET_MEDIA_CLOCK_REFERENCE_INFO (`df794e3`), SET and
  GET_SYSTEM_UNIQUE_ID (`acee3a2`), GET_AS_PATH and its notification
  (`729c9d4`, `dd985d9`).
- Dynamic audio mappings: GET_AUDIO_MAP, ADD and REMOVE_AUDIO_MAPPINGS
  on stream ports (`c79cecb` to `571f020`), a stream input port's
  mappings acted on by the listener's channel table and saved
  (`b16c022`, `064a09b`), and a format or rate that breaks a held
  mapping refused (`6488a2f`).
- Stream formats: "up to" format entries (`99e7f40`, `00621c4`,
  `faf4c9b`), the five Base channel counts on an AAF input (`85aff96`),
  and an input set to another channel count discards what is not its
  format (`b76294b`).
- Kept across a restart: the bound state, the entity name and the
  Milan 5.3.13 names (`efb5dc2`, `da1ed81`), the sampling rate
  (`867f3d0`), the max transit time (`ad3bb9a`), the clock source
  (`cabcb62`), the vendor-unique settings (`c25c28f`). Each entity's
  saved state has a directory named by its entity ID (`b9f5cd6`).
- Sixteen registered controllers with AEM and MVU ids per controller,
  monitored with CONTROLLER_AVAILABLE (`2b1efc2`, `cb17fe5`); a shared
  acquisition (`a0ab58b`); SET_NAME refuses a name that is not
  well-formed UTF-8 (`dbbca62`).

**Stream information and counters**

- GET_STREAM_INFO in 84 octets under Milan (`7b43b4d`), by Table 5.8
  for an input (`85e7a77`) and Table 5.9 for an output (`8344b20`); an
  output under IEEE 1722.1-2021 reports the latency it declares and
  withholds an address it does not have (`a7f1cbb`). Changes are
  notified for inputs and outputs under either profile (`9391d24`).
- GET_COUNTERS by observation interval under Milan for inputs and
  outputs (`02e4f5d` to `41b893a`, `c751832`), STREAM_INTERRUPTED
  (`9e660f9`), signal presence (`4384310`), and for the AVB interface
  (LINK_UP, LINK_DOWN, GPTP_GM_CHANGED) and the clock domain (LOCKED,
  UNLOCKED) (`1511fd1`).

**Media clock and streams**

- `tu` (`f3357e5` to `b58f624`) and `mr` (`fd5f3d4` to `36f81b4`) on the
  kit's AVTPDUs, tested on the wire (`6d3b289`, `5196c5c`).
- The media clock follows a CRF stream in rate and phase (`bc0275a`);
  a CRF recovery restarts on a toggled `mr` or a new source, and the
  stream outputs follow (`3d1cbc4` to `082211a`).
- A stream input that loses its stream is no longer locked and starts
  the next one afresh (`357a34b`, `19e39ba`); a refused AVTPDU keeps its
  place in the sequence (`2ff9c12`); `sv` clear is ignored (`e5c28cb`).
- A restarted talker's changed Talker Advertise waits out the old value
  (`3e302bc`, `d6e2194`, `9b1108f`, `4b2745c`).
- Streams sent and received beside the port, for an outside data plane
  (`1599a35`, `d9cac47`, `9f2e80b`, `b1e8e38`, `6922989`).

**PTP**

- `ptp.device` `auto` and `InterfacePtpClient` (`9ccd1f9`).
- The bridge reports how long its PHC reads take and why, and reads an
  interfered read again at once (`432d8f6`, `9313230`).
- `PulseLock` and `ExttsReader`, a PHC's lock to its 1 PPS (`6757432`);
  `PtpManagementClient`, ptp4l's grandmaster and ports as events
  (`1d6b347`).

**Models, tools and tests**

- The JSON models keep the Milan descriptor rules (`8c9de1e`,
  `fb72a99`); TIMING, PTP_INSTANCE and PTP_PORT can be authored
  (`3ad8a3a`); `redundant_offset` (`91207a5`).
- `statusbar-atdecc-ctl` waits for an entity it names, reads a Milan
  handshake with `--trace`, sets and gets names and max transit times,
  and reads and changes audio mappings (`566e39d`, `21d8ad6`, `d74ea84`,
  `4a937bd`); the
  controller keeps room in flight for a user's command (`87ffc1c`);
  `statusbar-aem-get-counters` names each descriptor type's counters
  (`57fd9bb`).
- Fuzzers for the AEM command handler and the audio mapping commands
  (`07fa810`, `44b081f`); each test of a Milan requirement names its
  clause (`9df22b1`).

## Public API changes

All additive. The ones a caller may notice:

- `PtpAppConfig` and `PtpSetupConfig` gain `interface_name`;
  `ptp.device` defaults to `auto` (`DEVICE_AUTO`); `InterfacePtpClient`,
  `system_locate()`, `system_open()`, `make_interface_client()`.
- `AvbEntityAudioIOConfig::atdecc_version` and `stream_address_mode`
  default to empty: read `effective_atdecc_version()` and
  `effective_stream_address_mode()`.
- `DescriptorStream::place_redundant_offset()`.
- `AvbInterfaceCounters`, `ClockDomainCounters`
  (`avb_entity_entity_counters.hpp`); `atdecc_counter_names.hpp`.

## Not changed, and known open

- A talker declares an accumulated latency of 0 in its Talker Advertise.
- No credit-based shaper: each stream's frames of a wake go out back to
  back, one frame per stream per observation interval.
- Saved values do not record the model they were saved under.
- A CRF media clock source does not toggle `mr` on the streams it
  clocks outside the cases listed above.
- `DescriptorStream` does not hold the redundant streams list.

## Packages beside the release

Not tagged 3.1.0, as they keep their own versions, but tested with it:

- **linuxptp4avb 0.4.2**: ptp4l grandmaster capable (no `clientOnly`),
  `priority1` 248 and `neighborPropDelayThresh` 900 ns.
- **rtkernel 6.12.90-nohzfull-rt+ 1.0-3**: a macb fix. The driver padded
  a frame under 60 octets by copying it, and the copy lost the transmit
  timestamp, so ptp4l faulted as grandmaster on a node where another
  packet socket held its Sync.

## Build, test and verify

- Every change landed through the CI branch flow: each run builds and
  tests all five packages on Linux x86-64 (with an AddressSanitizer
  stage) and arm64, unit and functional tests.
- Before push, each branch was formatted with the pinned clang-format,
  gated by the block-statement plugin, scrubbed, and built and tested on
  macOS arm64 (Homebrew LLVM 23.1.5); new functional tests ran 300 times
  in a row, and mutations of new code were checked against its tests.
- Five Raspberry Pi 5 nodes run the CI packages with linuxptp4avb 0.4.2
  and kernel 1.0-3. On each of four networks a 30-minute run was clean:
  two sites' switches with the node a slave (offsets within ±17 ns),
  a node as grandmaster for a directly cabled controller, and a site
  with Milan devices from another maker, whose listener of our CRF
  stream counted no unlock, interruption or sequence error in the run.
- The Milan v1.3 audit of 2026-11-24 and the device tests at a site with
  Milan gear drove most of the avb work.

## Where the detail is

- `avb/docs/ENTITY_CONSTRUCTION_KIT.md`: what the profile decides, the
  saved state, audio mappings, the counters.
- `avb/docs/TOOLS.md`: `statusbar-atdecc-ctl`, the controller TUI,
  `statusbar-aem-get-counters`, `ptp.device`.
- `avb/docs/MRP_STATE_MACHINES.md`: MSRP and MVRP.
- `RELEASE_3_0_0.md`, `RELEASE_2_9_0.md`, `RELEASE_2_8_0.md`, `RELEASE_2_7_0.md`,
  `RELEASE_2_5_0.md` and `RELEASE_2_4_0.md` (this folder): the previous releases.
