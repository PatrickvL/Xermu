# nv2a_vsh_cpu tests on the vertex interpreter

`upstream/` is a copy of [abaire/nv2a_vsh_cpu](https://github.com/abaire/nv2a_vsh_cpu)
(commit in `upstream/PROVENANCE`), public domain under the Unlicense
(`upstream/LICENSE`). Its sources and tests are unchanged.

- `vsh_bridge.cpp` replaces the upstream emulator's `nv2a_vsh_emu_execute`,
  `nv2a_vsh_emu_apply` and context-write tracking. Each step is encoded into the
  NV2A transform-program words that `src/gpu/shaders/nv2a_vsh.glsl` decodes, and
  the interpreter (compiled as C++) runs it. Limits of the encoding (one input
  index and one constant index per instruction) are handled by a MOV into a
  temporary first; the count of such splits is printed by the replay.
- `shim/` stands in for Boost.Test (only the macros the upstream tests use).
- `vsh_compare.comp.glsl` and `vsh_gpu_runner.cpp` run the same recorded calls
  on a Vulkan device through the GLSL source; `run_gpu_replay.sh` drives them.

CTest runs the C++ side: `nv2a_vsh_upstream_exceptional` (49 test cases; the
hardware records of `expectations.h`, except the 8 that the upstream test skips as
unverified approximations) and `nv2a_vsh_upstream_operations` (5 cases).

Not in CTest: the GPU replay (it needs a Vulkan device and the GPU lock).

Known differences from the upstream suite (`test/emulator/test_basic.cpp`, not
run by CTest, 3 of 19 cases fail):
- `arl_relative_context_read`, `fog_write_uses_most_significant_masked_component`:
  upstream treats oFog as a four-component register with masked writes. The
  interpreter writes oFog.x only, as measured on Intel hardware (lessons doc,
  fog_tests.cpp, Fog_coord_vec4).
- `r12_reads_output_position`: upstream reads oPos through r12 before the
  program writes it. The interpreter's r12 starts at zero. Whether the draw path
  can set oPos before a program runs is not checked.
