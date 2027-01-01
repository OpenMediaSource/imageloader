cmake_minimum_required(VERSION 3.16)

project(imageloader-plugin VERSION 0.1.0 LANGUAGES C CXX)

# Out-of-process big-image loading plugin for ImageViewer, released from this
# repository alone. image-plugin-sdk is a git submodule (see .gitmodules) and is
# the single declaration site for the plugin ABI, so this repository implements
# the contract instead of carrying a copy of it.
#
# The skeleton is deliberately contract-first: the entry point answers the
# handshake, advertises IVP_CAP_VENDOR and routes the vendor opcodes of
# docs/design.md section 4.2 to a session object whose operations report
# IVP_STATUS_UNSUPPORTED until they are implemented. No decoder, GPU context or
# license gate is linked yet.

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(UNIX)
    set(CMAKE_POSITION_INDEPENDENT_CODE ON)
endif()

if(MSVC)
    # Match ImageViewer's static CRT so the plugin can be dropped into the
    # portable app without an app-local MSVCP/VCRUNTIME DLL.
    set(CMAKE_MSVC_RUNTIME_LIBRARY
        "MultiThreaded$<$<CONFIG:Debug>:Debug>")
    add_compile_options(/utf-8 /W3)
    add_compile_definitions(NOMINMAX WIN32_LEAN_AND_MEAN _CRT_SECURE_NO_WARNINGS _CRT_NONSTDC_NO_WARNINGS)
endif()

if(APPLE)
    if(NOT CMAKE_OSX_DEPLOYMENT_TARGET)
        set(CMAKE_OSX_DEPLOYMENT_TARGET "11.0" CACHE STRING
            "Minimum macOS version for ImageLoader plugin builds" FORCE)
    endif()
endif()

# --- Third-party submodules ---
# A submodule that was never fetched leaves an empty directory behind, and the
# failure would surface later as a missing header; check a marker file and name
# the command that fixes it.
set(IMAGELOADER_THIRD_PARTY ${CMAKE_CURRENT_SOURCE_DIR}/third_party)

macro(imageloader_require_submodule name marker)
    if(NOT EXISTS "${IMAGELOADER_THIRD_PARTY}/${name}/${marker}")
        message(FATAL_ERROR
            "third_party/${name} is empty: it is a git submodule that was not checked out.\n"
            "Run: git submodule update --init --recursive")
    endif()
endmacro()

# --- image-plugin-sdk ---
# Header-only INTERFACE target; adding it as a subdirectory is what puts
# <imageplugin/...> and <imageloader/...> on the include path for every target
# below. The loading contract lives there, not in this repository: the SDK is
# the single declaration site, and the second marker check makes an old pin fail
# at configure time instead of at the first missing include.
imageloader_require_submodule(image-plugin-sdk include/imageplugin/plugin.h)
imageloader_require_submodule(image-plugin-sdk include/imageloader/loader_contract.h)
add_subdirectory(${IMAGELOADER_THIRD_PARTY}/image-plugin-sdk
    ${CMAKE_CURRENT_BINARY_DIR}/image-plugin-sdk EXCLUDE_FROM_ALL)

# --- Core decoding library ------------------------------------------------
# Kept separate from the shared-library entry point so the same implementation
# can be driven by headless tests without loading the plugin through a host.

# The hardware decode backend is Windows D3D12 Video and off by default, like
# imagegl-plugin: it pulls in d3d12/dxgi and creates a device at first use, which
# a CPU-only or non-Windows build must not pay for. Configure with
# -DIMAGELOADER_WITH_D3D12=ON to build it. Without it every block takes the CPU
# path and INFO reports no hardware capability, which is the same behaviour a
# machine without a decoder profile gets.
#
# D3D12 is the only hardware backend: the D3D11 path was removed once the
# submission was reworked against d3d12video.h, because maintaining two
# submissions that cannot both be verified on the available machines costs more
# than the fallback is worth (§7.2.3).
option(IMAGELOADER_WITH_D3D12 "Build the Windows D3D12 Video hardware decode backend" OFF)
if(IMAGELOADER_WITH_D3D12 AND NOT WIN32)
    message(FATAL_ERROR
        "IMAGELOADER_WITH_D3D12 is a Windows D3D12 backend; configure it OFF on this platform")
endif()

file(GLOB IMAGELOADER_SRC CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c
    # Decoder backends live under src/decode, the bitstream parsers they read
    # frames with under src/parser; the glob has to name each subdirectory.
    ${CMAKE_CURRENT_SOURCE_DIR}/src/decode/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/decode/*.c
    ${CMAKE_CURRENT_SOURCE_DIR}/src/parser/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/parser/*.c
)
list(REMOVE_ITEM IMAGELOADER_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/loader_plugin_entry.cpp)
if(NOT IMAGELOADER_WITH_D3D12)
    list(REMOVE_ITEM IMAGELOADER_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu_context.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/decode/decoder_d3d12.cpp
        # src/decode/nv12_convert.cpp stays: it is plain CPU byte work (matrix,
        # black-plane probe, conformance crop) with no D3D header in it, and
        # imageloader_nv12_test exercises it in every configuration.
        # The HEVC access-unit parser names DXVA structures from dxva.h, so it is
        # part of the hardware backend rather than of the always-built core.
        ${CMAKE_CURRENT_SOURCE_DIR}/src/parser/hevc_parser.cpp
        # Same reason: the DXVA_PicParams_AV1/DXVA_Tile_AV1 filler belongs to the
        # hardware backend, and the AV1 syntax itself stays in
        # src/parser/av1_parser.cpp which builds everywhere.
        ${CMAKE_CURRENT_SOURCE_DIR}/src/decode/av1_dxva.cpp)
endif()

add_library(imageloader_core STATIC ${IMAGELOADER_SRC})
target_include_directories(imageloader_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
    # Both subdirectory roots stay on the include path so call sites keep the
    # flat "decoder_backend.h" / "hevc_headers.h" spelling regardless of which
    # side of the split they live on.
    ${CMAKE_CURRENT_SOURCE_DIR}/src/decode
    ${CMAKE_CURRENT_SOURCE_DIR}/src/parser
)
target_include_directories(imageloader_core PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
)
find_package(Threads REQUIRED)
target_link_libraries(imageloader_core PUBLIC ImagePluginSdk Threads::Threads)

if(IMAGELOADER_WITH_D3D12)
    # PUBLIC because the definition decides which registration code compiles,
    # and the tests need it to know whether to assert on hardware behaviour.
    target_compile_definitions(imageloader_core PUBLIC IMAGELOADER_HAS_D3D12=1)
    # d3d12video.h declares the decode-profile GUIDs; dxguid defines them
    # (D3D12_VIDEO_DECODE_PROFILE_HEVC_MAIN and friends are exported there).
    # d3dcompiler builds the NV12 -> RGBA compute shader at first use instead of
    # shipping a precompiled blob; the DLL ships with Windows 10 and later
    # (design §7.2.6).
    target_link_libraries(imageloader_core PUBLIC d3d12 dxgi dxguid d3dcompiler)
    message(STATUS "imageloader: D3D12 hardware decode backend enabled")
endif()

# The submission is complete for both codecs but not verified end to end on
# hardware that decodes: on the machines it was developed on the driver either
# accepts every HEVC submission and writes a blank surface or rejects it with
# E_INVALIDARG, so advertising it would replace "CPU did it" with "hardware
# silently returned black" (design §7.2.2). Each codec therefore has its own
# claim switch, and either stays off until a machine is found that really decodes
# it.
option(IMAGELOADER_D3D12_DECODE_HEVC
    "Let the D3D12 backend claim HEVC blocks (only for hardware that decodes)" OFF)
option(IMAGELOADER_D3D12_DECODE_AV1
    "Let the D3D12 backend claim AV1 Profile 0 blocks (only for hardware that decodes)" OFF)
if(IMAGELOADER_D3D12_DECODE_HEVC AND NOT IMAGELOADER_WITH_D3D12)
    message(FATAL_ERROR
        "IMAGELOADER_D3D12_DECODE_HEVC needs IMAGELOADER_WITH_D3D12=ON")
endif()
if(IMAGELOADER_D3D12_DECODE_AV1 AND NOT IMAGELOADER_WITH_D3D12)
    message(FATAL_ERROR
        "IMAGELOADER_D3D12_DECODE_AV1 needs IMAGELOADER_WITH_D3D12=ON")
endif()
if(IMAGELOADER_D3D12_DECODE_HEVC)
    target_compile_definitions(imageloader_core PUBLIC IMAGELOADER_D3D12_DECODE_HEVC=1)
    message(STATUS "imageloader: D3D12 backend will claim HEVC")
endif()
if(IMAGELOADER_D3D12_DECODE_AV1)
    target_compile_definitions(imageloader_core PUBLIC IMAGELOADER_D3D12_DECODE_AV1=1)
    message(STATUS "imageloader: D3D12 backend will claim AV1 Profile 0")
endif()

if(EXISTS "${IMAGELOADER_THIRD_PARTY}/stb/stb_image.h")
    target_compile_definitions(imageloader_core PRIVATE IMAGELOADER_HAVE_STB=1)
else()
    message(WARNING "third_party/stb/stb_image.h is missing: JPEG/PNG standalone support will be disabled")
endif()

# HEVC needs a decoder that exists everywhere, because the hardware route cannot
# (design §7.2.2: the only machine available accepts every submission and returns
# a blank surface). libde265 is the heap-only LGPL-3.0 decoder from §7.3, pinned as
# a submodule; the encoder and the command line tools stay unbuilt so the plugin
# ships a decoder and nothing else.
set(IMAGELOADER_LIBDE265_DIR "${IMAGELOADER_THIRD_PARTY}/libde265")
option(IMAGELOADER_WITH_LIBDE265 "Build the libde265 HEVC software decoder" ON)
if(IMAGELOADER_WITH_LIBDE265 AND EXISTS "${IMAGELOADER_LIBDE265_DIR}/libde265/de265.h")
    set(ENABLE_SDL OFF CACHE BOOL "libde265: SDL based tools" FORCE)
    set(ENABLE_DECODER OFF CACHE BOOL "libde265: dec265 tool" FORCE)
    set(ENABLE_ENCODER OFF CACHE BOOL "libde265: enc265 tool" FORCE)
    set(ENABLE_SHERLOCK265 OFF CACHE BOOL "libde265: sherlock265 tool" FORCE)
    set(ENABLE_INTERNAL_DEVELOPMENT_TOOLS OFF CACHE BOOL "libde265: dev tools" FORCE)
    set(WITH_FUZZERS OFF CACHE BOOL "libde265: fuzzers" FORCE)
    # libde265 defaults to a shared library; the plugin is the only thing that
    # should be shared. Scoped so a host build's own BUILD_SHARED_LIBS survives.
    set(_imageloader_saved_build_shared "${BUILD_SHARED_LIBS}")
    set(BUILD_SHARED_LIBS OFF)
    add_subdirectory("${IMAGELOADER_LIBDE265_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/libde265" EXCLUDE_FROM_ALL)
    set(BUILD_SHARED_LIBS "${_imageloader_saved_build_shared}")
    unset(_imageloader_saved_build_shared)

    target_compile_definitions(imageloader_core PRIVATE
        IMAGELOADER_HAVE_LIBDE265=1
        # de265.h decorates its API with dllimport unless this is defined, which
        # would not link against the static library we just built.
        LIBDE265_STATIC_BUILD=1)
    # The header includes <libde265/de265-version.h>, which configure_file writes
    # into libde265's own binary directory, so both roots have to be visible.
    target_include_directories(imageloader_core PRIVATE
        "${IMAGELOADER_LIBDE265_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/libde265")
    target_link_libraries(imageloader_core PRIVATE de265)
    if(MSVC)
        # Third-party sources stay unmodified, so their conversion warnings are
        # silenced at the target instead of being "fixed" in the submodule.
        target_compile_options(de265 PRIVATE /w)
    endif()
    set(IMAGELOADER_HAVE_LIBDE265_BUILT ON)
    message(STATUS "imageloader: libde265 HEVC software decoder enabled")
elseif(IMAGELOADER_WITH_LIBDE265)
    message(WARNING
        "third_party/libde265 is missing (git submodule update --init); HEVC software decode disabled")
endif()

# JPEG 2000 tiles need a Part 1 decoder. OpenJPEG ships a CMake build, so it is
# added as a submodule and built in-tree; only the library target is compiled (no
# opj_compress/opj_decompress, no jpip/jpwl, no tests). HTJ2K (Part 15) is a
# separate backend and is not claimed here.
set(IMAGELOADER_OPENJPEG_DIR "${IMAGELOADER_THIRD_PARTY}/openjpeg")
option(IMAGELOADER_WITH_OPENJPEG "Build the OpenJPEG JPEG 2000 software decoder" ON)
if(IMAGELOADER_WITH_OPENJPEG AND EXISTS "${IMAGELOADER_OPENJPEG_DIR}/CMakeLists.txt")
    set(BUILD_CODEC OFF CACHE BOOL "openjpeg: command line tools" FORCE)
    set(BUILD_JPIP OFF CACHE BOOL "openjpeg: JPIP" FORCE)
    set(BUILD_JPWL OFF CACHE BOOL "openjpeg: JPWL" FORCE)
    set(BUILD_ARCHIVE OFF CACHE BOOL "openjpeg: archive" FORCE)
    set(BUILD_THIRDPARTY OFF CACHE BOOL "openjpeg: bundled third party" FORCE)
    set(BUILD_DOC OFF CACHE BOOL "openjpeg: documentation" FORCE)
    set(_imageloader_saved_build_testing "${BUILD_TESTING}")
    set(BUILD_TESTING OFF CACHE BOOL "openjpeg: tests" FORCE)
    set(_imageloader_saved_build_shared "${BUILD_SHARED_LIBS}")
    # Set as a cache entry so openjpeg's own option() does not clear it (CMP0077).
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "openjpeg: shared library" FORCE)
    # openjpeg's configure probes headers with try_compile; a static library keeps
    # those probes to a compile step, so its subproject configure never needs to
    # link a throwaway executable in the middle of our own configure.
    set(_imageloader_saved_try_compile "${CMAKE_TRY_COMPILE_TARGET_TYPE}")
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    add_subdirectory("${IMAGELOADER_OPENJPEG_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/openjpeg" EXCLUDE_FROM_ALL)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE "${_imageloader_saved_try_compile}")
    unset(_imageloader_saved_try_compile)
    set(BUILD_SHARED_LIBS "${_imageloader_saved_build_shared}" CACHE BOOL
        "openjpeg: shared library" FORCE)
    unset(_imageloader_saved_build_shared)
    # BUILD_TESTING is a property of the plugin project, not of the subproject, so
    # it is restored before our own tests are declared.
    set(BUILD_TESTING "${_imageloader_saved_build_testing}" CACHE BOOL
        "openjpeg: tests" FORCE)
    unset(_imageloader_saved_build_testing)

    target_compile_definitions(imageloader_core PRIVATE
        IMAGELOADER_HAVE_OPENJPEG=1
        # openjpeg.h decorates its API with dllimport unless this is defined.
        OPJ_STATIC=1)
    # openjpeg 2.5 exposes its include path directory-scoped rather than through
    # the target, so both the source header and the generated opj_config.h (which
    # lands in its binary dir) are named explicitly.
    target_include_directories(imageloader_core PRIVATE
        "${IMAGELOADER_OPENJPEG_DIR}/src/lib/openjp2"
        "${CMAKE_CURRENT_BINARY_DIR}/openjpeg/src/lib/openjp2")
    if(TARGET openjp2)
        # The library's own target carries its public include directories, which
        # cover both the source and the generated opj_config.h.
        target_link_libraries(imageloader_core PRIVATE openjp2)
        if(MSVC)
            target_compile_options(openjp2 PRIVATE /w)
        endif()
    endif()
    set(IMAGELOADER_HAVE_OPENJPEG_BUILT ON)
    message(STATUS "imageloader: OpenJPEG JPEG 2000 software decoder enabled")
elseif(IMAGELOADER_WITH_OPENJPEG)
    message(WARNING
        "third_party/openjpeg is missing (git submodule update --init); JPEG 2000 decoding disabled")
endif()

# HTJ2K (JPEG 2000 Part 15) needs OpenJPH: OpenJPEG cannot decode HT block
# coding, and OpenJPH has no tile or ROI selection, so the backend reconstructs a
# whole resolution level and the adapter crops tiles out of it (see docs §7.3.4).
set(IMAGELOADER_OPENJPH_DIR "${IMAGELOADER_THIRD_PARTY}/openjph")
option(IMAGELOADER_WITH_OPENJPH "Build the OpenJPH HTJ2K software decoder" ON)
if(IMAGELOADER_WITH_OPENJPH AND EXISTS "${IMAGELOADER_OPENJPH_DIR}/CMakeLists.txt")
    # Only the library is wanted; the command line tools, the TIFF wrappers, the
    # tests and the stream expander all pull extra targets into our build.
    set(OJPH_BUILD_EXECUTABLES OFF CACHE BOOL "openjph: command line tools" FORCE)
    set(OJPH_ENABLE_TIFF_SUPPORT OFF CACHE BOOL "openjph: TIFF support" FORCE)
    set(OJPH_BUILD_TESTS OFF CACHE BOOL "openjph: tests" FORCE)
    set(OJPH_BUILD_FUZZER OFF CACHE BOOL "openjph: fuzzer" FORCE)
    set(OJPH_BUILD_STREAM_EXPAND OFF CACHE BOOL "openjph: stream expander" FORCE)
    set(_imageloader_saved_openjph_shared "${BUILD_SHARED_LIBS}")
    set(BUILD_SHARED_LIBS OFF CACHE BOOL "openjph: shared library" FORCE)
    # Same reason as openjpeg: keep the subproject's feature probes to a compile
    # step so our configure never blocks on linking a throwaway executable.
    set(_imageloader_saved_openjph_try_compile "${CMAKE_TRY_COMPILE_TARGET_TYPE}")
    set(CMAKE_TRY_COMPILE_TARGET_TYPE STATIC_LIBRARY)
    add_subdirectory("${IMAGELOADER_OPENJPH_DIR}"
        "${CMAKE_CURRENT_BINARY_DIR}/openjph" EXCLUDE_FROM_ALL)
    set(CMAKE_TRY_COMPILE_TARGET_TYPE "${_imageloader_saved_openjph_try_compile}")
    unset(_imageloader_saved_openjph_try_compile)
    set(BUILD_SHARED_LIBS "${_imageloader_saved_openjph_shared}" CACHE BOOL
        "openjph: shared library" FORCE)
    unset(_imageloader_saved_openjph_shared)

    if(TARGET openjph)
        target_compile_definitions(imageloader_core PRIVATE
            IMAGELOADER_HAVE_OPENJPH=1)
        target_link_libraries(imageloader_core PRIVATE openjph)
        if(MSVC)
            # Upstream code; its warnings are not ours to fix.
            target_compile_options(openjph PRIVATE /w)
        endif()
        set(IMAGELOADER_HAVE_OPENJPH_BUILT ON)
        message(STATUS "imageloader: OpenJPH HTJ2K software decoder enabled")
    endif()
elseif(IMAGELOADER_WITH_OPENJPH)
    message(WARNING
        "third_party/openjph is missing (git submodule update --init); HTJ2K decoding disabled")
endif()

# AV1 decoding for AVIF/HEIF grid cells. dav1d only ships a meson build, so the
# plugin consumes an installed static library and scripts/build_dav1d.cmake is
# the CMake entry point that drives meson+ninja for it. Missing dav1d keeps the
# container parser and HEVC path working, while AVIF reports UNSUPPORTED instead
# of failing at link time.
set(IMAGELOADER_DAV1D_DIR "${IMAGELOADER_THIRD_PARTY}/dav1d")
set(IMAGELOADER_DAV1D_PREFIX "${CMAKE_CURRENT_SOURCE_DIR}/build-dav1d/prefix")
set(DAV1D_ROOT "" CACHE PATH "Prefix containing dav1d include/ and lib/")
option(IMAGELOADER_WITH_DAV1D "Build the dav1d AV1 software decoder backend" ON)
option(IMAGELOADER_BUILD_DAV1D
    "Build third_party/dav1d into build-dav1d/prefix when no library is found (runs scripts/build_dav1d.cmake at configure time)"
    OFF)

macro(_imageloader_find_dav1d)
    find_path(IMAGELOADER_DAV1D_INCLUDE_DIR NAMES dav1d/dav1d.h
        HINTS
            "${DAV1D_ROOT}/include"
            "${IMAGELOADER_DAV1D_PREFIX}/include"
            "${IMAGELOADER_DAV1D_DIR}/include"
    )
    find_file(IMAGELOADER_DAV1D_LIBRARY NAMES libdav1d.a dav1d.lib libdav1d.lib
        HINTS
            "${DAV1D_ROOT}/lib"
            "${IMAGELOADER_DAV1D_PREFIX}/lib"
    )
    if(NOT IMAGELOADER_DAV1D_LIBRARY)
        find_library(IMAGELOADER_DAV1D_LIBRARY NAMES dav1d
            HINTS
                "${DAV1D_ROOT}/lib"
                "${IMAGELOADER_DAV1D_PREFIX}/lib"
        )
    endif()
endmacro()

if(IMAGELOADER_WITH_DAV1D)
    _imageloader_find_dav1d()
    if(IMAGELOADER_BUILD_DAV1D
            AND NOT (IMAGELOADER_DAV1D_INCLUDE_DIR AND IMAGELOADER_DAV1D_LIBRARY))
        message(STATUS "imageloader: building dav1d via scripts/build_dav1d.cmake")
        execute_process(
            COMMAND "${CMAKE_COMMAND}" -P
                "${CMAKE_CURRENT_SOURCE_DIR}/scripts/build_dav1d.cmake"
            RESULT_VARIABLE _dav1d_build_result)
        if(NOT _dav1d_build_result EQUAL 0)
            message(WARNING
                "scripts/build_dav1d.cmake failed (${_dav1d_build_result}); "
                "AVIF/AV1 support disabled")
        endif()
        # The probe results are cached, so forget them before looking again.
        unset(IMAGELOADER_DAV1D_INCLUDE_DIR CACHE)
        unset(IMAGELOADER_DAV1D_LIBRARY CACHE)
        _imageloader_find_dav1d()
    endif()
    if(IMAGELOADER_DAV1D_INCLUDE_DIR AND IMAGELOADER_DAV1D_LIBRARY)
        target_compile_definitions(imageloader_core PRIVATE IMAGELOADER_HAVE_DAV1D=1)
        target_include_directories(imageloader_core PRIVATE
            "${IMAGELOADER_DAV1D_INCLUDE_DIR}")
        target_link_libraries(imageloader_core PRIVATE
            "${IMAGELOADER_DAV1D_LIBRARY}")
        set(IMAGELOADER_HAVE_DAV1D_BUILT ON)
        message(STATUS "imageloader: dav1d AV1 software decoder enabled")
    else()
        message(WARNING
            "dav1d not found (run cmake -P scripts/build_dav1d.cmake,"
            " or configure with -DIMAGELOADER_BUILD_DAV1D=ON,"
            " or pass -DDAV1D_ROOT=...); AVIF/AV1 support disabled")
    endif()
endif()

# zlib backs TIFF Deflate. Probed before the libjxl block on purpose: the
# bundled brotli runs its own find_package(ZLIB) and caches ZLIB_LIBRARY /
# ZLIB_INCLUDE_DIR as NOTFOUND when it cannot see one, which would silently
# leave TIFF Deflate disabled for the rest of this configure.
#
# A system zlib is preferred when one exists, and the submodule covers the hosts
# that ship none (Windows in particular). The bundled copy is compiled as a plain
# static target off the submodule sources instead of running zlib's own
# CMakeLists: that configure step renames the tracked zconf.h to
# zconf.h.included and writes a generated one into the source tree, which would
# leave third_party/zlib permanently dirty.
option(IMAGELOADER_BUNDLED_ZLIB
    "Build the zlib submodule when no system zlib is found" ON)
# A cache entry holding a bare target name is left over from an earlier
# configure of this tree; drop it so the probe below re-runs honestly.
if(ZLIB_LIBRARY STREQUAL "zlibstatic" OR
        ZLIB_LIBRARY STREQUAL "imageloader_zlib")
    unset(ZLIB_LIBRARY CACHE)
    unset(ZLIB_INCLUDE_DIR CACHE)
endif()
find_package(ZLIB QUIET)
set(IMAGELOADER_ZLIB_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party/zlib")
if(NOT ZLIB_FOUND AND IMAGELOADER_BUNDLED_ZLIB AND
        EXISTS "${IMAGELOADER_ZLIB_DIR}/zlib.h")
    add_library(imageloader_zlib STATIC
        "${IMAGELOADER_ZLIB_DIR}/adler32.c"
        "${IMAGELOADER_ZLIB_DIR}/compress.c"
        "${IMAGELOADER_ZLIB_DIR}/crc32.c"
        "${IMAGELOADER_ZLIB_DIR}/deflate.c"
        "${IMAGELOADER_ZLIB_DIR}/gzclose.c"
        "${IMAGELOADER_ZLIB_DIR}/gzlib.c"
        "${IMAGELOADER_ZLIB_DIR}/gzread.c"
        "${IMAGELOADER_ZLIB_DIR}/gzwrite.c"
        "${IMAGELOADER_ZLIB_DIR}/inflate.c"
        "${IMAGELOADER_ZLIB_DIR}/infback.c"
        "${IMAGELOADER_ZLIB_DIR}/inftrees.c"
        "${IMAGELOADER_ZLIB_DIR}/inffast.c"
        "${IMAGELOADER_ZLIB_DIR}/trees.c"
        "${IMAGELOADER_ZLIB_DIR}/uncompr.c"
        "${IMAGELOADER_ZLIB_DIR}/zutil.c")
    target_include_directories(imageloader_zlib PUBLIC "${IMAGELOADER_ZLIB_DIR}")
    if(MSVC)
        # Vendored C code, not held to this project's warning level.
        target_compile_options(imageloader_zlib PRIVATE /W0)
    endif()
    set(IMAGELOADER_ZLIB_TARGET imageloader_zlib)
    # Published so the nested brotli configure links the same copy instead of
    # re-probing; the alias keeps it from adding an imported target that points
    # at a target name as if it were a file.
    set(ZLIB_INCLUDE_DIR "${IMAGELOADER_ZLIB_DIR}"
        CACHE PATH "zlib headers used by TIFF Deflate" FORCE)
    set(ZLIB_LIBRARY imageloader_zlib CACHE STRING
        "zlib library used by TIFF Deflate" FORCE)
    set(ZLIB_FOUND TRUE)
    add_library(ZLIB::ZLIB ALIAS imageloader_zlib)
    message(STATUS
        "imageloader: zlib submodule built, TIFF Deflate enabled")
elseif(ZLIB_FOUND)
    set(IMAGELOADER_ZLIB_TARGET ZLIB::ZLIB)
    message(STATUS "imageloader: system zlib found, TIFF Deflate enabled")
else()
    message(STATUS
        "imageloader: no zlib (third_party/zlib missing, not fetched?),"
        " TIFF Deflate disabled")
endif()
if(ZLIB_FOUND)
    target_compile_definitions(imageloader_core PRIVATE IMAGELOADER_HAVE_ZLIB=1)
    target_link_libraries(imageloader_core PRIVATE ${IMAGELOADER_ZLIB_TARGET})
endif()

# JPEG XL still images. libjxl ships its own CMake build, so unlike dav1d it is
# compiled straight into the plugin from the submodule, the same shape as
# libde265 and OpenJPH. libjxl's configure step needs its nested brotli, highway
# and skcms submodules on disk; without them the target is skipped and JPEG XL
# reports UNSUPPORTED rather than failing at link time.
set(IMAGELOADER_LIBJXL_DIR "${IMAGELOADER_THIRD_PARTY}/libjxl")
option(IMAGELOADER_WITH_LIBJXL "Build the libjxl JPEG XL software decoder" ON)
if(IMAGELOADER_WITH_LIBJXL AND EXISTS "${IMAGELOADER_LIBJXL_DIR}/CMakeLists.txt")
    if(NOT EXISTS "${IMAGELOADER_LIBJXL_DIR}/third_party/brotli/CMakeLists.txt"
            OR NOT EXISTS "${IMAGELOADER_LIBJXL_DIR}/third_party/highway/CMakeLists.txt"
            OR NOT EXISTS "${IMAGELOADER_LIBJXL_DIR}/third_party/skcms/skcms.cc")
        message(WARNING
            "third_party/libjxl is missing its nested brotli/highway/skcms "
            "submodules (git submodule update --init --recursive "
            "third_party/libjxl); JPEG XL support disabled")
    else()
        # Only the decoder and its thread pool are wanted: tools, viewers,
        # examples, benchmark, docs and the JPEG recompression paths all pull
        # extra dependencies that a plugin does not need.
        set(_imageloader_saved_build_shared_libs "${BUILD_SHARED_LIBS}")
        set(BUILD_SHARED_LIBS OFF CACHE BOOL "" FORCE)
        set(JPEGXL_STATIC ON CACHE BOOL "" FORCE)
        set(JPEGXL_WARNINGS_AS_ERRORS OFF CACHE BOOL "" FORCE)
        set(JPEGXL_BUNDLE_LIBPNG OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_TOOLS OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_DEVTOOLS OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_EXAMPLES OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_BENCHMARK OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_MANPAGES OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_DOXYGEN OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_JNI OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_SJPEG OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_OPENEXR OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_VIEWERS OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_FUZZERS OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_PLUGINS OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_JPEGLI OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_JPEGLI_LIBJPEG OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_INSTALL_JPEGLI_LIBJPEG OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_TRANSCODE_JPEG OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_COVERAGE OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_TCMALLOC OFF CACHE BOOL "" FORCE)
        set(JPEGXL_ENABLE_SIZELESS_VECTORS OFF CACHE BOOL "" FORCE)
        # The bundled colour management keeps the build self-contained; a system
        # lcms2 would add another configure-time dependency.
        set(JPEGXL_ENABLE_SKCMS ON CACHE BOOL "" FORCE)
        set(JPEGXL_FORCE_SYSTEM_BROTLI OFF CACHE BOOL "" FORCE)
        set(JPEGXL_FORCE_SYSTEM_HWY OFF CACHE BOOL "" FORCE)
        set(JPEGXL_FORCE_SYSTEM_LCMS2 OFF CACHE BOOL "" FORCE)
        set(JPEGXL_FORCE_SYSTEM_GTEST OFF CACHE BOOL "" FORCE)
        add_subdirectory("${IMAGELOADER_LIBJXL_DIR}"
            "${CMAKE_CURRENT_BINARY_DIR}/libjxl" EXCLUDE_FROM_ALL)
        set(BUILD_SHARED_LIBS "${_imageloader_saved_build_shared_libs}" CACHE BOOL "" FORCE)

        target_compile_definitions(imageloader_core PRIVATE IMAGELOADER_HAVE_LIBJXL=1)
        target_link_libraries(imageloader_core PRIVATE jxl_dec jxl_threads)
        set(IMAGELOADER_HAVE_LIBJXL_BUILT ON)
        message(STATUS "imageloader: libjxl JPEG XL decoder enabled")
    endif()
elseif(IMAGELOADER_WITH_LIBJXL)
    message(WARNING "third_party/libjxl is not checked out; JPEG XL support disabled")
endif()

# --- Plugin shared library ---
add_library(imageloader_plugin SHARED
    ${CMAKE_CURRENT_SOURCE_DIR}/src/loader_plugin_entry.cpp)
target_compile_definitions(imageloader_plugin PRIVATE IVP_PLUGIN_BUILD)
target_include_directories(imageloader_plugin PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_link_libraries(imageloader_plugin PRIVATE imageloader_core ImagePluginSdk)

set_target_properties(imageloader_plugin PROPERTIES OUTPUT_NAME "imageloader_plugin")

# --- Headless unit tests ----------------------------------------------------
# Off by default, like imagegl-plugin: CI builds the plugin binary only.
option(IMAGELOADER_BUILD_TESTS "Build headless unit tests" OFF)
if(IMAGELOADER_BUILD_TESTS)
    enable_testing()
    add_executable(imageloader_contract_test
        tests/contract_test.cpp
        src/loader_contract_names.cpp)
    target_include_directories(imageloader_contract_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_contract_test PRIVATE ImagePluginSdk)
    add_test(NAME imageloader_contract_test COMMAND imageloader_contract_test)

    add_executable(imageloader_decode_test tests/decode_test.cpp)
    target_include_directories(imageloader_decode_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_decode_test PRIVATE imageloader_core ImagePluginSdk)
    target_compile_definitions(imageloader_decode_test PRIVATE
        IMAGELOADER_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    if(ZLIB_FOUND)
        target_compile_definitions(imageloader_decode_test PRIVATE IMAGELOADER_HAVE_ZLIB=1)
    endif()
    add_test(NAME imageloader_decode_test COMMAND imageloader_decode_test)

    # Only meaningful when a software HEVC decoder was built in; without one the
    # fixture cannot decode and the test would only measure the missing backend.
    if(IMAGELOADER_HAVE_LIBDE265_BUILT)
        add_executable(imageloader_hevc_test tests/hevc_test.cpp)
        target_include_directories(imageloader_hevc_test PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/src
        )
        target_link_libraries(imageloader_hevc_test PRIVATE imageloader_core ImagePluginSdk)
        target_compile_definitions(imageloader_hevc_test PRIVATE
            IMAGELOADER_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
        add_test(NAME imageloader_hevc_test COMMAND imageloader_hevc_test)
    endif()

    # AV1 syntax only: no decoder involved, so it runs everywhere and pins the
    # header fields the hardware submission copies.
    add_executable(imageloader_av1_test tests/av1_test.cpp)
    target_include_directories(imageloader_av1_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_av1_test PRIVATE imageloader_core ImagePluginSdk)
    target_compile_definitions(imageloader_av1_test PRIVATE
        IMAGELOADER_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    add_test(NAME imageloader_av1_test COMMAND imageloader_av1_test)

    add_executable(imageloader_isobmff_test tests/isobmff_test.cpp)
    target_include_directories(imageloader_isobmff_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_isobmff_test PRIVATE imageloader_core ImagePluginSdk)
    target_compile_definitions(imageloader_isobmff_test PRIVATE
        IMAGELOADER_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    add_test(NAME imageloader_isobmff_test COMMAND imageloader_isobmff_test)

    # JPEG 2000 header and tile index; needs no decoder library, so it always runs.
    add_executable(imageloader_jpeg2000_test tests/jpeg2000_test.cpp)
    target_include_directories(imageloader_jpeg2000_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_jpeg2000_test PRIVATE imageloader_core ImagePluginSdk)
    target_compile_definitions(imageloader_jpeg2000_test PRIVATE
        IMAGELOADER_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    add_test(NAME imageloader_jpeg2000_test COMMAND imageloader_jpeg2000_test)

    add_executable(imageloader_jpegxl_test tests/jpegxl_test.cpp)
    target_include_directories(imageloader_jpegxl_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_jpegxl_test PRIVATE imageloader_core ImagePluginSdk)
    if(IMAGELOADER_HAVE_LIBJXL_BUILT)
        # The round-trip case encodes its own fixture. libjxl has no separate
        # jxl_enc target: the encoder lives in the full `jxl` library next to the
        # decoder, so the test links that (imageloader_core already brings
        # jxl_dec, and the linker only pulls the encoder objects it still needs).
        target_compile_definitions(imageloader_jpegxl_test PRIVATE
            IMAGELOADER_HAVE_LIBJXL=1)
        target_link_libraries(imageloader_jpegxl_test PRIVATE jxl jxl_threads)
    endif()
    add_test(NAME imageloader_jpegxl_test COMMAND imageloader_jpegxl_test)

    # DICOM WSI: Part 10 parsing and the frame-to-tile mapping need no decoder
    # library, and the encapsulated cases report whatever backend was built in.
    add_executable(imageloader_dicom_test tests/dicom_test.cpp)
    target_include_directories(imageloader_dicom_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_dicom_test PRIVATE imageloader_core ImagePluginSdk)
    target_compile_definitions(imageloader_dicom_test PRIVATE
        IMAGELOADER_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data")
    add_test(NAME imageloader_dicom_test COMMAND imageloader_dicom_test)

    # NV12 -> RGBA: the hardware path is held to the software path's bytes, so this
    # test carries a literal copy of that pipeline and compares pixel for pixel.
    add_executable(imageloader_nv12_test tests/nv12_test.cpp)
    target_include_directories(imageloader_nv12_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_nv12_test PRIVATE imageloader_core ImagePluginSdk)
    add_test(NAME imageloader_nv12_test COMMAND imageloader_nv12_test)

    # Profile selection (design §7.2.2): the catalog is standards-only and the rule
    # takes the enumerated list as an argument, so this runs without a GPU and in a
    # CPU-only build too.
    add_executable(imageloader_profile_catalog_test tests/profile_catalog_test.cpp)
    target_include_directories(imageloader_profile_catalog_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_profile_catalog_test PRIVATE
        imageloader_core ImagePluginSdk)
    add_test(NAME imageloader_profile_catalog_test
        COMMAND imageloader_profile_catalog_test)

    # Withdrawing the hardware claim after repeated failures (design §7.1): the
    # streak lives in `codec_claim.*`, which has no D3D header in it, so the rule
    # gets a regression here instead of waiting for hardware that fails on cue.
    add_executable(imageloader_codec_claim_test tests/codec_claim_test.cpp)
    target_include_directories(imageloader_codec_claim_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_codec_claim_test PRIVATE
        imageloader_core ImagePluginSdk)
    add_test(NAME imageloader_codec_claim_test
        COMMAND imageloader_codec_claim_test)

    # The host-tile recycle (design §7.2.6) is header-only and D3D-free, so its
    # slots, caps and counters are assertable where no device exists. The ceiling
    # is latched per process, so the override cases re-run the executable.
    add_executable(imageloader_tile_buffer_pool_test tests/tile_buffer_pool_test.cpp)
    target_include_directories(imageloader_tile_buffer_pool_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_tile_buffer_pool_test PRIVATE
        imageloader_core ImagePluginSdk)
    add_test(NAME imageloader_tile_buffer_pool_test
        COMMAND imageloader_tile_buffer_pool_test)

    # The borrow rule that decides whether 33 MB is copied per tile (design
    # §7.2.6): a plain predicate plus the crop's refusal of an unmaterialized
    # tile, so it runs without a device and in a CPU-only build.
    add_executable(imageloader_borrow_policy_test tests/borrow_policy_test.cpp)
    target_include_directories(imageloader_borrow_policy_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_borrow_policy_test PRIVATE
        imageloader_core ImagePluginSdk)
    add_test(NAME imageloader_borrow_policy_test
        COMMAND imageloader_borrow_policy_test)

    # DecodedTile's two storage modes: Bytes()/Data()/Materialize()/ClearMeta()
    # under a borrowed read-back (design §7.2.6). Plain memory, no device.
    add_executable(imageloader_decoded_tile_test tests/decoded_tile_test.cpp)
    target_include_directories(imageloader_decoded_tile_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_decoded_tile_test PRIVATE
        imageloader_core ImagePluginSdk)
    add_test(NAME imageloader_decoded_tile_test
        COMMAND imageloader_decoded_tile_test)

    # The device-side pool's rules without the device (design §7.2.6): reuse
    # matching per kind, release-order eviction, the byte budget and the
    # generation drop, all in src/decode/pool_ledger.* with no D3D header.
    add_executable(imageloader_pool_ledger_test tests/pool_ledger_test.cpp)
    target_include_directories(imageloader_pool_ledger_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_pool_ledger_test PRIVATE
        imageloader_core ImagePluginSdk)
    add_test(NAME imageloader_pool_ledger_test
        COMMAND imageloader_pool_ledger_test)

    # Which GPU serves which codec (design §7.2.2, N-17c): the assignment is
    # arithmetic over LUID/name pins and a per-adapter codec bitmask, so
    # src/decode/adapter_plan.* has no dxgi.h in it and runs here too.
    add_executable(imageloader_adapter_plan_test tests/adapter_plan_test.cpp)
    target_include_directories(imageloader_adapter_plan_test PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_adapter_plan_test PRIVATE
        imageloader_core ImagePluginSdk)
    add_test(NAME imageloader_adapter_plan_test
        COMMAND imageloader_adapter_plan_test)
endif()

# --- Viewport benchmark -----------------------------------------------------
# Writes a multi-gigabyte synthetic BigTIFF and measures first-frame latency,
# hit ratio and bytes read, so it is opt-in and deliberately not a CTest entry.
option(IMAGELOADER_BUILD_BENCH "Build the viewport benchmark" OFF)
if(IMAGELOADER_BUILD_BENCH)
    add_executable(imageloader_bench tests/bench_view.cpp)
    target_include_directories(imageloader_bench PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
        ${CMAKE_CURRENT_SOURCE_DIR}/src/decode
    )
    target_link_libraries(imageloader_bench PRIVATE imageloader_core ImagePluginSdk)
    if(ZLIB_FOUND)
        target_compile_definitions(imageloader_bench PRIVATE IMAGELOADER_HAVE_ZLIB=1)
    endif()
endif()

# --- Hardware block benchmark -----------------------------------------------
# Splits one hardware block into fresh / warm / borrow, the three shapes a
# pooling or borrow change moves (design §7.2.4/§7.2.6), and hashes the pixels
# so a speedup is always reported next to byte equivalence. It needs a GPU that
# claims HEVC, so it is opt-in and deliberately not a CTest entry.
option(IMAGELOADER_BUILD_HW_BENCH "Build the hardware block benchmark" OFF)
if(IMAGELOADER_BUILD_HW_BENCH AND IMAGELOADER_WITH_D3D12)
    add_executable(imageloader_hw_bench tests/bench_hardware.cpp)
    target_include_directories(imageloader_hw_bench PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_hw_bench PRIVATE imageloader_core ImagePluginSdk)
endif()
