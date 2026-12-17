#!/bin/bash
# ---------------------------------------------------------------------------
# run_gpu_mac_check.sh [jobs] -- mac_check.comp.glsl on the GPU through
# vsh_gpu_runner: <jobs> dispatches (default 256) of 64 x 4096 operand pairs.
# Prints the mismatch count (and the first mismatch). Takes the GPU lock
# XERMU_GPU_LOCK names, if any.
# ---------------------------------------------------------------------------
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
work="${XERMU_VSH_WORK:-$HOME/.local/share/xermu/vsh-compare}"
jobs="${1:-256}"
mkdir -p "$work"
# The GPU lock: XERMU_GPU_LOCK (a command run as "$XERMU_GPU_LOCK -- <cmd>"),
# else none (a machine without other GPU users, e.g. CI).
lock=()
if [ -n "${XERMU_GPU_LOCK:-}" ]; then
    lock=($XERMU_GPU_LOCK --)
else
    echo "run_gpu_mac_check: XERMU_GPU_LOCK unset, running without a GPU lock" >&2
fi
glslangValidator -V --target-env vulkan1.2 -I"$root/src/gpu/shaders" -I"$here" \
    "$here/mac_check.comp.glsl" -o "$work/mac_check.spv" > /dev/null
g++ -std=c++20 -O1 -I"$here" -I"${VULKAN_SDK:-/usr}/include" "$here/vsh_gpu_runner.cpp" \
    -o "$work/vsh_gpu_runner" -lvulkan
python3 -c "
import struct, sys
with open(sys.argv[1], 'wb') as f:
    for j in range(int(sys.argv[2])): f.write(struct.pack('<I', j) + bytes(1480 * 4 - 4))
" "$work/mac_jobs.bin" "$jobs"
"${lock[@]}" "$work/vsh_gpu_runner" "$work/mac_check.spv" "$work/mac_jobs.bin" "$work/mac_results.bin"
python3 -c "
import struct, sys
d = open(sys.argv[1], 'rb').read(); n = len(d) // (872 * 4)
w = struct.unpack_from('<4I', d, (n - 1) * 872 * 4)   # (the result buffer accumulates over the jobs)
bad, first = w[0], w[1:] if w[0] else None
print(f'mac check: {n * 64 * 4096} pairs, {bad} mismatches' + (f'; first {first[0]:08X} {first[1]:08X}' if first else ''))
sys.exit(1 if bad else 0)
" "$work/mac_results.bin"
