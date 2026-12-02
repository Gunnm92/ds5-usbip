#!/usr/bin/env python3
"""End-to-end haptics latency, SteamBox -> AIBox dongle, for one path.

The test signal is a synthetic haptic effect (20 ms bursts of a 160 Hz sine
on channels 3-4), played by pacat into the DualSense sink of SteamBox.
Departure: burst entering the DualSense sink of SteamBox (monitor read by
parec, steambox_monitor.py); the Unraid kernel has no usbmon, and what follows
(ALSA buffer, vhci, libvirtualhid) is common to both paths. Arrival: burst
sent over USB to the DS5Dongle on AIBox (usbmon, usbmon_pulses.py), common to
the RTP and the Moonlight paths. SteamBox shares this container's kernel
clock; the AIBox offset is measured by ssh ping-pong before and after the run.

Run from the code-server container, with the session of the path under test
open (RTP: ds5-usbip-client; Moonlight: moonlight-qt Nonary / ds5-low-latency):
    python3 tests/latency/measure.py --label rtp
"""
import argparse
import json
import re
import math
import os
import statistics
import struct
import subprocess
import sys
import threading
import time

HERE = os.path.dirname(os.path.abspath(__file__))
DOCKER_ENV = dict(os.environ, DOCKER_HOST="tcp://docker-socket-proxy:2375")
for k in ("DOCKER_TLS_VERIFY", "DOCKER_CERT_PATH"):
    DOCKER_ENV.pop(k, None)
STEAMBOX = "SteamBox"
# moonshine-ds test container: its own Pulse server, the test DualSense sink, the burst probe
# (MOONSHINE_DS_PROBE) as departure.
MOONSHINE = "moonshine-test"
MOONSHINE_PULSE = "unix:/run/user/99/moonshine/pulse/native"
MOONSHINE_SINK = "alsa_output.usb-Sony_Interactive_Entertainment_DualSense_Wireless_Controller-00.analog-surround-40"
USER_ENV = ["-u", "99", "-e", "XDG_RUNTIME_DIR=/run/user/99"]
RATE = 48000


def clock_offset(samples=200):
    """AIBox clock minus local clock, from the lowest-RTT ping."""
    p = subprocess.Popen(
        ["ssh", "aibox", "python3 -u -c 'import sys,time\nfor l in sys.stdin: print(repr(time.time()),flush=True)'"],
        stdin=subprocess.PIPE, stdout=subprocess.PIPE, text=True, bufsize=1)
    best = None
    for _ in range(samples):
        t0 = time.time()
        p.stdin.write("x\n")
        p.stdin.flush()
        remote = float(p.stdout.readline())
        t1 = time.time()
        rtt = t1 - t0
        if best is None or rtt < best[1]:
            best = (remote - (t0 + t1) / 2, rtt)
    p.stdin.close()
    p.wait()
    return best


def pulses(count, value, freq=160.0, burst_s=0.020, bed=0, dither=False):
    lead = int(0.5 * RATE)
    width = int(burst_s * RATE)
    off = struct.pack("<hhhh", 0, 0, 0, 0)
    burst = b"".join(
        struct.pack("<hhhh", 0, 0, v, v)
        for v in (int(value * math.sin(2 * math.pi * freq * i / RATE)) for i in range(width)))
    frames = bytearray(off * lead)
    for i in range(count):
        gap = int((0.45 + (i % 5) * 0.013) * RATE)
        frames += burst + off * (gap - width)
    frames += off * lead
    if dither:
        # Alternating ±1 instead of zeros on channels 3-4: inaudible, but never "silence".
        out = bytearray(frames)
        for i in range(len(out) // 8):
            a, b, c3, c4 = struct.unpack_from("<hhhh", out, i * 8)
            if c3 == 0 and c4 == 0:
                v = 1 if i % 2 else -1
                struct.pack_into("<hhhh", out, i * 8, a, b, v, v)
        return bytes(out)
    if bed:
        # Continuous low-level 40 Hz tone under the detection threshold (500): the stream never goes silent.
        out = bytearray(frames)
        for i in range(len(out) // 8):
            v = int(bed * math.sin(2 * math.pi * 40 * i / RATE))
            a, b, c3, c4 = struct.unpack_from("<hhhh", out, i * 8)
            if c3 == 0 and c4 == 0:
                struct.pack_into("<hhhh", out, i * 8, a, b, v, v)
        return bytes(out)
    return bytes(frames)


def dualsense_sink():
    out = subprocess.run(["docker", "exec", *USER_ENV, STEAMBOX, "pactl", "list",
                          "short", "sinks"], env=DOCKER_ENV, capture_output=True,
                         text=True, check=True).stdout
    for line in out.splitlines():
        if "DualSense" in line or "Sony" in line:
            return line.split()[1]
    sys.exit("no DualSense sink in SteamBox (no Moonlight session?)\n" + out)


def start_probe(cmd, script, args, env=None):
    p = subprocess.Popen(cmd + args, stdin=open(script), stdout=subprocess.PIPE,
                         stderr=subprocess.PIPE, text=True, env=env)
    info = []
    ready = threading.Event()

    def watch():
        for line in p.stderr:
            line = line.rstrip()
            info.append(line)
            if line == "READY":
                ready.set()
        ready.set()
    threading.Thread(target=watch, daemon=True).start()
    return p, ready, info


def read_events(p):
    out, _ = p.communicate()
    return [json.loads(l) for l in out.splitlines() if l.startswith("{")]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--label", required=True, help="rtp, moonlight-nonary, moonlight-ll…")
    ap.add_argument("--count", type=int, default=20)
    ap.add_argument("--value", type=int, default=16000)
    ap.add_argument("--bed", type=int, default=0, help="continuous tone under the threshold (e.g. 300): no silence between bursts")
    ap.add_argument("--dither", action="store_true", help="alternating ±1 instead of zeros on channels 3-4")
    ap.add_argument("--out", default=os.path.join(HERE, "results"))
    ap.add_argument("--target", choices=["steambox", "moonshine"], default="steambox",
                    help="moonshine: moonshine-ds test container, departure = Moonshine's burst probe")
    args = ap.parse_args()
    if args.target == "moonshine":
        return main_moonshine(args)

    sink = dualsense_sink()
    off0, rtt0 = clock_offset()
    print(f"sink {sink}; offset AIBox {off0:+.4f} s (rtt {rtt0*1e3:.2f} ms)")

    duration = ["--duration", str(0.5 + args.count * 0.48 + 3.5)]
    sb, sb_ready, sb_info = start_probe(
        ["docker", "exec", "-i", *USER_ENV, STEAMBOX, "python3", "-", "--sink", sink],
        os.path.join(HERE, "steambox_monitor.py"), duration, DOCKER_ENV)
    ab, ab_ready, ab_info = start_probe(
        ["ssh", "aibox", "sudo", "python3", "-"],
        os.path.join(HERE, "usbmon_pulses.py"), duration)
    if not (sb_ready.wait(30) and ab_ready.wait(30)):
        sys.exit("probes not ready: " + " ".join(sb_info + ab_info))
    time.sleep(0.5)

    subprocess.run(["docker", "exec", "-i", *USER_ENV, STEAMBOX, "pacat", "--raw",
                    "-d", sink, "--format=s16le", "--rate=48000", "--channels=4",
                    "--channel-map=front-left,front-right,rear-left,rear-right",
                    "--volume=65536", "--latency-msec=10"],
                   input=pulses(args.count, args.value, bed=args.bed, dither=args.dither), env=DOCKER_ENV, check=True)

    sent = read_events(sb)
    recv = read_events(ab)
    off1, rtt1 = clock_offset()
    return report(args, sent, recv, off0, rtt0, off1, rtt1, sb_info, ab_info)


def report(args, sent, recv, off0, rtt0, off1, rtt1, sb_info, ab_info):
    offset = (off0 + off1) / 2
    print("Unraid:  ", " ".join(sb_info))
    print("AIBox:   ", " ".join(ab_info))
    print(f"offset drift {(off1 - off0)*1e3:+.2f} ms; pulses sent {len(sent)}, "
          f"received {len(recv)}")

    arrivals = [r["t"] - offset for r in recv]
    rows = []
    for s in sent:
        match = [a for a in arrivals if s["t"] - 0.02 <= a <= s["t"] + 0.4]
        rows.append({"sent": s["t"], "latency_ms": (match[0] - s["t"]) * 1e3 if match else None})
    lat = [r["latency_ms"] for r in rows if r["latency_ms"] is not None]
    for i, r in enumerate(rows):
        v = r["latency_ms"]
        print(f"  pulse {i:2d}: " + (f"{v:7.2f} ms" if v is not None else "  lost"))
    result = {"label": args.label, "date": time.strftime("%Y-%m-%dT%H:%M:%S"),
              "offset_s": offset, "rtt_ms": min(rtt0, rtt1) * 1e3,
              "drift_ms": (off1 - off0) * 1e3, "sent": len(sent),
              "received": len(lat), "rows": rows, "aibox_info": ab_info}
    if lat:
        lat_sorted = sorted(lat)
        result.update(min=lat_sorted[0], median=statistics.median(lat),
                      p95=lat_sorted[int(0.95 * (len(lat) - 1))], max=lat_sorted[-1],
                      stdev=statistics.pstdev(lat))
        print(f"{args.label}: min {result['min']:.2f}  median {result['median']:.2f}  "
              f"p95 {result['p95']:.2f}  max {result['max']:.2f}  "
              f"stdev {result['stdev']:.2f} ms  ({len(lat)}/{len(sent)}); "
              f"clock uncertainty ±{result['rtt_ms']/2:.2f} ms")
    os.makedirs(args.out, exist_ok=True)
    path = os.path.join(args.out, f"{args.label}-{time.strftime('%Y%m%d-%H%M%S')}.json")
    with open(path, "w") as f:
        json.dump(result, f, indent=1)
    print("saved", path)


def moonshine_departures(since):
    """Burst starts logged by Moonshine's probe since `since` (unix time)."""
    out = subprocess.run(["docker", "logs", "--since", f"{since:.3f}", MOONSHINE],
                         env=DOCKER_ENV, capture_output=True, text=True).stdout
    out += subprocess.run(["docker", "logs", "--since", f"{since:.3f}", MOONSHINE],
                          env=DOCKER_ENV, capture_output=True, text=True).stderr
    return [{"t": float(m)} for m in re.findall(r"probe burst t=([0-9.]+)", out)]


def main_moonshine(args):
    off0, rtt0 = clock_offset()
    print(f"moonshine sink; offset AIBox {off0:+.4f} s (rtt {rtt0*1e3:.2f} ms)")
    duration = ["--duration", str(0.5 + args.count * 0.48 + 3.5)]
    ab, ab_ready, ab_info = start_probe(
        ["ssh", "aibox", "sudo", "python3", "-"],
        os.path.join(HERE, "usbmon_pulses.py"), duration)
    if not ab_ready.wait(30):
        sys.exit("probe not ready: " + " ".join(ab_info))
    time.sleep(0.5)
    start = time.time()
    subprocess.run(["docker", "exec", "-i", *USER_ENV, "-e", f"PULSE_SERVER={MOONSHINE_PULSE}", MOONSHINE,
                    "pacat", "--raw", "-d", MOONSHINE_SINK, "--format=s16le", "--rate=48000",
                    "--channels=4", "--channel-map=front-left,front-right,rear-left,rear-right",
                    "--volume=65536", "--latency-msec=10"],
                   input=pulses(args.count, args.value, bed=args.bed, dither=args.dither), env=DOCKER_ENV, check=True)
    recv = read_events(ab)
    sent = moonshine_departures(start - 1)
    off1, rtt1 = clock_offset()
    return report(args, sent, recv, off0, rtt0, off1, rtt1, ["moonshine probe"], ab_info)


if __name__ == "__main__":
    main()
