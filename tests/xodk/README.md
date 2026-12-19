# XODK's GP effects program

`effects.out` is the GP DSP program of [XODK](https://github.com/kooscode/xodk)
(commit 36e8fca4, `src/audio/dsp/effects.out`, the dsp56300-asm 1.0.0 output of
`effects.a56`, `effect_routines.a56` and `reverb.a56`), MIT, "XODK
contributors" (`LICENSE`). It is unchanged.

`effects_cases.txt` holds the configuration words XODK's driver design code
makes for each case (see its header), the output hash of XODK's
`tools/dsp_frame_runner` for the same scenario, this model's cycles and the
console's measured cost.

CTest `apu_gp_effects` (`src/tests/test_apu_gp_effects.cpp`) runs the cases.
With `--runner SCENARIO` the test binary stands in for `dsp_frame_runner`, so
XODK's `tests/apu_effects_host` checks the model's output against XODK's
reference models (35 checks, all equal on 2026-12-19).
With `--emit DIR` it writes the cases as `dsp_frame_runner` scenarios.
