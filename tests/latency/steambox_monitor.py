#!/usr/bin/env python3
"""Departure probe, runs inside SteamBox as the PipeWire user.

Reads the monitor of the DualSense sink with parec (2 ms latency) and prints
the instant each burst enters the sink: first frame with |ch3| or |ch4| above
the threshold after a silence, dated at read time minus the frames read after
it. The part that follows (ALSA buffer, vhci, libvirtualhid) is common to the
RTP and Moonlight paths. No usbmon needed on the Unraid kernel.

Output: one JSON line per burst on stdout; "READY" on stderr once reading.
Usage: docker exec -i -u 99 -e XDG_RUNTIME_DIR=/run/user/99 SteamBox \
           python3 - --sink <sink> --duration 14 < steambox_monitor.py
"""
import argparse
import array
import json
import os
import subprocess
import sys
import time

RATE = 48000
CHANNELS = 4
SILENCE_S = 0.1


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--sink", required=True)
    ap.add_argument("--duration", type=float, default=14.0)
    ap.add_argument("--threshold", type=int, default=500)
    args = ap.parse_args()

    p = subprocess.Popen(
        ["parec", "-d", args.sink + ".monitor", "--raw", "--format=s16le",
         "--rate=%d" % RATE, "--channels=%d" % CHANNELS, "--latency-msec=2"],
        stdout=subprocess.PIPE)
    fd = p.stdout.fileno()
    frame_bytes = 2 * CHANNELS
    pending = b""
    loud_until = 0.0
    frames_total = 0
    ready = False
    end = time.time() + args.duration
    while time.time() < end:
        chunk = os.read(fd, 4096)
        now = time.time()
        if not chunk:
            break
        if not ready:
            print("READY", file=sys.stderr, flush=True)
            ready = True
        data = pending + chunk
        usable = len(data) - len(data) % frame_bytes
        pending = data[usable:]
        arr = array.array("h")
        arr.frombytes(data[:usable])
        n = len(arr) // CHANNELS
        frames_total += n
        c3, c4 = arr[2::CHANNELS], arr[3::CHANNELS]
        for i in range(n):
            if abs(c3[i]) > args.threshold or abs(c4[i]) > args.threshold:
                t = now - (n - i) / RATE
                if t - loud_until > SILENCE_S:
                    print(json.dumps({"t": t, "peak": max(abs(c3[i]), abs(c4[i]))}),
                          flush=True)
                loud_until = t
    p.terminate()
    print(json.dumps({"monitor_frames": frames_total}), file=sys.stderr, flush=True)


if __name__ == "__main__":
    main()
