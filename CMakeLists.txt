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

# The D3D11 hardware decode backend is Windows-only and off by default, like
# imagegl-plugin: it pulls in d3d11/dxgi and creates a device at first use, which
# a CPU-only or non-Windows build must not pay for. Configure with
# -DIMAGELOADER_WITH_D3D11=ON to build it. Without it every block takes the CPU
# path and INFO reports no hardware capability, which is the same behaviour a
# machine without a decoder profile gets.
option(IMAGELOADER_WITH_D3D11 "Build the Windows D3D11 hardware decode backend" OFF)
if(IMAGELOADER_WITH_D3D11 AND NOT WIN32)
    message(FATAL_ERROR
        "IMAGELOADER_WITH_D3D11 is a Windows D3D11 backend; configure it OFF on this platform")
endif()

file(GLOB IMAGELOADER_SRC CONFIGURE_DEPENDS
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/src/*.c
)
list(REMOVE_ITEM IMAGELOADER_SRC
    ${CMAKE_CURRENT_SOURCE_DIR}/src/loader_plugin_entry.cpp)
if(NOT IMAGELOADER_WITH_D3D11)
    list(REMOVE_ITEM IMAGELOADER_SRC
        ${CMAKE_CURRENT_SOURCE_DIR}/src/gpu_context.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/decoder_d3d11.cpp
        # The HEVC bitstream parser names DXVA structures from dxva.h, so it is
        # part of the hardware backend rather than of the always-built core.
        ${CMAKE_CURRENT_SOURCE_DIR}/src/hevc_parser.cpp)
endif()

add_library(imageloader_core STATIC ${IMAGELOADER_SRC})
target_include_directories(imageloader_core PUBLIC
    ${CMAKE_CURRENT_SOURCE_DIR}/src
)
target_include_directories(imageloader_core PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/third_party/stb
)
find_package(Threads REQUIRED)
target_link_libraries(imageloader_core PUBLIC ImagePluginSdk Threads::Threads)

if(IMAGELOADER_WITH_D3D11)
    # PUBLIC because the definition decides which registration code compiles,
    # and the tests need it to know whether to assert on hardware behaviour.
    target_compile_definitions(imageloader_core PUBLIC IMAGELOADER_HAS_D3D11=1)
    # dxguid carries the D3D11 decoder profile GUIDs, which d3d11.h only declares.
    target_link_libraries(imageloader_core PUBLIC d3d11 dxgi dxguid)
    message(STATUS "imageloader: D3D11 hardware decode backend enabled")
endif()

# The HEVC decode path is complete but not verified end to end: on the machine it
# was developed on the driver accepts every submission with S_OK and writes a
# blank surface, so advertising it would replace "CPU did it" with "hardware
# silently returned black". Claims therefore stay off until a machine decodes
# (design §7.2.2). Turn this on only to finish that verification on real hardware.
option(IMAGELOADER_D3D11_EXPERIMENTAL_DECODE
    "Let the D3D11 backend claim HEVC (only for verifying on hardware that decodes)" OFF)
if(IMAGELOADER_D3D11_EXPERIMENTAL_DECODE AND NOT IMAGELOADER_WITH_D3D11)
    message(FATAL_ERROR
        "IMAGELOADER_D3D11_EXPERIMENTAL_DECODE needs IMAGELOADER_WITH_D3D11=ON")
endif()
if(IMAGELOADER_D3D11_EXPERIMENTAL_DECODE)
    target_compile_definitions(imageloader_core PUBLIC IMAGELOADER_D3D11_EXPERIMENTAL_DECODE=1)
    message(STATUS "imageloader: D3D11 backend will claim HEVC (experimental)")
endif()

if(EXISTS "${IMAGELOADER_THIRD_PARTY}/stb/stb_image.h")
    target_compile_definitions(imageloader_core PRIVATE IMAGELOADER_HAVE_STB=1)
else()
    message(WARNING "third_party/stb/stb_image.h is missing: JPEG/PNG standalone support will be disabled")
endif()

find_package(ZLIB QUIET)
if(ZLIB_FOUND)
    target_compile_definitions(imageloader_core PRIVATE IMAGELOADER_HAVE_ZLIB=1)
    target_link_libraries(imageloader_core PRIVATE ZLIB::ZLIB)
    message(STATUS "imageloader: zlib found, TIFF Deflate enabled")
else()
    message(STATUS "imageloader: zlib not found, TIFF Deflate disabled")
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
    if(ZLIB_FOUND)
        target_compile_definitions(imageloader_decode_test PRIVATE IMAGELOADER_HAVE_ZLIB=1)
    endif()
    add_test(NAME imageloader_decode_test COMMAND imageloader_decode_test)
endif()

# --- Viewport benchmark -----------------------------------------------------
# Writes a multi-gigabyte synthetic BigTIFF and measures first-frame latency,
# hit ratio and bytes read, so it is opt-in and deliberately not a CTest entry.
option(IMAGELOADER_BUILD_BENCH "Build the viewport benchmark" OFF)
if(IMAGELOADER_BUILD_BENCH)
    add_executable(imageloader_bench tests/bench_view.cpp)
    target_include_directories(imageloader_bench PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/src
    )
    target_link_libraries(imageloader_bench PRIVATE imageloader_core ImagePluginSdk)
    if(ZLIB_FOUND)
        target_compile_definitions(imageloader_bench PRIVATE IMAGELOADER_HAVE_ZLIB=1)
    endif()
endif()
