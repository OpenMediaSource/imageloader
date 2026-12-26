# Builds the dav1d static library from third_party/dav1d into build-dav1d/prefix.
#
# dav1d upstream only ships a meson build, so this script is the CMake entry
# point that drives meson + ninja for it. Two ways to run it:
#
#   cmake -P scripts/build_dav1d.cmake              # standalone
#   cmake -S . -B build -DIMAGELOADER_BUILD_DAV1D=ON  # bootstrapped by configure
#
# The top-level CMakeLists.txt picks the result up from build-dav1d/prefix
# automatically, so -DDAV1D_ROOT is only needed for a custom prefix.
#
# Cache variables (pass with -D<name>=<value> before -P):
#   DAV1D_SOURCE_DIR       default <repo>/third_party/dav1d
#   DAV1D_BUILD_DIR        default <repo>/build-dav1d/obj
#   DAV1D_INSTALL_PREFIX   default <repo>/build-dav1d/prefix
#   DAV1D_ENABLE_ASM       AUTO (default) | ON | OFF; AUTO turns asm off when
#                          nasm is missing so the build still succeeds
#   DAV1D_USE_VSENV        ON (default on Windows): let meson activate the
#                          Visual Studio environment via --vsenv, so no
#                          developer command prompt is required

cmake_minimum_required(VERSION 3.16)

set(_root "${CMAKE_CURRENT_LIST_DIR}/..")
get_filename_component(_root "${_root}" ABSOLUTE)

if(NOT DAV1D_SOURCE_DIR)
    set(DAV1D_SOURCE_DIR "${_root}/third_party/dav1d")
endif()
if(NOT DAV1D_BUILD_DIR)
    set(DAV1D_BUILD_DIR "${_root}/build-dav1d/obj")
endif()
if(NOT DAV1D_INSTALL_PREFIX)
    set(DAV1D_INSTALL_PREFIX "${_root}/build-dav1d/prefix")
endif()
if(NOT DAV1D_ENABLE_ASM)
    set(DAV1D_ENABLE_ASM "AUTO")
endif()
if(NOT DEFINED DAV1D_USE_VSENV)
    if(WIN32)
        set(DAV1D_USE_VSENV ON)
    else()
        set(DAV1D_USE_VSENV OFF)
    endif()
endif()

if(NOT EXISTS "${DAV1D_SOURCE_DIR}/meson.build")
    message(FATAL_ERROR
        "third_party/dav1d is missing at ${DAV1D_SOURCE_DIR}. Run: "
        "git submodule update --init --recursive")
endif()

# meson: prefer the executable on PATH, fall back to the python module so a
# pip-installed meson works even when its Scripts directory is off PATH.
find_program(MESON_EXECUTABLE NAMES meson meson.py)
if(MESON_EXECUTABLE)
    set(_meson "${MESON_EXECUTABLE}")
else()
    find_program(DAV1D_PYTHON NAMES python3 python)
    if(NOT DAV1D_PYTHON)
        message(FATAL_ERROR
            "meson not found and no python interpreter to run it. Install meson "
            "(python -m pip install meson) or add its Scripts directory to PATH.")
    endif()
    set(_meson "${DAV1D_PYTHON}" "-m" "mesonbuild.mesonmain")
endif()

find_program(NINJA_EXECUTABLE NAMES ninja ninja-build)
if(NOT NINJA_EXECUTABLE)
    message(FATAL_ERROR
        "ninja not found in PATH. Install ninja (for example pip install ninja) "
        "or put ninja.exe on PATH.")
endif()

if(DAV1D_ENABLE_ASM STREQUAL "AUTO")
    find_program(NASM_EXECUTABLE NAMES nasm)
    if(NASM_EXECUTABLE)
        set(_asm_value "true")
    else()
        message(STATUS "dav1d: nasm not found, assembly optimisations disabled")
        set(_asm_value "false")
    endif()
elseif(DAV1D_ENABLE_ASM)
    set(_asm_value "true")
else()
    set(_asm_value "false")
endif()

# meson looks for ninja on PATH; make sure the one we found is reachable even
# when it lives outside PATH. Setting the environment of this process is the
# only reliable way from script mode: passing PATH through `cmake -E env` would
# split the list at the ';' separators.
get_filename_component(_meson_dir "${_meson}" DIRECTORY)
get_filename_component(_ninja_dir "${NINJA_EXECUTABLE}" DIRECTORY)
if(WIN32)
    set(ENV{PATH} "${_ninja_dir};${_meson_dir};$ENV{PATH}")
else()
    set(ENV{PATH} "${_ninja_dir}:${_meson_dir}:$ENV{PATH}")
endif()

set(_setup_args
    "${DAV1D_BUILD_DIR}" "${DAV1D_SOURCE_DIR}"
    "--prefix=${DAV1D_INSTALL_PREFIX}"
    "--default-library=static"
    "--buildtype=release"
    "-Denable_asm=${_asm_value}"
    "-Denable_tools=false"
    "-Denable_tests=false"
    "-Denable_examples=false"
    "-Denable_docs=false")

if(DAV1D_USE_VSENV AND WIN32)
    list(APPEND _setup_args "--vsenv")
endif()
# MSVC builds must not depend on the VC++ redistributable: match the plugin's
# static CRT. b_vscrt only exists for MSVC, so keep it Windows-only.
if(WIN32)
    list(APPEND _setup_args "-Db_vscrt=mt")
endif()

if(EXISTS "${DAV1D_BUILD_DIR}/build.ninja")
    set(_setup_verb "--reconfigure")
else()
    set(_setup_verb "")
endif()

message(STATUS "dav1d: configuring ${DAV1D_SOURCE_DIR} -> ${DAV1D_BUILD_DIR}")
execute_process(
    COMMAND ${_meson} setup ${_setup_verb} ${_setup_args}
    RESULT_VARIABLE _result)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "dav1d: meson setup failed (${_result})")
endif()

message(STATUS "dav1d: compiling")
execute_process(
    COMMAND ${_meson} compile -C "${DAV1D_BUILD_DIR}"
    RESULT_VARIABLE _result)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "dav1d: meson compile failed (${_result})")
endif()

message(STATUS "dav1d: installing to ${DAV1D_INSTALL_PREFIX}")
execute_process(
    COMMAND ${_meson} install -C "${DAV1D_BUILD_DIR}"
    RESULT_VARIABLE _result)
if(NOT _result EQUAL 0)
    message(FATAL_ERROR "dav1d: meson install failed (${_result})")
endif()

if(NOT EXISTS "${DAV1D_INSTALL_PREFIX}/include/dav1d/dav1d.h")
    message(FATAL_ERROR
        "dav1d: ${DAV1D_INSTALL_PREFIX}/include/dav1d/dav1d.h is missing after install")
endif()
if(NOT EXISTS "${DAV1D_INSTALL_PREFIX}/lib/libdav1d.a")
    message(FATAL_ERROR
        "dav1d: ${DAV1D_INSTALL_PREFIX}/lib/libdav1d.a is missing after install "
        "(meson produced a different library name; pass -DDAV1D_INSTALL_PREFIX "
        "and -DDAV1D_ROOT to point CMake at it)")
endif()

message(STATUS "dav1d: built ${DAV1D_INSTALL_PREFIX}")
