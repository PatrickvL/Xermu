# SPDX-License-Identifier: GPL-2.0-or-later
#
# The open Xbox kernel: a freestanding i386 replacement for xboxkrnl.exe.
# Standalone project, independent of the rest of Xermu:
#
#   cmake -S oxkrnl -B build-oxkrnl -G Ninja \
#         -DCMAKE_TOOLCHAIN_FILE=oxkrnl/cmake/clang-i386-xbox.cmake
#   cmake --build build-oxkrnl        # -> build-oxkrnl/xboxkrnl.exe
#
# See doc/design/oxkrnl.md.
cmake_minimum_required(VERSION 3.20)

if(NOT CMAKE_TOOLCHAIN_FILE)
    set(CMAKE_TOOLCHAIN_FILE "${CMAKE_CURRENT_LIST_DIR}/cmake/clang-i386-xbox.cmake")
endif()
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

project(xboxkrnl VERSION 0.1 LANGUAGES C CXX ASM)

# Header dependencies: CMake does not ask a clang that targets the MSVC ABI
# on the Generic platform for them.
foreach(lang C CXX ASM)
    set(CMAKE_DEPFILE_FLAGS_${lang} "-MD -MT <DEP_TARGET> -MF <DEP_FILE>")
    set(CMAKE_${lang}_DEPFILE_FORMAT gcc)
endforeach()

set(XK_SOURCES
    src/apc.cpp
    src/av.cpp
    src/av_encoder.cpp
    src/av_options.cpp
    src/clock.cpp
    src/debug.cpp
    src/dispatch.cpp
    src/ex.cpp
    src/ex_misc.cpp
    src/ex_rwlock.cpp
    src/hal.cpp
    src/interrupt.cpp
    src/io/ata.cpp
    src/io/build_request.cpp
    src/io/atapi.cpp
    src/io/cdrom.cpp
    src/io/device_queue.cpp
    src/io/fatx.cpp
    src/io/file.cpp
    src/io/hdd.cpp
    src/io/idex.cpp
    src/io/io.cpp
    src/io/iop.cpp
    src/io/nt_file.cpp
    src/io/raw.cpp
    src/io/start_packet.cpp
    src/io/xdvdfs.cpp
    src/ki.cpp
    src/main.cpp
    src/misc.cpp
    src/mm.cpp
    src/nt.cpp
    src/ob/nt_objects.cpp
    src/ob/ob.cpp
    src/ob/obp.cpp
    src/ob.cpp
    src/phy.cpp
    src/ps.cpp
    src/queue.cpp
    src/reboot.cpp
    src/rt.cpp
    src/rtl.cpp
    src/rtl_convert.cpp
    src/rtl_strings.cpp
    src/rtl_time.cpp
    src/rtl_walk.cpp
    src/seh.cpp
    src/selftest.cpp
    src/smbus.cpp
    src/thread.cpp
    src/trace.cpp
    src/vad_tree.cpp
    src/vm.cpp
    src/wait.cpp
    src/xc.cpp
    src/xc_crypt.cpp
    src/xc_rc4.cpp
    src/xc_vector.cpp
    src/xbe.cpp
)
set(XK_ASM_SOURCES
    src/divide.S
    src/entry.S
    src/isr.S
    src/seh.S
    src/swap.S
    src/trace.S
)

# Exports: the .def file and the stubs, from the table and the sources' marks.
set(XK_TABLE ${CMAKE_CURRENT_SOURCE_DIR}/include/xboxkrnl/exports.inc)
set(XK_DEF ${CMAKE_CURRENT_BINARY_DIR}/xboxkrnl.def)
set(XK_STUBS ${CMAKE_CURRENT_BINARY_DIR}/exports_stubs.S)
set(XK_SOURCE_LIST ${CMAKE_CURRENT_BINARY_DIR}/export_sources.txt)
set(_abs_sources "")
foreach(s ${XK_SOURCES})
    list(APPEND _abs_sources ${CMAKE_CURRENT_SOURCE_DIR}/${s})
endforeach()
string(REPLACE ";" "\n" _source_lines "${_abs_sources}")
file(WRITE ${XK_SOURCE_LIST}.in "${_source_lines}\n")
configure_file(${XK_SOURCE_LIST}.in ${XK_SOURCE_LIST} COPYONLY)
add_custom_command(
    OUTPUT ${XK_DEF} ${XK_STUBS}
    COMMAND ${CMAKE_COMMAND} -DTABLE=${XK_TABLE} -DSOURCE_LIST=${XK_SOURCE_LIST}
            -DDEF=${XK_DEF} -DSTUBS=${XK_STUBS}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_exports.cmake
    DEPENDS ${XK_TABLE} ${_abs_sources} ${XK_SOURCE_LIST} ${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_exports.cmake
    COMMENT "Generating the xboxkrnl export table"
    VERBATIM)

add_executable(xboxkrnl ${XK_SOURCES} ${XK_ASM_SOURCES} ${XK_STUBS})
set_target_properties(xboxkrnl PROPERTIES OUTPUT_NAME xboxkrnl SUFFIX .exe LINK_DEPENDS ${XK_DEF}
                                          CXX_STANDARD 20 CXX_STANDARD_REQUIRED ON CXX_EXTENSIONS OFF)
target_include_directories(xboxkrnl PRIVATE include src src/compat)

# Freestanding, no floating point or SIMD in the kernel (titles own the
# FPU/SSE state), no exceptions, no stack probes, no stack protector.
target_compile_options(xboxkrnl PRIVATE
    -ffreestanding -nostdlibinc -fno-stack-protector -mno-stack-arg-probe
    -march=pentium3 -mno-mmx -mno-sse -mno-sse2
    -fno-asynchronous-unwind-tables -fno-unwind-tables
    $<$<COMPILE_LANGUAGE:CXX>:-Wno-deprecated-volatile>
    $<$<COMPILE_LANGUAGE:CXX>:-fno-exceptions -fno-rtti -fno-threadsafe-statics>
    $<$<NOT:$<COMPILE_LANGUAGE:ASM>>:-Wall -Wextra -Wno-unused-parameter>
    $<$<NOT:$<COMPILE_LANGUAGE:ASM>>:-O2>)
set_source_files_properties(src/rt.cpp PROPERTIES COMPILE_OPTIONS -fno-builtin)
# The call-stack exports walk EBP frames: their own functions need them.
set_source_files_properties(src/rtl_convert.cpp src/rtl_walk.cpp PROPERTIES COMPILE_OPTIONS -fno-omit-frame-pointer)
# Ported nboxkrnl sources keep their code as it is.
set_source_files_properties(src/ob/nt_objects.cpp src/ob/ob.cpp src/ob/obp.cpp src/ex_rwlock.cpp
                            src/io/io.cpp src/io/iop.cpp src/io/file.cpp src/io/hdd.cpp src/io/raw.cpp
                            PROPERTIES COMPILE_OPTIONS "-Wno-sign-compare;-Wno-unused-variable")

# Cold code (set-up, self-test, crypto set-up, device options, object and
# file-system paths dominated by device time): size-optimised.
set_property(SOURCE
    src/av.cpp src/av_encoder.cpp src/av_options.cpp src/debug.cpp src/ex_misc.cpp src/hal.cpp
    src/io/build_request.cpp src/io/cdrom.cpp src/io/device_queue.cpp src/io/fatx.cpp src/io/file.cpp src/io/hdd.cpp
    src/io/io.cpp src/io/iop.cpp src/io/nt_file.cpp src/io/raw.cpp src/io/start_packet.cpp src/io/xdvdfs.cpp
    src/io/ata.cpp src/io/atapi.cpp src/io/idex.cpp
    src/main.cpp src/misc.cpp src/nt.cpp src/ob/nt_objects.cpp src/ob/ob.cpp src/ob/obp.cpp src/ob.cpp src/phy.cpp
    src/reboot.cpp src/rtl_convert.cpp src/rtl_strings.cpp src/rtl_time.cpp src/rtl_walk.cpp src/seh.cpp
    src/selftest.cpp src/smbus.cpp src/trace.cpp src/vad_tree.cpp src/xc.cpp src/xc_crypt.cpp src/xc_rc4.cpp
    src/xc_vector.cpp src/xbe.cpp
    APPEND PROPERTY COMPILE_OPTIONS -Os)

# The image: base 0x80010000, no relocations, native subsystem, exports by
# ordinal only, reproducible.
target_link_options(xboxkrnl PRIVATE
    /machine:x86 /base:0x80010000 /fixed /dynamicbase:no /subsystem:native
    /entry:KernelEntry /nodefaultlib /safeseh:no /noimplib /Brepro /opt:ref
    /def:${XK_DEF} /map:${CMAKE_CURRENT_BINARY_DIR}/xboxkrnl.map)   # the map: kernel addresses in logs to functions

install(TARGETS xboxkrnl RUNTIME DESTINATION .)
