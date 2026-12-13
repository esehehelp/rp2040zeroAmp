#!/usr/bin/env -S uv run --script
# /// script
# requires-python = ">=3.9"
# dependencies = ["pyusb"]
# ///
"""Talk to the rp2040zeroAmp firmware over its vendor control requests.

    ampctl.py stats     print the buffer / feedback statistics once
    ampctl.py watch     print them every half second
    ampctl.py monitor   print a line (and ring the terminal bell) every time the
                        board drops off USB or resets, with the cause
    ampctl.py bootsel   reboot into the UF2 bootloader (for flashing)
    ampctl.py clocks off|on
                        freeze / resume BCK, WS and DIN (noise diagnostics)
    ampctl.py tone left|right|both|off [--level DB]
                        1 kHz test tone from the firmware itself, ignoring the
                        host audio and volume (default level -30 dBFS)
    ampctl.py swap on|off
                        exchange left and right on the way to the DAC
    ampctl.py offset N  add N (0..16384) to every DAC code, to keep quiet
                        passages away from the PT8211's zero crossing
    ampctl.py dither on|off
                        dither the volume control
"""

import argparse
import struct
import sys
import time

import usb.core
import usb.util

REQ_STATS = 0x01
REQ_BOOTSEL = 0x02
REQ_CLOCKS = 0x03
REQ_TONE = 0x04
REQ_SWAP = 0x05
REQ_OFFSET = 0x06
REQ_DITHER = 0x07

TONE_CHANNELS = {"off": 0, "left": 1, "right": 2, "both": 3}

IN_VENDOR_DEVICE = 0xC0
OUT_VENDOR_DEVICE = 0x40

STATS_FORMAT = "<8I3h3B3B2H2B5IHBBH"
HOST_OS = ["unknown", "Linux", "macOS", "Windows"]


def find_device(vid, pid):
    dev = usb.core.find(idVendor=vid, idProduct=pid)
    if dev is None:
        sys.exit(f"no device {vid:04x}:{pid:04x} found")
    return dev


def read_stats(dev, timeout=1000):
    raw = bytes(dev.ctrl_transfer(IN_VENDOR_DEVICE, REQ_STATS, 0, 0, struct.calcsize(STATS_FORMAT), timeout=timeout))
    f = struct.unpack(STATS_FORMAT, raw)
    return {
        "version": f[0],
        "level": f[1],
        "level_avg": f[2] / 256,
        "feedback_hz": f[3] / 65536 * 1000,
        "underruns": f[4],
        "overruns": f[5],
        "rx_packets": f[6],
        "rx_frames": f[7],
        "volume_db": [v / 256 for v in f[8:11]],
        "mute": list(f[11:14]),
        "streaming": bool(f[14]),
        "primed": bool(f[15]),
        "host_os": HOST_OS[f[16]] if f[16] < len(HOST_OS) else str(f[16]),
        "peak": list(f[17:19]),
        "tone": next(k for k, v in TONE_CHANNELS.items() if v == f[19]),
        "swapped": bool(f[20]),
        "uptime_s": f[21] / 1000,
        "boot_count": f[22],
        "boot_reason": f[23],
        "last_panic": f[24],
        "last_fault_pc": f[25],
        "dc_offset": f[26],
        "dither": bool(f[27]),
        "oversample": f[28],
        "isr_us_max": f[29],
    }


def format_stats(s):
    vol = "/".join(f"{v:.0f}" for v in s["volume_db"])
    mute = "".join("M" if m else "-" for m in s["mute"])
    return (
        f"stream={'on ' if s['streaming'] else 'off'} primed={int(s['primed'])} "
        f"level={s['level']:4d} avg={s['level_avg']:7.2f} fb={s['feedback_hz']:9.2f} Hz "
        f"under={s['underruns']} over={s['overruns']} "
        f"pkts={s['rx_packets']} frames={s['rx_frames']} "
        f"vol(m/l/r)={vol} dB mute={mute} host={s['host_os']} "
        f"in_peak(l/r)={s['peak'][0]}/{s['peak'][1]} tone={s['tone']} swap={int(s['swapped'])} "
        f"offset={s['dc_offset']} dither={int(s['dither'])} x{s['oversample']} isr={s['isr_us_max']}us "
        f"up={s['uptime_s']:.1f}s boots={s['boot_count']} "
        f"reset={'watchdog' if s['boot_reason'] else 'power-on'} "
        f"panic={s['last_panic']:#x} fault_pc={s['last_fault_pc']:#x}"
    )


def monitor(vid, pid):
    """Reports USB drop-outs and resets as they happen. Meant for tap tests."""
    last = None
    lost = True
    print("watching; Ctrl-C to stop", flush=True)
    try:
        while True:
            now = time.strftime("%H:%M:%S")
            try:
                dev = usb.core.find(idVendor=vid, idProduct=pid)
                if dev is None:
                    raise OSError("not on the bus")
                cur = read_stats(dev, timeout=300)
                usb.util.dispose_resources(dev)
            except (usb.core.USBError, OSError):
                if not lost:
                    print(f"\a{now}  DROPPED off USB", flush=True)
                lost = True
            else:
                if lost:
                    if last is None:
                        what = "connected"
                    elif cur["uptime_s"] >= last["uptime_s"]:
                        what = "back: USB link dropped, MCU kept running"
                    elif cur["boot_reason"] == 0:
                        what = "back: MCU was RESET by power loss / brown-out"
                    else:
                        what = (f"back: MCU was reset by the watchdog (firmware) "
                                f"panic={cur['last_panic']:#x} fault_pc={cur['last_fault_pc']:#x}")
                    print(f"{now}  {what}  (up {cur['uptime_s']:.1f}s)", flush=True)
                last = cur
                lost = False
            time.sleep(0.2)
    except KeyboardInterrupt:
        pass


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("command", choices=["stats", "watch", "monitor", "bootsel", "clocks", "tone", "swap", "offset", "dither"])
    parser.add_argument("state", nargs="?",
                        help="argument of the command: on, off, left, right, both, or a number for offset")
    parser.add_argument("--level", type=float, default=-30.0, help="tone level in dBFS (default -30)")
    parser.add_argument("--vid", type=lambda x: int(x, 16), default=0x2E8A)
    parser.add_argument("--pid", type=lambda x: int(x, 16), default=0x1F50)
    args = parser.parse_args()

    if args.command == "monitor":
        monitor(args.vid, args.pid)
        return

    dev = find_device(args.vid, args.pid)

    if args.command == "stats":
        print(format_stats(read_stats(dev)))
    elif args.command == "watch":
        try:
            while True:
                print(format_stats(read_stats(dev)), flush=True)
                time.sleep(0.5)
        except KeyboardInterrupt:
            pass
    elif args.command == "offset":
        if args.state is None or not args.state.isdigit() or int(args.state) > 16384:
            parser.error("offset needs a number from 0 to 16384")
        dev.ctrl_transfer(OUT_VENDOR_DEVICE, REQ_OFFSET, int(args.state), 0, None)
        print(f"DC offset {args.state}")
    elif args.command in ("clocks", "swap", "dither"):
        if args.state not in ("on", "off"):
            parser.error(f"{args.command} needs on or off")
        request = {"clocks": REQ_CLOCKS, "swap": REQ_SWAP, "dither": REQ_DITHER}[args.command]
        dev.ctrl_transfer(OUT_VENDOR_DEVICE, request, 1 if args.state == "on" else 0, 0, None)
        print(f"{args.command} {args.state}")
    elif args.command == "tone":
        if args.state not in TONE_CHANNELS:
            parser.error("tone needs left, right, both or off")
        level = min(96, max(0, round(-args.level)))
        dev.ctrl_transfer(OUT_VENDOR_DEVICE, REQ_TONE, TONE_CHANNELS[args.state], level, None)
        print(f"tone {args.state}" + ("" if args.state == "off" else f" at -{level} dBFS"))
    elif args.command == "bootsel":
        try:
            dev.ctrl_transfer(OUT_VENDOR_DEVICE, REQ_BOOTSEL, 0, 0, None)
        except usb.core.USBError:
            pass  # the device may drop off the bus before the transfer is reported
        print("rebooting into the bootloader")


if __name__ == "__main__":
    main()
