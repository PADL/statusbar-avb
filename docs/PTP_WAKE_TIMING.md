<!-- Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com> -->


# PTP Wake Timing Guide

This document covers the `statusbar-ptpclient-wake` tool (built from `ptpclient_wake_example.cpp`) and performance tuning recommendations for achieving sub-microsecond precision wake timing using PTP hardware clocks on Linux.

## Overview

The PTP Wake Example demonstrates precision wake timing by:
1. Reading the PTP hardware clock via `/dev/ptp*` devices
2. Fitting PTP time against the local timing reference, `CLOCK_MONOTONIC_RAW`, with a continuously sampled linear mapping (`PtpTimeBridge`)
3. Waking at precise PTP-synchronized times: each PTP deadline becomes a `CLOCK_MONOTONIC_RAW` deadline, the thread sleeps early on `CLOCK_MONOTONIC` through the RAW↔MONOTONIC line (`realtime::MonotonicRawLine`, the only clock `clock_nanosleep()` can target), then spins on RAW to the exact instant
4. Telling the wake to the callback on both clocks (`TimerWakeInfo`: the scheduled and actual wake as typed PTP instants, and the same wake as a typed RAW instant), so nothing the callback runs reads a clock

## Command Line Usage

```bash
Usage: statusbar-ptpclient-wake [options]

Options:
  --ptp.driver=CHOICE   PTP driver: linuxptp, ntpshm or system
                        (default: linuxptp on Linux, system on macOS)
  --ptp.device=FILE     PTP device path (default: /dev/ptp0)
  --ptp.period=INTEGER  Wake period in nanoseconds (default: 1000000 = 1ms)
  --ptp.compensation=INTEGER
                        Compensation offset in ns (default: 0, negative = wake earlier)
  --ptp.cpu=INTEGER     CPU core affinity (default: 3)
  --ptp.no-rt           Disable realtime priority
  --ptp.no-mlock        Disable memory locking
  --ptp.quiet           Suppress verbose output
  --ptp.threshold=INTEGER
                        PTP sync threshold in ns (default: 50000)
  --ptp.spin_ns=INTEGER Busy-spin window before each wake in ns (default: 50000,
                        0 = no busy-wait)
  --ptp.spin_yield_interval_ns=INTEGER
                        Least time between two sched_yield()s of that spin in ns
                        (default: 20000, 0 = never yield)
  --ptp.holdover_drift_ppb=INTEGER
                        How fast the worst-case error of the PHC link grows while
                        the PHC cannot be read, in parts per billion (default: 15000)
  --ptp.fixed_error_ns=INTEGER
                        An error of the PHC link that no measurement here shows,
                        in nanoseconds, added to its worst-case error (default: 0)
  --help                Show help message
  --config-load=FILE    Load configuration from TOML file
  --config-save=FILE    Save current configuration to TOML file
```

### Examples

```bash
# Basic usage with defaults (1ms period, no compensation, with RT priority)
sudo statusbar-ptpclient-wake --ptp.driver=linuxptp --ptp.device=/dev/ptp0

# 1ms period with -3µs compensation to account for wake overhead
sudo statusbar-ptpclient-wake --ptp.driver=linuxptp --ptp.device=/dev/ptp0 \
    --ptp.period=1000000 --ptp.compensation=-3000

# Without realtime priority (for testing without CAP_SYS_NICE)
sudo statusbar-ptpclient-wake --ptp.period=1000000 --ptp.compensation=-3000 --ptp.no-rt

# 500µs period (2kHz wake rate)
sudo statusbar-ptpclient-wake --ptp.period=500000 --ptp.compensation=-3000

# Using a TOML configuration file
sudo statusbar-ptpclient-wake --config-load=ptp_config.toml
```

### Configuration File Example

Settings can be stored in a TOML file:
```toml
[ptp]
driver = "linuxptp"
device = "/dev/ptp0"
period = 1000000
compensation = -3000
cpu = 3
no-rt = false
```

## Prerequisites

### PTP Hardware Clock Setup

The PTP hardware clock must be synchronized before use:

```bash
# Check PTP device exists
ls -la /dev/ptp*

# Read current PHC time
sudo phc_ctl /dev/ptp0 get

# Sync system clock to PHC (if PHC is authoritative)
sudo phc2sys -s /dev/ptp0 -c CLOCK_REALTIME -O 0

# Or sync PHC to system clock (if system clock is authoritative)
sudo phc2sys -s CLOCK_REALTIME -c /dev/ptp0 -O 0
```

### Required Capabilities

For realtime priority (SCHED_FIFO) and memory locking, the program needs either:
- Root privileges (`sudo`)
- `CAP_SYS_NICE` capability (for SCHED_FIFO)
- `CAP_IPC_LOCK` capability (for mlockall)

## Performance Tuning

### Measured Results

On a Raspberry Pi 5 with stock PREEMPT kernel (6.12.47), SCHED_FIFO, and `mlockall()`:

| Configuration | Average Error | Std Deviation | Max Error |
|--------------|---------------|---------------|-----------|
| No tuning (no RT, no compensation) | ~3-5 µs | ~1-2 µs | ~20 µs |
| SCHED_FIFO + mlockall, no load | -81 ns | 542 ns | 119 µs |
| SCHED_FIFO + mlockall, heavy build | +7.1 µs | 6.8 µs | 5 ms |
| **isolcpus + SCHED_FIFO + mlockall, no load** | **-493 ns** | **460 ns** | **6.3 µs** |
| **isolcpus + SCHED_FIFO + mlockall, heavy build** | **-43 ns** | **1.1 µs** | **39 µs** |

The `isolcpus` option provides the most dramatic improvement under load, reducing max latency from 5ms to 39µs (128x improvement).

### Compensation Value

The compensation parameter accounts for the overhead between the target wake time and when your code actually runs. To find the optimal value:

1. Run first without compensation to measure average error:
   ```bash
   sudo statusbar-ptpclient-wake --ptp.driver=linuxptp --ptp.device=/dev/ptp0 \
       --ptp.period=1000000 --ptp.compensation=0
   ```

2. Note the "Average error" from the output (e.g., +3000 ns)

3. Apply compensation to subtract this offset:
   ```bash
   sudo statusbar-ptpclient-wake --ptp.driver=linuxptp --ptp.device=/dev/ptp0 \
       --ptp.period=1000000 --ptp.compensation=-3000
   ```

4. The program will suggest an optimal compensation value on exit if the average error is significant.

### Memory Locking (mlockall)

The program calls `mlockall(MCL_CURRENT)` once the bridge is healthy, unless `--ptp.no-mlock` or `--ptp.no-rt` is given. This prevents page faults during the realtime wake loop, which can cause multi-millisecond latency spikes under memory pressure (e.g., during heavy builds).

`MCL_CURRENT` takes in only what is mapped at that moment, so a timer thread made afterwards has an unlocked stack and, with glibc, an unlocked allocator arena. The kernel may move such pages (memory compaction), and a thread that touches one while it is being moved waits for the move: 0.2 to 2.6 ms was measured on a 1 GB host. `PtpTimer::set_lock_memory(true)` makes the timer thread allocate once and lock again from itself before its loop. The entity tools set it from `PtpAppContext::lock_memory`; a program with its own `PtpTimer` should do the same wherever the process locks its memory. `MCL_FUTURE` is not used.

Without memory locking, running a parallel build caused 5-7ms max latency spikes. With `mlockall()`, the same load produced only 39µs max latency (when combined with `isolcpus`).

### CPU Isolation (isolcpus)

Dedicate a CPU core exclusively to the wake timing process by preventing the scheduler from running other tasks on it. This is the **most important optimization** for handling system load.

1. Edit boot parameters (Raspberry Pi: `/boot/firmware/cmdline.txt`):
   ```
   isolcpus=3
   ```

2. Reboot and verify:
   ```bash
   cat /sys/devices/system/cpu/isolated
   # Should show: 3
   ```

3. Run the program on the isolated core (use `--ptp.cpu=3` for affinity, taskset optional):
   ```bash
   sudo statusbar-ptpclient-wake --ptp.driver=linuxptp --ptp.device=/dev/ptp0 \
       --ptp.period=1000000 --ptp.compensation=-2900 --ptp.cpu=3
   ```

**Note**: `taskset` pins the entire process to the specified CPU. The PtpTimeBridge sampling thread will also run on this CPU. For optimal performance, the sampling thread could be moved to a non-isolated CPU, but in practice the current design works well since the sampling thread is lightweight.

### IRQ Affinity

Move interrupts away from the isolated CPU to reduce jitter:

```bash
# List IRQs and their CPU affinity
cat /proc/interrupts

# Move all IRQs away from CPU 3 (set affinity to CPUs 0-2)
for irq in /proc/irq/*/smp_affinity; do
    echo 7 | sudo tee $irq 2>/dev/null
done
```

### PREEMPT_RT Kernel

For the tightest timing bounds, use a fully preemptible kernel:

- **Raspberry Pi**: PREEMPT kernel is available by default
- **Desktop Linux**: Install `linux-image-rt-*` packages or build with `CONFIG_PREEMPT_RT`

Check your kernel's preemption model:
```bash
cat /proc/version
# Look for "PREEMPT" or "PREEMPT_RT"

# Or check config
zcat /proc/config.gz | grep PREEMPT
```

### Complete High-Performance Setup

For best results, combine all optimizations:

```bash
# Boot with isolated CPU
# /boot/firmware/cmdline.txt: ... isolcpus=3 nohz_full=3

# After boot, set IRQ affinity
for irq in /proc/irq/*/smp_affinity; do
    echo 7 | sudo tee $irq 2>/dev/null
done

# Run on isolated core with RT priority and compensation
sudo statusbar-ptpclient-wake --ptp.driver=linuxptp --ptp.device=/dev/ptp0 \
    --ptp.period=1000000 --ptp.compensation=-2900 --ptp.cpu=3
```

### Optimization Summary

| Optimization | Effect | Improvement |
|-------------|--------|-------------|
| `mlockall()` | Prevents page fault latency | Eliminates multi-ms spikes from memory pressure |
| `SCHED_FIFO` | Realtime scheduling priority | Reduces average latency and jitter |
| `isolcpus` | Dedicated CPU core | **128x reduction** in max latency under load |
| IRQ affinity | Move interrupts away | Further reduces occasional spikes |
| `nohz_full` | Tickless kernel on isolated CPU | Eliminates timer tick interrupts |
| PREEMPT_RT kernel | Fully preemptible kernel | Tightest latency bounds |

For most applications, `mlockall()` + `SCHED_FIFO` + `isolcpus` provides excellent results (sub-40µs worst case under heavy load) without requiring a custom kernel.

## Interpreting Output

### Startup Phase

```
PTP Wake Example
  Driver: linuxptp
  Device: /dev/ptp0
  Period: 1000000 ns (1.000 ms)
  Compensation: -3000 ns (-3.000 us)
  Realtime priority: enabled
  PTP client opened successfully
  Current PTP time:       1735689600123456789 ns (1735689600.123 seconds)
  Current MONOTONIC_RAW:  12345678901234 ns (12345.679 seconds)
  Difference (PTP-raw):   1735677254444555555 ns
  Bridge sampling started
  Waiting for bridge to become healthy...
```

### Running Statistics

```
Wakes:     1000  Error:      +27 ns (+0.027 us)
```

The count of wakes and that wake's error (positive = late, negative =
early). The averages, the bounds and the standard deviation are in the
final report.

### Final Report

```
=== Final Wake Statistics ===
  Total wakes:     60772
  Compensation:    -3000 ns (-3.000 us)
  Average error:   +27.1 ns (+0.027 us)
  Minimum error:   -1536 ns (-1.536 us)
  Maximum error:   +10752 ns (+10.752 us)
  Std deviation:   608.5 ns (0.608 us)

  Suggested compensation: -3027 ns (-3.027 us)
```

## Troubleshooting

### "PTP hardware clock appears uninitialized"

The PHC time is near zero, indicating it hasn't been synchronized:
```bash
sudo phc2sys -s CLOCK_REALTIME -c /dev/ptp0 -O 0
```

### "Could not set realtime priority"

Run with `sudo` or grant `CAP_SYS_NICE`:
```bash
sudo setcap cap_sys_nice+ep $(command -v statusbar-ptpclient-wake)
```

Or use `--ptp.no-rt` to run without realtime priority.

### "Could not lock memory"

Run with `sudo` or grant `CAP_IPC_LOCK`:
```bash
sudo setcap cap_ipc_lock+ep $(command -v statusbar-ptpclient-wake)
```

Memory locking is strongly recommended to prevent page fault latency spikes.

### High jitter despite tuning

Check for:
- Background processes (`top`, `htop`)
- Thermal throttling (`vcgencmd measure_temp` on RPi)
- Power management (`cpupower frequency-set -g performance`)
- Competing IRQs on the same CPU

## Implementation Notes

### Clock Types

The bridge's reference clock is `CLOCK_MONOTONIC_RAW`, the timing reference
for all of statusbar (core's [`TIME_POLICY.md`](../../core/docs/TIME_POLICY.md)):
the raw hardware counter, immune to the frequency slew NTP or phc2sys apply
to `CLOCK_MONOTONIC`. The PHC is fitted against RAW, deadlines are RAW, and
wake error is measured on RAW.

`clock_nanosleep()` cannot target `CLOCK_MONOTONIC_RAW`, so a sleep goes
through the RAW↔MONOTONIC line (`realtime::MonotonicRawLine`,
`monotonic = rate * raw + offset`, published by the bridge's sampler): the
RAW deadline becomes a coarse `CLOCK_MONOTONIC` target, the thread wakes
early by a guard sized from the line's rate, then spins on RAW to the
deadline. `CLOCK_MONOTONIC` is for sleeping, never for timing.

The guard is `wake_refine_spin_ns` (the spin window, 50 us by default) plus
a slew term for what `CLOCK_MONOTONIC` could gain on RAW over the sleep. The
spin reads RAW with the CPU's pause hint each turn. It gives the CPU up with
`sched_yield()` at most once every `spin_yield_interval_ns` (20 us by
default) and never in the last 10 us, since a yield is a system call that may
come back late. With the default window that is one yield per wake. Under
`SCHED_FIFO` or `SCHED_RR` a yield can only hand the core to a realtime thread
of the same priority on it, so a timer thread alone on an isolated core gives
up nothing with `--ptp.spin_yield_interval_ns=0` and saves that system call.

A `PtpTimer` spins for no more than half its period (`longest_timer_spin()`),
whatever the window: with the default window a timer faster than 100 us sleeps
for half of each period. A window as long as the period would leave the timer
no sleep at all. Its thread would hold a whole core, and a kernel that limits
its realtime threads (`kernel.sched_rt_runtime_us`: the Armbian kernel of
[RADXA_ZERO_3E.md](RADXA_ZERO_3E.md) does, the Raspberry Pi 5 kernel that
`rtkernel` builds does not) stops such a thread for 50 ms of every second. A caller of `sleep_until_ptp()` sets the same limit for one sleep with
its fourth argument.

`sleep_until_ptp()` can report the **spin headroom** of each wake through its
third argument: what was left of the spin window when the kernel sleep
returned. It is the whole window when the kernel woke the thread on time and
negative when the sleep overran the window, so the kernel's wake latency is
the window less the headroom. A window that the headroom never comes near the
bottom of can be made smaller, which spins less; a headroom that goes negative
means late wakes, and the window wants to be larger. A wake that did not sleep
reports nothing. `spin_headroom()` is the same figure told its clock readings.

`PtpTimer` passes the figure on with every wake, as
`TimerWakeInfo::spin_headroom` (empty for a wake that did not sleep), and
`statusbar-ptpclient-wake` prints its statistics when it stops:

```
Spin headroom of the 50000 ns window: avg 44512 ns  min 20804 ns  max 49120 ns  over 600000 sleeps
```

The smallest figure is the one to read: here the kernel never woke the thread
more than 29 us late, so a 30 us window (`--ptp.spin_ns=30000`) would still
have been enough.

A program with its own `PtpTimer` reads the same statistics from
`wake_headroom()`. Beside it, `stats()` gives each wake's lateness, its
`duration` (the callback's time) and `skipped_counts` (the periods a late
wake skipped, as `missed_cycles()`); `reset_stats()` starts them all afresh,
from any thread, as `start()` does. The timer thread is named `ptp-timer`
(`set_thread_name()`, before `start()`, names it otherwise) and the bridge's
sampler thread `ptp-sampler`, so `top -H` and `perf` tell them apart.

The startup lines above print one `CLOCK_MONOTONIC_RAW` reading and the
PTP-minus-RAW difference for orientation; the mapping the timer runs on is
the continuously sampled RAW fit.

### The wake is told on both clocks

`TimerWakeInfo` carries `scheduled_time` and `actual_time` as
`realtime::GptpClock0::time_point`, `error` as `realtime::Nanoseconds`
(`scheduled_time_ns()` / `actual_time_ns()` / `error_ns()` give the bare
counts), and `actual_raw`, the same wake as a typed
`realtime::MonotonicRawClock::time_point`. A callback tells PTP time to what
stamps on PTP (AVTP presentation) and the RAW instant to what stamps on RAW
(an RX drain, a transmit gate); it reads no clock of its own. See
[`TIME_POLICY.md`](../../core/docs/TIME_POLICY.md) for the rule.

### A timer with a timing contract

A `PtpTimer` can be given a timing contract: how late a call may be, how much
of a stall to recover from, and what to do past that. Core's `TIME_POLICY.md`
explains the terms and how to choose them.

```cpp
auto const contract = realtime::check_contract(
    {.period = 125us,
     .deadline = 1ms,       // what the buffer after this timer covers
     .budget = 100us,
     .longest_hold = 5ms,
     .late = realtime::CatchUp{.longest_stall = 1ms},
     .blown = realtime::BlownAction::tell_application},
    {.earliest = 0ns, .latest = 20us});  // how late this host wakes, measured
if (!contract) {
    return report(realtime::describe(contract.error()));
}
auto timer = ptpclient::make_ptp_timer(
    bridge, {.contract = *contract, .blown = on_blown, .cpu = 3}, on_wake);
```

`on_wake` is called as before, once for each cycle, late ones as well. Each
call is told its own `scheduled_time`, and in `skipped_counts` how many cycles
were dropped since the call before. `on_blown` is told when the contract is
blown. `late_record()` has the counts and `take_evidence()` the calls that led
up to a violation. A timer made without a contract behaves as it always did.

### The media timer of an entity

The entity programs that share the runner (`avb_entity_runner.hpp`) hold their
media timer to a contract. The ticks that a stall held up are all made, one
straight after the other. Each is told its own scheduled time, so it makes the
packet that was its own, of the usual size, and the packets leave in order.

| Option | Default | Meaning |
|---|---|---|
| `media_timer.contract` | `true` | `false`: no contract. A tick more than a period late is dropped, and the media clock makes up for it by one sample a tick |
| `media_timer.budget_us` | 0: four fifths of the period | The longest one tick is expected to work |
| `media_timer.longest_stall_us` | 0: half of the presentation offset | The longest stall caught up with when every tick takes its whole budget; ticks that are quicker catch up with a longer one |

With options that no contract can keep, the entity says why when it starts, and
runs without one. After a stall it says whether the thread was woken late or a
tick worked too long:

```
[media timer] contract almost blown: began 682us late and worked 4us; longest tick 4us, 682us late; dropped 0
```

Measured on a Raspberry Pi 5 with the media thread's core taken away from it
for 700 us, forty times: without the contract 188 ticks were dropped and about
1200 packets left more than 100 us later than usual. With it no tick was
dropped and about 100 did. Stalls of 3 ms, 120 of them, lost no packet and left
none out of order.

`statusbar-avb-am824-io` and `statusbar-avb-stereo-io`, which have loops of
their own, take the same options and keep the same contract.

### The timers that receive and send for an entity

The timer that drains the stream inputs (`stream_rx.rt_timer`) and the one that
sends the frames held for their departure (`stream_tx.kicker`) keep a contract
as well. Each of their calls does all the work that is due, so a call that was
missed is not made up:

- A call late by a period at the most is made at once.
- A later one is left out, and the next on the schedule does its work.
- A stall of more than a quarter of the presentation offset is reported, with
  what led up to it, and one of more than half counts as a blown contract.

They have no options of their own. A period of 5 us is too short for a
contract: the timer says so and runs without one.

A program with such a timer gets the same contract from
`ptpclient::skip_contract()`, as `statusbar-nanoavb` does.

When the sending timer stands still for so long that the hold is full, the
media thread sends the frames whose departure has passed, so that a new frame
does not go before them.

### When the grandmaster is lost, and when it returns

The bridge follows the PHC and does not ask who disciplines it. While there is
no grandmaster the PHC runs free, the bridge stays healthy and the timer goes
on without a break.

When a grandmaster returns, the PTP daemon may step the PHC. The bridge takes
a step past `step_threshold_ns` (200 us) for a new timeline and learns the PHC
again from `min_samples_for_healthy` readings, 32 ms at the default rate. Until
then a `PtpTimer` has no time to go by: it makes no calls for a cycle and tells
the callback `bridge_epoch_changed` or `bridge_not_healthy`, the latter every
10 ms. It then goes on at the next period boundary of the new time. With the
default settings no cycle is called for about 40 ms. `recovery_count()` counts
this once. The cycles in between are not counted as missed, and with a contract
they are not late and blow nothing.

A smaller step, or a PHC that is slewed, bends the line that the bridge fits,
and the timer goes on.

### FD_TO_CLOCKID

The Linux kernel converts PTP device file descriptors to clock IDs using:
```c
#define FD_TO_CLOCKID(fd) ((~(clockid_t)(fd) << 3) | CLOCKFD)
// where CLOCKFD = 3
```

This allows `clock_gettime()` to read the PTP hardware clock directly.

### Linear Regression Mapping

The PtpTimeBridge maintains a linear mapping between the PHC and
`CLOCK_MONOTONIC_RAW`:
```
ptp_ns = raw_ns * rate + offset
```

The mapping is continuously updated using samples to track clock drift.
`to_raw_ns()` / `from_raw_ns()` are the primary conversions, in the bare
nanoseconds a `realtime::ClockAdapter<GptpClock0, PtpTimeBridge>` gives
their clocks: hold typed time through the adapter, which also reports the
bridge's health and the worst-case accuracy of each conversion. The typed
`to_monotonic()` / `from_monotonic()` pair goes through the RAW↔MONOTONIC
line as well and exists for sleeping.

### Step reports

With `BridgeSamplingParams::step_report_ns` set, the sampler reports each step of the PHC against `CLOCK_MONOTONIC_RAW`
(ptp4l stepping it onto a new grandmaster's time) for a consumer that moves what it fitted against the PHC. A jump of at
least `step_report_ns` from the last sample, at the fitted rate then, is confirmed by the next sample. Reads with a
bracket over a quarter of the threshold are never used, and a sample four or more intervals after the last becomes the
new base. Each step is queued (16) with its size and the PHC's time at the first stepped sample. `step_fd()` (a pipe's
read end) becomes readable, `for_each_step()` reads the steps, and the bridge begins a new epoch so the published line
moves by the step. Two steps within one sampling interval are seen as one (their sum, or none when they cancel), and a
step within a gap of four or more intervals is not reported (the fit's own step threshold still resets it).

