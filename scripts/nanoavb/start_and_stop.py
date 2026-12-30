#!/usr/bin/env python3
# Copyright 2026 Jeff Koftinoff <jeff.koftinoff@statusbar.com>
# SPDX-License-Identifier: MIT
"""Starts statusbar-nanoavb, waits for its loops, and stops it.

Usage: start_and_stop.py <statusbar-nanoavb>

It is given an interface that does not exist and the system clock, so the whole
start runs with no network and no rights: each socket fails to open, which the
program reports and carries on from.
"""

import os
import pty
import select
import signal
import subprocess
import sys
import time

LONGEST_WAIT_S = 60.0
ARGS = [
    "--no-default-config",
    "--interface=nosuchif0",
    "--ptp.driver=system",
    "--ptp.cpu=0",
    "--ptp.no-rt",
    "--ptp.no-mlock",
]


def read_output(terminal, wanted=None):
    """What the program prints, up to `wanted`, its end, or the longest wait."""
    text = ""
    deadline = time.monotonic() + LONGEST_WAIT_S
    while time.monotonic() < deadline and (wanted is None or wanted not in text):
        if not select.select([terminal], [], [], 0.5)[0]:
            continue
        try:
            chunk = os.read(terminal, 4096)
        except OSError:  # how Linux says that the other end has closed
            break
        if not chunk:
            break
        text += chunk.decode(errors="replace")
    return text


def main():
    # On a terminal the program's lines come out as they are printed.
    ours, theirs = pty.openpty()
    program = subprocess.Popen(
        [sys.argv[1], *ARGS], stdin=subprocess.DEVNULL, stdout=theirs, stderr=theirs
    )
    os.close(theirs)
    status = None
    try:
        text = read_output(ours, "Starting loops")
        started = "Starting loops" in text
        if started:
            program.send_signal(signal.SIGTERM)
            text += read_output(ours)
        status = program.wait(LONGEST_WAIT_S)
    except subprocess.TimeoutExpired:
        pass
    finally:
        if program.poll() is None:
            program.kill()
            program.wait()
    print(text)
    print(f"loops started: {started}, exit status: {status}")
    return 0 if started and status == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
