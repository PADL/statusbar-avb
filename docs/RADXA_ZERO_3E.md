<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->

# Running an AVB entity on a Radxa ZERO 3E

The packaged entities run on a Radxa ZERO 3E with no change to the source. The
package's defaults are written for a Raspberry Pi 5, so the board needs a few
settings of its own, a PREEMPT_RT kernel built for it, and cooling. This guide
gives the steps.

## What was tested

One board, in December 2026:

| Item | Value |
|---|---|
| Board | Radxa ZERO 3E: RK3566, four Cortex-A55 cores at 1.416 GHz, 2 GB RAM |
| OS | Armbian 26.11.3 on Ubuntu 26.04, minimal image |
| Kernel | `6.18.65-current-rockchip64`, stock and then rebuilt with PREEMPT_RT |
| Ethernet | `end0`: stmmac (`rk_gmac-dwmac`) with an RTL8211F PHY |
| Timestamps | hardware transmit and receive, PHC at `/dev/ptp0` |
| Queues | one transmit, one receive |
| Packages | statusbar 4.2.0, built as below |

The `tones` entity at 48 kHz (8 channels of AAF and a CRF stream) and the
`tone-generator` entity at 96 kHz streamed to a Mac over a direct cable. ptp4l
ran on the hardware clock as grandmaster and the Mac locked to it. Two-minute
recordings on the Mac had no discontinuities.

The entity uses about 13 MB of memory and the packages about 104 MB of disk.
CPU time is the tight resource: the two realtime timer threads take about 25 %
and 12 % of a core each with the settings below.

Limits of the test:

- The clean runs with cooling in place were short, under two minutes. There
  was no long soak.
- Only the talker side was measured. The entity reported its listener streams
  connected, and nothing more was checked.
- With one transmit queue the port has no per-class hardware shaping. AF_XDP
  and launch time were not tried.
- Energy Efficient Ethernet was left on.

## What you need

- The board, an SD card with the Armbian minimal image, and an Ethernet cable.
- A heatsink or a fan. Without one the board cannot hold its clock speed (see
  [Cooling](#cooling)).
- An arm64 host with podman to build the packages and the kernel. An x86 host
  needs qemu-user-static, as `scripts/container-build.sh` says.
- A 3.3 V serial adapter is worth having. The board has no fallback boot menu,
  and a kernel that does not boot can only be seen on the serial console
  (`ttyS2`, 1500000 baud).

## Check the board first

Other revisions and images can differ. On the board:

```sh
ethtool -T end0          # hardware-transmit, hardware-receive, a PTP clock
ethtool -l end0          # the queue counts
ls /sys/class/leds       # which LEDs exist
uname -r; zcat /proc/config.gz | grep -E 'PREEMPT|CPU_ISOLATION|NO_HZ_FULL'
```

## Build the packages

From the statusbar umbrella checkout:

```sh
STATUSBAR_STATIC_CXX=ON ./scripts/container-build.sh
```

The packages land in `deb-output/`: statusbar-core, -crypto, -audio and -avb,
linuxptp and linuxptp4avb. `STATUSBAR_STATIC_CXX=ON` links the C++ runtime
into the programs. The default clang build depends on the libc++ of its Debian
base image, which Ubuntu 26.04 does not have.

## Install them

Set the board's clock before the first apt run. Ours was three weeks behind on
first boot, and apt then rejects the repository signatures.

```sh
date +%s                         # on the build host
sudo date -u -s @<that number>   # on the board
```

Copy the `.deb` files to the board and install them together, so apt fetches
what they depend on (`libbpf1`, `libxdp1`, `libasound2t64`):

```sh
sudo apt install ./*.deb
```

A board with no route to the internet can reach the package servers through
the build host. Log in with a SOCKS tunnel and point apt at it:

```sh
ssh -R 1080 <board>
sudo apt -o "Acquire::http::Proxy=socks5h://[::1]:1080" \
         -o "Acquire::https::Proxy=socks5h://[::1]:1080" install ./*.deb
```

Write the proxy as `[::1]` when the board has no IPv4 address; apt refuses
`127.0.0.1` there.

## Configure gPTP and the entity

The packaged files name the Pi's interface and LED. Three settings change, in
`/etc/default/gptp` and in the configuration of the entity kind you run
(`/etc/statusbar-avb/tones.toml` here; see
[TOOLS.md](TOOLS.md#choosing-the-entity-a-node-runs) for the kinds).

`/etc/default/gptp`:

```
PTP_INTERFACE=end0
```

With `eth0` left in place `gptp.service` restarts in a loop. Versions after
4.2.1 set this and the `interface` of every entity configuration in one step,
with `sudo statusbar-avb-entity interface end0`
([TOOLS.md](TOOLS.md#choosing-the-entity-a-node-runs)).

`/etc/statusbar-avb/tones.toml`:

```toml
interface = "end0"

# Optional: the 48 kHz model. The packaged file names the 96 kHz one.
descriptor-storage = "/usr/local/share/statusbar-avb/entity_audio_tones_aaf_48k.bin"

[identify]
led = ""          # this board has no /sys/class/leds/ACT

[ptp]
spin_ns = 15000   # see below
```

Then select the entity and start both services:

```sh
sudo systemctl enable --now gptp
sudo statusbar-avb-entity set tones
```

### Why `spin_ns` has to change

A timer sleeps until `ptp.spin_ns` before its deadline and busy-waits the rest
([PTP_WAKE_TIMING.md](PTP_WAKE_TIMING.md)). The default is 50000 ns, and the
stream timer's period (`stream_rx.period_us`) is 50 µs.

In 4.2.1 and earlier a timer whose period is no longer than the spin never
sleeps, so its SCHED_FIFO thread takes a whole core. On this board the
kernel's realtime throttle then stops that thread for 50 ms of every second
(`kernel.sched_rt_runtime_us` is 950000). The stream has a gap of about 47 ms
once a second, and `dmesg` shows:

```
sched: RT throttling activated
```

Later versions keep a timer's spin to half its period, so the default window
no longer leaves a timer without a sleep. That was not run on this board.

With `spin_ns = 15000`, which is what was run here, each thread sleeps for most
of its period: the throttle never acts and the board makes less heat. Wakes
are a little less exact: 2 to 3 µs late on the RT kernel, against a few tenths
of a microsecond with a 35 µs spin.

## Build a PREEMPT_RT kernel

On the stock kernel the media timer saw stalls of 5 to 7 ms. Armbian builds
that kernel without `CONFIG_CPU_ISOLATION` and `CONFIG_NO_HZ_FULL`, so
`isolcpus=` and `nohz_full=` do nothing on it. Keeping other work off two cores
with cgroup cpusets helped, and the 48 kHz `tones` entity still missed 22 media
cycles in 50 seconds.

The `rtkernel` repository builds the Raspberry Pi's kernel and does not apply
here. This board runs Armbian's mainline kernel with its own patches and boot
files, so the kernel is built with Armbian's framework. The result installs
over the stock kernel as any Armbian kernel package does. On 6.18 for arm64
PREEMPT_RT is a configuration option and needs no patch set.

### The build tree

Use the framework commit the board's image was built from. The image records
it:

```sh
grep -r BUILD_REPOSITORY_COMMIT /etc/armbian*
```

Clone `https://github.com/armbian/build`, check that commit out, and build in
a privileged Debian container:

```sh
podman run -d --name kbuild --privileged \
    --env ARMBIAN_RUNNING_IN_CONTAINER=yes --env LANG=C.UTF-8 \
    -v <the clone>:/armbian docker.io/library/debian:trixie sleep infinity
```

The tree has to be on a Linux file system. On a macOS bind mount the build
fails after about 15 minutes with `tar: ... Permission denied` while it makes
`kernel/kheaders_data.tar.xz`. On a Mac, keep the tree in an ext4 image file
and loop-mount it at `/armbian` inside the container. The podman machine's
container has no loop devices until you make them
(`mknod /dev/loop0 b 7 0`), and the mount is gone when the container or the
machine restarts. Allow 25 GB.

### The option set

Save this as `userpatches/extensions/statusbar-rt.sh` in the tree:

```bash
function custom_kernel_config__statusbar_rt() {
    # Preemption model: fully preemptible.
    opts_y+=("PREEMPT_RT")
    opts_n+=("PREEMPT" "PREEMPT_VOLUNTARY" "PREEMPT_NONE" "PREEMPT_LAZY" "PREEMPT_DYNAMIC")

    # Timer tick: 1 kHz, and none at all on a CPU that runs one task.
    opts_y+=("HZ_1000")
    opts_n+=("HZ_100" "HZ_250" "HZ_300")
    opts_val["HZ"]="1000"
    opts_y+=("NO_HZ_FULL")
    opts_n+=("NO_HZ_IDLE" "TICK_CPU_ACCOUNTING")
    opts_y+=("VIRT_CPU_ACCOUNTING_GEN")

    # Isolated CPUs: no scheduler load balancing, RCU callbacks moved off them.
    opts_y+=("CPU_ISOLATION" "RCU_NOCB_CPU" "RCU_BOOST")
    opts_y+=("IRQ_FORCED_THREADING")

    # A CPU frequency governor that leaves the timer's core at one speed.
    opts_y+=("CPU_FREQ_DEFAULT_GOV_PERFORMANCE")
    opts_n+=("CPU_FREQ_DEFAULT_GOV_ONDEMAND" "CPU_FREQ_DEFAULT_GOV_SCHEDUTIL")

    # Latency tracers.
    opts_y+=("FUNCTION_TRACER" "FUNCTION_GRAPH_TRACER" "DYNAMIC_FTRACE" "FTRACE_SYSCALLS")
    opts_y+=("SCHED_TRACER" "OSNOISE_TRACER" "TIMERLAT_TRACER" "HWLAT_TRACER")
}
```

It follows what `rtkernel/new-variant.sh` sets for the Pi 5 and adds
`CPU_ISOLATION`, `RCU_BOOST` and the `performance` governor.

Armbian's own configuration keeps `RT_GROUP_SCHED` on (a later hook of its
build sets it for containers), with `RT_GROUP_SCHED_DEFAULT_DISABLED`. The
realtime throttle described above is therefore still in this kernel. With
4.2.1 and earlier, keep `spin_ns` below the timer period.

### Build

Inside the container:

```sh
cd /armbian
./compile.sh kernel BOARD=radxa-zero3 BRANCH=current KERNELBRANCH=tag:v6.18.65 \
    KERNEL_GIT=shallow ARTIFACT_IGNORE_CACHE=yes KERNEL_CONFIGURE=no \
    ENABLE_EXTENSIONS=statusbar-rt
```

`KERNELBRANCH` pins the kernel to the version the board runs; use your
image's. `ARTIFACT_IGNORE_CACHE=yes` makes the framework build the kernel and
not download Armbian's. The build takes about 10 minutes on an Apple silicon
Mac and leaves three packages in `output/debs/`: `linux-image`, `linux-dtb`
and `linux-headers`.

It is worth building once without `ENABLE_EXTENSIONS` first and booting that.
It shows the build tree makes a kernel that works on the board before the
options change. Armbian pins the build time, so the rebuilt kernel's version
line is the same as the stock one's; `/proc/config.gz` tells them apart.

## Install the kernel

Save `/boot` and `/lib/modules` first. Then, on the board:

```sh
sudo dpkg -i linux-headers-*.deb linux-dtb-*.deb linux-image-*.deb
sudo apt-mark hold linux-image-current-rockchip64 linux-dtb-current-rockchip64 \
                   linux-headers-current-rockchip64
```

The install takes about 15 minutes because the image's DKMS modules are
rebuilt on the board. Set the hold after `dpkg -i`, which clears an earlier
one. Without the hold `apt upgrade` replaces the kernel with Armbian's next
stock package.

Add the isolation arguments to `extraargs` in `/boot/armbianEnv.txt`, keeping
what is already there, and reboot:

```
extraargs=cma=256M isolcpus=2-3 nohz_full=2-3 rcu_nocbs=2-3 irqaffinity=0-1
```

CPUs 2 and 3 are the ones the entity's timers use by default: the stream
timer runs on `stream_rx.cpu` (2) and the media timer on `ptp.cpu` (3).

After the reboot:

```sh
uname -v                                   # ... SMP PREEMPT_RT ...
cat /sys/devices/system/cpu/isolated       # 2-3
cat /sys/devices/system/cpu/nohz_full      # 2-3
grep end0 /proc/interrupts                 # no counts on CPU 2 and 3
ethtool -T end0                            # as before
```

To go back, install the stock kernel packages again and restore
`/boot/armbianEnv.txt`.

## Cooling

A bare board idles at 66 to 67 °C and the kernel throttles at 70 °C. With an
entity running it sat on that trip point. The CPU clock moved between 408 and
1104 MHz several times a second, and media cycles were missed in bursts while
it did: 267 in 5 hours 45 minutes. Capping the clock at 816 MHz did not stop
it.

With a fan on the board it held 1416 MHz at 67.5 °C and missed no cycles. That
is 2.5 °C of margin, so fit a heatsink as well.

```sh
cat /sys/class/thermal/thermal_zone0/temp
cat /sys/devices/system/cpu/cpu2/cpufreq/scaling_cur_freq
```

## Check the result

When an entity stops it prints `Missed Cycles:`, the count of media cycles
its timer was too late for. Run with `--verbose` it also logs the timer once a
second:

```
[bridge] timer recovery=0 missed=0 wake=... err=+2400ns state=...
```

`err` is how late the last wake was. What each configuration gave here, with the
48 kHz `tones` entity:

| Kernel and state | Missed media cycles | Wake error |
|---|---|---|
| Stock, default spin | a 47 ms gap in the stream every second | |
| Stock, spin 15 µs, cpusets | 22 in 50 s | +16 to +38 µs |
| RT, isolated, spin 35 µs | 0 in 80 s | +0.1 to +0.3 µs |
| RT, isolated, spin 15 µs, no cooling | 267 in 5 h 45 min | +15 to +30 µs |
| RT, isolated, spin 15 µs, with a fan | 0 in 45 s | +2 to +3 µs |

A capture on another machine does not always show the stream frames, and the
minimal image has no tcpdump. The entity can record its own. Stop the service
and run the program by hand, as the service does, with the capture options:

```sh
sudo systemctl stop statusbar-avb-node
statusbar-avb-tones --config-load=/etc/statusbar-avb/tones.toml \
    --tx_pcap.path=/tmp/tx.pcap --tx_pcap.seconds=30
```

On the RT kernel that capture had 264,338 AAF frames in 33 seconds with no
sequence breaks, 94 to 156 µs between frames against 125 µs nominal, and AVTP
timestamps exactly 125,000 ns apart.

A Mac lists the entity as an audio device once it connects, so the stream can
also be recorded there and examined for discontinuities.

`/var/log` on the Armbian image is a small compressed RAM volume, and an entity
logs a lot. Watch it on a long run.

## Symptoms and causes

| Symptom | Cause | What to do |
|---|---|---|
| `gptp.service` restarts in a loop | `PTP_INTERFACE=eth0` | Set it to `end0` |
| A gap in the stream once a second; `RT throttling activated` in `dmesg` | A timer that never sleeps (4.2.1 and earlier) | Lower `ptp.spin_ns` below the timer period |
| Stalls of several milliseconds | Stock kernel, no CPU isolation | The RT kernel and the `isolcpus` arguments |
| Missed cycles in bursts; the CPU clock keeps changing | Heat | A fan or a heatsink |
| apt rejects the repository signatures | The clock is behind | Set the date |
| apt refuses the `127.0.0.1` proxy | No IPv4 address on the board | Write `[::1]` |
| The kernel build stops at `kheaders_data.tar.xz` | The tree is on a macOS mount | Build on ext4 |
