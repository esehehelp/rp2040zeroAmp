#!/usr/bin/env bash
# Flash build/rp2040zero_amp.uf2.
#
# If the board is already running this firmware it is asked to reboot into the
# bootloader first. Otherwise hold BOOT while plugging it in (or while tapping
# RESET) so that it shows up as "RP2 Boot".
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
uf2="$here/build/rp2040zero_amp.uf2"
[[ -f "$uf2" ]] || { echo "$uf2 not found, run ./build.sh first" >&2; exit 1; }

picotool="$(command -v picotool || true)"
if [[ -z "$picotool" ]]; then
    picotool="$(ls -d "$HOME"/.arduino15/packages/rp2040/tools/pqt-picotool/*/picotool 2>/dev/null | sort -V | tail -n 1)"
fi
[[ -x "$picotool" ]] || { echo "picotool not found" >&2; exit 1; }

in_bootsel() { lsusb -d 2e8a:0003 >/dev/null 2>&1; }

if ! in_bootsel; then
    "$here/tools/ampctl.py" bootsel || true
    for _ in $(seq 50); do
        in_bootsel && break
        sleep 0.1
    done
fi
in_bootsel || { echo "no RP2040 in BOOTSEL mode found" >&2; exit 1; }
sleep 0.5

"$picotool" load -v -x "$uf2"
