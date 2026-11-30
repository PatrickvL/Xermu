# SPDX-License-Identifier: GPL-2.0-or-later
#
# Cross toolchain for the kernel: clang and lld-link, freestanding i386,
# PE/COFF output (the format of xboxkrnl.exe).  No MSVC, no C runtime.
#
#   cmake -S oxkrnl -B build-oxkrnl -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=oxkrnl/cmake/clang-i386-xbox.cmake
#
# Override the tools with -DXK_CLANG=... -DXK_LLD_LINK=... -DXK_AR=...

set(CMAKE_SYSTEM_NAME Generic)
set(CMAKE_SYSTEM_PROCESSOR i386)
set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
# CMake's internal test projects re-read this file without the cache: pass
# the chosen tools on, or they are searched for again (and maybe not found).
set(CMAKE_TRY_COMPILE_PLATFORM_VARIABLES XK_CLANG XK_LLD_LINK XK_AR)

set(_xk_hints "$ENV{ProgramFiles}/LLVM/bin" "C:/Program Files/LLVM/bin")
set(_xk_versions 21 20 19 18 17 16 15 14)
set(_xk_clang_names clang)
set(_xk_lld_names lld-link)
set(_xk_ar_names llvm-ar llvm-lib)
foreach(v ${_xk_versions})
    list(APPEND _xk_clang_names clang-${v})
    list(APPEND _xk_lld_names lld-link-${v})
    list(APPEND _xk_ar_names llvm-ar-${v})
    list(APPEND _xk_hints "/usr/local/llvm${v}/bin")   # FreeBSD llvmNN packages
endforeach()

find_program(XK_CLANG NAMES ${_xk_clang_names} HINTS ${_xk_hints})
find_program(XK_LLD_LINK NAMES ${_xk_lld_names} HINTS ${_xk_hints})
find_program(XK_AR NAMES ${_xk_ar_names} HINTS ${_xk_hints})
if(NOT XK_CLANG OR NOT XK_LLD_LINK)
    message(FATAL_ERROR "The kernel needs clang and lld-link (found: '${XK_CLANG}', '${XK_LLD_LINK}')")
endif()

set(XK_TARGET i686-pc-windows-msvc)
foreach(lang C CXX ASM)
    set(CMAKE_${lang}_COMPILER "${XK_CLANG}")
    set(CMAKE_${lang}_COMPILER_TARGET ${XK_TARGET})
    # Not every CMake version adds --target for a clang simulating MSVC.
    set(CMAKE_${lang}_FLAGS_INIT "--target=${XK_TARGET}")
endforeach()
set(CMAKE_LINKER "${XK_LLD_LINK}" CACHE FILEPATH "" FORCE)
if(XK_AR)
    set(CMAKE_AR "${XK_AR}" CACHE FILEPATH "" FORCE)
endif()

# The compiler checks link with the host's conventions; skip them.
set(CMAKE_C_COMPILER_WORKS 1)
set(CMAKE_CXX_COMPILER_WORKS 1)
set(CMAKE_ASM_COMPILER_WORKS 1)

set(CMAKE_EXECUTABLE_SUFFIX .exe)
set(CMAKE_C_OUTPUT_EXTENSION .obj)
set(CMAKE_CXX_OUTPUT_EXTENSION .obj)
set(CMAKE_ASM_OUTPUT_EXTENSION .obj)

# Link with lld-link directly.
foreach(lang C CXX ASM)
    set(CMAKE_${lang}_LINK_EXECUTABLE "<CMAKE_LINKER> /nologo <LINK_FLAGS> <OBJECTS> /out:<TARGET> <LINK_LIBRARIES>")
endforeach()
