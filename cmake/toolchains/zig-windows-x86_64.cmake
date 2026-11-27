# Cross-compile Xermu for x86-64 Windows (MinGW ABI) with zig, and run the
# tests under Wine.  This exercises the Windows fault handler and the
# fixed-address fastmem window (Wine has no VirtualAlloc2 placeholders).
#
#   cmake -B build-win -DCMAKE_TOOLCHAIN_FILE=cmake/toolchains/zig-windows-x86_64.cmake \
#         -DXERMU_BUILD_FRONTEND=OFF
#   cmake --build build-win && ctest --test-dir build-win
#
# Set ZIG to the zig executable if it is not on PATH.
set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

set(_zig_tools ${CMAKE_CURRENT_LIST_DIR}/../../tools/zig)
set(CMAKE_C_COMPILER   ${_zig_tools}/zig-cc)
set(CMAKE_CXX_COMPILER ${_zig_tools}/zig-c++)
set(CMAKE_AR           ${_zig_tools}/zig-ar)
set(CMAKE_RANLIB       ${_zig_tools}/zig-ranlib)

find_program(XERMU_WINE NAMES wine64 wine)
if(XERMU_WINE)
    set(CMAKE_CROSSCOMPILING_EMULATOR ${XERMU_WINE})
endif()

set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
