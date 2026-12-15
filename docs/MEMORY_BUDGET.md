# Memory budget of an entity

What an entity holds once it is made, part by part, so the memory a
device needs can be set from what it really holds. The tool
`statusbar-avb-memory-map` makes an entity from a model, counts every
byte the heap gives while it is made, and prints its memory map.

## How to read a map

Each row is a part: a member of the object above it, or a block the
object above it holds on the heap ("heap" in the kind column). A row
with parts below it shows its bytes with all of them; the bytes it
holds beside the parts it names are its "(other members and
padding)". A leaf's bytes are its own. The own bytes of every row add
up to the total.

Each part says what decides its size:

| Kind | What decides its size | How it is tuned |
|---|---|---|
| FIXED | nothing: the same for any model and build | by changing the code |
| MODEL | the entity model, read when the entity is made ("27 x 16 B: CONTROL descriptors") | by the model |
| BUILD | a build option or a constant of the code, named in the row | by that option or constant |
| PLATFORM | the platform's back end, such as a stream port's Ethernet buffers | by the platform's port |

The summary gives the bytes of each kind, the bytes measured, and
what was measured that no part names, as "unattributed". The tones
entity's map names every byte it holds. The audio entity's leaves 104
bytes unattributed: its strings on the heap.

## Making a map

```sh
statusbar-avb-memory-map <model.bin> [--entity=tones|audio-io] [--format=text|csv|md]
statusbar-avb-memory-map <model.bin> --entity=tones --check
statusbar-avb-memory-map <model.bin> --entity=tones --budget=<file>
statusbar-avb-memory-map <model.bin> --entity=tones --write-budget > <file>
```

The tool is built on every platform: it opens no network. It makes
the entity as the packaged audio-tones-aaf kind does (the Milan
profile, the model given as a view so the entity holds no copy of it).
The maps below come from
`avb/statusbar/avb_entity/testdata/entity_audio_tones_aaf.bin`. A build
with other options gives the map of that build: `STATUSBAR_MAX_AVB_INTERFACES`
and `STATUSBAR_MAX_ENTITY_STREAMS` are the two that change most.

```sh
cmake -B build-if1 -DSTATUSBAR_MAX_AVB_INTERFACES=1 ...
ninja -C build-if1 avb_entity_memory_map_tool
build-if1/avb/statusbar/avb_entity/statusbar-avb-memory-map \
    avb/statusbar/avb_entity/testdata/entity_audio_tones_aaf.bin --entity=tones --format=md
```

## The tests

- `statusbar/avb/memory_map_tones_counted` and
  `statusbar/avb/memory_map_audio-io_counted`: the map's total and the
  bytes the heap held agree within 1024 bytes. The count replaces the
  tool's `operator new` and `operator delete`, which a build turns off with
  `-DSTATUSBAR_ALLOCATION_COUNT=none`; an AddressSanitizer build does so by
  itself. The tool then still makes the entity, and these two tests are
  skipped.
- `statusbar/avb/memory_budget_<entity>-if<N>`: each part holds no more
  than its budget, in
  `testdata/memory_budget_<entity>-if<N>-<platform>.csv`. A budget is
  for one build, written in its first lines (entity, platform,
  interfaces, streams, pointer size, standard library); with another
  build the test is skipped. A part over its budget is named, and so
  is a part the budget does not know. PLATFORM parts are not budgeted.
  A test is made only where its file exists for the platform.
- `tones_entity.the_memory_map_names_every_byte_the_entity_takes_from_its_resource`:
  without the Milan profile the tones entity's map is what it takes
  from its resource, to the byte.

When a part grows on purpose, write the budget again from the build it
is for, and say in the commit which part grew and why:

```sh
statusbar-avb-memory-map avb/statusbar/avb_entity/testdata/entity_audio_tones_aaf.bin \
    --entity=tones --write-budget > avb/statusbar/avb_entity/testdata/memory_budget_tones-if2-Darwin.csv
```

A budget gives each part its bytes and 5 % more, rounded up to 64.

## Adding a part

A component that holds room reports it in a `map_memory(map, at)` of
its own, next to its members (`nanoavb_memory_map.hpp`):

- `map.member(at, "name", sizeof(member_), kind, "what sizes it")` for a
  member worth naming;
- `map.table(at, "name", table_, kind, "what sizes it")` for a table
  whose room it took from a resource: it is a block of its capacity;
- `map.block(at, "name", bytes, kind, "...")` for any other block on
  the heap;
- the owner calls the `map_memory()` of each object it holds, at the
  path `member()` gave.

A new member left unnamed is counted in its owner's "(other members and
padding)", so the totals still hold. A new heap block left unreported
shows as unattributed, and the `_counted` tests fail once it is more
than 1024 bytes.

## A 32-bit map for a board

The map's code is the entity's own code, so it can run where the entity
runs. Two ways:

- On the board, as a shell command that makes the map of the entity it
  runs and prints it as CSV on the console. This counts with the
  board's compiler, standard library, alignment, and its own stream
  port back end, which a host build cannot have. This is the better
  way.
- A 32-bit host build with the board's options. It shows the sizes of
  the shared parts with 4-byte pointers, without the board's back end
  or standard library. Useful before the board runs the entity; a
  host's 32-bit toolchain is needed.

## Where the room goes

In 4.1.0 the tones entity holds 441,919 bytes with two AVB interfaces
and 34 streams (the defaults), and the audio entity 516,327. The tables
and maps from here on were made before the tones entity mixed its
inputs, which is most of what it has gained since. The tool prints the
map of the build at hand.

The tones entity then held 397,111 bytes with two interfaces, 302,503
with one interface, and 262,879 with one interface and five streams.
With two interfaces:

| Kind | Bytes |
|---|---:|
| PLATFORM | 181,680 |
| BUILD | 110,152 |
| FIXED | 63,192 |
| MODEL | 42,087 |

The largest parts and what would make them smaller (bytes as of this
map; "saves" is for the tones model with two interfaces):

| Part | Bytes | Kind | What would make it smaller | Saves |
|---|---:|---|---|---:|
| stream port Ethernet back ends, each interface | 90,120 | PLATFORM | The port is a variant of the back ends, so it takes the raw back end's size (8 + 8 frame buffers and two raw contexts) even when the XDP or mmap back end runs. A build without the raw back end, or its buffers taken when it opens. A board's own back end replaces it. | up to 180,000 |
| host log channels | 33,664 | FIXED | Lines of 256 and 64 kept in place; a build option for the two counts (64 and 16 lines) | about 25,000 |
| listener input slots, each input's margin histogram | 3 x 8,192 | MODEL | `AtomicHistogram<128>` holds its base's 1024 bins whatever its size; 128 bins in place | 21,504 |
| MSRP participant tables | 24,120 | BUILD | `DefaultMsrpLimits` keeps at least 32 talker, listener and stream ID records and 16 failed talkers and observers, so five streams still take 20,952; sized from the model's streams instead | about 15,000 |
| ACMP talker connections | 11,632 | BUILD | `TalkerContext<32, 32>`: 32 streams of 32 listeners for a model with two outputs | about 10,900 |
| Milan ACMP listener bindings | 12,008 | FIXED | At least 32 bindings for a model with three inputs | about 10,800 |
| talker stream slots, listener pending consumers | 12,248 + 10,632 | BUILD | `STATUSBAR_MAX_ENTITY_STREAMS`; 5 streams takes 1,808 + 1,584 | about 19,500 |
| AEM queued notifications and pending commands | 6,160 + 4,560 | BUILD | Their constants | small |
| descriptor object names | 4,964 | MODEL | 68 bytes for each descriptor with a name; read from the model's flash until one is set | about 4,900 |

## The maps

### The tones entity, two AVB interfaces (the default)

`entity=tones platform=Darwin interfaces=2 streams=34 pointer=8 library=libc++`

| Part | Bytes | Kind | What sizes it |
|---|---:|---|---|
| tones entity | 397111 | FIXED, heap | the entity object, from its resource |
| &nbsp;&nbsp;&nbsp;&nbsp;configuration | 1048 | FIXED | AvbEntityAudioIOConfig |
| &nbsp;&nbsp;&nbsp;&nbsp;tone set | 976 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;audio buffer | 416 | MODEL, heap | 104 x 4 B: floats: the model's channels x a packet's samples and one more |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;oscillator banks | 320 | MODEL, heap | 1 x 320 B: one for each eight of the model's channels |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 240 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;descriptor handler | 7135 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control states | 432 | MODEL, heap | 27 x 16 B: CONTROL descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control values | 85 | MODEL, heap | 85 x 1 B: each CONTROL's value octets |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control knowledge | 108 | MODEL, heap | 27 x 4 B: CONTROL descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;matrix states | 0 | MODEL, heap | 0 x 20 B: MATRIX descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;matrix values | 0 | MODEL, heap | 0 x 1 B: each MATRIX's grid |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;selector states | 0 | MODEL, heap | 0 x 8 B: SIGNAL_SELECTOR descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;clock domain states | 4 | MODEL, heap | 1 x 4 B: CLOCK_DOMAIN descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AVB interface states | 32 | MODEL, heap | 1 x 32 B: AVB_INTERFACE descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mixer states | 0 | MODEL, heap | 0 x 12 B: MIXER descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream states | 70 | MODEL, heap | 5 x 14 B: STREAM_INPUT and STREAM_OUTPUT descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;sampling rate states | 8 | MODEL, heap | 1 x 8 B: AUDIO_UNIT descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;object names | 4964 | MODEL, heap | 73 x 68 B: descriptors with an object_name |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1432 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;kit | 387792 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;host | 121952 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;components | 83544 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AEM command handler | 15984 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;pending commands | 4560 | BUILD | MAX_PENDING_COMMANDS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;unsolicited registrations | 1808 | BUILD | 16 x STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;queued notifications | 6160 | BUILD | MAX_QUEUED_NOTIFICATIONS, MAX_AFTER_RESPONSE |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mirrored body | 1476 | FIXED | an AEM response |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;media clock reference info | 264 | BUILD | MAX_CLOCK_DOMAINS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1716 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ACMP talker | 15656 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;connections | 11632 | BUILD | streams and listeners each the IEEE 1722.1 talker keeps |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held connects | 3544 | BUILD | MAX_HELD_CONNECTS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 480 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ACMP listener | 2952 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;sinks | 1992 | BUILD | the sinks the IEEE 1722.1 listener keeps |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;fast connect goals | 416 | BUILD | MAX_FAST_CONNECT_GOALS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 544 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MVRP | 6328 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;VLANs | 72 | BUILD | DefaultMvrpLimits::max_vlans |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;participant | 5944 | BUILD | MVRP attribute tables, DefaultMvrpLimits |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 312 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MSRP | 27264 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;talker streams | 1920 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;listener streams | 760 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;participant | 24120 | BUILD | MSRP attribute tables, STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 464 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ADP advertiser | 680 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;parsed model store | 1008 | FIXED | empty: a handler serves the descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream interfaces | 68 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ATDECC senders | 80 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Milan ACMP talker | 1144 | FIXED, heap | the Milan profile's; on the global heap |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Milan ACMP listener | 12008 | FIXED, heap | the Milan profile's; on the global heap |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 372 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;log channels | 33664 | FIXED | 256 and 64 lines |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;interface runs | 3616 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ptp4l clients | 464 | PLATFORM | a ptp4l management client for each interface, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AVB info | 72 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 592 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream port 0 | 90608 | PLATFORM | one for each interface, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Ethernet back ends | 90120 | PLATFORM | the largest back end the platform builds |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;XDP receive rules | 480 | PLATFORM | net::AvtpStreamRules |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 8 | PLATFORM |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream port 1 | 90608 | PLATFORM | one for each interface, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Ethernet back ends | 90120 | PLATFORM | the largest back end the platform builds |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;XDP receive rules | 480 | PLATFORM | net::AvtpStreamRules |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 8 | PLATFORM |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;dynamic audio maps | 288 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mappings | 64 | MODEL, heap | 8 x 8 B: what the ports with dynamic mappings hold |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;port keys | 32 | MODEL, heap | 8 x 4 B: one for each mapping |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;next set | 64 | MODEL, heap | 8 x 8 B: the largest port's mappings |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 128 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream specs | 3280 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream info told | 3332 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream counters | 2380 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream offsets and flags | 340 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;admission, retiming, kept advertises | 2544 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control bindings | 2640 | BUILD | MAX_CONTROL_BINDINGS, MAX_SAVED_CONTROL_VALUES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MAAP acquirers | 544 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;CRF recovery | 1056 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;host sensors | 424 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;counters | 28 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;clock sources | 32 | BUILD | MAX_CLOCK_SOURCES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;talker streams | 22904 | FIXED, heap | from the entity's resource |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream slots | 12248 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;per-stream counters and flags | 1428 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held frame queues | 1280 | BUILD | HELD_FRAMES slots, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;capture recorder | 88 | FIXED | its arena is taken when a capture is asked for |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held frames, AVB interface 0 | 7480 | MODEL, heap | 7480 x 1 B: octets: its outputs' largest frame in each slot |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held frames, AVB interface 1 | 0 | MODEL, heap | 0 x 1 B: octets: its outputs' largest frame in each slot |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 380 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;listener streams | 43416 | FIXED, heap | from the entity's resource |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;receive buffer | 2048 | FIXED | one frame |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;channel routes | 2210 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS x MAX_ROUTED_CHANNELS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;pending consumers | 10632 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;per-stream flags and formats | 306 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;input slots | 28008 | MODEL, heap | 3 x 9336 B: the model's stream inputs |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 212 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1416 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 160 | FIXED |  |

| Kind | Bytes |
|---|---:|
| FIXED | 63192 |
| MODEL | 42087 |
| BUILD | 110152 |
| PLATFORM | 181680 |
| unattributed | 0 |
| measured | 397111 |

### The tones entity, one AVB interface

`entity=tones platform=Darwin interfaces=1 streams=34 pointer=8 library=libc++`

| Part | Bytes | Kind | What sizes it |
|---|---:|---|---|
| tones entity | 302503 | FIXED, heap | the entity object, from its resource |
| &nbsp;&nbsp;&nbsp;&nbsp;configuration | 1048 | FIXED | AvbEntityAudioIOConfig |
| &nbsp;&nbsp;&nbsp;&nbsp;tone set | 976 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;audio buffer | 416 | MODEL, heap | 104 x 4 B: floats: the model's channels x a packet's samples and one more |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;oscillator banks | 320 | MODEL, heap | 1 x 320 B: one for each eight of the model's channels |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 240 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;descriptor handler | 7135 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control states | 432 | MODEL, heap | 27 x 16 B: CONTROL descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control values | 85 | MODEL, heap | 85 x 1 B: each CONTROL's value octets |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control knowledge | 108 | MODEL, heap | 27 x 4 B: CONTROL descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;matrix states | 0 | MODEL, heap | 0 x 20 B: MATRIX descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;matrix values | 0 | MODEL, heap | 0 x 1 B: each MATRIX's grid |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;selector states | 0 | MODEL, heap | 0 x 8 B: SIGNAL_SELECTOR descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;clock domain states | 4 | MODEL, heap | 1 x 4 B: CLOCK_DOMAIN descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AVB interface states | 32 | MODEL, heap | 1 x 32 B: AVB_INTERFACE descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mixer states | 0 | MODEL, heap | 0 x 12 B: MIXER descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream states | 70 | MODEL, heap | 5 x 14 B: STREAM_INPUT and STREAM_OUTPUT descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;sampling rate states | 8 | MODEL, heap | 1 x 8 B: AUDIO_UNIT descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;object names | 4964 | MODEL, heap | 73 x 68 B: descriptors with an object_name |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1432 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;kit | 293184 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;host | 118944 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;components | 82608 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AEM command handler | 15088 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;pending commands | 4560 | BUILD | MAX_PENDING_COMMANDS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;unsolicited registrations | 912 | BUILD | 16 x STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;queued notifications | 6160 | BUILD | MAX_QUEUED_NOTIFICATIONS, MAX_AFTER_RESPONSE |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mirrored body | 1476 | FIXED | an AEM response |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;media clock reference info | 264 | BUILD | MAX_CLOCK_DOMAINS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1716 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ACMP talker | 15656 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;connections | 11632 | BUILD | streams and listeners each the IEEE 1722.1 talker keeps |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held connects | 3544 | BUILD | MAX_HELD_CONNECTS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 480 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ACMP listener | 2952 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;sinks | 1992 | BUILD | the sinks the IEEE 1722.1 listener keeps |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;fast connect goals | 416 | BUILD | MAX_FAST_CONNECT_GOALS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 544 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MVRP | 6328 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;VLANs | 72 | BUILD | DefaultMvrpLimits::max_vlans |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;participant | 5944 | BUILD | MVRP attribute tables, DefaultMvrpLimits |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 312 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MSRP | 27264 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;talker streams | 1920 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;listener streams | 760 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;participant | 24120 | BUILD | MSRP attribute tables, STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 464 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ADP advertiser | 680 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;parsed model store | 1008 | FIXED | empty: a handler serves the descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream interfaces | 68 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ATDECC senders | 40 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Milan ACMP talker | 1144 | FIXED, heap | the Milan profile's; on the global heap |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Milan ACMP listener | 12008 | FIXED, heap | the Milan profile's; on the global heap |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 372 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;log channels | 33664 | FIXED | 256 and 64 lines |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;interface runs | 1808 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ptp4l clients | 232 | PLATFORM | a ptp4l management client for each interface, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AVB info | 64 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 568 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream port 0 | 90608 | PLATFORM | one for each interface, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Ethernet back ends | 90120 | PLATFORM | the largest back end the platform builds |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;XDP receive rules | 480 | PLATFORM | net::AvtpStreamRules |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 8 | PLATFORM |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;dynamic audio maps | 288 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mappings | 64 | MODEL, heap | 8 x 8 B: what the ports with dynamic mappings hold |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;port keys | 32 | MODEL, heap | 8 x 4 B: one for each mapping |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;next set | 64 | MODEL, heap | 8 x 8 B: the largest port's mappings |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 128 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream specs | 3280 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream info told | 3332 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream counters | 2380 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream offsets and flags | 340 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;admission, retiming, kept advertises | 2544 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control bindings | 2640 | BUILD | MAX_CONTROL_BINDINGS, MAX_SAVED_CONTROL_VALUES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MAAP acquirers | 272 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;CRF recovery | 1056 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;host sensors | 424 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;counters | 28 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;clock sources | 32 | BUILD | MAX_CLOCK_SOURCES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;talker streams | 22200 | FIXED, heap | from the entity's resource |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream slots | 12248 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;per-stream counters and flags | 1428 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held frame queues | 640 | BUILD | HELD_FRAMES slots, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;capture recorder | 88 | FIXED | its arena is taken when a capture is asked for |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held frames, AVB interface 0 | 7480 | MODEL, heap | 7480 x 1 B: octets: its outputs' largest frame in each slot |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 316 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;listener streams | 43400 | FIXED, heap | from the entity's resource |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;receive buffer | 2048 | FIXED | one frame |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;channel routes | 2210 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS x MAX_ROUTED_CHANNELS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;pending consumers | 10632 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;per-stream flags and formats | 306 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;input slots | 28008 | MODEL, heap | 3 x 9336 B: the model's stream inputs |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 196 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1416 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 160 | FIXED |  |

| Kind | Bytes |
|---|---:|
| FIXED | 63080 |
| MODEL | 42087 |
| BUILD | 106496 |
| PLATFORM | 90840 |
| unattributed | 0 |
| measured | 302503 |

### The tones entity, one AVB interface and five streams (STATUSBAR_MAX_ENTITY_STREAMS=5)

`entity=tones platform=Darwin interfaces=1 streams=5 pointer=8 library=libc++`

| Part | Bytes | Kind | What sizes it |
|---|---:|---|---|
| tones entity | 262879 | FIXED, heap | the entity object, from its resource |
| &nbsp;&nbsp;&nbsp;&nbsp;configuration | 1048 | FIXED | AvbEntityAudioIOConfig |
| &nbsp;&nbsp;&nbsp;&nbsp;tone set | 976 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;audio buffer | 416 | MODEL, heap | 104 x 4 B: floats: the model's channels x a packet's samples and one more |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;oscillator banks | 320 | MODEL, heap | 1 x 320 B: one for each eight of the model's channels |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 240 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;descriptor handler | 7135 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control states | 432 | MODEL, heap | 27 x 16 B: CONTROL descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control values | 85 | MODEL, heap | 85 x 1 B: each CONTROL's value octets |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control knowledge | 108 | MODEL, heap | 27 x 4 B: CONTROL descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;matrix states | 0 | MODEL, heap | 0 x 20 B: MATRIX descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;matrix values | 0 | MODEL, heap | 0 x 1 B: each MATRIX's grid |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;selector states | 0 | MODEL, heap | 0 x 8 B: SIGNAL_SELECTOR descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;clock domain states | 4 | MODEL, heap | 1 x 4 B: CLOCK_DOMAIN descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AVB interface states | 32 | MODEL, heap | 1 x 32 B: AVB_INTERFACE descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mixer states | 0 | MODEL, heap | 0 x 12 B: MIXER descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream states | 70 | MODEL, heap | 5 x 14 B: STREAM_INPUT and STREAM_OUTPUT descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;sampling rate states | 8 | MODEL, heap | 1 x 8 B: AUDIO_UNIT descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;object names | 4964 | MODEL, heap | 73 x 68 B: descriptors with an object_name |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1432 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;kit | 253560 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;host | 112848 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;components | 76480 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AEM command handler | 15088 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;pending commands | 4560 | BUILD | MAX_PENDING_COMMANDS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;unsolicited registrations | 912 | BUILD | 16 x STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;queued notifications | 6160 | BUILD | MAX_QUEUED_NOTIFICATIONS, MAX_AFTER_RESPONSE |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mirrored body | 1476 | FIXED | an AEM response |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;media clock reference info | 264 | BUILD | MAX_CLOCK_DOMAINS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1716 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ACMP talker | 13784 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;connections | 11632 | BUILD | streams and listeners each the IEEE 1722.1 talker keeps |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held connects | 1672 | BUILD | MAX_HELD_CONNECTS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 480 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ACMP listener | 2736 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;sinks | 1992 | BUILD | the sinks the IEEE 1722.1 listener keeps |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;fast connect goals | 200 | BUILD | MAX_FAST_CONNECT_GOALS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 544 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MVRP | 6328 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;VLANs | 72 | BUILD | DefaultMvrpLimits::max_vlans |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;participant | 5944 | BUILD | MVRP attribute tables, DefaultMvrpLimits |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 312 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MSRP | 23936 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;talker streams | 1808 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;listener streams | 712 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;participant | 20952 | BUILD | MSRP attribute tables, STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 464 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ADP advertiser | 680 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;parsed model store | 1008 | FIXED | empty: a handler serves the descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream interfaces | 10 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ATDECC senders | 40 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Milan ACMP talker | 1112 | FIXED, heap | the Milan profile's; on the global heap |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Milan ACMP listener | 11384 | FIXED, heap | the Milan profile's; on the global heap |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 374 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;log channels | 33664 | FIXED | 256 and 64 lines |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;interface runs | 1808 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ptp4l clients | 232 | PLATFORM | a ptp4l management client for each interface, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AVB info | 64 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 600 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream port 0 | 90608 | PLATFORM | one for each interface, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Ethernet back ends | 90120 | PLATFORM | the largest back end the platform builds |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;XDP receive rules | 480 | PLATFORM | net::AvtpStreamRules |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 8 | PLATFORM |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;dynamic audio maps | 288 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mappings | 64 | MODEL, heap | 8 x 8 B: what the ports with dynamic mappings hold |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;port keys | 32 | MODEL, heap | 8 x 4 B: one for each mapping |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;next set | 64 | MODEL, heap | 8 x 8 B: the largest port's mappings |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 128 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream specs | 496 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream info told | 490 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream counters | 350 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream offsets and flags | 50 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;admission, retiming, kept advertises | 400 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control bindings | 2640 | BUILD | MAX_CONTROL_BINDINGS, MAX_SAVED_CONTROL_VALUES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MAAP acquirers | 216 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;CRF recovery | 1056 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;host sensors | 424 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;counters | 28 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;clock sources | 32 | BUILD | MAX_CLOCK_SOURCES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;talker streams | 10552 | FIXED, heap | from the entity's resource |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream slots | 1808 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;per-stream counters and flags | 210 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held frame queues | 640 | BUILD | HELD_FRAMES slots, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;capture recorder | 88 | FIXED | its arena is taken when a capture is asked for |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held frames, AVB interface 0 | 7480 | MODEL, heap | 7480 x 1 B: octets: its outputs' largest frame in each slot |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 326 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;listener streams | 32208 | FIXED, heap | from the entity's resource |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;receive buffer | 2048 | FIXED | one frame |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;channel routes | 325 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS x MAX_ROUTED_CHANNELS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;pending consumers | 1584 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;per-stream flags and formats | 45 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;input slots | 28008 | MODEL, heap | 3 x 9336 B: the model's stream inputs |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 198 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 874 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 160 | FIXED |  |

| Kind | Bytes |
|---|---:|
| FIXED | 61928 |
| MODEL | 42087 |
| BUILD | 68024 |
| PLATFORM | 90840 |
| unattributed | 0 |
| measured | 262879 |

### The audio entity (AvbEntityAudioIO), two AVB interfaces

`entity=audio-io platform=Darwin interfaces=2 streams=34 pointer=8 library=libc++`

| Part | Bytes | Kind | What sizes it |
|---|---:|---|---|
| audio entity | 510455 | FIXED, heap | the entity object, on the global heap |
| &nbsp;&nbsp;&nbsp;&nbsp;configuration | 1048 | FIXED | AvbEntityAudioIOConfig |
| &nbsp;&nbsp;&nbsp;&nbsp;tone set | 976 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;audio buffer | 416 | MODEL, heap | 104 x 4 B: floats: the model's channels x a packet's samples and one more |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;oscillator banks | 320 | MODEL, heap | 1 x 320 B: one for each eight of the model's channels |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 240 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;descriptor handler | 7135 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control states | 432 | MODEL, heap | 27 x 16 B: CONTROL descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control values | 85 | MODEL, heap | 85 x 1 B: each CONTROL's value octets |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control knowledge | 108 | MODEL, heap | 27 x 4 B: CONTROL descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;matrix states | 0 | MODEL, heap | 0 x 20 B: MATRIX descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;matrix values | 0 | MODEL, heap | 0 x 1 B: each MATRIX's grid |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;selector states | 0 | MODEL, heap | 0 x 8 B: SIGNAL_SELECTOR descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;clock domain states | 4 | MODEL, heap | 1 x 4 B: CLOCK_DOMAIN descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AVB interface states | 32 | MODEL, heap | 1 x 32 B: AVB_INTERFACE descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mixer states | 0 | MODEL, heap | 0 x 12 B: MIXER descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream states | 70 | MODEL, heap | 5 x 14 B: STREAM_INPUT and STREAM_OUTPUT descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;sampling rate states | 8 | MODEL, heap | 1 x 8 B: AUDIO_UNIT descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;object names | 4964 | MODEL, heap | 73 x 68 B: descriptors with an object_name |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1432 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;kit | 387792 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;host | 121952 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;components | 83544 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AEM command handler | 15984 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;pending commands | 4560 | BUILD | MAX_PENDING_COMMANDS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;unsolicited registrations | 1808 | BUILD | 16 x STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;queued notifications | 6160 | BUILD | MAX_QUEUED_NOTIFICATIONS, MAX_AFTER_RESPONSE |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mirrored body | 1476 | FIXED | an AEM response |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;media clock reference info | 264 | BUILD | MAX_CLOCK_DOMAINS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1716 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ACMP talker | 15656 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;connections | 11632 | BUILD | streams and listeners each the IEEE 1722.1 talker keeps |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held connects | 3544 | BUILD | MAX_HELD_CONNECTS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 480 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ACMP listener | 2952 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;sinks | 1992 | BUILD | the sinks the IEEE 1722.1 listener keeps |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;fast connect goals | 416 | BUILD | MAX_FAST_CONNECT_GOALS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 544 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MVRP | 6328 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;VLANs | 72 | BUILD | DefaultMvrpLimits::max_vlans |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;participant | 5944 | BUILD | MVRP attribute tables, DefaultMvrpLimits |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 312 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MSRP | 27264 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;talker streams | 1920 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;listener streams | 760 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;participant | 24120 | BUILD | MSRP attribute tables, STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 464 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ADP advertiser | 680 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;parsed model store | 1008 | FIXED | empty: a handler serves the descriptors |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream interfaces | 68 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ATDECC senders | 80 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Milan ACMP talker | 1144 | FIXED, heap | the Milan profile's; on the global heap |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Milan ACMP listener | 12008 | FIXED, heap | the Milan profile's; on the global heap |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 372 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;log channels | 33664 | FIXED | 256 and 64 lines |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;interface runs | 3616 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;ptp4l clients | 464 | PLATFORM | a ptp4l management client for each interface, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;AVB info | 72 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 592 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream port 0 | 90608 | PLATFORM | one for each interface, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Ethernet back ends | 90120 | PLATFORM | the largest back end the platform builds |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;XDP receive rules | 480 | PLATFORM | net::AvtpStreamRules |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 8 | PLATFORM |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream port 1 | 90608 | PLATFORM | one for each interface, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;Ethernet back ends | 90120 | PLATFORM | the largest back end the platform builds |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;XDP receive rules | 480 | PLATFORM | net::AvtpStreamRules |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 8 | PLATFORM |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;dynamic audio maps | 288 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;mappings | 64 | MODEL, heap | 8 x 8 B: what the ports with dynamic mappings hold |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;port keys | 32 | MODEL, heap | 8 x 4 B: one for each mapping |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;next set | 64 | MODEL, heap | 8 x 8 B: the largest port's mappings |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 128 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream specs | 3280 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream info told | 3332 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream counters | 2380 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream offsets and flags | 340 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;admission, retiming, kept advertises | 2544 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;control bindings | 2640 | BUILD | MAX_CONTROL_BINDINGS, MAX_SAVED_CONTROL_VALUES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;MAAP acquirers | 544 | BUILD | STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;CRF recovery | 1056 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;host sensors | 424 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;counters | 28 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;clock sources | 32 | BUILD | MAX_CLOCK_SOURCES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;talker streams | 22904 | FIXED, heap | from the entity's resource |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;stream slots | 12248 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;per-stream counters and flags | 1428 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held frame queues | 1280 | BUILD | HELD_FRAMES slots, STATUSBAR_MAX_AVB_INTERFACES |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;capture recorder | 88 | FIXED | its arena is taken when a capture is asked for |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held frames, AVB interface 0 | 7480 | MODEL, heap | 7480 x 1 B: octets: its outputs' largest frame in each slot |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;held frames, AVB interface 1 | 0 | MODEL, heap | 0 x 1 B: octets: its outputs' largest frame in each slot |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 380 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;listener streams | 43416 | FIXED, heap | from the entity's resource |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;receive buffer | 2048 | FIXED | one frame |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;channel routes | 2210 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS x MAX_ROUTED_CHANNELS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;pending consumers | 10632 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;per-stream flags and formats | 306 | BUILD | STATUSBAR_MAX_ENTITY_STREAMS |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;input slots | 28008 | MODEL, heap | 3 x 9336 B: the model's stream inputs |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 212 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1416 | FIXED |  |
| &nbsp;&nbsp;&nbsp;&nbsp;inter-site tunnel | 112256 | FIXED, heap | the UDP tunnel, on the global heap |
| &nbsp;&nbsp;&nbsp;&nbsp;(other members and padding) | 1248 | FIXED |  |

| Kind | Bytes |
|---|---:|
| FIXED | 176536 |
| MODEL | 42087 |
| BUILD | 110152 |
| PLATFORM | 181680 |
| unattributed | 104 |
| measured | 510559 |
