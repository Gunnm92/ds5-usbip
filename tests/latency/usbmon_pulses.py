#!/usr/bin/env python3
"""Pulse probe on a Sony USB audio device, runs as root with usbmon loaded.

Used at both ends of the haptics path:
- departure, on the Unraid kernel (privileged throwaway container): the
  USB/IP DualSense on vhci, fed by snd-usb-audio, before libvirtualhid;
- arrival, on AIBox: the DS5Dongle, fed by PipeWire (RTP path) or by
  moonlight-qt in ALSA direct (Moonlight path).

Reads the binary usbmon interface of the device's bus and prints the instant
each pulse goes over USB: first frame with |ch3| or |ch4| above the threshold
after a silence. The instant is taken from the URB completion, minus the
frames that follow it in the URB (48 kHz), so it does not depend on how deep
the player queues URBs.

Output: one JSON line per pulse on stdout; "READY" on stderr once listening.
Usage: ssh aibox sudo python3 - --duration 14 < usbmon_pulses.py
"""
import argparse
import array
import ctypes
import glob
import json
import os
import re
import struct
import sys
import time

MON_IOCX_GETX = 0x4018920A  # _IOW(0x92, 10, struct mon_bin_get)
HDR = struct.Struct("<QBBBBHccqiiII8siiII")  # struct mon_bin_hdr, 64 bytes
FORMATS = {"S16_LE": (2, "<h"), "S32_LE": (4, "<i"), "S24_3LE": (3, None)}
SILENCE_S = 0.1


class MonGet(ctypes.Structure):
    _fields_ = [("hdr", ctypes.c_void_p), ("data", ctypes.c_void_p),
                ("alloc", ctypes.c_size_t)]


def find_device():
    for dev in sorted(glob.glob("/sys/bus/usb/devices/*")):
        try:
            if open(dev + "/idVendor").read().strip() != "054c":
                continue
            bus = int(open(dev + "/busnum").read())
            num = int(open(dev + "/devnum").read())
            prod = open(dev + "/idProduct").read().strip()
            return bus, num, prod
        except OSError:
            continue
    sys.exit("no Sony USB device (DualSense off, or no Moonlight session?)")


def playback_format():
    """(format, channels) of the running playback altset of the Sony card."""
    for path in glob.glob("/proc/asound/card*/stream0"):
        text = open(path).read()
        if "Sony" not in text and "DualSense" not in text:
            continue
        pb = text.split("Playback:", 1)[1].split("Capture:", 1)[0]
        running = re.search(r"Status: Running.*?Altset = (\d+)", pb, re.S)
        alts = re.findall(r"Altset (\d+)\s+Format: (\S+)\s+Channels: (\d+)", pb)
        for alt, fmt, ch in alts:
            if running is None or alt == running.group(1):
                return fmt, int(ch), running is not None
    return "S16_LE", 4, False


def samples(data, fmt, channels, chans):
    if fmt == "S16_LE":
        arr = array.array("h")
        arr.frombytes(data[:len(data) - len(data) % 2])
        n = len(arr) // channels
        cols = [arr[c::channels] for c in chans]
        for i in range(n):
            yield i, max(abs(col[i]) for col in cols), n
        return
    width, code = FORMATS[fmt]
    frame = width * channels
    n = len(data) // frame
    for i in range(n):
        base = i * frame
        peak = 0
        for c in chans:
            off = base + c * width
            if code:
                v = struct.unpack_from(code, data, off)[0]
                if width == 4:
                    v >>= 16
            else:
                v = int.from_bytes(data[off:off + 3], "little", signed=True) >> 8
            peak = max(peak, abs(v))
        yield i, peak, n


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--duration", type=float, default=14.0)
    ap.add_argument("--threshold", type=int, default=500)
    args = ap.parse_args()

    bus, devnum, prod = find_device()
    fmt, channels, running = playback_format()
    chans = [2, 3] if channels >= 4 else list(range(channels))
    print(json.dumps({"bus": bus, "dev": devnum, "product": prod, "format": fmt,
                      "channels": channels, "running": running}),
          file=sys.stderr, flush=True)

    dev_path = "/dev/usbmon%d" % bus
    if not os.path.exists(dev_path):
        os.system("modprobe usbmon 2>/dev/null")
    if not os.path.exists(dev_path):  # container: create the node from sysfs
        major_minor = open("/sys/class/usbmon/usbmon%d/dev" % bus).read().strip()
        major, minor = map(int, major_minor.split(":"))
        os.mknod(dev_path, 0o600 | 0o020000, os.makedev(major, minor))
    fd = os.open(dev_path, os.O_RDONLY)
    libc = ctypes.CDLL(None, use_errno=True)
    hdr = ctypes.create_string_buffer(64)
    data = ctypes.create_string_buffer(1 << 16)
    arg = MonGet(ctypes.addressof(hdr), ctypes.addressof(data), len(data))
    print("READY", file=sys.stderr, flush=True)

    pending = {}  # urb id -> (frame index of onset, frames in URB, peak)
    loud_until = 0.0  # last time a loud frame was seen (completion clock)
    urbs = 0
    end = time.time() + args.duration
    while time.time() < end:
        if libc.ioctl(fd, MON_IOCX_GETX, ctypes.byref(arg)) < 0:
            continue
        (uid, typ, xfer, ep, dev, _bus, _fs, flag_data, ts_sec, ts_usec,
         status, _len_urb, len_cap, _setup, _iv, _sf, _xf, ndesc) = HDR.unpack(hdr.raw)
        if dev != devnum or xfer != 0 or ep & 0x80:
            continue
        t = ts_sec + ts_usec / 1e6
        if typ == ord("S"):
            urbs += 1
            if flag_data != b"\x00" or len_cap == 0:
                continue
            onset = None
            peak_max = 0
            nframes = 0
            # ISO: the captured data starts with ndesc 16-byte descriptors.
            payload = ctypes.string_at(ctypes.addressof(data) + 16 * ndesc,
                                      max(0, min(len_cap, len(data)) - 16 * ndesc))
            for i, peak, n in samples(payload, fmt, channels, chans):
                nframes = n
                if peak > args.threshold:
                    peak_max = max(peak_max, peak)
                    if onset is None:
                        onset = i
            if onset is not None:
                pending[uid] = (onset, nframes, peak_max)
        elif typ == ord("C") and uid in pending:
            onset, nframes, peak = pending.pop(uid)
            t_onset = t - (nframes - onset) / 48000.0
            if t_onset - loud_until > SILENCE_S:
                print(json.dumps({"t": t_onset, "peak": peak, "frames": nframes}),
                      flush=True)
            loud_until = t
    print(json.dumps({"iso_out_urbs": urbs}), file=sys.stderr, flush=True)


if __name__ == "__main__":
    main()
