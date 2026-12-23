# Contributing to Xermu

Thanks for looking. Xermu aims to reproduce the original Xbox as measured on
real consoles, so a change is judged by what it does to measured results.

## Before you send a change

- **Build without warnings.** Configure with
  `-DXERMU_WARNINGS_AS_ERRORS=ON`, as CI does, under GCC and Clang. The code
  must also build with MSVC.
- **Run the tests.** Run `ctest -LE known-failure`; see
  [building.md](doc/design/building.md#tests). CI builds and tests every push
  on Linux, Windows, FreeBSD and macOS.
- **Compare against hardware, not against other emulators.** For NV2A work,
  run the affected [nxdk_pgraph_tests](https://github.com/abaire/nxdk_pgraph_tests)
  suites against their golden images. The CPU and GPU push-buffer parsers
  must produce identical images.
- **Speed changes need a measurement.** Give before and after timings on
  the same machine, with the same power state and GPU clock. A change that
  makes the code faster in one spot but not the whole run faster is not
  merged as a speed change.
- **Keep hot paths cheap.** Use no virtual calls and no extra branches per
  instruction, vertex or pixel. Probe optional Vulkan features at run time and
  give each one a fallback.
- **New shader code also compiles as C++.** It goes through the shared
  prelude and gets a conformance test.

## Commits

- Write one change per commit. The subject is `Area: what is now true`, for
  example `NV2A: swizzled render targets stay resident in the surface pool`.
- The body says why, and what was measured. State only what was tested, and
  label anything else as untested or planned.
- When a fact comes from somewhere (a data sheet, a test result, another
  project's documentation), name the source in the commit message.

## Where code may come from

Xermu is GPL-3.0-or-later. The open guest kernel in `oxkrnl/` is
GPL-2.0-or-later, so that projects under that licence can take code back.

| Source | What may be used |
|---|---|
| Your own work | Anything, under the file's licence |
| GPL emulators and kernels (xemu, Cxbx-Reloaded, nxbx, nboxkrnl, ReactOS, Cromwell) | Facts about the hardware or the kernel API, written in your own code; no copied code. The one exception is the nboxkrnl files ported into `oxkrnl/`, which keep their SPDX headers and are listed in [oxkrnl/NOTICE](oxkrnl/NOTICE) |
| Hardware documentation (envytools, nouveau, pbkit) and test suites | Facts, with credit; see [Credits](README.md#credits) |
| Emusyne (PolyForm Noncommercial) | Learning only. Its code is never copied, because the licence is not GPL-compatible. Its separate hardware-research results (CC-BY-4.0) may be used with credit |
| Leaked Microsoft source code or debug symbols | Never, not even to read |

**Console files.** BIOS, MCPX ROM, EEPROM, key and game bytes are never
committed and never quoted. Tests that need them skip when they are absent.

**Game titles.** Naming a game title is fine. Details of anyone's game
collection (paths, counts, dumps) stay out of the repository.

## AI assistance

Much of Xermu's code is written with an AI coding assistant. The project's
author decides the architecture, the scope, and whether a result is right.
The [about page](https://patrickvl.github.io/Xermu/about.html#ai) explains
how this works. AI-assisted contributions follow the same rules as any
other: the contributor is responsible for every line, its provenance and its
tests.

## Licence

By contributing, you agree that your contribution is licensed under the
licence of the files it changes. That is GPL-3.0-or-later for Xermu as a
whole, and GPL-2.0-or-later for files in `oxkrnl/` unless their SPDX header
says otherwise.
