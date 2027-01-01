cmake_minimum_required(VERSION 3.21)

# macOS: the JIT emits x86-64 code, so Xermu is an x86-64 program on every
# Mac (Apple silicon runs it under Rosetta 2), also when built on an arm64
# Mac.  macOS 12 is what the bundled MoltenVK needs.  Set before project();
# a parent project's choice (Xermu as a subdirectory) is left alone.
if(CMAKE_HOST_SYSTEM_NAME STREQUAL "Darwin" OR CMAKE_SYSTEM_NAME STREQUAL "Darwin")
    if(NOT DEFINED CMAKE_OSX_ARCHITECTURES)
        set(CMAKE_OSX_ARCHITECTURES x86_64 CACHE STRING "macOS architectures (Xermu: x86_64 only)")
    endif()
    if(NOT DEFINED CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET 12.0 CACHE STRING "Minimum macOS version")
    endif()
endif()

project(xermu CXX)

if(APPLE AND NOT CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64" AND NOT CMAKE_SYSTEM_PROCESSOR STREQUAL "x86_64")
    message(FATAL_ERROR "Xermu's JIT generates x86-64 code: build with -DCMAKE_OSX_ARCHITECTURES=x86_64 "
                        "(on Apple silicon it runs under Rosetta 2)")
endif()

# Release packages: the C++ runtime linked in.  Windows: the MSVC runtime,
# so that xermu.exe runs without the Visual C++ redistributable; Linux:
# libstdc++ and libgcc, so that only glibc must be new enough; macOS: no
# change (libc++ is part of the system).  Set before any target.
option(XERMU_STATIC_RUNTIME "Link the C++ runtime statically (release packages)" OFF)
if(XERMU_STATIC_RUNTIME)
    set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    if(NOT MSVC AND NOT APPLE)
        add_link_options(-static-libstdc++ -static-libgcc)
    endif()
endif()
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

include(FetchContent)

# ---------------------------------------------------------------------------
# Zydis — x86 instruction decoder
# ---------------------------------------------------------------------------
FetchContent_Declare(zydis
    GIT_REPOSITORY https://github.com/zyantific/zydis.git
    GIT_TAG        v4.1.0
    GIT_SHALLOW    TRUE
)
# Minimal build: no formatter, no encoder, no tools
# NOTE: ZYDIS_MINIMAL_MODE strips semantic info but keeps full operand decode
#       (base/index/scale/disp). If operand detail comes back empty, set OFF.
set(ZYDIS_BUILD_TOOLS       OFF CACHE BOOL "" FORCE)
set(ZYDIS_BUILD_EXAMPLES    OFF CACHE BOOL "" FORCE)
# XERMU_DISASM: build Zydis' formatter for Intel-syntax operands in the
# instruction trace (Cpu::set_insn_trace); without it the trace shows the
# mnemonic and the instruction bytes.
option(XERMU_DISASM "Format operands in the instruction trace (builds the Zydis formatter)" OFF)
set(ZYDIS_FEATURE_FORMATTER ${XERMU_DISASM} CACHE BOOL "" FORCE)
set(ZYDIS_FEATURE_ENCODER   OFF CACHE BOOL "" FORCE)
set(ZYDIS_MINIMAL_MODE      OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(zydis)

# When Xermu is pulled in with add_subdirectory()/FetchContent (e.g. to use
# the xermu_cpu library), the frontend and the tests default to off.
option(XERMU_BUILD_FRONTEND "Build the xermu frontend (SDL3, ImGui, Vulkan, shaders)" ${PROJECT_IS_TOP_LEVEL})
option(XERMU_BUILD_TESTS    "Build and register the tests" ${PROJECT_IS_TOP_LEVEL})
option(XERMU_BUILD_EXAMPLES "Build the examples of the public CPU interface" ${PROJECT_IS_TOP_LEVEL})

if(XERMU_BUILD_TESTS)
    enable_testing()
endif()

# Sanitizers for every target, e.g. -DXERMU_SANITIZE=address,undefined
# (gcc/clang).  The fault handler owns SIGSEGV/SIGBUS, so run with
# ASAN_OPTIONS=handle_segv=0:handle_sigbus=0:allow_user_segv_handler=1.
set(XERMU_SANITIZE "" CACHE STRING "Comma-separated -fsanitize= list (empty: off)")
if(XERMU_SANITIZE)
    add_compile_options(-fsanitize=${XERMU_SANITIZE} -fno-omit-frame-pointer
                        -fno-sanitize-recover=all)
    add_link_options(-fsanitize=${XERMU_SANITIZE})
endif()

if(XERMU_BUILD_FRONTEND)
# ---------------------------------------------------------------------------
# SDL3 — cross-platform windowing, input, and Vulkan surface
# ---------------------------------------------------------------------------
# The patch: on Xfce (Xfwm4) the window's size never followed it into
# fullscreen (SDL waited for a _NET_FRAME_EXTENTS update the window
# manager does not send), so the UI kept the windowed size.
find_package(Git REQUIRED)
FetchContent_Declare(sdl3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG        release-3.2.14
    GIT_SHALLOW    TRUE
    PATCH_COMMAND  ${CMAKE_COMMAND} -DGIT=${GIT_EXECUTABLE}
                   -DPATCH=${CMAKE_CURRENT_SOURCE_DIR}/cmake/patches/sdl3-x11-fullscreen-size.patch
                   -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/apply_patch.cmake
)
set(SDL_SHARED  OFF CACHE BOOL "" FORCE)
set(SDL_STATIC  ON  CACHE BOOL "" FORCE)
set(SDL_TEST    OFF CACHE BOOL "" FORCE)
set(SDL_VULKAN  ON  CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(sdl3)

# The community gamepad mapping database (zlib licence): several times the
# pads SDL's built-in list knows, embedded into the frontend at build time.
set(GAMECONTROLLERDB_REV 3fcd764d7663159540146fc2840e044938581c1e)
FetchContent_Declare(gamecontrollerdb
    URL      https://raw.githubusercontent.com/mdqinc/SDL_GameControllerDB/${GAMECONTROLLERDB_REV}/gamecontrollerdb.txt
    URL_HASH SHA256=701c4f7ecb5d00a5cb40129aeb225601a1028868e94fa69c6d06d58b5ead322a
    DOWNLOAD_NO_EXTRACT TRUE
)
FetchContent_MakeAvailable(gamecontrollerdb)
set(GAMECONTROLLERDB_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/gamecontrollerdb.h)
add_custom_command(
    OUTPUT  ${GAMECONTROLLERDB_HEADER}
    COMMAND ${CMAKE_COMMAND} -DIN_FILE=${gamecontrollerdb_SOURCE_DIR}/gamecontrollerdb.txt
            -DHEADER_FILE=${GAMECONTROLLERDB_HEADER} -DARRAY_NAME=gamecontrollerdb_txt
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_bytes.cmake
    DEPENDS ${gamecontrollerdb_SOURCE_DIR}/gamecontrollerdb.txt ${CMAKE_CURRENT_SOURCE_DIR}/cmake/embed_bytes.cmake
    COMMENT "Embedding gamecontrollerdb.txt"
    VERBATIM
)

# ---------------------------------------------------------------------------
# Dear ImGui — immediate-mode debug/UI overlay
# ---------------------------------------------------------------------------
FetchContent_Declare(imgui
    GIT_REPOSITORY https://github.com/ocornut/imgui.git
    GIT_TAG        v1.91.8
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(imgui)

# ---------------------------------------------------------------------------
# Vulkan-Headers + volk — Vulkan without requiring the SDK installed.
# volk dynamically loads vulkan-1.dll at runtime.
# ---------------------------------------------------------------------------
FetchContent_Declare(vulkan_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/Vulkan-Headers.git
    GIT_TAG        vulkan-sdk-1.4.313.0
    GIT_SHALLOW    TRUE
)
FetchContent_MakeAvailable(vulkan_headers)

FetchContent_Declare(volk
    GIT_REPOSITORY https://github.com/zeux/volk.git
    GIT_TAG        vulkan-sdk-1.4.313.0
    GIT_SHALLOW    TRUE
)
set(VOLK_HEADERS_ONLY OFF CACHE BOOL "" FORCE)
set(VOLK_INSTALL      OFF CACHE BOOL "" FORCE)
# Point volk at our fetched Vulkan headers
set(VULKAN_HEADERS_INSTALL_DIR "${vulkan_headers_SOURCE_DIR}" CACHE PATH "" FORCE)
FetchContent_MakeAvailable(volk)

# ---------------------------------------------------------------------------
# SPIRV-Tools' optimizer — the renderer pre-specialises the draw fragment
# shader's variants with it where the driver does not fold specialisation
# constants itself (nv2a_vk_renderer.cpp specialize_spirv()).  Pinned to
# v2026.3.rc1 and the SPIRV-Headers commit its DEPS names (glslang 15.2.0's
# known_good f289d047 did not finish optimising one variant in 25 minutes;
# this one takes ~2 s).  XERMU_SPIRV_OPT: on for Windows and Linux; off on
# macOS (MoltenVK goes through MSL, whose compiler folds function constants
# itself) and elsewhere.  Off: neither project is fetched or built, and the
# renderer builds without the optimiser (run_spirv_opt(): not available).
# ---------------------------------------------------------------------------
if(WIN32 OR CMAKE_SYSTEM_NAME STREQUAL "Linux")
    set(_xermu_spirv_opt_default ON)
else()
    set(_xermu_spirv_opt_default OFF)
endif()
option(XERMU_SPIRV_OPT "Build SPIRV-Tools to pre-specialise draw fragment variants" ${_xermu_spirv_opt_default})
if(XERMU_SPIRV_OPT)
FetchContent_Declare(spirv_headers
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Headers.git
    GIT_TAG        29981f65241605e08b0ede4cfeb999fe3b723c6a
)
set(SPIRV_HEADERS_SKIP_EXAMPLES ON CACHE BOOL "" FORCE)
set(SPIRV_HEADERS_SKIP_INSTALL  ON CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(spirv_headers)
FetchContent_Declare(spirv_tools
    GIT_REPOSITORY https://github.com/KhronosGroup/SPIRV-Tools.git
    GIT_TAG        b707790a898e44038547df54580022fc1cf89c3d   # v2026.3.rc1
)
set(SPIRV-Headers_SOURCE_DIR "${spirv_headers_SOURCE_DIR}" CACHE PATH "" FORCE)
set(SPIRV_SKIP_TESTS         ON  CACHE BOOL "" FORCE)
set(SPIRV_SKIP_EXECUTABLES   ON  CACHE BOOL "" FORCE)
set(SPIRV_WERROR             OFF CACHE BOOL "" FORCE)
set(SKIP_SPIRV_TOOLS_INSTALL ON  CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(spirv_tools)
# (Only SPIRV-Tools-opt and what it links get built, not reduce / link / lint /
# diff / the shared library: out of "all", built when a target needs them.)
set_property(DIRECTORY "${spirv_headers_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
set_property(DIRECTORY "${spirv_tools_SOURCE_DIR}" PROPERTY EXCLUDE_FROM_ALL TRUE)
endif()

# ---------------------------------------------------------------------------
# glslang — builds glslangValidator for offline GLSL→SPIR-V compilation
# ---------------------------------------------------------------------------
FetchContent_Declare(glslang
    GIT_REPOSITORY https://github.com/KhronosGroup/glslang.git
    GIT_TAG        15.2.0
    GIT_SHALLOW    TRUE
)
set(ENABLE_SPVREMAPPER      OFF CACHE BOOL "" FORCE)
set(ENABLE_GLSLANG_BINARIES ON  CACHE BOOL "" FORCE)
set(ENABLE_HLSL             OFF CACHE BOOL "" FORCE)
set(BUILD_TESTING           OFF CACHE BOOL "" FORCE)
set(ENABLE_OPT              OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(glslang)

# ---------------------------------------------------------------------------
# Precompiled SPIR-V shaders with proper build dependencies.
# Each .glsl is compiled to .spv then converted to a C uint32_t array header.
# ---------------------------------------------------------------------------
set(SHADER_DIR ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/shaders)
set(SHADER_OUT_DIR ${CMAKE_CURRENT_BINARY_DIR}/shaders)
set(SPIRV_HEADER_SCRIPT ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu/gen_spirv_header.cmake)
file(MAKE_DIRECTORY ${SHADER_OUT_DIR})

# Map shader files to their glslangValidator stage flags and array names
set(SHADER_SOURCES
    pushbuf_parse.comp.glsl
    surface.comp.glsl
    scanout.vert.glsl
    scanout.frag.glsl
    nv2a_draw.vert.glsl
    nv2a_draw.frag.glsl
    nv2a_vxf.comp.glsl
    texdecode.comp.glsl
    bcselftest.comp.glsl
    texbufselftest.comp.glsl
    filterselftest.comp.glsl
    costselftest.vert.glsl
    costselftest.frag.glsl
)
# The files the shaders include (each shader is rebuilt when one changes).
set(SHADER_INCLUDES
    ${SHADER_DIR}/nv2a_regs.h ${SHADER_DIR}/nv2a_slots.h ${SHADER_DIR}/nv2a_common.glsl ${SHADER_DIR}/nv2a_draw_record.glsl ${SHADER_DIR}/nv2a_vsh.glsl ${SHADER_DIR}/nv2a_fetch.glsl
    ${SHADER_DIR}/nv2a_xform.glsl ${SHADER_DIR}/nv2a_xform_draw.glsl ${SHADER_DIR}/nv2a_vxf.glsl ${SHADER_DIR}/nv2a_vxf_spec.glsl ${SHADER_DIR}/nv2a_vxf_table.glsl
    ${SHADER_DIR}/pushbuf_parse.glsl ${SHADER_DIR}/nv2a_ramht.glsl ${SHADER_DIR}/nv2a_method_error.glsl ${SHADER_DIR}/nv2a_method_code.glsl ${SHADER_DIR}/nv2a_texel.glsl ${SHADER_DIR}/nv2a_texdecode.glsl ${SHADER_DIR}/nv2a_texlayout.glsl ${SHADER_DIR}/nv2a_texfmt.glsl
    ${SHADER_DIR}/nv2a_tex_key.glsl ${SHADER_DIR}/nv2a_filter.glsl ${SHADER_DIR}/nv2a_surface_a7.glsl ${SHADER_DIR}/nv2a_surface_word.glsl ${SHADER_DIR}/nv2a_dither.glsl ${SHADER_DIR}/nv2a_line.glsl ${SHADER_DIR}/nv2a_convert.glsl ${SHADER_DIR}/nv2a_cost.glsl ${SHADER_DIR}/nv2a_tables.glsl)
set(SHADER_ARRAY_NAMES
    spv_pushbuf_parse_comp
    spv_surface_comp
    spv_scanout_vert
    spv_scanout_frag
    spv_nv2a_draw_vert
    spv_nv2a_draw_frag
    spv_nv2a_vxf_comp
    spv_texdecode_comp
    spv_bcselftest_comp
    spv_texbufselftest_comp
    spv_filterselftest_comp
    spv_costselftest_vert
    spv_costselftest_frag
)

set(SPIRV_HEADERS)
list(LENGTH SHADER_SOURCES SHADER_COUNT)
math(EXPR SHADER_LAST "${SHADER_COUNT} - 1")
foreach(I RANGE 0 ${SHADER_LAST})
    list(GET SHADER_SOURCES ${I} SHADER_FILE)
    list(GET SHADER_ARRAY_NAMES ${I} ARRAY_NAME)
    set(GLSL_PATH ${SHADER_DIR}/${SHADER_FILE})
    set(SPV_PATH ${SHADER_OUT_DIR}/${SHADER_FILE}.spv)
    set(HDR_PATH ${SHADER_OUT_DIR}/${SHADER_FILE}.h)

    # Step 1: GLSL → SPIR-V (depends on glslang-standalone being built)
    add_custom_command(
        OUTPUT  ${SPV_PATH}
        COMMAND $<TARGET_FILE:glslang-standalone> -V --target-env vulkan1.2
                ${GLSL_PATH} -o ${SPV_PATH}
        DEPENDS ${GLSL_PATH} ${SHADER_INCLUDES} glslang-standalone
        COMMENT "GLSL→SPIR-V: ${SHADER_FILE}"
        VERBATIM
    )
    # Step 2: SPIR-V → C header
    add_custom_command(
        OUTPUT  ${HDR_PATH}
        COMMAND ${CMAKE_COMMAND}
                -DSPV_FILE=${SPV_PATH}
                -DHEADER_FILE=${HDR_PATH}
                -DARRAY_NAME=${ARRAY_NAME}
                -P ${SPIRV_HEADER_SCRIPT}
        DEPENDS ${SPV_PATH} ${SPIRV_HEADER_SCRIPT}
        COMMENT "SPIR-V→header: ${SHADER_FILE}.h"
        VERBATIM
    )
    list(APPEND SPIRV_HEADERS ${HDR_PATH})
endforeach()

# The draw fragment shader is built three times: the draw fragment shader without the ordered
# pixel interlock (NV2A_PORTABLE), for devices that lack
# VK_EXT_fragment_shader_interlock.  The renderer creates a pipeline for
# one of the two only.
set(GLSL_PATH ${SHADER_DIR}/nv2a_draw.frag.glsl)
set(SPV_PATH ${SHADER_OUT_DIR}/nv2a_draw.frag.portable.spv)
set(HDR_PATH ${SHADER_OUT_DIR}/nv2a_draw.frag.portable.h)
add_custom_command(
    OUTPUT  ${SPV_PATH}
    COMMAND $<TARGET_FILE:glslang-standalone> -V --target-env vulkan1.2 -DNV2A_PORTABLE
            -S frag ${GLSL_PATH} -o ${SPV_PATH}
    DEPENDS ${GLSL_PATH} ${SHADER_INCLUDES} glslang-standalone
    COMMENT "GLSL→SPIR-V: nv2a_draw.frag.glsl (portable)"
    VERBATIM
)
add_custom_command(
    OUTPUT  ${HDR_PATH}
    COMMAND ${CMAKE_COMMAND}
            -DSPV_FILE=${SPV_PATH}
            -DHEADER_FILE=${HDR_PATH}
            -DARRAY_NAME=spv_nv2a_draw_frag_portable
            -P ${SPIRV_HEADER_SCRIPT}
    DEPENDS ${SPV_PATH} ${SPIRV_HEADER_SCRIPT}
    COMMENT "SPIR-V→header: nv2a_draw.frag.portable.h"
    VERBATIM
)
list(APPEND SPIRV_HEADERS ${HDR_PATH})

# And the full draw fragment shader with the texture cache's host images
# (NV2A_HOST_IMAGES: sampled image arrays indexed non-uniformly, which only
# devices with that descriptor indexing feature may load).
set(GLSL_PATH ${SHADER_DIR}/nv2a_draw.frag.glsl)
set(SPV_PATH ${SHADER_OUT_DIR}/nv2a_draw.frag.hostimg.spv)
set(HDR_PATH ${SHADER_OUT_DIR}/nv2a_draw.frag.hostimg.h)
add_custom_command(
    OUTPUT  ${SPV_PATH}
    COMMAND $<TARGET_FILE:glslang-standalone> -V --target-env vulkan1.2 -DNV2A_HOST_IMAGES
            -S frag ${GLSL_PATH} -o ${SPV_PATH}
    DEPENDS ${GLSL_PATH} ${SHADER_INCLUDES} glslang-standalone
    COMMENT "GLSL→SPIR-V: nv2a_draw.frag.glsl (host images)"
    VERBATIM
)
add_custom_command(
    OUTPUT  ${HDR_PATH}
    COMMAND ${CMAKE_COMMAND}
            -DSPV_FILE=${SPV_PATH}
            -DHEADER_FILE=${HDR_PATH}
            -DARRAY_NAME=spv_nv2a_draw_frag_hostimg
            -P ${SPIRV_HEADER_SCRIPT}
    DEPENDS ${SPV_PATH} ${SPIRV_HEADER_SCRIPT}
    COMMENT "SPIR-V→header: nv2a_draw.frag.hostimg.h"
    VERBATIM
)
list(APPEND SPIRV_HEADERS ${HDR_PATH})

# The draw vertex shader again as its NV2A_VXF variant: the stream vertices
# read from the vertex pre-transform pass's records (nv2a_vxf.comp.glsl).
set(GLSL_PATH ${SHADER_DIR}/nv2a_draw.vert.glsl)
set(SPV_PATH ${SHADER_OUT_DIR}/nv2a_draw.vert.vxf.spv)
set(HDR_PATH ${SHADER_OUT_DIR}/nv2a_draw.vert.vxf.h)
add_custom_command(
    OUTPUT  ${SPV_PATH}
    COMMAND $<TARGET_FILE:glslang-standalone> -V --target-env vulkan1.2 -DNV2A_VXF
            -S vert ${GLSL_PATH} -o ${SPV_PATH}
    DEPENDS ${GLSL_PATH} ${SHADER_INCLUDES} glslang-standalone
    COMMENT "GLSL→SPIR-V: nv2a_draw.vert.glsl (vxf)"
    VERBATIM
)
add_custom_command(
    OUTPUT  ${HDR_PATH}
    COMMAND ${CMAKE_COMMAND}
            -DSPV_FILE=${SPV_PATH}
            -DHEADER_FILE=${HDR_PATH}
            -DARRAY_NAME=spv_nv2a_draw_vert_vxf
            -P ${SPIRV_HEADER_SCRIPT}
    DEPENDS ${SPV_PATH} ${SPIRV_HEADER_SCRIPT}
    COMMENT "SPIR-V→header: nv2a_draw.vert.vxf.h"
    VERBATIM
)
list(APPEND SPIRV_HEADERS ${HDR_PATH})

# The vertex pre-transform pass again per program slot count: one vertex
# program's words as specialisation constants (nv2a_vxf_spec.glsl).
foreach(SLOTS 8 16 32 64 136)
    set(GLSL_PATH ${SHADER_DIR}/nv2a_vxf.comp.glsl)
    set(SPV_PATH ${SHADER_OUT_DIR}/nv2a_vxf.comp.s${SLOTS}.spv)
    set(HDR_PATH ${SHADER_OUT_DIR}/nv2a_vxf.comp.s${SLOTS}.h)
    add_custom_command(
        OUTPUT  ${SPV_PATH}
        COMMAND $<TARGET_FILE:glslang-standalone> -V --target-env vulkan1.2 -DVXF_SPEC_SLOTS=${SLOTS}
                -S comp ${GLSL_PATH} -o ${SPV_PATH}
        DEPENDS ${GLSL_PATH} ${SHADER_INCLUDES} glslang-standalone
        COMMENT "GLSL→SPIR-V: nv2a_vxf.comp.glsl (${SLOTS} program slots)"
        VERBATIM
    )
    add_custom_command(
        OUTPUT  ${HDR_PATH}
        COMMAND ${CMAKE_COMMAND}
                -DSPV_FILE=${SPV_PATH}
                -DHEADER_FILE=${HDR_PATH}
                -DARRAY_NAME=spv_nv2a_vxf_comp_s${SLOTS}
                -P ${SPIRV_HEADER_SCRIPT}
        DEPENDS ${SPV_PATH} ${SPIRV_HEADER_SCRIPT}
        COMMENT "SPIR-V→header: nv2a_vxf.comp.s${SLOTS}.h"
        VERBATIM
    )
    list(APPEND SPIRV_HEADERS ${HDR_PATH})
endforeach()

add_custom_target(shader_spirv ALL DEPENDS ${SPIRV_HEADERS})

# Build ImGui as a static library with SDL3 + Vulkan backends
set(IMGUI_DIR ${imgui_SOURCE_DIR})
add_library(imgui_lib STATIC
    ${IMGUI_DIR}/imgui.cpp
    ${IMGUI_DIR}/imgui_demo.cpp
    ${IMGUI_DIR}/imgui_draw.cpp
    ${IMGUI_DIR}/imgui_tables.cpp
    ${IMGUI_DIR}/imgui_widgets.cpp
    ${IMGUI_DIR}/backends/imgui_impl_sdl3.cpp
    ${IMGUI_DIR}/backends/imgui_impl_vulkan.cpp
)
target_include_directories(imgui_lib PUBLIC ${IMGUI_DIR} ${IMGUI_DIR}/backends)
target_link_libraries(imgui_lib PUBLIC SDL3::SDL3-static Vulkan::Headers volk)
# Tell ImGui's Vulkan backend to use volk for function loading
target_compile_definitions(imgui_lib PUBLIC IMGUI_IMPL_VULKAN_USE_VOLK)


endif() # XERMU_BUILD_FRONTEND

# ---------------------------------------------------------------------------
# Common source files (shared between executables)
# ---------------------------------------------------------------------------
set(COMMON_SOURCES
    src/cpu/trace_builder.cpp
    src/cpu/emit_handlers.cpp
    src/cpu/trace_exits.cpp
    src/cpu/shared_stubs.cpp
    src/cpu/executor.cpp
    src/cpu/executor_memory.cpp
    src/cpu/cpu_stats.cpp
    src/cpu/poll_loop.cpp
    src/cpu/executor_realmode.cpp
    src/cpu/jit_helpers.cpp
    src/cpu/privileged.cpp
    src/cpu/fault_handler.cpp
    src/cpu/log.cpp
    src/core/stop_request.cpp
)

# The JIT emits x86-64 code.  On other hosts (doc/design/arm64-host.md) the core
# still builds, for the devices, HLE and their tests, but cannot run guest
# code: dispatch_trace aborts with a message.
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(x86_64|AMD64|amd64)$" OR CMAKE_OSX_ARCHITECTURES STREQUAL "x86_64")
    set(XERMU_HOST_X86_64 ON)
else()
    set(XERMU_HOST_X86_64 OFF)
    message(STATUS "Host ${CMAKE_SYSTEM_PROCESSOR}: no CPU backend (the JIT emits x86-64 code); "
                   "devices, HLE and their tests only")
endif()

if(MSVC AND CMAKE_CXX_COMPILER_ARCHITECTURE_ID STREQUAL "x64")
    enable_language(ASM_MASM)
    list(APPEND COMMON_SOURCES src/cpu/dispatch_trace.asm)
endif()

# ---------------------------------------------------------------------------
# Generic chip models (src/chip) and USB devices (src/devices): header-only,
# one INTERFACE target per folder (chip_io, chip_bus_smbus, devices_usb, ...;
# doc/design/chip-catalog.md).  chip_headers compiles every header on its
# own; none may include a machine's code (src/systems).
# ---------------------------------------------------------------------------
file(GLOB_RECURSE CHIP_HEADERS CONFIGURE_DEPENDS
     ${CMAKE_CURRENT_SOURCE_DIR}/src/chip/*.hpp ${CMAKE_CURRENT_SOURCE_DIR}/src/devices/*.hpp)
set(CHIP_HEADER_TUS)
foreach(h ${CHIP_HEADERS})
    file(RELATIVE_PATH rel ${CMAKE_CURRENT_SOURCE_DIR}/src ${h})
    file(STRINGS ${h} xbox_inc REGEX "#include \"systems/")
    if(xbox_inc)
        message(FATAL_ERROR "src/${rel} includes machine code: ${xbox_inc}")
    endif()
    get_filename_component(dir ${rel} DIRECTORY)
    string(REPLACE "/" "_" target ${dir})
    if(NOT TARGET ${target})
        add_library(${target} INTERFACE)
        target_include_directories(${target} INTERFACE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    endif()
    string(MAKE_C_IDENTIFIER ${rel} id)
    set(tu ${CMAKE_CURRENT_BINARY_DIR}/chip_headers/${id}.cpp)
    file(CONFIGURE OUTPUT ${tu} CONTENT "#include \"${rel}\"\n")
    list(APPEND CHIP_HEADER_TUS ${tu})
endforeach()
add_library(chip_headers OBJECT ${CHIP_HEADER_TUS})
target_include_directories(chip_headers PRIVATE src)
# The MCPX APU runs on the device runtime (src/core/device_events.hpp),
# which reaches the executor and so Zydis' headers.
target_link_libraries(chip_headers PRIVATE Zydis)

# ---------------------------------------------------------------------------
# xermu_cpu — the CPU core as a static library (JIT, executor, fault handler).
# ---------------------------------------------------------------------------
add_library(xermu_cpu STATIC ${COMMON_SOURCES} src/api/cpu.cpp)
# The DSP56300 core's JIT: the chip and machine code is header-only, compiled
# into each executable, all of which link this library.
target_sources(xermu_cpu PRIVATE src/chip/dsp/dsp563xx/dsp56300_jit.cpp)
# The guest-kernel tools' title disk backing (lazy commit on Windows).
target_sources(xermu_cpu PRIVATE src/systems/microsoft/xbox/xkernel_disk.cpp src/systems/microsoft/xbox/hdd_image.cpp)
# The NIC's user-mode NAT (src/systems/microsoft/xbox/net_nat.hpp): host sockets, a poll thread.
target_sources(xermu_cpu PRIVATE src/systems/microsoft/xbox/net_nat.cpp)
# Bridged networking to a host tap device (net_tap.hpp; Linux so far).
target_sources(xermu_cpu PRIVATE src/systems/microsoft/xbox/net_tap.cpp)
# Devices in controller ports instead of the controller (port_devices.cpp).
target_sources(xermu_cpu PRIVATE src/systems/microsoft/xbox/port_devices.cpp src/devices/usb/host_libusb.cpp)
# A state file's path as the host resolves it (frontend/snapshots.hpp's
# real_path): xermu_capture's GDB monitor and the frontend's control pipe.
target_sources(xermu_cpu PRIVATE src/frontend/state_path.cpp)
target_link_libraries(xermu_cpu PRIVATE ${CMAKE_DL_LIBS})   # libusb, loaded at run time
if(WIN32)
    target_link_libraries(xermu_cpu PUBLIC ws2_32)
else()
    find_package(Threads REQUIRED)
    target_link_libraries(xermu_cpu PUBLIC Threads::Threads)
endif()
# include/ holds the public interface (xermu/cpu.hpp); src and src/cpu stay
# public for the existing tests and the frontend, which use Executor directly.
target_include_directories(xermu_cpu PUBLIC include src src/cpu)
target_link_libraries(xermu_cpu PUBLIC Zydis)
if(XERMU_DISASM)
    target_compile_definitions(xermu_cpu PUBLIC XERMU_DISASM=1)
endif()
target_compile_features(xermu_cpu PUBLIC cxx_std_20)
# Warning flags for Xermu's own targets.  CI builds with warnings as errors;
# off by default so that a newer compiler cannot break builds of projects
# that embed the library.  C++ only: the flags must not reach ml64 (MSVC
# dispatch_trace.asm) or NASM.  fopen and friends are used deliberately
# (portable C), and sources are UTF-8.
option(XERMU_WARNINGS_AS_ERRORS "Treat warnings in Xermu's own code as errors" OFF)
function(xermu_warnings target)
    if(MSVC)
        target_compile_options(${target} PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:/W3 /utf-8 $<$<BOOL:${XERMU_WARNINGS_AS_ERRORS}>:/WX>>)
        target_compile_definitions(${target} PRIVATE _CRT_SECURE_NO_WARNINGS)
    else()
        target_compile_options(${target} PRIVATE
            $<$<COMPILE_LANGUAGE:CXX>:-Wall -Wextra -O2 $<$<BOOL:${XERMU_WARNINGS_AS_ERRORS}>:-Werror>>)
    endif()
endfunction()
xermu_warnings(xermu_cpu)
# Shader source compiled as C++ (nv2a_glsl_cpp.hpp): a GLSL float literal
# without its f is a double in C++, so the C++ side computes in double where
# the shader computes in float, and MSVC fails on the narrowing (C4244 as
# error).  gcc / clang treat both conversions as errors in these files.
set(XERMU_SHADER_CPP_FLAGS "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-Werror=float-conversion;-Werror=double-promotion>")
function(xermu_shader_cpp target)
    target_compile_options(${target} PRIVATE "${XERMU_SHADER_CPP_FLAGS}")
endfunction()

# ---------------------------------------------------------------------------
# xermu_vfs — files inside archives (nested) and disc images, with a
# registry of file formats and launch rules (src/vfs).  Kept out of
# xermu_cpu: embedders of the CPU core need no archive readers.
# xermu_xbox_media — Xbox discs on it (XDVDFS images, game folders as
# discs) and the Xbox formats it registers.  Every executable below links
# both (see the end).
# ---------------------------------------------------------------------------
include(cmake/archive_deps.cmake)
add_library(xermu_vfs STATIC src/vfs/vfs.cpp src/vfs/archive.cpp
            src/vfs/compressed_image.cpp src/vfs/cci_writer.cpp src/vfs/cci_cache.cpp src/vfs/format_registry.cpp
            src/vfs/launch.cpp src/vfs/chd_image.cpp src/vfs/qcow2_image.cpp)
target_include_directories(xermu_vfs PUBLIC src)
target_link_libraries(xermu_vfs PRIVATE xermu_libarchive chdr-static zstd)   # zstd: qcow2 (archive_deps.cmake)
if(NOT WIN32)
    target_link_libraries(xermu_vfs PUBLIC Threads::Threads)
endif()
target_compile_features(xermu_vfs PUBLIC cxx_std_20)
xermu_warnings(xermu_vfs)
add_library(xermu_xbox_media STATIC src/systems/microsoft/xbox/media/disc.cpp
            src/systems/microsoft/xbox/media/formats.cpp src/systems/microsoft/xbox/media/dashboard.cpp
            src/systems/microsoft/xbox/media/cci_convert.cpp)
target_link_libraries(xermu_xbox_media PUBLIC xermu_vfs)
xermu_warnings(xermu_xbox_media)

# xermu_machine — the machine's setup, boot paths, run loop and HLE kernel
# call (xbox_system.hpp, bootstrap.hpp, xkernel_boot.hpp, hle_kernel.hpp),
# compiled once: the chips, devices and HLE kernel they
# reach are header code, which every program that boots a machine compiled
# again.  Every executable links it (see the end); embedders of the CPU
# core alone do not build it.
if(XERMU_BUILD_FRONTEND OR XERMU_BUILD_TESTS)
    add_library(xermu_machine STATIC src/systems/microsoft/xbox/hle/bootstrap.cpp
                src/systems/microsoft/xbox/hle/hle_kernel.cpp src/systems/microsoft/xbox/xbox_system.cpp
                src/systems/microsoft/xbox/xkernel_boot.cpp src/systems/microsoft/xbox/save_state.cpp)
    target_link_libraries(xermu_machine PUBLIC xermu_cpu xermu_xbox_media)
    target_link_libraries(xermu_machine PRIVATE zstd)   # save states (save_state.cpp)
    xermu_warnings(xermu_machine)
endif()

# ---------------------------------------------------------------------------
# xermu_lib86cpu — lib86cpu-compatible interface on top of the core.  Put
# include/lib86cpu-compat on the include path instead of lib86cpu's include/.
# ---------------------------------------------------------------------------
add_library(xermu_lib86cpu STATIC src/compat/lib86cpu.cpp)
target_include_directories(xermu_lib86cpu PUBLIC include/lib86cpu-compat)
target_link_libraries(xermu_lib86cpu PUBLIC xermu_cpu)
xermu_warnings(xermu_lib86cpu)

# ---------------------------------------------------------------------------
# xermu_frontend_core — the frontend's SDL-free parts (settings file, input
# bindings, title library), unit tested without a window.
# ---------------------------------------------------------------------------
if(XERMU_BUILD_FRONTEND OR XERMU_BUILD_TESTS)
    add_library(xermu_frontend_core STATIC
        src/frontend/input_map.cpp
        src/frontend/settings.cpp
        src/frontend/profiles.cpp
        src/frontend/log_config.cpp
        src/frontend/library.cpp
        src/frontend/network.cpp
        src/frontend/host_env.cpp
        src/frontend/file_browser.cpp
        src/frontend/disc_set.cpp
        src/frontend/fetch.cpp
        src/frontend/compat_report.cpp
        src/frontend/patch_db.cpp
        src/frontend/title_db.cpp
        src/frontend/title_icons.cpp
        src/frontend/boot_files.cpp
        src/frontend/control_pipe.cpp
    )
    target_include_directories(xermu_frontend_core PUBLIC src src/cpu)
    target_link_libraries(xermu_frontend_core PUBLIC xermu_cpu xermu_xbox_media PRIVATE xermu_nv2a_cpu)
    if(WIN32)
        target_link_libraries(xermu_frontend_core PRIVATE advapi32)   # (control_pipe.cpp: the pipe's access list)
    endif()
    xermu_warnings(xermu_frontend_core)

    # The NV2A code compiled as C++ for the CPU (the push buffer parser, the
    # texture stages' key words): compiled once for the frontend and the tests.
    # The CPU pusher compiles the GPU parser's GLSL source: GLSL's int
    # arithmetic wraps on overflow (MSVC does not optimise on signed overflow).
    add_library(xermu_nv2a_cpu STATIC src/gpu/nv2a_cpu_pusher.cpp src/gpu/nv2a_fs_key_tex.cpp src/gpu/nv2a_tex_image.cpp)
    set_source_files_properties(src/gpu/nv2a_cpu_pusher.cpp PROPERTIES
        COMPILE_OPTIONS "$<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-fwrapv>")
    target_include_directories(xermu_nv2a_cpu PRIVATE src src/cpu)
    target_link_libraries(xermu_nv2a_cpu PRIVATE xermu_cpu)
    xermu_warnings(xermu_nv2a_cpu)
    xermu_shader_cpp(xermu_nv2a_cpu)

    # Which patches of the local patch database apply to which titles.
    add_executable(xermu_patch_census src/tools/patch_census.cpp)
    target_link_libraries(xermu_patch_census PRIVATE xermu_frontend_core)
    xermu_warnings(xermu_patch_census)
endif()

if(XERMU_BUILD_TESTS)

# ---------------------------------------------------------------------------
# Examples of the public interface (examples/); run as tests when enabled.
# ---------------------------------------------------------------------------
if(XERMU_BUILD_EXAMPLES)
    add_executable(xermu_example_hello examples/hello_cpu.cpp)
    xermu_warnings(xermu_example_hello)
    target_link_libraries(xermu_example_hello PRIVATE xermu_cpu)
    if(XERMU_BUILD_TESTS)
        add_test(NAME example_hello COMMAND xermu_example_hello)
    endif()
endif()

# ---------------------------------------------------------------------------
# Test: basic inline tests (formerly main.cpp — byte-array self-tests)
# ---------------------------------------------------------------------------
add_executable(test_basic src/tests/test_basic.cpp)
target_include_directories(test_basic PRIVATE src src/cpu)
target_link_libraries(test_basic PRIVATE xermu_cpu)

xermu_warnings(test_basic)
if(NOT MSVC)
    if(UNIX)
        target_link_libraries(test_basic PRIVATE m)
    endif()
endif()

# ---------------------------------------------------------------------------
# Test: the vertex transform (nv2a_xform.glsl) compiled as C++
# ---------------------------------------------------------------------------
add_executable(test_nv2a_xform src/tests/test_nv2a_xform.cpp)
target_include_directories(test_nv2a_xform PRIVATE src)
xermu_shader_cpp(test_nv2a_xform)
add_test(NAME nv2a_xform COMMAND test_nv2a_xform)
add_executable(test_nv2a_surface_pool src/tests/test_nv2a_surface_pool.cpp)
target_include_directories(test_nv2a_surface_pool PRIVATE src)
xermu_warnings(test_nv2a_surface_pool)
add_test(NAME nv2a_surface_pool COMMAND test_nv2a_surface_pool)
add_executable(test_nv2a_range_heap src/tests/test_nv2a_range_heap.cpp)
target_include_directories(test_nv2a_range_heap PRIVATE src)
xermu_warnings(test_nv2a_range_heap)
add_test(NAME nv2a_range_heap COMMAND test_nv2a_range_heap)
add_executable(test_nv2a_vertex_arena src/tests/test_nv2a_vertex_arena.cpp)
target_include_directories(test_nv2a_vertex_arena PRIVATE src)
xermu_shader_cpp(test_nv2a_vertex_arena)
add_test(NAME nv2a_vertex_arena COMMAND test_nv2a_vertex_arena)
add_executable(test_nv2a_vxf_table src/tests/test_nv2a_vxf_table.cpp)
target_include_directories(test_nv2a_vxf_table PRIVATE src)
xermu_warnings(test_nv2a_vxf_table)
add_test(NAME nv2a_vxf_table COMMAND test_nv2a_vxf_table)

# ---------------------------------------------------------------------------
# Tests: abaire/nv2a_vsh_cpu's exceptional-value and operation tests (vendored
# under tests/vsh_upstream, public domain: see upstream/LICENSE) run on the
# vertex interpreter, nv2a_vsh.glsl compiled as C++ (tests/vsh_upstream/
# vsh_bridge.cpp). Boost.Test is replaced by tests/vsh_upstream/shim. The GPU
# replay of the same calls is tests/vsh_upstream/run_gpu_replay.sh.
# ---------------------------------------------------------------------------
set(VSH_UP ${CMAKE_CURRENT_SOURCE_DIR}/tests/vsh_upstream)
# The project enables C++ only; these two upstream C files compile as C++ as they are.
add_library(vsh_upstream_support STATIC
    ${VSH_UP}/upstream/src/nv2a_vsh_cpu.c
    ${VSH_UP}/upstream/src/nv2a_vsh_emulator_execution_state.c)
set_source_files_properties(${VSH_UP}/upstream/src/nv2a_vsh_cpu.c
    ${VSH_UP}/upstream/src/nv2a_vsh_emulator_execution_state.c PROPERTIES LANGUAGE CXX)
target_include_directories(vsh_upstream_support PUBLIC ${VSH_UP}/upstream/src)
add_library(vsh_upstream_bridge STATIC ${VSH_UP}/vsh_bridge.cpp)
target_include_directories(vsh_upstream_bridge PUBLIC src ${VSH_UP} ${VSH_UP}/upstream/src)
target_link_libraries(vsh_upstream_bridge PUBLIC vsh_upstream_support)
xermu_shader_cpp(vsh_upstream_bridge)
add_executable(test_vsh_upstream_exceptional
    ${VSH_UP}/upstream/test/exceptional_values/test_exceptional_values.cpp
    ${VSH_UP}/shim/shim_main.cpp)
target_include_directories(test_vsh_upstream_exceptional PRIVATE ${VSH_UP}/shim ${VSH_UP}/upstream/test)
target_link_libraries(test_vsh_upstream_exceptional PRIVATE vsh_upstream_bridge)
add_test(NAME nv2a_vsh_upstream_exceptional COMMAND test_vsh_upstream_exceptional)
add_executable(test_vsh_upstream_operations
    ${VSH_UP}/upstream/test/operations/test_basic.cpp
    ${VSH_UP}/shim/shim_main.cpp)
target_include_directories(test_vsh_upstream_operations PRIVATE ${VSH_UP}/shim ${VSH_UP}/upstream/test)
target_link_libraries(test_vsh_upstream_operations PRIVATE vsh_upstream_bridge)
add_test(NAME nv2a_vsh_upstream_operations COMMAND test_vsh_upstream_operations)

# ---------------------------------------------------------------------------
# Test: block R/W helpers (read_guest_block / write_guest_block)
# ---------------------------------------------------------------------------
add_executable(test_block_rw src/tests/test_block_rw.cpp)
target_include_directories(test_block_rw PRIVATE src src/cpu)
target_link_libraries(test_block_rw PRIVATE xermu_cpu)

xermu_warnings(test_block_rw)
if(NOT MSVC)
    if(UNIX)
        target_link_libraries(test_block_rw PRIVATE m)
    endif()
endif()

# ---------------------------------------------------------------------------
# Test: nboxkrnl host I/O port handlers
# ---------------------------------------------------------------------------
add_executable(test_nboxkrnl_ports src/tests/test_nboxkrnl_ports.cpp)
target_include_directories(test_nboxkrnl_ports PRIVATE src src/cpu)
target_link_libraries(test_nboxkrnl_ports PRIVATE xermu_cpu)

xermu_warnings(test_nboxkrnl_ports)
if(NOT MSVC)
    if(UNIX)
        target_link_libraries(test_nboxkrnl_ports PRIVATE m)
    endif()
endif()

# ---------------------------------------------------------------------------
# Test: nboxkrnl file I/O system
# ---------------------------------------------------------------------------
add_executable(test_nboxkrnl_io src/tests/test_nboxkrnl_io.cpp)
target_include_directories(test_nboxkrnl_io PRIVATE src src/cpu)
target_link_libraries(test_nboxkrnl_io PRIVATE xermu_cpu)

xermu_warnings(test_nboxkrnl_io)
if(NOT MSVC)
    if(UNIX)
        target_link_libraries(test_nboxkrnl_io PRIVATE m)
    endif()
endif()

# ---------------------------------------------------------------------------
# Test: nboxkrnl path setup
# ---------------------------------------------------------------------------
add_executable(test_hle_fs src/tests/test_hle_fs.cpp)
target_include_directories(test_hle_fs PRIVATE src src/cpu)
target_link_libraries(test_hle_fs PRIVATE xermu_cpu)  # xlog
xermu_warnings(test_hle_fs)

add_executable(test_hle_kernel_image src/tests/test_hle_kernel_image.cpp)
target_include_directories(test_hle_kernel_image PRIVATE src src/cpu)
target_link_libraries(test_hle_kernel_image PRIVATE xermu_cpu)
xermu_warnings(test_hle_kernel_image)

add_executable(test_hle_timers src/tests/test_hle_timers.cpp)
target_include_directories(test_hle_timers PRIVATE src src/cpu)
target_link_libraries(test_hle_timers PRIVATE xermu_cpu)
xermu_warnings(test_hle_timers)

add_executable(test_online_session src/tests/test_online_session.cpp)
target_include_directories(test_online_session PRIVATE src src/cpu)
xermu_warnings(test_online_session)

add_executable(test_game_patches src/tests/test_game_patches.cpp)
target_include_directories(test_game_patches PRIVATE src src/cpu)
target_link_libraries(test_game_patches PRIVATE xermu_xbox_media xermu_cpu)
xermu_warnings(test_game_patches)

add_executable(test_title_updates src/tests/test_title_updates.cpp)
target_include_directories(test_title_updates PRIVATE src src/cpu)
target_link_libraries(test_title_updates PRIVATE xermu_cpu)
xermu_warnings(test_title_updates)

add_executable(test_hle_smc src/tests/test_hle_smc.cpp)
target_include_directories(test_hle_smc PRIVATE src src/cpu)
target_link_libraries(test_hle_smc PRIVATE xermu_cpu)
xermu_warnings(test_hle_smc)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_hle_smc PRIVATE Threads::Threads)
endif()
add_executable(test_hle_smbus src/tests/test_hle_smbus.cpp)
target_include_directories(test_hle_smbus PRIVATE src src/cpu)
target_link_libraries(test_hle_smbus PRIVATE xermu_cpu)
xermu_warnings(test_hle_smbus)

add_executable(test_hle_objects src/tests/test_hle_objects.cpp)
target_include_directories(test_hle_objects PRIVATE src src/cpu)
target_link_libraries(test_hle_objects PRIVATE xermu_cpu)
xermu_warnings(test_hle_objects)
add_executable(test_hle_paging src/tests/test_hle_paging.cpp)
target_include_directories(test_hle_paging PRIVATE src src/cpu)
target_link_libraries(test_hle_paging PRIVATE xermu_cpu)
xermu_warnings(test_hle_paging)

add_executable(test_hle_exports src/tests/test_hle_exports.cpp)
target_include_directories(test_hle_exports PRIVATE src src/cpu oxkrnl/include)
target_link_libraries(test_hle_exports PRIVATE xermu_cpu)
xermu_warnings(test_hle_exports)

add_executable(test_frontend src/tests/test_frontend.cpp)
target_link_libraries(test_frontend PRIVATE xermu_frontend_core)
xermu_warnings(test_frontend)
# A compatibility report sent to a local mock server (127.0.0.1 only).
find_package(Python3 COMPONENTS Interpreter)
# Not when cross-compiling: the script runs test_frontend itself (a Windows
# .exe on the zig + Wine job), and that build's curl would be a Windows one.
if(Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
    add_test(NAME compat_report_mock COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/compat_report_mock_test.py
             $<TARGET_FILE:test_frontend>)
    set_tests_properties(compat_report_mock PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
endif()

add_executable(test_usb_xid src/tests/test_usb_xid.cpp)
target_include_directories(test_usb_xid PRIVATE src src/cpu)
xermu_warnings(test_usb_xid)

add_executable(test_nvnet src/tests/test_nvnet.cpp)
target_include_directories(test_nvnet PRIVATE src src/cpu)
xermu_warnings(test_nvnet)

add_executable(test_pic8259 src/tests/test_pic8259.cpp)
target_include_directories(test_pic8259 PRIVATE src src/cpu)
xermu_warnings(test_pic8259)

add_executable(test_eeprom src/tests/test_eeprom.cpp)
target_include_directories(test_eeprom PRIVATE src src/cpu)
xermu_warnings(test_eeprom)

add_executable(test_ide_ata src/tests/test_ide_ata.cpp)
target_include_directories(test_ide_ata PRIVATE src src/cpu)
xermu_warnings(test_ide_ata)

add_executable(test_ide_atapi src/tests/test_ide_atapi.cpp)
target_include_directories(test_ide_atapi PRIVATE src src/cpu)
xermu_warnings(test_ide_atapi)

add_executable(test_net_nat src/tests/test_net_nat.cpp)
target_link_libraries(test_net_nat PRIVATE xermu_cpu)   # logging, sockets, threads
xermu_warnings(test_net_nat)

# Devices in controller ports: host USB passthrough (fake host), Steel Battalion controller.
add_executable(test_usb_passthrough src/tests/test_usb_passthrough.cpp)
target_include_directories(test_usb_passthrough PRIVATE src src/cpu)
target_link_libraries(test_usb_passthrough PRIVATE xermu_frontend_core)
xermu_warnings(test_usb_passthrough)
add_executable(test_net_tap src/tests/test_net_tap.cpp)
target_link_libraries(test_net_tap PRIVATE xermu_cpu)
xermu_warnings(test_net_tap)

add_executable(test_boot_clock src/tests/test_boot_clock.cpp)
target_include_directories(test_boot_clock PRIVATE src src/cpu)
target_link_libraries(test_boot_clock PRIVATE xermu_cpu)
xermu_warnings(test_boot_clock)

add_executable(test_nboxkrnl_paths src/tests/test_nboxkrnl_paths.cpp)
target_include_directories(test_nboxkrnl_paths PRIVATE src src/cpu)
target_link_libraries(test_nboxkrnl_paths PRIVATE xermu_cpu)
xermu_warnings(test_nboxkrnl_paths)

# ---------------------------------------------------------------------------
# Test: nboxkrnl boot (PE loader + page tables + mock kernel)
# ---------------------------------------------------------------------------
add_executable(test_nboxkrnl_boot src/tests/test_nboxkrnl_boot.cpp)
target_include_directories(test_nboxkrnl_boot PRIVATE src src/cpu)
target_link_libraries(test_nboxkrnl_boot PRIVATE xermu_cpu)
xermu_warnings(test_nboxkrnl_boot)

# ---------------------------------------------------------------------------
# Test: nboxkrnl EEPROM/certificate keys
# ---------------------------------------------------------------------------
add_executable(test_nboxkrnl_keys src/tests/test_nboxkrnl_keys.cpp)
target_include_directories(test_nboxkrnl_keys PRIVATE src src/cpu)
target_link_libraries(test_nboxkrnl_keys PRIVATE xermu_cpu)
xermu_warnings(test_nboxkrnl_keys)

# ---------------------------------------------------------------------------
# Test: title keys under the user's certificate key
# ---------------------------------------------------------------------------
add_executable(test_cert_keys src/tests/test_cert_keys.cpp)
target_include_directories(test_cert_keys PRIVATE src src/cpu)
target_link_libraries(test_cert_keys PRIVATE xermu_cpu)
xermu_warnings(test_cert_keys)
if(NOT MSVC)
    target_link_libraries(test_cert_keys PRIVATE Threads::Threads)
endif()

# ---------------------------------------------------------------------------
# Test: the console's MAC address at boot (built-in EEPROM, HLE, an import)
# ---------------------------------------------------------------------------
add_executable(test_console_mac src/tests/test_console_mac.cpp)
target_include_directories(test_console_mac PRIVATE src src/cpu)
target_link_libraries(test_console_mac PRIVATE xermu_cpu)
xermu_warnings(test_console_mac)
if(NOT MSVC)
    target_link_libraries(test_console_mac PRIVATE Threads::Threads)
endif()

# ---------------------------------------------------------------------------
# Test: nboxkrnl end-to-end integration
# ---------------------------------------------------------------------------
add_executable(test_nboxkrnl_e2e src/tests/test_nboxkrnl_e2e.cpp)
target_include_directories(test_nboxkrnl_e2e PRIVATE src src/cpu)
target_link_libraries(test_nboxkrnl_e2e PRIVATE xermu_cpu)
xermu_warnings(test_nboxkrnl_e2e)

endif() # XERMU_BUILD_TESTS

if(XERMU_BUILD_FRONTEND)
# ---------------------------------------------------------------------------
# Main executable — Xermu emulator with SDL3/ImGui/Vulkan UI
# ---------------------------------------------------------------------------
# Version string (git describe), regenerated on every build; the header
# only changes with the version.  XERMU_VERSION_OVERRIDE sets it (CI, or a
# source tree without git).
set(XERMU_VERSION_OVERRIDE "" CACHE STRING "Version string instead of git describe")
# XERMU_PACKAGE_VERSION: the name the package carries (CI passes the tag);
# also the macOS bundle version (its MAJOR.MINOR.PATCH: tags are SemVer,
# vMAJOR.MINOR.PATCH[-pre-release]).
set(XERMU_PACKAGE_VERSION "dev" CACHE STRING "Version in the package file name")
set(XERMU_VERSION_HEADER ${CMAKE_CURRENT_BINARY_DIR}/generated/xermu_version.h)
add_custom_target(xermu_version
    COMMAND ${CMAKE_COMMAND} -DSRC=${CMAKE_CURRENT_SOURCE_DIR} -DOUT=${XERMU_VERSION_HEADER}
            -DXERMU_VERSION_OVERRIDE=${XERMU_VERSION_OVERRIDE}
            -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/gen_version.cmake
    BYPRODUCTS ${XERMU_VERSION_HEADER}
    COMMENT "Version string")

# The Vulkan NV2A renderer, its texture cache and the headless capture
# (xermu --headless, xermu_capture): compiled once for xermu, xermu_capture
# and the tests.
add_library(xermu_nv2a_vk STATIC src/gpu/nv2a_vk_renderer.cpp src/gpu/nv2a_vk_texcache.cpp
            src/tools/capture.cpp)
add_dependencies(xermu_nv2a_vk shader_spirv)
target_include_directories(xermu_nv2a_vk PRIVATE src src/cpu oxkrnl/include ${CMAKE_CURRENT_BINARY_DIR}/shaders)
target_link_libraries(xermu_nv2a_vk PUBLIC xermu_nv2a_cpu xermu_cpu volk Vulkan::Headers
                                    PRIVATE xermu_xbox_media)
xermu_warnings(xermu_nv2a_vk)
if(XERMU_SPIRV_OPT)   # (run_spirv_opt(), nv2a_vk_renderer.cpp)
    target_link_libraries(xermu_nv2a_vk PRIVATE SPIRV-Tools-opt)
    target_compile_definitions(xermu_nv2a_vk PRIVATE XERMU_SPIRV_OPT=1)
endif()

add_executable(xermu src/main.cpp
    src/frontend/app.cpp
    src/frontend/app_boot.cpp
    src/frontend/app_profiles.cpp
    src/frontend/app_input.cpp
    src/frontend/app_states.cpp
    src/frontend/input_test.cpp
    src/frontend/script_host.cpp
    src/frontend/ui.cpp
    src/frontend/vk_context.cpp
    src/frontend/icon_atlas.cpp
    ${GAMECONTROLLERDB_HEADER}
)
add_dependencies(xermu shader_spirv xermu_version)
target_include_directories(xermu PRIVATE src src/cpu ${CMAKE_CURRENT_BINARY_DIR}/shaders
                                         ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(xermu PRIVATE xermu_nv2a_vk xermu_cpu xermu_frontend_core imgui_lib SDL3::SDL3-static volk)

xermu_warnings(xermu)
if(UNIX)
    target_link_libraries(xermu PRIVATE m ${CMAKE_DL_LIBS} pthread)
endif()

# Windows: the application icon in xermu.exe.
if(WIN32)
    target_sources(xermu PRIVATE packaging/windows/xermu.rc)
endif()

# macOS: Xermu.app.  Contents/MacOS/Xermu, Info.plist (packaging/macos), the
# icon, and MoltenVK in Contents/Frameworks (with its licence in Resources),
# which the frontend loads first (src/gpu/vk_loader.hpp): macOS has no
# system Vulkan.  XERMU_MOLTENVK: a libMoltenVK.dylib with an x86-64 slice,
# e.g. from packaging/macos/fetch-moltenvk.sh.  Without it the app needs a
# Vulkan SDK installed.  packaging/macos/make-dmg.sh signs and packs it.
if(APPLE)
    set(XERMU_MOLTENVK "" CACHE FILEPATH "libMoltenVK.dylib to bundle in Xermu.app (x86_64 or universal)")
    string(REGEX MATCH "^v?([0-9]+(\\.[0-9]+)?(\\.[0-9]+)?)" _bv "${XERMU_PACKAGE_VERSION}")
    set(XERMU_BUNDLE_VERSION "${CMAKE_MATCH_1}")
    if(NOT XERMU_BUNDLE_VERSION)
        set(XERMU_BUNDLE_VERSION "0.0.0")
    endif()
    configure_file(packaging/macos/Info.plist.in ${CMAKE_CURRENT_BINARY_DIR}/generated/Info.plist @ONLY)
    set(_icon ${CMAKE_CURRENT_SOURCE_DIR}/packaging/macos/xermu.icns)
    target_sources(xermu PRIVATE ${_icon})
    set_source_files_properties(${_icon} PROPERTIES MACOSX_PACKAGE_LOCATION Resources)
    set_target_properties(xermu PROPERTIES
        MACOSX_BUNDLE TRUE
        OUTPUT_NAME Xermu
        MACOSX_BUNDLE_INFO_PLIST ${CMAKE_CURRENT_BINARY_DIR}/generated/Info.plist)
    if(XERMU_MOLTENVK)
        execute_process(COMMAND lipo -archs ${XERMU_MOLTENVK} OUTPUT_VARIABLE _mvk_archs
                        OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
        if(NOT _mvk_archs MATCHES "x86_64")
            message(FATAL_ERROR "XERMU_MOLTENVK (${XERMU_MOLTENVK}) has no x86_64 slice (${_mvk_archs}); "
                                "use packaging/macos/fetch-moltenvk.sh (Homebrew's is arm64 only on Apple silicon)")
        endif()
        get_filename_component(_mvk_dir ${XERMU_MOLTENVK} DIRECTORY)
        set(_mvk_license ${_mvk_dir}/MoltenVK-LICENSE.txt)
        add_custom_command(TARGET xermu POST_BUILD
            COMMAND ${CMAKE_COMMAND} -E make_directory $<TARGET_BUNDLE_CONTENT_DIR:xermu>/Frameworks
            COMMAND ${CMAKE_COMMAND} -E copy_if_different ${XERMU_MOLTENVK}
                    $<TARGET_BUNDLE_CONTENT_DIR:xermu>/Frameworks/libMoltenVK.dylib
            COMMENT "Bundling MoltenVK")
        if(EXISTS ${_mvk_license})
            add_custom_command(TARGET xermu POST_BUILD
                COMMAND ${CMAKE_COMMAND} -E copy_if_different ${_mvk_license}
                        $<TARGET_BUNDLE_CONTENT_DIR:xermu>/Resources/MoltenVK-LICENSE.txt)
        endif()
    else()
        message(WARNING "XERMU_MOLTENVK not set: Xermu.app will need a Vulkan SDK (MoltenVK) installed")
    endif()
endif()

# Scripted host input through to a title (xermu --input-test), e.g. the XDK
# Gamepad sample: -DXERMU_TEST_INPUT_XBE=<path>/Gamepad.xbe.  No GPU.
set(XERMU_TEST_INPUT_XBE "" CACHE FILEPATH "XBE for the input_title test (empty: test off)")
if(XERMU_BUILD_TESTS AND XERMU_TEST_INPUT_XBE)
    add_test(NAME input_title COMMAND xermu --input-test default ${XERMU_TEST_INPUT_XBE})
    # The frontend keeps its hard disk between runs: start from an empty one
    # each time, so the test does not depend on what an earlier run left.
    add_test(NAME input_title_hdd_reset
             COMMAND ${CMAKE_COMMAND} -E remove_directory ${CMAKE_CURRENT_BINARY_DIR}/input_title_hdd)
    set_tests_properties(input_title_hdd_reset PROPERTIES FIXTURES_SETUP input_title_hdd)
    set_tests_properties(input_title PROPERTIES
        ENVIRONMENT "XERMU_HDD_DIR=${CMAKE_CURRENT_BINARY_DIR}/input_title_hdd" TIMEOUT 900
        FIXTURES_REQUIRED input_title_hdd)
endif()

# ---------------------------------------------------------------------------
# Headless capture: boots an XBE (HLE) with the Vulkan NV2A renderer
# off-screen and writes the scanout to PNG at given scheduler steps.
# ---------------------------------------------------------------------------
add_executable(xermu_capture src/tools/capture_main.cpp)
add_dependencies(xermu_capture xermu_version)
target_include_directories(xermu_capture PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/generated)
target_link_libraries(xermu_capture PRIVATE xermu_nv2a_vk)
xermu_warnings(xermu_capture)
if(UNIX)
    target_link_libraries(xermu_capture PRIVATE m ${CMAKE_DL_LIBS} pthread)
endif()

endif() # XERMU_BUILD_FRONTEND

if(XERMU_BUILD_TESTS)

# ---------------------------------------------------------------------------
# Test runner executable (loads flat 32-bit .bin files)
# ---------------------------------------------------------------------------
add_executable(test_runner src/tests/test_runner.cpp)
target_include_directories(test_runner PRIVATE src src/cpu)
target_link_libraries(test_runner PRIVATE xermu_cpu)

# Xbox runs with device threads off repeat exactly (determinism.asm).
add_executable(test_xbox_clocks src/tests/test_xbox_clocks.cpp)
target_include_directories(test_xbox_clocks PRIVATE src src/cpu)
target_link_libraries(test_xbox_clocks PRIVATE xermu_cpu)
xermu_warnings(test_xbox_clocks)
# The GDB remote stub (tools/gdb_stub.hpp): packets and a session over TCP.
add_executable(test_gdb_stub src/tests/test_gdb_stub.cpp)
target_include_directories(test_gdb_stub PRIVATE src src/cpu)
target_link_libraries(test_gdb_stub PRIVATE xermu_cpu)
xermu_warnings(test_gdb_stub)
# The same stub driven from Python (and by gdb itself when it is installed).
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND AND NOT CMAKE_CROSSCOMPILING)
    add_test(NAME gdb_stub_client COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/gdb_stub_check.py
             --serve $<TARGET_FILE:test_gdb_stub>)
    set_tests_properties(gdb_stub_client PROPERTIES TIMEOUT 180)
endif()
# Input replay at device ticks and frame advance.
add_executable(test_input_replay src/tests/test_input_replay.cpp)
target_include_directories(test_input_replay PRIVATE src src/cpu)
target_link_libraries(test_input_replay PRIVATE xermu_cpu)
xermu_warnings(test_input_replay)
# Guest timing under host stalls: the pacer, a machine's interrupts, nboxkrnl's clock.
add_executable(test_stall_timing src/tests/test_stall_timing.cpp)
target_include_directories(test_stall_timing PRIVATE src src/cpu)
target_link_libraries(test_stall_timing PRIVATE xermu_cpu)
xermu_warnings(test_stall_timing)
add_executable(test_determinism src/tests/test_determinism.cpp)
target_include_directories(test_determinism PRIVATE src src/cpu)
target_link_libraries(test_determinism PRIVATE xermu_cpu)
xermu_warnings(test_determinism)
# Save states: a state saved at step M and resumed gives the same state at
# step N as the run that never stopped; corrupt files and other machines are
# refused (doc/design/save-states.md).
add_executable(test_save_state src/tests/test_save_state.cpp)
target_include_directories(test_save_state PRIVATE src src/cpu)
target_link_libraries(test_save_state PRIVATE xermu_cpu zstd)
xermu_warnings(test_save_state)
add_test(NAME save_state COMMAND test_save_state)
# The same through xermu_capture (save, load in a new process, run on: the
# same state, end and picture as a straight run) and the frontend's slots
# (tools/save_state_test.py).  Uses the GPU; skipped without Vulkan.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND AND TARGET xermu_capture AND NOT CMAKE_CROSSCOMPILING)
    set(_ss_args --test-save-state $<TARGET_FILE:test_save_state> --capture $<TARGET_FILE:xermu_capture>
                 --work ${CMAKE_CURRENT_BINARY_DIR}/save_state_runs)
    if(TARGET xermu)
        list(APPEND _ss_args --xermu $<TARGET_FILE:xermu>)
    endif()
    add_test(NAME save_state_runs COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/save_state_test.py ${_ss_args})
    set_tests_properties(save_state_runs PROPERTIES LABELS gpu RUN_SERIAL TRUE SKIP_RETURN_CODE 77 TIMEOUT 900)
endif()

xermu_warnings(test_runner)
if(NOT MSVC)
    if(UNIX)
        target_link_libraries(test_runner PRIVATE m)
    endif()
endif()

# ---------------------------------------------------------------------------
# PE loader unit test (standalone — no JIT, no Zydis)
# ---------------------------------------------------------------------------
add_executable(test_pe_loader src/tests/test_pe_loader.cpp)
target_include_directories(test_pe_loader PRIVATE src src/cpu)
target_link_libraries(test_pe_loader PRIVATE xermu_cpu)  # xlog
xermu_warnings(test_pe_loader)

# PGRAPH RDI (vertex constants, context read-in) and PTIMER alarm / ratio rules, on Nv2aState.
add_executable(test_nv2a_rdi_ptimer src/tests/test_nv2a_rdi_ptimer.cpp)
target_include_directories(test_nv2a_rdi_ptimer PRIVATE src src/cpu)
target_link_libraries(test_nv2a_rdi_ptimer PRIVATE xermu_cpu)  # xlog
xermu_warnings(test_nv2a_rdi_ptimer)

# ---------------------------------------------------------------------------
# MCPX APU DSP56300 core and GP glue unit test (standalone)
# ---------------------------------------------------------------------------
add_executable(test_apu_dsp src/tests/test_apu_dsp.cpp)
target_include_directories(test_apu_dsp PRIVATE src src/cpu)
target_link_libraries(test_apu_dsp PRIVATE xermu_cpu)  # xlog
xermu_warnings(test_apu_dsp)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_apu_dsp PRIVATE Threads::Threads)
endif()

# The interpreter against MCPX silicon results from a local dsp56300 clone
# (XERMU_DSP56300_GOLDENS = its tools/difftest/goldens; skipped when unset).
add_executable(test_apu_dsp_silicon src/tests/test_apu_dsp_silicon.cpp)
target_include_directories(test_apu_dsp_silicon PRIVATE src src/cpu)
target_link_libraries(test_apu_dsp_silicon PRIVATE xermu_cpu)
xermu_warnings(test_apu_dsp_silicon)

# XODK's GP effects program (tests/xodk, MIT) on the GP model; with
# --runner SCENARIO a drop-in for XODK's tools/dsp_frame_runner.
add_executable(test_apu_gp_effects src/tests/test_apu_gp_effects.cpp)
target_include_directories(test_apu_gp_effects PRIVATE src src/cpu)
target_link_libraries(test_apu_gp_effects PRIVATE xermu_cpu)
target_compile_definitions(test_apu_gp_effects PRIVATE XERMU_XODK_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/xodk")
xermu_warnings(test_apu_gp_effects)

# Host audio: voice processor sample generation, AC'97 DMA and the sink.
add_executable(test_apu_vp src/tests/test_apu_vp.cpp)
target_include_directories(test_apu_vp PRIVATE src src/cpu)
target_link_libraries(test_apu_vp PRIVATE xermu_cpu)  # xlog
xermu_warnings(test_apu_vp)
if(NOT MSVC)
    target_link_libraries(test_apu_vp PRIVATE Threads::Threads)
endif()

# Host audio: the drift controller of the frontend's audio sink
add_executable(test_audio_host src/tests/test_audio_host.cpp)
target_include_directories(test_audio_host PRIVATE src)
xermu_warnings(test_audio_host)

# The DSP JIT against the interpreter: random programs, whole-state compare
add_executable(test_apu_dsp_jit src/tests/test_apu_dsp_jit.cpp)
target_include_directories(test_apu_dsp_jit PRIVATE src src/cpu)
target_link_libraries(test_apu_dsp_jit PRIVATE xermu_cpu)
xermu_warnings(test_apu_dsp_jit)

# Nothing of one machine reaches the next: devices at power-on after a
# dirtied machine, the host audio sink reset, the renderer's power-on state
# buffer (with volk: the header only, no GPU)
add_executable(test_machine_reset src/tests/test_machine_reset.cpp)
target_include_directories(test_machine_reset PRIVATE src src/cpu)
target_link_libraries(test_machine_reset PRIVATE xermu_cpu)
xermu_warnings(test_machine_reset)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_machine_reset PRIVATE Threads::Threads)
endif()
if(TARGET volk)
    target_link_libraries(test_machine_reset PRIVATE volk Vulkan::Headers)
    target_compile_definitions(test_machine_reset PRIVATE XERMU_TEST_RENDERER_RESET)
endif()

# ---------------------------------------------------------------------------
# Device event queue, device workers and the run loop's commit point
# ---------------------------------------------------------------------------
add_executable(test_hle_gpu_time src/tests/test_hle_gpu_time.cpp)
target_include_directories(test_hle_gpu_time PRIVATE src src/cpu)
target_link_libraries(test_hle_gpu_time PRIVATE xermu_cpu)
xermu_warnings(test_hle_gpu_time)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_hle_gpu_time PRIVATE Threads::Threads)
endif()

add_executable(test_hle_relaunch src/tests/test_hle_relaunch.cpp)
target_include_directories(test_hle_relaunch PRIVATE src src/cpu)
target_link_libraries(test_hle_relaunch PRIVATE xermu_cpu)
xermu_warnings(test_hle_relaunch)
if(NOT MSVC)
    target_link_libraries(test_hle_relaunch PRIVATE Threads::Threads)
endif()

add_executable(test_hle_xiso src/tests/test_hle_xiso.cpp)
target_include_directories(test_hle_xiso PRIVATE src src/cpu)
target_link_libraries(test_hle_xiso PRIVATE xermu_cpu xermu_libarchive)
xermu_warnings(test_hle_xiso)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_hle_xiso PRIVATE Threads::Threads)
endif()

add_executable(test_device_events src/tests/test_device_events.cpp)
target_include_directories(test_device_events PRIVATE src src/cpu)
target_link_libraries(test_device_events PRIVATE xermu_cpu)
xermu_warnings(test_device_events)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_device_events PRIVATE Threads::Threads)
endif()

# ---------------------------------------------------------------------------
# C++ unit tests (no NASM dependency)
# ---------------------------------------------------------------------------
add_executable(test_x64 src/tests/test_x64.cpp)
xermu_warnings(test_x64)
target_link_libraries(test_x64 PRIVATE xermu_cpu)

add_executable(test_fuzz src/tests/test_fuzz.cpp)

xermu_warnings(test_fuzz)
target_include_directories(test_fuzz PRIVATE src/cpu)
target_link_libraries(test_fuzz PRIVATE xermu_cpu)

add_executable(test_smc_data src/tests/test_smc_data.cpp)

xermu_warnings(test_smc_data)
target_include_directories(test_smc_data PRIVATE src/cpu)
target_link_libraries(test_smc_data PRIVATE xermu_cpu)
add_executable(test_p6_isa src/tests/test_p6_isa.cpp)
xermu_warnings(test_p6_isa)
target_include_directories(test_p6_isa PRIVATE src/cpu)
target_link_libraries(test_p6_isa PRIVATE xermu_cpu)
# The SingleStepTests 80386 real-mode suite, transposed to flat mode (data
# not in the repository: XERMU_SST386_DIR, else skipped).
add_executable(test_sst386 src/tests/test_sst386.cpp)
xermu_warnings(test_sst386)
target_include_directories(test_sst386 PRIVATE src/cpu)
target_link_libraries(test_sst386 PRIVATE xermu_cpu zlibstatic)
add_test(NAME sst386 COMMAND test_sst386)
set_tests_properties(sst386 PROPERTIES SKIP_RETURN_CODE 77)
add_executable(test_smc_threads src/tests/test_smc_threads.cpp)
xermu_warnings(test_smc_threads)
target_include_directories(test_smc_threads PRIVATE src/cpu)
target_link_libraries(test_smc_threads PRIVATE xermu_cpu)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_smc_threads PRIVATE Threads::Threads)
endif()
add_executable(test_spin src/tests/test_spin.cpp)
xermu_warnings(test_spin)
target_include_directories(test_spin PRIVATE src/cpu)
target_link_libraries(test_spin PRIVATE xermu_cpu)
add_executable(test_cycle_cost src/tests/test_cycle_cost.cpp)
xermu_warnings(test_cycle_cost)
target_include_directories(test_cycle_cost PRIVATE src/cpu)
target_link_libraries(test_cycle_cost PRIVATE xermu_cpu)
add_test(NAME cycle_cost COMMAND test_cycle_cost)
add_executable(test_fpu_state src/tests/test_fpu_state.cpp)
xermu_warnings(test_fpu_state)
target_include_directories(test_fpu_state PRIVATE src/cpu)
target_link_libraries(test_fpu_state PRIVATE xermu_cpu)
add_executable(test_unpaged_aliases src/tests/test_unpaged_aliases.cpp)
xermu_warnings(test_unpaged_aliases)
target_include_directories(test_unpaged_aliases PRIVATE src/cpu)
target_link_libraries(test_unpaged_aliases PRIVATE xermu_cpu)

add_executable(test_xlog src/tests/test_xlog.cpp)
target_include_directories(test_xlog PRIVATE src/cpu)
target_link_libraries(test_xlog PRIVATE xermu_cpu)
xermu_warnings(test_xlog)

add_test(NAME hle_guest_access
         COMMAND ${CMAKE_COMMAND} -DHLE_DIR=${CMAKE_CURRENT_SOURCE_DIR}/src/systems/microsoft/xbox/hle
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/src/tests/check_hle_guest_access.cmake)
# Diagnostics go through xlog: no raw printf / std::cout outside src/tests
# and src/tools.
add_test(NAME no_raw_prints
         COMMAND ${CMAKE_COMMAND} -DSRC_DIR=${CMAKE_CURRENT_SOURCE_DIR}/src
                 -P ${CMAKE_CURRENT_SOURCE_DIR}/src/tests/check_no_raw_prints.cmake)

add_executable(test_identity_remap src/tests/test_identity_remap.cpp)
xermu_warnings(test_identity_remap)
target_include_directories(test_identity_remap PRIVATE src/cpu)
target_link_libraries(test_identity_remap PRIVATE xermu_cpu)
add_executable(test_unpaged_overlay src/tests/test_unpaged_overlay.cpp)
xermu_warnings(test_unpaged_overlay)
target_include_directories(test_unpaged_overlay PRIVATE src/cpu)
target_link_libraries(test_unpaged_overlay PRIVATE xermu_cpu)
add_executable(test_guest_debug src/tests/test_guest_debug.cpp)
xermu_warnings(test_guest_debug)
target_include_directories(test_guest_debug PRIVATE src/cpu)
target_link_libraries(test_guest_debug PRIVATE xermu_cpu)

add_executable(test_lib86cpu_compat src/tests/test_lib86cpu_compat.cpp)

xermu_warnings(test_lib86cpu_compat)
target_link_libraries(test_lib86cpu_compat PRIVATE xermu_lib86cpu)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_lib86cpu_compat PRIVATE Threads::Threads)
endif()

add_executable(test_lib86cpu_boot src/tests/test_lib86cpu_boot.cpp)

xermu_warnings(test_lib86cpu_boot)
target_link_libraries(test_lib86cpu_boot PRIVATE xermu_lib86cpu)

# Files inside archives, built XDVDFS images, discs in archives (src/vfs).
add_executable(test_vfs src/tests/test_vfs.cpp)
target_include_directories(test_vfs PRIVATE src src/cpu)
target_link_libraries(test_vfs PRIVATE xermu_vfs xermu_libarchive xermu_frontend_core)
xermu_warnings(test_vfs)

# qcow2 disk images: tiny ones built in the test (src/vfs/qcow2_image.cpp).
add_executable(test_qcow2 src/tests/test_qcow2.cpp)
target_include_directories(test_qcow2 PRIVATE src)
target_link_libraries(test_qcow2 PRIVATE xermu_vfs zlibstatic)
xermu_warnings(test_qcow2)
add_test(NAME qcow2 COMMAND test_qcow2)

# A stop request (SIGTERM) during hard disk writes ends the process cleanly
# and leaves a consistent qcow2 image and FATX volume (core/stop_request.hpp).
add_executable(test_stop_request src/tests/test_stop_request.cpp src/core/stop_request.cpp src/cpu/log.cpp)
target_include_directories(test_stop_request PRIVATE src)
target_link_libraries(test_stop_request PRIVATE xermu_vfs zlibstatic)
xermu_warnings(test_stop_request)
# POSIX only: the driver sends SIGTERM and runs the test binary itself.
find_package(Python3 COMPONENTS Interpreter)
if(Python3_Interpreter_FOUND AND NOT WIN32)
    add_test(NAME stop_request COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/stop_request_test.py
             $<TARGET_FILE:test_stop_request>)
    set_tests_properties(stop_request PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 120)
endif()

# Dashboard versions and choice on synthetic XBEs (media/dashboard.cpp).
add_executable(test_dashboard src/tests/test_dashboard.cpp)
target_include_directories(test_dashboard PRIVATE src)
target_link_libraries(test_dashboard PRIVATE xermu_xbox_media)
xermu_warnings(test_dashboard)
add_test(NAME dashboard COMMAND test_dashboard)

add_executable(test_api src/tests/test_api.cpp)
target_link_libraries(test_api PRIVATE xermu_cpu)
xermu_warnings(test_api)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_api PRIVATE Threads::Threads)
endif()

foreach(t x64 fuzz unpaged_aliases identity_remap unpaged_overlay guest_debug fpu_state spin smc_data smc_threads p6_isa xbox_clocks input_replay stall_timing gdb_stub api lib86cpu_compat lib86cpu_boot pe_loader
          nv2a_rdi_ptimer apu_dsp apu_vp apu_dsp_jit audio_host device_events basic block_rw nboxkrnl_ports nboxkrnl_io nboxkrnl_paths nboxkrnl_boot
          nboxkrnl_keys cert_keys console_mac nboxkrnl_e2e hle_fs hle_kernel_image hle_timers title_updates game_patches online_session usb_xid usb_passthrough nvnet net_nat net_tap eeprom frontend hle_objects hle_paging hle_exports hle_smc hle_smbus
          ide_ata ide_atapi pic8259 boot_clock xlog machine_reset hle_gpu_time hle_relaunch hle_xiso vfs apu_gp_effects)
    add_test(NAME ${t} COMMAND test_${t} WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
endforeach()
set_tests_properties(fuzz PROPERTIES SKIP_RETURN_CODE 77)
add_test(NAME apu_dsp_silicon COMMAND test_apu_dsp_silicon WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
set_tests_properties(apu_dsp_silicon PROPERTIES SKIP_RETURN_CODE 77)
# The push buffer parser's shared unorm conversion (nv2a_common.glsl) against
# IEEE division, as the CPU pusher compiles it.
add_executable(test_nv2a_unorm src/tests/test_nv2a_unorm.cpp)
target_include_directories(test_nv2a_unorm PRIVATE src src/cpu)
target_link_libraries(test_nv2a_unorm PRIVATE xermu_nv2a_cpu xermu_cpu)
xermu_warnings(test_nv2a_unorm)
xermu_shader_cpp(test_nv2a_unorm)
add_test(NAME nv2a_unorm COMMAND test_nv2a_unorm WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# The anti-aliased surfaces' pixel grid arithmetic (nv2a_common.glsl msaa_*).
add_executable(test_nv2a_msaa src/tests/test_nv2a_msaa.cpp)
target_include_directories(test_nv2a_msaa PRIVATE src src/cpu)
target_link_libraries(test_nv2a_msaa PRIVATE xermu_nv2a_cpu xermu_cpu)
xermu_warnings(test_nv2a_msaa)
xermu_shader_cpp(test_nv2a_msaa)
add_test(NAME nv2a_msaa COMMAND test_nv2a_msaa WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
# The exact fast-forward of counting loops (counter_loop.hpp) against brute force.
add_executable(test_counter_loop src/tests/test_counter_loop.cpp)
target_include_directories(test_counter_loop PRIVATE src src/cpu)
target_link_libraries(test_counter_loop PRIVATE xermu_cpu)
xermu_warnings(test_counter_loop)
add_test(NAME counter_loop COMMAND test_counter_loop)
# The NV2A register header (gpu/shaders/nv2a_regs.h): its field wrappers in C++
# and, compiled by glslang, in GLSL.
add_executable(test_nv2a_regs src/tests/test_nv2a_regs.cpp)
target_include_directories(test_nv2a_regs PRIVATE src)
xermu_warnings(test_nv2a_regs)
add_test(NAME nv2a_regs COMMAND test_nv2a_regs)
if(TARGET glslang-standalone)   # glslang is fetched with the frontend only
    add_test(NAME nv2a_regs_glsl COMMAND $<TARGET_FILE:glslang-standalone> -V --target-env vulkan1.2 -S comp
             ${CMAKE_CURRENT_SOURCE_DIR}/src/tests/nv2a_regs_check.comp.glsl -o ${CMAKE_CURRENT_BINARY_DIR}/nv2a_regs_check.spv)
endif()
# The register slots (gpu/shaders/nv2a_slots.h) against their list.
add_executable(test_nv2a_slots src/tests/test_nv2a_slots.cpp)
target_include_directories(test_nv2a_slots PRIVATE src)
xermu_warnings(test_nv2a_slots)
add_test(NAME nv2a_slots COMMAND test_nv2a_slots)
# The parser's method codes (gpu/shaders/nv2a_method_code.glsl) against their rules.
add_executable(test_nv2a_method_code src/tests/test_nv2a_method_code.cpp)
target_include_directories(test_nv2a_method_code PRIVATE src)
xermu_shader_cpp(test_nv2a_method_code)
xermu_warnings(test_nv2a_method_code)
add_test(NAME nv2a_method_code COMMAND test_nv2a_method_code)
# The NV2A texel decode shared by the shaders and the texture cache (nv2a_texdecode.glsl, compiled as C++): bit for bit against references.
# The RAMHT hash and lookup (gpu/shaders/nv2a_ramht.glsl).
add_executable(test_nv2a_ramht src/tests/test_nv2a_ramht.cpp)
target_include_directories(test_nv2a_ramht PRIVATE src)
xermu_warnings(test_nv2a_ramht)
add_test(NAME nv2a_ramht COMMAND test_nv2a_ramht)
add_executable(test_nv2a_texdecode src/tests/test_nv2a_texdecode.cpp)
target_include_directories(test_nv2a_texdecode PRIVATE src)
# (No FMA contraction: the shader side's `precise` sums, the reference's single roundings.)
target_compile_options(test_nv2a_texdecode PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-ffp-contract=off -fwrapv>)
xermu_warnings(test_nv2a_texdecode)
xermu_shader_cpp(test_nv2a_texdecode)
add_test(NAME nv2a_texdecode COMMAND test_nv2a_texdecode)
# The texture stages' class words for the fragment shader key (nv2a_tex_key.glsl, compiled as C++).
add_executable(test_nv2a_tex_key src/tests/test_nv2a_tex_key.cpp)
target_include_directories(test_nv2a_tex_key PRIVATE src)
target_link_libraries(test_nv2a_tex_key PRIVATE xermu_nv2a_cpu)
xermu_warnings(test_nv2a_tex_key)
xermu_shader_cpp(test_nv2a_tex_key)
add_test(NAME nv2a_tex_key COMMAND test_nv2a_tex_key)
# The NV2A fixed-point filter helpers (nv2a_filter.glsl, compiled as C++): exact sum recovery.
add_executable(test_nv2a_filter src/tests/test_nv2a_filter.cpp)
target_include_directories(test_nv2a_filter PRIVATE src)
target_compile_options(test_nv2a_filter PRIVATE $<$<NOT:$<CXX_COMPILER_ID:MSVC>>:-ffp-contract=off>)
xermu_warnings(test_nv2a_filter)
xermu_shader_cpp(test_nv2a_filter)
add_test(NAME nv2a_filter COMMAND test_nv2a_filter)
# The X1A7R8G8B8 alpha helpers (nv2a_surface_a7.glsl, compiled as C++).
add_executable(test_nv2a_surface_a7 src/tests/test_nv2a_surface_a7.cpp)
target_include_directories(test_nv2a_surface_a7 PRIVATE src)
xermu_warnings(test_nv2a_surface_a7)
xermu_shader_cpp(test_nv2a_surface_a7)
add_test(NAME nv2a_surface_a7 COMMAND test_nv2a_surface_a7)
# A colour surface pixel's RAM bits <-> render target (nv2a_surface_word.glsl, as C++).
add_executable(test_nv2a_surface_word src/tests/test_nv2a_surface_word.cpp)
target_include_directories(test_nv2a_surface_word PRIVATE src)
xermu_warnings(test_nv2a_surface_word)
xermu_shader_cpp(test_nv2a_surface_word)
add_test(NAME nv2a_surface_word COMMAND test_nv2a_surface_word)
# The 16-bit surface dither (nv2a_dither.glsl, compiled as C++).
add_executable(test_nv2a_dither src/tests/test_nv2a_dither.cpp)
target_include_directories(test_nv2a_dither PRIVATE src)
xermu_warnings(test_nv2a_dither)
xermu_shader_cpp(test_nv2a_dither)
add_test(NAME nv2a_dither COMMAND test_nv2a_dither)
# Aliased line coverage (nv2a_line.glsl, compiled as C++).
add_executable(test_nv2a_line src/tests/test_nv2a_line.cpp)
target_include_directories(test_nv2a_line PRIVATE src)
xermu_warnings(test_nv2a_line)
xermu_shader_cpp(test_nv2a_line)
add_test(NAME nv2a_line COMMAND test_nv2a_line)
# The GPU time model's costs (nv2a_cost.glsl, compiled as C++) against XODK's console numbers.
add_executable(test_nv2a_cost src/tests/test_nv2a_cost.cpp)
target_include_directories(test_nv2a_cost PRIVATE src)
xermu_warnings(test_nv2a_cost)
xermu_shader_cpp(test_nv2a_cost)
add_test(NAME nv2a_cost COMMAND test_nv2a_cost)
# The pixel pipeline's fixed-point conversions (nv2a_convert.glsl, compiled as C++).
add_executable(test_nv2a_convert src/tests/test_nv2a_convert.cpp)
target_include_directories(test_nv2a_convert PRIVATE src)
xermu_warnings(test_nv2a_convert)
xermu_shader_cpp(test_nv2a_convert)
add_test(NAME nv2a_convert COMMAND test_nv2a_convert)
# The texture cache's dirty-list invalidation against the parser's mark_dirty (no GPU).
# It needs the shader headers and Vulkan's, so it is built only with the frontend.
if(TARGET shader_spirv)
    add_executable(test_nv2a_texcache_dirty src/tests/test_nv2a_texcache_dirty.cpp)
    add_dependencies(test_nv2a_texcache_dirty shader_spirv)
    target_include_directories(test_nv2a_texcache_dirty PRIVATE src src/cpu ${CMAKE_CURRENT_BINARY_DIR}/shaders)
    target_link_libraries(test_nv2a_texcache_dirty PRIVATE xermu_nv2a_vk)
    xermu_warnings(test_nv2a_texcache_dirty)
    add_test(NAME nv2a_texcache_dirty COMMAND test_nv2a_texcache_dirty)
    # The renderer's state slots: what a batch's raster passes read from its
    # slot equals one state buffer (XERMU_VK_STATE_SLOTS=1), CPU pusher, no GPU.
    add_executable(test_nv2a_state_slots src/tests/test_nv2a_state_slots.cpp)
    add_dependencies(test_nv2a_state_slots shader_spirv)
    target_include_directories(test_nv2a_state_slots PRIVATE src src/cpu ${CMAKE_CURRENT_BINARY_DIR}/shaders)
    target_link_libraries(test_nv2a_state_slots PRIVATE xermu_nv2a_cpu xermu_cpu volk Vulkan::Headers)
    xermu_warnings(test_nv2a_state_slots)
    add_test(NAME nv2a_state_slots COMMAND test_nv2a_state_slots)
    # Memory to memory format: strides, notifier record (the parser's C++ build, no GPU).
    add_executable(test_nv2a_m2mf src/tests/test_nv2a_m2mf.cpp)
    add_dependencies(test_nv2a_m2mf shader_spirv)
    target_include_directories(test_nv2a_m2mf PRIVATE src src/cpu ${CMAKE_CURRENT_BINARY_DIR}/shaders)
    target_link_libraries(test_nv2a_m2mf PRIVATE xermu_nv2a_cpu xermu_cpu volk Vulkan::Headers)
    xermu_warnings(test_nv2a_m2mf)
    add_test(NAME nv2a_m2mf COMMAND test_nv2a_m2mf)
    # The pages a queued batch reads (watch_sources) and the executor's
    # flush-before-store hook (no GPU).
    add_executable(test_nv2a_coherence src/tests/test_nv2a_coherence.cpp)
    add_dependencies(test_nv2a_coherence shader_spirv)
    target_include_directories(test_nv2a_coherence PRIVATE src src/cpu ${CMAKE_CURRENT_BINARY_DIR}/shaders)
    target_link_libraries(test_nv2a_coherence PRIVATE xermu_nv2a_vk)
    xermu_warnings(test_nv2a_coherence)
    add_test(NAME nv2a_coherence COMMAND test_nv2a_coherence)
    # The lag model's CPU-thread fetch and stall scanner against the CPU
    # parser (nv2a_fetch.hpp): the same stop points (no GPU).
    add_executable(test_nv2a_fetch src/tests/test_nv2a_fetch.cpp)
    add_dependencies(test_nv2a_fetch shader_spirv)
    target_include_directories(test_nv2a_fetch PRIVATE src src/cpu ${CMAKE_CURRENT_BINARY_DIR}/shaders)
    target_link_libraries(test_nv2a_fetch PRIVATE xermu_nv2a_cpu xermu_cpu volk Vulkan::Headers)
    xermu_warnings(test_nv2a_fetch)
    add_test(NAME nv2a_fetch COMMAND test_nv2a_fetch)
    # The NV2A render thread (XERMU_VK_RENDER_THREAD=1): the job queue, and the
    # lag model with the thread on against it off over the CPU parser (no GPU).
    add_executable(test_nv2a_render_thread src/tests/test_nv2a_render_thread.cpp)
    add_dependencies(test_nv2a_render_thread shader_spirv)
    target_include_directories(test_nv2a_render_thread PRIVATE src src/cpu ${CMAKE_CURRENT_BINARY_DIR}/shaders)
    target_link_libraries(test_nv2a_render_thread PRIVATE xermu_nv2a_cpu xermu_cpu volk Vulkan::Headers)
    xermu_warnings(test_nv2a_render_thread)
    add_test(NAME nv2a_render_thread COMMAND test_nv2a_render_thread)
endif()
# Polling loops on a timer port skipped up to the next device tick (poll_loop.cpp).
add_executable(test_poll_loop src/tests/test_poll_loop.cpp)
target_include_directories(test_poll_loop PRIVATE src src/cpu)
target_link_libraries(test_poll_loop PRIVATE xermu_cpu)
xermu_warnings(test_poll_loop)
# One test per loop shape: under Rosetta 2 the first five together take about 90 s,
# near CI's 120 s per test.
foreach(poll_case cromwell_wait ke_stall popcnt_refused count_in_memory ram_wait ram_wait_rare call_wait hle_time_wait hle_time_arg_wait hle_time_arg_changed)
    list(LENGTH poll_cases_done poll_index)
    add_test(NAME poll_loop_${poll_case} COMMAND test_poll_loop ${poll_index})
    list(APPEND poll_cases_done ${poll_case})
endforeach()

# Device models (MMIO/PIO) clock by clock.
add_executable(test_pit8254 src/tests/test_pit8254.cpp)
target_include_directories(test_pit8254 PRIVATE src src/cpu)
xermu_warnings(test_pit8254)
add_test(NAME pit8254 COMMAND test_pit8254)
add_executable(test_rtc_cmos src/tests/test_rtc_cmos.cpp)
target_include_directories(test_rtc_cmos PRIVATE src src/cpu)
xermu_warnings(test_rtc_cmos)
add_test(NAME rtc_cmos COMMAND test_rtc_cmos)
add_executable(test_ide_seq src/tests/test_ide_seq.cpp)
target_include_directories(test_ide_seq PRIVATE src src/cpu)
xermu_warnings(test_ide_seq)
add_test(NAME ide_seq COMMAND test_ide_seq)

add_executable(test_drive_mechanics src/tests/test_drive_mechanics.cpp)
target_include_directories(test_drive_mechanics PRIVATE src src/cpu)
xermu_warnings(test_drive_mechanics)
add_test(NAME drive_mechanics COMMAND test_drive_mechanics)
add_executable(test_legacy_ports src/tests/test_legacy_ports.cpp)
target_include_directories(test_legacy_ports PRIVATE src src/cpu)
target_link_libraries(test_legacy_ports PRIVATE xermu_cpu)
xermu_warnings(test_legacy_ports)
add_test(NAME legacy_ports COMMAND test_legacy_ports)
add_executable(test_acpi_pm src/tests/test_acpi_pm.cpp)
target_include_directories(test_acpi_pm PRIVATE src src/cpu)
target_link_libraries(test_acpi_pm PRIVATE xermu_cpu)
xermu_warnings(test_acpi_pm)
add_test(NAME acpi_pm COMMAND test_acpi_pm)
add_executable(test_bios_pubkey src/tests/test_bios_pubkey.cpp)
target_include_directories(test_bios_pubkey PRIVATE src)
xermu_warnings(test_bios_pubkey)
add_test(NAME bios_pubkey COMMAND test_bios_pubkey)
add_executable(test_known_images src/tests/test_known_images.cpp)
target_include_directories(test_known_images PRIVATE src)
xermu_warnings(test_known_images)
add_test(NAME known_images COMMAND test_known_images)
# The console board table and Auto's choice (board_profiles.hpp).
add_executable(test_board_profiles src/tests/test_board_profiles.cpp)
target_include_directories(test_board_profiles PRIVATE src)
xermu_warnings(test_board_profiles)
add_test(NAME board_profiles COMMAND test_board_profiles)

# The CPU's cached stores into a device that ignores writes (cached_stores.hpp).
add_executable(test_cached_stores src/tests/test_cached_stores.cpp)
target_include_directories(test_cached_stores PRIVATE src)
xermu_warnings(test_cached_stores)
add_test(NAME cached_stores COMMAND test_cached_stores)
add_executable(test_pci_bars src/tests/test_pci_bars.cpp)
target_include_directories(test_pci_bars PRIVATE src src/cpu)
target_link_libraries(test_pci_bars PRIVATE xermu_cpu)
xermu_warnings(test_pci_bars)
add_test(NAME pci_bars COMMAND test_pci_bars)
add_executable(test_mcpx_boot src/tests/test_mcpx_boot.cpp)
target_include_directories(test_mcpx_boot PRIVATE src src/cpu)
target_link_libraries(test_mcpx_boot PRIVATE xermu_cpu)
xermu_warnings(test_mcpx_boot)
add_test(NAME mcpx_boot COMMAND test_mcpx_boot WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
add_executable(test_linux_boot src/tests/test_linux_boot.cpp)
target_include_directories(test_linux_boot PRIVATE src src/cpu)
target_link_libraries(test_linux_boot PRIVATE xermu_cpu)
xermu_warnings(test_linux_boot)
add_test(NAME linux_boot COMMAND test_linux_boot WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
add_executable(test_hle_media src/tests/test_hle_media.cpp)
target_include_directories(test_hle_media PRIVATE src src/cpu)
target_link_libraries(test_hle_media PRIVATE xermu_cpu)
xermu_warnings(test_hle_media)
if(NOT MSVC)
    find_package(Threads REQUIRED)
    target_link_libraries(test_hle_media PRIVATE Threads::Threads)
endif()
add_test(NAME hle_media COMMAND test_hle_media WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
add_executable(test_smc_host src/tests/test_smc_host.cpp)
target_include_directories(test_smc_host PRIVATE src src/cpu)
target_link_libraries(test_smc_host PRIVATE xermu_cpu)
xermu_warnings(test_smc_host)
add_test(NAME smc_host COMMAND test_smc_host)

# The guest's flicker / soft display filter: HLE's AvSendTVEncoderOption
# options 11 and 14 write the CX25871 registers, guest_display_filter.hpp decodes them.
add_executable(test_display_filter src/tests/test_display_filter.cpp)
target_include_directories(test_display_filter PRIVATE src src/cpu)
target_link_libraries(test_display_filter PRIVATE xermu_cpu)
xermu_warnings(test_display_filter)
add_test(NAME display_filter COMMAND test_display_filter)

# oxkrnl's VAD tree (oxkrnl/src/vad_tree.cpp, from nboxkrnl) built on the host:
# a model-based property test, with and without failed pool allocations.
add_executable(test_oxkrnl_vad_tree src/tests/test_oxkrnl_vad_tree.cpp oxkrnl/src/vad_tree.cpp)
target_include_directories(test_oxkrnl_vad_tree PRIVATE src/tests)
target_compile_definitions(test_oxkrnl_vad_tree PRIVATE VAD_TREE_HOST_HEADER=\"oxkrnl_vad_host.hpp\")
xermu_warnings(test_oxkrnl_vad_tree)
add_test(NAME oxkrnl_vad_tree COMMAND test_oxkrnl_vad_tree 1 20000)
add_test(NAME oxkrnl_vad_tree_oom COMMAND test_oxkrnl_vad_tree 2 20000 oom)

# ---------------------------------------------------------------------------
# NASM test binary assembly (optional — only if NASM is installed)
# ---------------------------------------------------------------------------
find_program(NASM_EXECUTABLE nasm)

set(TEST_ASM_FILES
    src/tests/alu.asm
    src/tests/memory.asm
    src/tests/flow.asm
    src/tests/fpu.asm
    src/tests/sse.asm
    src/tests/advanced.asm
    src/tests/string.asm
    src/tests/segment.asm
    src/tests/indirect.asm
    src/tests/privileged.asm
    src/tests/misc.asm
    src/tests/smc.asm
    src/tests/interrupt.asm
    src/tests/paging.asm
    src/tests/xbox.asm
    src/tests/hle.asm
    src/tests/seh.asm
    src/tests/io_driver.asm
    src/tests/linking.asm
    src/tests/pic.asm
    src/tests/pit.asm
    src/tests/nv2a_timer.asm
    src/tests/pcrtc.asm
    src/tests/smbus.asm
    src/tests/nv2a_gpu.asm
    src/tests/esp_mem.asm
    src/tests/esp_lea.asm
    src/tests/apu.asm
    src/tests/ide.asm
    src/tests/usb.asm
    src/tests/mtrr.asm
    src/tests/gdt_tss.asm
    src/tests/far_transfer.asm
    src/tests/flash.asm
    src/tests/pfifo.asm
    src/tests/ac97.asm
    src/tests/pci.asm
    src/tests/pvideo.asm
    src/tests/pbus.asm
    src/tests/pramdac.asm
    src/tests/ptimer_alarm.asm
    src/tests/smbus_smc.asm
    src/tests/ide_dma.asm
    src/tests/usb_ohci.asm
    src/tests/flash_cmd.asm
    src/tests/apu_voice.asm
    src/tests/nv2a_pmc.asm
    src/tests/xbox_io.asm
    src/tests/fastmem.asm
    src/tests/smc_stress.asm
    src/tests/div_error.asm
    src/tests/mmio_alu.asm
    src/tests/ud2.asm
    src/tests/movx.asm
    src/tests/bounds.asm
    src/tests/memflags.asm
    src/tests/tlb.asm
    src/tests/smc_alias.asm
    src/tests/dflag.asm
    src/tests/sreg_stack.asm
    src/tests/fxsave.asm
    src/tests/straddle.asm
    src/tests/flags_live.asm
    src/tests/host_ud.asm
    src/tests/sse_align_gp.asm
    src/tests/cross_page_remap.asm
    src/tests/guest_isa.asm
    src/tests/straddle_stack.asm
    src/tests/smc_paging.asm
    src/tests/smc_selfcheck.asm
    src/tests/loop_flags.asm
    src/tests/helper_pf.asm
    src/tests/mmio_forms.asm
    src/tests/stack16.asm
    src/tests/if_inline.asm
    src/tests/spin_reads.asm
    src/tests/determinism.asm
    src/tests/tlb_time.asm
    src/tests/host_timing.asm
    src/tests/irq_exit.asm
    src/tests/pit_pmtmr.asm
    src/tests/prefetch_nofault.asm
    src/tests/io_cost.asm
    src/tests/timer_steps.asm
    src/tests/ide_pio_timing.asm
    src/tests/mmio_cost.asm
    src/tests/ide_dma_timing.asm
    src/tests/ide_dma_instant.asm
)

if(NASM_EXECUTABLE)
    message(STATUS "Found NASM: ${NASM_EXECUTABLE}")

    set(TEST_BINS "")
    foreach(asm_file ${TEST_ASM_FILES})
        get_filename_component(test_name ${asm_file} NAME_WE)
        set(bin_file ${CMAKE_CURRENT_BINARY_DIR}/tests/${test_name}.bin)
        add_custom_command(
            OUTPUT  ${bin_file}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/tests
            COMMAND ${NASM_EXECUTABLE} -f bin
                    -I${CMAKE_CURRENT_SOURCE_DIR}/src/tests/
                    -o ${bin_file}
                    ${CMAKE_CURRENT_SOURCE_DIR}/${asm_file}
            DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/${asm_file}
                    ${CMAKE_CURRENT_SOURCE_DIR}/src/tests/harness.inc
            COMMENT "Assembling ${asm_file} → ${test_name}.bin"
        )
        list(APPEND TEST_BINS ${bin_file})
    endforeach()

    add_custom_target(test_bins ALL DEPENDS ${TEST_BINS})

    # Benchmark workloads (bench/*.asm), run by tools/bench.py.
    file(GLOB BENCH_ASM_FILES CONFIGURE_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/bench/*.asm)
    set(BENCH_BINS "")
    foreach(asm_file ${BENCH_ASM_FILES})
        get_filename_component(bench_name ${asm_file} NAME_WE)
        set(bin_file ${CMAKE_CURRENT_BINARY_DIR}/bench/${bench_name}.bin)
        add_custom_command(
            OUTPUT  ${bin_file}
            COMMAND ${CMAKE_COMMAND} -E make_directory ${CMAKE_CURRENT_BINARY_DIR}/bench
            COMMAND ${NASM_EXECUTABLE} -f bin -I${CMAKE_CURRENT_SOURCE_DIR}/src/tests/
                    -o ${bin_file} ${asm_file}
            DEPENDS ${asm_file} ${CMAKE_CURRENT_SOURCE_DIR}/src/tests/harness.inc
            COMMENT "Assembling bench/${bench_name}.asm")
        list(APPEND BENCH_BINS ${bin_file})
    endforeach()
    add_custom_target(bench_bins ALL DEPENDS ${BENCH_BINS})

    foreach(asm_file ${TEST_ASM_FILES})
        get_filename_component(test_name ${asm_file} NAME_WE)
        set(bin_file ${CMAKE_CURRENT_BINARY_DIR}/tests/${test_name}.bin)
        if(test_name STREQUAL "xbox" OR test_name STREQUAL "hle" OR test_name STREQUAL "seh" OR test_name STREQUAL "io_driver" OR test_name STREQUAL "pic" OR test_name STREQUAL "pit" OR test_name STREQUAL "nv2a_timer" OR test_name STREQUAL "pcrtc" OR test_name STREQUAL "smbus" OR test_name STREQUAL "nv2a_gpu" OR test_name STREQUAL "apu" OR test_name STREQUAL "ide" OR test_name STREQUAL "usb" OR test_name STREQUAL "flash" OR test_name STREQUAL "pfifo" OR test_name STREQUAL "ac97" OR test_name STREQUAL "pci" OR test_name STREQUAL "pvideo" OR test_name STREQUAL "pbus" OR test_name STREQUAL "pramdac" OR test_name STREQUAL "ptimer_alarm" OR test_name STREQUAL "smbus_smc" OR test_name STREQUAL "ide_dma" OR test_name STREQUAL "usb_ohci" OR test_name STREQUAL "flash_cmd" OR test_name STREQUAL "apu_voice" OR test_name STREQUAL "nv2a_pmc" OR test_name STREQUAL "xbox_io" OR test_name STREQUAL "fastmem" OR test_name STREQUAL "smc_alias" OR test_name STREQUAL "determinism" OR test_name STREQUAL "tlb_time" OR test_name STREQUAL "pit_pmtmr" OR test_name STREQUAL "io_cost" OR test_name STREQUAL "timer_steps" OR test_name STREQUAL "ide_pio_timing" OR test_name STREQUAL "mmio_cost" OR test_name STREQUAL "ide_dma_timing")
            set(runner_args --xbox)
        else()
            set(runner_args)
        endif()
        if(test_name STREQUAL "ide_dma_instant")
            set(runner_args --xbox --ide-timing instant)
        endif()
        # Cycle time without HLE, as under a guest kernel (host_timing.asm).
        if(test_name STREQUAL "host_timing")
            set(runner_args --xbox --no-hle)
        endif()
        if(test_name STREQUAL "irq_exit")
            set(runner_args --xbox --no-hle --steps 4000000000)
        endif()
        # CLI/STI inline: a PIC and PIT without an HLE handler, as under a
        # guest kernel; also without the Xbox heuristics.  Under cycle time
        # the step limit counts cycles: test 7's million CLI/STI iterations
        # take 11 cycles each (STI 17 µops), past the default 10 million.
        if(test_name STREQUAL "if_inline")
            set(runner_args --xbox --no-hle --steps 40000000)
            add_test(NAME ${test_name}_generic
                     COMMAND test_runner --generic ${runner_args} ${bin_file})
        endif()
        # Each program runs in both memory modes.
        add_test(NAME ${test_name}
                 COMMAND test_runner ${runner_args} ${bin_file})
        add_test(NAME ${test_name}_handlers
                 COMMAND test_runner --mem-handlers ${runner_args} ${bin_file})
        # Generic machine (no Xbox heuristics; loop back-edges linked).
        if(NOT runner_args)
            add_test(NAME ${test_name}_generic
                     COMMAND test_runner --generic ${bin_file})
        endif()
        # Device-register forms: the test register file is only MMIO in
        # the generic memory map, so also run handler mode there.
        if(test_name STREQUAL "mmio_forms")
            add_test(NAME ${test_name}_generic_handlers
                     COMMAND test_runner --generic --mem-handlers ${bin_file})
        endif()
        # CLI/STI run in the trace with cycle time only; the default step
        # model (the stops) runs the same program as if_inline_steps.
        if(test_name STREQUAL "if_inline")
            set_tests_properties(${test_name} ${test_name}_handlers ${test_name}_generic
                                 PROPERTIES ENVIRONMENT XERMU_CYCLE_TIME=1)
            add_test(NAME ${test_name}_steps COMMAND test_runner ${runner_args} ${bin_file})
            set_tests_properties(${test_name}_steps PROPERTIES ENVIRONMENT XERMU_CYCLE_TIME=0)
        endif()
        # Without paged fastmem (on by default where the host can map guest
        # pages; XERMU_PAGED_FASTMEM=0): the soft-TLB lookup, for the paging
        # and SMC programs.
        if(test_name MATCHES "^(paging|smc_paging|tlb)$")
            add_test(NAME ${test_name}_soft_tlb COMMAND test_runner ${runner_args} ${bin_file})
            set_tests_properties(${test_name}_soft_tlb PROPERTIES ENVIRONMENT XERMU_PAGED_FASTMEM=0)
        endif()
        # Run twice with device threads off: the same hash of every clock read.
        if(test_name STREQUAL "determinism")
            add_test(NAME determinism_repeat COMMAND test_determinism ${bin_file})
        endif()
        # Guest time does not depend on the soft TLB's size.
        if(test_name STREQUAL "tlb_time")
            add_test(NAME tlb_time_sizes COMMAND test_determinism --tlb-sizes ${bin_file})
        endif()
        # Cycle time: guest timing does not depend on the host code (links,
        # code size, flushes).
        if(test_name STREQUAL "irq_exit")
            set_tests_properties(${test_name} ${test_name}_handlers PROPERTIES ENVIRONMENT XERMU_CYCLE_TIME=1)
        endif()
        if(test_name STREQUAL "host_timing")
            set_tests_properties(${test_name} ${test_name}_handlers PROPERTIES ENVIRONMENT XERMU_CYCLE_TIME=1)
            # One test per memory mode: under Rosetta 2 all variants together
            # take about 150 s, past CI's 120 s per test.
            add_test(NAME host_timing_variants COMMAND test_determinism --host-variants fastmem ${bin_file})
            add_test(NAME host_timing_variants_handlers COMMAND test_determinism --host-variants handlers ${bin_file})
        endif()
    endforeach()
endif()

# ---------------------------------------------------------------------------
# The open Xbox kernel (oxkrnl/, doc/design/oxkrnl.md): a guest-side xboxkrnl.exe,
# a project of its own built with clang and lld-link.  test_xkernel_boot
# boots it.  AUTO builds it when clang, lld-link and a Ninja or Makefile
# generator are available.
# ---------------------------------------------------------------------------
set(XERMU_BUILD_KERNEL AUTO CACHE STRING "Build the guest kernel in oxkrnl/ (ON, OFF, AUTO)")
set(_xk_enable OFF)
if(NOT XERMU_BUILD_KERNEL STREQUAL "OFF")
    set(_xk_hints "$ENV{ProgramFiles}/LLVM/bin" "C:/Program Files/LLVM/bin")
    set(_xk_clang_names clang)
    set(_xk_lld_names lld-link)
    foreach(v 21 20 19 18 17 16 15 14)
        list(APPEND _xk_clang_names clang-${v})
        list(APPEND _xk_lld_names lld-link-${v})
        list(APPEND _xk_hints "/usr/local/llvm${v}/bin")   # FreeBSD llvmNN packages
    endforeach()
    find_program(XERMU_KERNEL_CLANG NAMES ${_xk_clang_names} HINTS ${_xk_hints})
    find_program(XERMU_KERNEL_LINKER NAMES ${_xk_lld_names} HINTS ${_xk_hints})
    if(CMAKE_GENERATOR MATCHES "Ninja|Makefiles")
        set(_xk_generator ${CMAKE_GENERATOR})
        set(_xk_make ${CMAKE_MAKE_PROGRAM})
    else()
        find_program(XERMU_KERNEL_NINJA ninja)
        set(_xk_generator Ninja)
        set(_xk_make ${XERMU_KERNEL_NINJA})
    endif()
    if(XERMU_KERNEL_CLANG AND XERMU_KERNEL_LINKER AND _xk_make)
        set(_xk_enable ON)
    elseif(XERMU_BUILD_KERNEL STREQUAL "ON")
        message(FATAL_ERROR "XERMU_BUILD_KERNEL=ON needs clang, lld-link and Ninja or Make")
    else()
        message(STATUS "Guest kernel (oxkrnl/) not built: needs clang, lld-link and Ninja or Make")
    endif()
endif()

# Test: the persistent hard disk of retail kernel boots
add_executable(test_retail_disk src/tests/test_retail_disk.cpp)
target_include_directories(test_retail_disk PRIVATE src src/cpu)
target_link_libraries(test_retail_disk PRIVATE xermu_cpu)
xermu_warnings(test_retail_disk)
add_test(NAME retail_disk COMMAND test_retail_disk)

add_executable(test_xkernel_boot src/tests/test_xkernel_boot.cpp)
target_include_directories(test_xkernel_boot PRIVATE src src/cpu)
target_link_libraries(test_xkernel_boot PRIVATE xermu_cpu)
xermu_warnings(test_xkernel_boot)
if(UNIX)
    target_link_libraries(test_xkernel_boot PRIVATE m)
endif()
if(_xk_enable)
    include(ExternalProject)
    set(XERMU_KERNEL_DIR ${CMAKE_CURRENT_BINARY_DIR}/oxkrnl)
    ExternalProject_Add(xkernel
        SOURCE_DIR ${CMAKE_CURRENT_SOURCE_DIR}/oxkrnl
        BINARY_DIR ${XERMU_KERNEL_DIR}
        CMAKE_GENERATOR ${_xk_generator}
        CMAKE_ARGS -DCMAKE_TOOLCHAIN_FILE=${CMAKE_CURRENT_SOURCE_DIR}/oxkrnl/cmake/clang-i386-xbox.cmake
                   -DCMAKE_MAKE_PROGRAM=${_xk_make}
                   -DXK_CLANG=${XERMU_KERNEL_CLANG} -DXK_LLD_LINK=${XERMU_KERNEL_LINKER}
                   -DCMAKE_BUILD_TYPE=Release
        INSTALL_COMMAND ""
        BUILD_ALWAYS ON
        BUILD_BYPRODUCTS ${XERMU_KERNEL_DIR}/xboxkrnl.exe)
    add_dependencies(test_xkernel_boot xkernel)
    target_compile_definitions(test_xkernel_boot PRIVATE XERMU_KERNEL_IMAGE="${XERMU_KERNEL_DIR}/xboxkrnl.exe")
    # Every test of the kernel first brings the image up to date, so that a
    # ctest after a build of other targets never runs an old kernel.
    add_test(NAME xkernel_image COMMAND ${CMAKE_COMMAND} --build ${CMAKE_BINARY_DIR} --target xkernel)
    set_tests_properties(xkernel_image PROPERTIES LABELS kernel FIXTURES_SETUP xkernel_image)
    add_test(NAME xkernel_boot COMMAND test_xkernel_boot WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(xkernel_boot PROPERTIES LABELS kernel FIXTURES_REQUIRED xkernel_image SKIP_RETURN_CODE 77)
    add_test(NAME xkernel_selftest COMMAND test_xkernel_boot --selftest WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(xkernel_selftest PROPERTIES LABELS kernel FIXTURES_REQUIRED xkernel_image SKIP_RETURN_CODE 77)
    add_test(NAME xkernel_quick_reboot COMMAND test_xkernel_boot --quick-reboot WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(xkernel_quick_reboot PROPERTIES LABELS kernel FIXTURES_REQUIRED xkernel_image SKIP_RETURN_CODE 77)
    add_test(NAME xkernel_smc_events COMMAND test_xkernel_boot --smc-events WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(xkernel_smc_events PROPERTIES LABELS kernel FIXTURES_REQUIRED xkernel_image SKIP_RETURN_CODE 77)
    # The same with a development kit's 128 MB (the second instance memory copy)
    # and a Focus video encoder (the Av set-up of the other common board).
    add_test(NAME xkernel_selftest_128mb COMMAND test_xkernel_boot --selftest --ram 128 --encoder focus
             WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
    set_tests_properties(xkernel_selftest_128mb PROPERTIES LABELS kernel FIXTURES_REQUIRED xkernel_image SKIP_RETURN_CODE 77)
    # A Direct3D title under the open kernel, until it presents frames, e.g.
    # the XDK CreateDevice sample: -DXERMU_TEST_KERNEL_XBE=<path>/CreateDevice.xbe.
    # No GPU (the CPU pusher consumes the push buffer).
    set(XERMU_TEST_KERNEL_XBE "" CACHE FILEPATH "D3D XBE for the xkernel_title test (empty: test off)")
    if(XERMU_TEST_KERNEL_XBE)
        add_test(NAME xkernel_title COMMAND test_xkernel_boot --xbe ${XERMU_TEST_KERNEL_XBE} --expect-frames 4
                 WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
        set_tests_properties(xkernel_title PROPERTIES LABELS kernel FIXTURES_REQUIRED xkernel_image SKIP_RETURN_CODE 77 TIMEOUT 600)
    endif()
    # The XDK's compiled samples under the open kernel, each booted from a disc
    # image with its media until it presents frames:
    # -DXERMU_TEST_KERNEL_SAMPLES=<XDK>/Samples/Compiled (a directory per
    # sample, <Name>/<Name>.xbe and media).  Headless, no GPU.  Gamepad must
    # present 1000 frames, its controller page: its first 15 or so frames
    # each wait for the vblank in a busy loop (about 12M instructions a
    # frame, as on hardware), then it presents at every vblank.
    set(XERMU_TEST_KERNEL_SAMPLES "" CACHE PATH "Compiled XDK samples for the xkernel_<sample> tests (empty: off)")
    if(XERMU_TEST_KERNEL_SAMPLES)
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
        foreach(entry CreateDevice:8 Vertices:8 Matrices:8 Lights:8 Textures:8 Gamepad:1000)
            string(REPLACE ":" ";" entry "${entry}")
            list(GET entry 0 sample)
            list(GET entry 1 frames)
            add_test(NAME xkernel_${sample}
                     COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/xkernel_title_test.py
                             $<TARGET_FILE:test_xkernel_boot> ${XERMU_TEST_KERNEL_SAMPLES}/${sample} ${frames}
                     WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
            set_tests_properties(xkernel_${sample} PROPERTIES LABELS kernel FIXTURES_REQUIRED xkernel_image SKIP_RETURN_CODE 77 TIMEOUT 600)
        endforeach()
        # The same samples under the HLE kernel: device time must advance
        # per scheduler step (ZSprite renders through software method traps
        # that its DPC releases; see run_step's GPU_TRAP_TICKS).
        foreach(entry ZSprite:2800:0.5)
            string(REPLACE ":" ";" entry "${entry}")
            list(GET entry 0 sample)
            list(GET entry 1 steps)
            list(GET entry 2 min_seconds)
            add_test(NAME hle_time_${sample}
                     COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/hle_guest_time_test.py
                             $<TARGET_FILE:test_runner> ${XERMU_TEST_KERNEL_SAMPLES}/${sample} ${steps} ${min_seconds}
                     WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
            set_tests_properties(hle_time_${sample} PROPERTIES SKIP_RETURN_CODE 77 TIMEOUT 600)
        endforeach()
        # The frontend's scripted UI test (tools/frontend_ui_test.py): AlphaFog
        # as a two-disc XISO set through xermu's own window (SDL's dummy video
        # driver): eject, next disc, insert, power, the AV pack and the video
        # modes from hotkeys, the quick menu, the running bar and the settings,
        # under HLE and the open kernel.  Uses the GPU; about a minute each.
        if(XERMU_BUILD_FRONTEND)
            foreach(kernel hle xkernel)
                set(_ui_args --xermu $<TARGET_FILE:xermu> --sample ${XERMU_TEST_KERNEL_SAMPLES}/AlphaFog
                             --work ${CMAKE_CURRENT_BINARY_DIR}/frontend_ui_${kernel})
                if(kernel STREQUAL "xkernel")
                    list(APPEND _ui_args --xkernel ${XERMU_KERNEL_DIR}/xboxkrnl.exe)
                endif()
                add_test(NAME frontend_ui_${kernel}
                         COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/frontend_ui_test.py ${_ui_args})
                set_tests_properties(frontend_ui_${kernel} PROPERTIES LABELS "gpu;long" RUN_SERIAL TRUE
                                     SKIP_RETURN_CODE 77 TIMEOUT 1800)
            endforeach()
            set_tests_properties(frontend_ui_xkernel PROPERTIES FIXTURES_REQUIRED xkernel_image)
        endif()
    endif()
    # The Xbox kernel test suite (github.com/Cxbx-Reloaded/xbox_kernel_test_suite,
    # a default.xbe built with the expanded tests of its pull request 126,
    # 378 tests, kept outside the repository) under the open kernel: it must
    # reach its end with at least as many passing tests as the kernel passed
    # when the minimum was last set (331 of 378 on the published fork, with the
    # test stub key; IoQueryFileInformation and NtQueryInformationFile follow
    # the retail FATX behaviour the published tests do not expect yet).
    # RtlWalkFrameChain gives 10 frames where the suite expects 8: the chain
    # of a hardware log (the suite's pull request 75) with this XBE's call
    # depth is 10.  XcVerifyPKCS1Signature needs the
    # retail public key from the user's BIOS, see below.
    # A build of the older 87-test suite needs XERMU_TEST_KERNEL_SUITE_MIN=84.
    set(XERMU_TEST_KERNEL_SUITE_XBE "" CACHE FILEPATH "Xbox kernel test suite default.xbe for xkernel_test_suite (empty: off)")
    if(NOT DEFINED XERMU_TEST_KERNEL_SUITE_MIN)   # not cached, so that a raised minimum takes effect
        set(XERMU_TEST_KERNEL_SUITE_MIN 331)
    endif()
    # The user's own retail BIOS (optional): the boot takes the XBE public
    # key from it, and the two suite tests that need it must then pass too.
    # Without it the suite runs with Xermu's test stub key
    # (XERMU_STUB_PUBKEY=1, stub_pubkey.hpp, not a console key):
    # XePublicKeyData passes, and XcVerifyPKCS1Signature, which checks a
    # retail-key signature, is reported as skipped (needs user data).
    set(XERMU_TEST_KERNEL_SUITE_BIOS "" CACHE FILEPATH "The user's retail BIOS image for the suite's public-key tests (empty: they are skipped)")
    if(XERMU_TEST_KERNEL_SUITE_XBE)
        find_package(Python3 COMPONENTS Interpreter REQUIRED)
        set(_suite_key_args "")
        if(XERMU_TEST_KERNEL_SUITE_BIOS)
            set(_suite_key_args --key-bios ${XERMU_TEST_KERNEL_SUITE_BIOS})
        endif()
        add_test(NAME xkernel_test_suite
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/xkernel_suite_test.py
                         $<TARGET_FILE:test_xkernel_boot> ${XERMU_TEST_KERNEL_SUITE_XBE} ${XERMU_TEST_KERNEL_SUITE_MIN}
                         ${_suite_key_args}
                 WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
        set_tests_properties(xkernel_test_suite PROPERTIES LABELS kernel FIXTURES_REQUIRED xkernel_image SKIP_RETURN_CODE 77 TIMEOUT 900)
    endif()
    # The same suite under the HLE kernel (the XBE from the cache variable,
    # else the XERMU_TEST_KERNEL_SUITE_XBE environment variable; skipped
    # without one), with the HLE's minimum pass count; its pbkit video
    # output off (with it the verbose section tests take minutes).
    find_package(Python3 COMPONENTS Interpreter)
    if(Python3_Interpreter_FOUND)
        add_test(NAME hle_kernel_test_suite
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/hle_suite_test.py
                         $<TARGET_FILE:test_runner> "${XERMU_TEST_KERNEL_SUITE_XBE}" 85
                         XERMU_TEST_KERNEL_SUITE_XBE disable-video=1
                 WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
        set_tests_properties(hle_kernel_test_suite PROPERTIES LABELS kernel SKIP_RETURN_CODE 77 TIMEOUT 600)
        # The expanded suite (tests for all exports; an external build of
        # it): its XBE from this cache variable, else the environment
        # variable of the same name; skipped without one.
        # With the user's BIOS (XERMU_TEST_KERNEL_SUITE_BIOS) its two
        # public-key tests must pass too; without it the test stub key is
        # used, as for xkernel_test_suite.
        set(_hle_key_args "")
        if(XERMU_TEST_KERNEL_SUITE_BIOS)
            set(_hle_key_args --key-bios ${XERMU_TEST_KERNEL_SUITE_BIOS})
        endif()
        set(XERMU_TEST_KERNEL_SUITE_FULL_XBE "" CACHE FILEPATH "Expanded Xbox kernel test suite default.xbe for hle_kernel_test_suite_full (empty: off)")
        add_test(NAME hle_kernel_test_suite_full
                 COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/tools/hle_suite_test.py
                         $<TARGET_FILE:test_runner> "${XERMU_TEST_KERNEL_SUITE_FULL_XBE}" ${XERMU_TEST_KERNEL_SUITE_MIN} ${_hle_key_args}
                         XERMU_TEST_KERNEL_SUITE_FULL_XBE disable-video=1 disable-verbose=1 disable-timing=1
                 WORKING_DIRECTORY ${CMAKE_CURRENT_BINARY_DIR})
        set_tests_properties(hle_kernel_test_suite_full PROPERTIES LABELS kernel SKIP_RETURN_CODE 77 TIMEOUT 900)
    endif()
endif()

# Tests that currently fail on every host, for reasons unrelated to the host
# platform: list them here with the reason (assembly tests also run as
# <name>_handlers and <name>_generic).  CI excludes them with
# `ctest -LE known-failure`; remove an entry once its test passes.
set(XERMU_KNOWN_FAILING_TESTS)
foreach(t ${XERMU_KNOWN_FAILING_TESTS})
    if(TEST ${t})
        set_tests_properties(${t} PROPERTIES LABELS known-failure)
    endif()
endforeach()

# Hosts without a CPU backend (XERMU_HOST_X86_64 OFF): every test that runs
# guest code aborts in dispatch_trace.  Label those needs-cpu-backend, so that
# `ctest -LE "known-failure|needs-cpu-backend"` runs the host-independent
# ones (devices, HLE structures, APU, frontend core).  The list below is
# what passes on aarch64 Linux (zig cross build under qemu-aarch64).
if(XERMU_BUILD_TESTS AND NOT XERMU_HOST_X86_64)
    set(XERMU_PORTABLE_TESTS
        no_raw_prints hle_guest_access x64 xbox_clocks pe_loader apu_dsp
        apu_dsp_silicon apu_vp apu_dsp_jit audio_host block_rw nboxkrnl_io
        nboxkrnl_paths nboxkrnl_keys hle_fs hle_timers title_updates game_patches
        online_session usb_xid nvnet net_nat eeprom frontend hle_objects
        hle_exports hle_smbus ide_ata ide_atapi pic8259 boot_clock xlog
        machine_reset pit8254 rtc_cmos ide_seq acpi_pm oxkrnl_vad_tree
        oxkrnl_vad_tree_oom)
    get_property(_all_tests DIRECTORY PROPERTY TESTS)
    foreach(t ${_all_tests})
        if(NOT t IN_LIST XERMU_PORTABLE_TESTS)
            set_property(TEST ${t} APPEND PROPERTY LABELS needs-cpu-backend)
        endif()
    endforeach()
endif()

if(NOT NASM_EXECUTABLE)
    message(WARNING "NASM not found — NASM test binaries will not be assembled. "
                    "Install NASM to enable: https://www.nasm.us/")
endif()

endif() # XERMU_BUILD_TESTS

# ---------------------------------------------------------------------------
# Release package (cpack): the xermu executable, the README and licence, and
# an empty data folder that says what the user may put there.  No system
# software: no kernels, BIOS images or keys.  Linux: .tar.gz; Windows: .zip
# (with XERMU_STATIC_RUNTIME, nothing else needed next to xermu.exe: SDL3
# and ImGui are linked in, Vulkan is the system's loader).
# ---------------------------------------------------------------------------
if(XERMU_BUILD_FRONTEND)
    # Component "xermu": only these go into the package (dependencies such
    # as Zydis install their own files, which do not belong in it).
    install(TARGETS xermu RUNTIME DESTINATION . COMPONENT xermu BUNDLE DESTINATION . COMPONENT xermu)
    install(FILES README.md LICENSE DESTINATION . COMPONENT xermu)
    install(FILES packaging/data-README.txt DESTINATION data RENAME README.txt COMPONENT xermu)

    set(CPACK_PACKAGE_NAME "xermu")
    set(CPACK_PACKAGE_VENDOR "Xermu")
    set(CPACK_PACKAGE_DESCRIPTION_SUMMARY "Xermu, an original Xbox emulator")
    set(CPACK_RESOURCE_FILE_LICENSE "${CMAKE_CURRENT_SOURCE_DIR}/LICENSE")
    if(WIN32)
        set(CPACK_GENERATOR "ZIP")
        set(_platform "windows-x86_64")
    elseif(APPLE)
        # The release package is the disk image from packaging/macos/make-dmg.sh;
        # this .tar.gz holds the same (unsigned) Xermu.app.
        set(CPACK_GENERATOR "TGZ")
        set(_platform "macos-x86_64")
    else()
        set(CPACK_GENERATOR "TGZ")
        set(_platform "linux-x86_64")
    endif()
    set(CPACK_PACKAGE_FILE_NAME "xermu-${XERMU_PACKAGE_VERSION}-${_platform}")
    set(CPACK_ARCHIVE_COMPONENT_INSTALL ON)
    set(CPACK_COMPONENTS_ALL xermu)
    set(CPACK_ARCHIVE_XERMU_FILE_NAME "${CPACK_PACKAGE_FILE_NAME}")
    set(CPACK_INCLUDE_TOPLEVEL_DIRECTORY ON)
    set(CPACK_COMPONENT_INCLUDE_TOPLEVEL_DIRECTORY ON)
    include(CPack)
endif()

# The machine, the VFS and Xbox discs for every executable: the devices and
# the HLE file system (header-only) open discs through them.
get_property(_xermu_targets DIRECTORY PROPERTY BUILDSYSTEM_TARGETS)
foreach(t ${_xermu_targets})
    get_target_property(_type ${t} TYPE)
    if(_type STREQUAL "EXECUTABLE" AND NOT t MATCHES "^xermu_example")
        target_link_libraries(${t} PRIVATE xermu_machine xermu_xbox_media)
    endif()
endforeach()
