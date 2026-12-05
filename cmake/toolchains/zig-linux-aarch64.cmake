# Cross-compile Xermu for aarch64 Linux (glibc) with zig.  Groundwork for a
# native ARM64 host (doc/design/arm64-host.md): the CPU core's JIT emits x86-64 code
# and is not built for this target; the device, HLE and frontend-core
# libraries and their unit tests are.  With qemu-aarch64 (user mode) on PATH,
# or given as -DXERMU_QEMU_AARCH64=, ctest runs the tests through it; point
# QEMU_LD_PREFIX at an aarch64 glibc root (the binaries link glibc
# dynamically).  Tests that run guest code are labelled needs-cpu-backend.
#
#   cmake -B build/a64 -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/zig-linux-aarch64.cmake \
#         -DXERMU_BUILD_FRONTEND=OFF
#   cmake --build build/a64
#   QEMU_LD_PREFIX=<root> ctest --test-dir build/a64 -LE "known-failure|needs-cpu-backend"
#
# Set ZIG to the zig executable if it is not on PATH.
set(CMAKE_SYSTEM_NAME Linux)
set(CMAKE_SYSTEM_PROCESSOR aarch64)

set(_zig_tools ${CMAKE_CURRENT_LIST_DIR}/../../tools/zig)
set(CMAKE_C_COMPILER   ${_zig_tools}/zig-cc-aarch64-linux)
set(CMAKE_CXX_COMPILER ${_zig_tools}/zig-c++-aarch64-linux)
set(CMAKE_AR           ${_zig_tools}/zig-ar)
set(CMAKE_RANLIB       ${_zig_tools}/zig-ranlib)

find_program(XERMU_QEMU_AARCH64 NAMES qemu-aarch64 qemu-aarch64-static)
if(XERMU_QEMU_AARCH64)
    set(CMAKE_CROSSCOMPILING_EMULATOR ${XERMU_QEMU_AARCH64})
endif()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
