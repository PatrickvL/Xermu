#!/bin/bash
# ---------------------------------------------------------------------------
# run_gpu_replay.sh <build-dir> -- runs the upstream exceptional-value checks on
# the GPU: the interpreter calls are recorded from the C++ run, replayed through
# vsh_compare.comp.glsl (nv2a_vsh.glsl) on a Vulkan device, and the upstream
# checks run on the GPU results. Every dword that differs from the C++ run is
# reported. The device is the first compute device, or VSH_DEVICE=<index>.
#
# The GPU run takes the machine-wide GPU lock: XERMU_GPU_LOCK, or else
# tools/gpu_lock.py of the Univers repo (~/Git/Univers). Without a lock tool the
# script refuses to run.
# ---------------------------------------------------------------------------
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"
root="$(cd "$here/../.." && pwd)"
build="${1:?usage: run_gpu_replay.sh <build-dir>}"
work="${XERMU_VSH_WORK:-$HOME/.local/share/xermu/vsh-compare}"
mkdir -p "$work"
tests="$build/test_vsh_upstream_exceptional"
[ -x "$tests" ] || { echo "missing $tests (build the target first)" >&2; exit 1; }

lock=()
if [ -n "${XERMU_GPU_LOCK:-}" ]; then
    lock=($XERMU_GPU_LOCK --label vsh-compare --)
elif [ -f "$HOME/Git/Univers/tools/gpu_lock.py" ]; then
    lock=(python3 "$HOME/Git/Univers/tools/gpu_lock.py" --label vsh-compare --)
else
    echo "no GPU lock tool: set XERMU_GPU_LOCK" >&2
    exit 1
fi

VSH_RECORD="$work/jobs.bin" "$tests" > "$work/record.log" 2>&1
glslangValidator -V --target-env vulkan1.2 -I"$root/src/gpu/shaders" -I"$here" \
    "$here/vsh_compare.comp.glsl" -o "$work/vsh_compare.spv" > /dev/null
g++ -std=c++20 -O1 -I"$here" -I"${VULKAN_SDK:-/usr}/include" "$here/vsh_gpu_runner.cpp" \
    -o "$work/vsh_gpu_runner" -lvulkan
"${lock[@]}" "$work/vsh_gpu_runner" "$work/vsh_compare.spv" "$work/jobs.bin" "$work/results.bin"
VSH_REPLAY="$work/results.bin" "$tests" 2> "$work/replay.log" | tail -1
tail -1 "$work/replay.log"
