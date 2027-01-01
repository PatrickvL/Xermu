# ---------------------------------------------------------------------------
# Archive readers for the VFS (src/vfs): libarchive with zlib (zip deflate,
# gzip) and liblzma (7z LZMA/LZMA2, xz), and libchdr (CHD images, with its
# own bundled LZMA SDK, miniz, zstd and dr_flac).  All are static and built
# from source, outside the default target and the install, so that every
# platform reads the same formats without system packages.
# ---------------------------------------------------------------------------

# FetchContent with EXCLUDE_FROM_ALL (CMake 3.28+ takes it directly).
macro(xermu_fetch_excluded name)
    FetchContent_GetProperties(${name})
    if(NOT ${name}_POPULATED)
        if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.28)
            FetchContent_MakeAvailable(${name})
        else()
            FetchContent_Populate(${name})
            add_subdirectory(${${name}_SOURCE_DIR} ${${name}_BINARY_DIR} EXCLUDE_FROM_ALL)
        endif()
    endif()
endmacro()

set(_xermu_saved_build_testing ${BUILD_TESTING})
set(_xermu_saved_shared ${BUILD_SHARED_LIBS})
set(BUILD_TESTING OFF)
set(BUILD_SHARED_LIBS OFF)
if(CMAKE_VERSION VERSION_GREATER_EQUAL 3.28)
    set(_xermu_exclude EXCLUDE_FROM_ALL)
endif()

# zlib
set(ZLIB_BUILD_EXAMPLES OFF CACHE BOOL "" FORCE)
set(SKIP_INSTALL_ALL ON CACHE BOOL "" FORCE)
FetchContent_Declare(zlib
    GIT_REPOSITORY https://github.com/madler/zlib.git
    GIT_TAG        v1.3.1
    GIT_SHALLOW    TRUE
    ${_xermu_exclude}
)
xermu_fetch_excluded(zlib)
set_target_properties(zlibstatic PROPERTIES POSITION_INDEPENDENT_CODE ON)

# xz (liblzma): decoders only, no tools, no threads.
foreach(v XZ_TOOL_XZ XZ_TOOL_XZDEC XZ_TOOL_LZMADEC XZ_TOOL_LZMAINFO XZ_TOOL_SCRIPTS XZ_TOOL_SYMLINKS
          XZ_TOOL_SYMLINKS_LZMA XZ_DOC XZ_NLS XZ_DOXYGEN XZ_SANDBOX)
    set(${v} OFF CACHE BOOL "" FORCE)
endforeach()
set(ENABLE_THREADS OFF CACHE STRING "" FORCE)
set(XZ_THREADS no CACHE STRING "" FORCE)
FetchContent_Declare(xz
    GIT_REPOSITORY https://github.com/tukaani-project/xz.git
    GIT_TAG        v5.6.3
    GIT_SHALLOW    TRUE
    ${_xermu_exclude}
)
xermu_fetch_excluded(xz)

# libarchive finds them through CMake's Find modules: point those at the
# fetched sources and answer the link checks (the libraries are built
# later, with the project).
set(ZLIB_INCLUDE_DIR "${zlib_SOURCE_DIR};${zlib_BINARY_DIR}" CACHE PATH "" FORCE)
set(ZLIB_LIBRARY zlibstatic CACHE STRING "" FORCE)
set(LIBLZMA_INCLUDE_DIR "${xz_SOURCE_DIR}/src/liblzma/api" CACHE PATH "" FORCE)
set(LIBLZMA_LIBRARY liblzma CACHE STRING "" FORCE)
set(LIBLZMA_HAS_AUTO_DECODER TRUE CACHE BOOL "" FORCE)
set(LIBLZMA_HAS_EASY_ENCODER TRUE CACHE BOOL "" FORCE)
set(LIBLZMA_HAS_LZMA_PRESET TRUE CACHE BOOL "" FORCE)

# libarchive: readers only (the formats need no further libraries).
foreach(v ENABLE_TEST ENABLE_TAR ENABLE_CPIO ENABLE_CAT ENABLE_UNZIP ENABLE_INSTALL ENABLE_OPENSSL ENABLE_LIBB2
          ENABLE_LZ4 ENABLE_ZSTD ENABLE_BZip2 ENABLE_LIBXML2 ENABLE_EXPAT ENABLE_PCRE2POSIX ENABLE_PCREPOSIX
          ENABLE_LIBGCC ENABLE_CNG ENABLE_MBEDTLS ENABLE_NETTLE ENABLE_XATTR ENABLE_ACL ENABLE_ICONV ENABLE_LZO
          ENABLE_WERROR ENABLE_COVERAGE)
    set(${v} OFF CACHE BOOL "" FORCE)
endforeach()
set(ENABLE_ZLIB ON CACHE BOOL "" FORCE)
set(ENABLE_LZMA ON CACHE BOOL "" FORCE)
set(POSIX_REGEX_LIB "NONE" CACHE STRING "" FORCE)
FetchContent_Declare(libarchive
    GIT_REPOSITORY https://github.com/libarchive/libarchive.git
    GIT_TAG        v3.8.1
    GIT_SHALLOW    TRUE
    ${_xermu_exclude}
)
xermu_fetch_excluded(libarchive)

# zstd (BSD-3): compression and decompression, for save states
# (doc/design/save-states.md) and the readers (qcow2, CHD).  Its library
# sources only, single-threaded, without the x86-64 assembly decoder
# loop; defined before libchdr, which then uses it instead of its bundled
# decoder (one zstd in the build).
FetchContent_Declare(zstd
    GIT_REPOSITORY https://github.com/facebook/zstd.git
    GIT_TAG        v1.5.7
    GIT_SHALLOW    TRUE
    SOURCE_SUBDIR  lib/none   # (no CMakeLists.txt there: fetched only, the library is defined below)
    ${_xermu_exclude}
)
# Not xermu_fetch_excluded: before CMake 3.28 it adds the source root as a
# subdirectory, and zstd's root has no CMakeLists.txt.  MakeAvailable adds
# SOURCE_SUBDIR only where a CMakeLists.txt exists, so this only fetches.
FetchContent_MakeAvailable(zstd)
enable_language(C)   # (the project is C++; zstd is C)
file(GLOB _xermu_zstd_sources ${zstd_SOURCE_DIR}/lib/common/*.c ${zstd_SOURCE_DIR}/lib/compress/*.c
     ${zstd_SOURCE_DIR}/lib/decompress/*.c)
add_library(zstd STATIC EXCLUDE_FROM_ALL ${_xermu_zstd_sources})
target_include_directories(zstd PUBLIC ${zstd_SOURCE_DIR}/lib)
# No assembly, no threads (ZSTD_MULTITHREAD unset); like the other _deps,
# compiled without Xermu's warnings (xermu_warnings is not applied).
target_compile_definitions(zstd PRIVATE ZSTD_DISABLE_ASM)
set_target_properties(zstd PROPERTIES POSITION_INDEPENDENT_CODE ON)

# libchdr (BSD-3): reads CHD images; its codecs come bundled.
set(CHDR_WANT_TESTS OFF CACHE BOOL "" FORCE)
set(INSTALL_STATIC_LIBS OFF CACHE BOOL "" FORCE)
FetchContent_Declare(libchdr
    GIT_REPOSITORY https://github.com/rtissera/libchdr.git
    GIT_TAG        72db197125ab29f1ef3bec4066884ec0e10851c8
    ${_xermu_exclude}
)
xermu_fetch_excluded(libchdr)

set(BUILD_TESTING ${_xermu_saved_build_testing})
set(BUILD_SHARED_LIBS ${_xermu_saved_shared})

add_library(xermu_libarchive INTERFACE)
target_include_directories(xermu_libarchive INTERFACE ${libarchive_SOURCE_DIR}/libarchive)
target_compile_definitions(xermu_libarchive INTERFACE LIBARCHIVE_STATIC)
target_link_libraries(xermu_libarchive INTERFACE archive_static zlibstatic liblzma)
