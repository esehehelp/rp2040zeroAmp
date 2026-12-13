#!/usr/bin/env bash
# Configure and build the firmware.
#
# Uses PICO_SDK_PATH / PICO_TOOLCHAIN_PATH from the environment when set.
# Otherwise falls back to the pico-sdk, GCC, pioasm, picotool and Python that
# the Arduino-Pico core (rp2040:rp2040) installs under ~/.arduino15.
#
# Extra arguments are passed to the CMake configure step, e.g.
#   ./build.sh -DAMP_SWAP_CHANNELS=ON
set -euo pipefail

here="$(cd "$(dirname "$0")" && pwd)"
build="$here/build"

latest() { ls -d "$1"/*/ 2>/dev/null | sort -V | tail -n 1 | sed 's:/$::'; }

args=()
pkg="$HOME/.arduino15/packages/rp2040"

if [[ -z "${PICO_SDK_PATH:-}" ]]; then
    core="$(latest "$pkg/hardware/rp2040")"
    if [[ -z "$core" || ! -d "$core/pico-sdk" ]]; then
        echo "PICO_SDK_PATH is not set and no Arduino-Pico core was found in $pkg" >&2
        exit 1
    fi
    export PICO_SDK_PATH="$core/pico-sdk"
fi

if [[ -z "${PICO_TOOLCHAIN_PATH:-}" ]] && ! command -v arm-none-eabi-gcc >/dev/null; then
    gcc_dir="$(latest "$pkg/tools/pqt-gcc")"
    [[ -n "$gcc_dir" ]] && export PICO_TOOLCHAIN_PATH="$gcc_dir"
fi

for tool in pioasm picotool; do
    dir="$(latest "$pkg/tools/pqt-$tool")"
    if [[ -n "$dir" && -x "$dir/$tool" ]]; then
        var="$(echo "$tool" | tr '[:lower:]' '[:upper:]')_BIN"
        args+=("-D$var=$dir/$tool")
    fi
done

py_dir="$(latest "$pkg/tools/pqt-python3")"
if [[ -n "$py_dir" && -x "$py_dir/python3" ]]; then
    args+=("-DPython3_EXECUTABLE=$py_dir/python3")
fi

cmake -S "$here" -B "$build" -DCMAKE_BUILD_TYPE=Release "${args[@]}" "$@"
cmake --build "$build" --parallel

echo
echo "Built: $build/rp2040zero_amp.uf2"
