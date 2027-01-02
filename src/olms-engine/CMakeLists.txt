# Copyright (C) 2026 Francesco Nano
#
# This file is part of the Open Live Mixing System (OLMS).
#
# OLMS is free software: you can redistribute it and/or modify
# it under the terms of the GNU General Public License as published by
# the Free Software Foundation, either version 3 of the License, or
# (at your option) any later version.
#
# This program is distributed in the hope that it will be useful,
# but WITHOUT ANY WARRANTY; without even the implied warranty of
# MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE. See the
# GNU General Public License for more details.
#
# Created with AI collaboration. Visit: https://openlivemixingsystem.org/

cmake_minimum_required(VERSION 3.22)
project(olms-engine VERSION 0.3.0 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    message(FATAL_ERROR "olms-engine requires Clang 20+ (found ${CMAKE_CXX_COMPILER_ID})")
endif()
if(CMAKE_CXX_COMPILER_VERSION VERSION_LESS "20.0")
    message(FATAL_ERROR "olms-engine requires Clang 20+ for RTSan (found ${CMAKE_CXX_COMPILER_VERSION})")
endif()

option(OLMS_ENABLE_RTSAN "Enable Clang RealtimeSanitizer (-fsanitize=realtime) and -Wfunction-effects" OFF)
option(OLMS_ENABLE_ASAN_UBSAN "Enable AddressSanitizer and UndefinedBehaviorSanitizer" OFF)
option(OLMS_ENABLE_TSAN "Enable ThreadSanitizer" OFF)

find_package(Threads REQUIRED)
find_package(PkgConfig REQUIRED)
pkg_check_modules(JACK REQUIRED IMPORTED_TARGET jack)
pkg_check_modules(HWY REQUIRED IMPORTED_TARGET libhwy)
pkg_check_modules(SNDFILE REQUIRED IMPORTED_TARGET sndfile)
pkg_check_modules(LILV REQUIRED IMPORTED_TARGET lilv-0)
pkg_check_modules(LV2 REQUIRED IMPORTED_TARGET lv2)
pkg_check_modules(LIBLO REQUIRED IMPORTED_TARGET liblo)

set(TP_DIR "${CMAKE_CURRENT_SOURCE_DIR}/third_party")

# Global sanitizer flags (applied to ALL targets including third-party DSP static libs)
set(OLMS_SAN_COMPILE_FLAGS "")
set(OLMS_SAN_LINK_FLAGS "")
if(OLMS_ENABLE_RTSAN)
    list(APPEND OLMS_SAN_COMPILE_FLAGS -fsanitize=realtime)
    list(APPEND OLMS_SAN_LINK_FLAGS -fsanitize=realtime)
endif()
if(OLMS_ENABLE_ASAN_UBSAN)
    list(APPEND OLMS_SAN_COMPILE_FLAGS -fsanitize=address,undefined -fno-omit-frame-pointer)
    list(APPEND OLMS_SAN_LINK_FLAGS -fsanitize=address,undefined)
endif()
if(OLMS_ENABLE_TSAN)
    list(APPEND OLMS_SAN_COMPILE_FLAGS -fsanitize=thread -fno-omit-frame-pointer)
    list(APPEND OLMS_SAN_LINK_FLAGS -fsanitize=thread)
endif()

if(OLMS_SAN_COMPILE_FLAGS)
    add_compile_options(${OLMS_SAN_COMPILE_FLAGS})
    add_link_options(${OLMS_SAN_LINK_FLAGS})
endif()

# ---------------------------------------------------------------------------
# Third-party: LSP pure DSP subset (zero lsp-runtime-lib, zero GUI)
# ---------------------------------------------------------------------------
file(GLOB LSP_COMMON_SRCS "${TP_DIR}/lsp-common-lib/src/main/*.cpp")

set(LSP_DSP_LIB_SRCS
    "${TP_DIR}/lsp-dsp-lib/src/main/dsp.cpp"
    "${TP_DIR}/lsp-dsp-lib/src/main/generic/generic.cpp"
)

if(CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    list(APPEND LSP_DSP_LIB_SRCS
        "${TP_DIR}/lsp-dsp-lib/src/main/x86/x86.cpp"
        "${TP_DIR}/lsp-dsp-lib/src/main/x86/sse.cpp"
        "${TP_DIR}/lsp-dsp-lib/src/main/x86/sse2.cpp"
        "${TP_DIR}/lsp-dsp-lib/src/main/x86/sse3.cpp"
        "${TP_DIR}/lsp-dsp-lib/src/main/x86/sse4.cpp"
        "${TP_DIR}/lsp-dsp-lib/src/main/x86/avx.cpp"
        "${TP_DIR}/lsp-dsp-lib/src/main/x86/avx_nz.cpp"
        "${TP_DIR}/lsp-dsp-lib/src/main/x86/avx2.cpp"
        "${TP_DIR}/lsp-dsp-lib/src/main/x86/avx512.cpp"
    )
    set_source_files_properties("${TP_DIR}/lsp-dsp-lib/src/main/x86/sse.cpp"    PROPERTIES COMPILE_OPTIONS "-mmmx;-msse")
    set_source_files_properties("${TP_DIR}/lsp-dsp-lib/src/main/x86/sse2.cpp"   PROPERTIES COMPILE_OPTIONS "-mmmx;-msse;-msse2")
    set_source_files_properties("${TP_DIR}/lsp-dsp-lib/src/main/x86/sse3.cpp"   PROPERTIES COMPILE_OPTIONS "-mmmx;-msse;-msse2;-msse3;-mssse3")
    set_source_files_properties("${TP_DIR}/lsp-dsp-lib/src/main/x86/sse4.cpp"   PROPERTIES COMPILE_OPTIONS "-mmmx;-msse;-msse2;-msse3;-mssse3;-msse4;-msse4a;-msse4.1;-msse4.2")
    set_source_files_properties("${TP_DIR}/lsp-dsp-lib/src/main/x86/avx.cpp"    PROPERTIES COMPILE_OPTIONS "-mavx;-mvzeroupper")
    set_source_files_properties("${TP_DIR}/lsp-dsp-lib/src/main/x86/avx_nz.cpp" PROPERTIES COMPILE_OPTIONS "-mavx;-mno-vzeroupper")
    set_source_files_properties("${TP_DIR}/lsp-dsp-lib/src/main/x86/avx2.cpp"   PROPERTIES COMPILE_OPTIONS "-mavx;-mvzeroupper;-mavx2")
    set_source_files_properties("${TP_DIR}/lsp-dsp-lib/src/main/x86/avx512.cpp" PROPERTIES COMPILE_OPTIONS "-mavx512f;-mavx512vl")
endif()

set(LSP_DSP_UNITS_SRCS
    "${TP_DIR}/lsp-dsp-units/src/main/dynamics/Gate.cpp"
    "${TP_DIR}/lsp-dsp-units/src/main/dynamics/Compressor.cpp"
    "${TP_DIR}/lsp-dsp-units/src/main/filters/Equalizer.cpp"
    "${TP_DIR}/lsp-dsp-units/src/main/filters/Filter.cpp"
    "${TP_DIR}/lsp-dsp-units/src/main/filters/FilterBank.cpp"
    "${TP_DIR}/lsp-dsp-units/src/main/misc/interpolation.cpp"
    "${TP_DIR}/lsp-dsp-units/src/main/misc/windows.cpp"
    "${TP_DIR}/lsp-dsp-units/src/main/util/Convolver.cpp"
    "${TP_DIR}/lsp-dsp-units/src/main/util/ShiftBuffer.cpp"
    "${TP_DIR}/lsp-dsp-units/src/main/util/Delay.cpp"
)

add_library(olms_lsp_dsp STATIC
    ${LSP_COMMON_SRCS}
    ${LSP_DSP_LIB_SRCS}
    ${LSP_DSP_UNITS_SRCS}
)
target_include_directories(olms_lsp_dsp PUBLIC
    "${TP_DIR}/lsp-common-lib/include"
    "${TP_DIR}/lsp-dsp-lib/include"
    "${TP_DIR}/lsp-dsp-units/include"
)
target_compile_definitions(olms_lsp_dsp PUBLIC
    USE_LSP_COMMON_LIB
    USE_LSP_DSP_LIB
    LSP_USE_STATIC
)
target_compile_options(olms_lsp_dsp PRIVATE -O3 -fPIC -w)

# ---------------------------------------------------------------------------
# Third-party: Dragonfly / Freeverb3 pure algorithmic DSP (zero DPF/UI)
# ---------------------------------------------------------------------------
set(FV3_DIR "${TP_DIR}/dragonfly-dsp/common/freeverb")
add_library(olms_dragonfly_dsp STATIC
    "${FV3_DIR}/allpass.cpp"
    "${FV3_DIR}/biquad.cpp"
    "${FV3_DIR}/comb.cpp"
    "${FV3_DIR}/delay.cpp"
    "${FV3_DIR}/delayline.cpp"
    "${FV3_DIR}/dl_gardner.cpp"
    "${FV3_DIR}/earlyref.cpp"
    "${FV3_DIR}/efilter.cpp"
    "${FV3_DIR}/nrev.cpp"
    "${FV3_DIR}/nrevb.cpp"
    "${FV3_DIR}/progenitor.cpp"
    "${FV3_DIR}/progenitor2.cpp"
    "${FV3_DIR}/revbase.cpp"
    "${FV3_DIR}/slot.cpp"
    "${FV3_DIR}/strev.cpp"
    "${FV3_DIR}/utils.cpp"
    "${FV3_DIR}/zrev.cpp"
    "${FV3_DIR}/zrev2.cpp"
)
target_include_directories(olms_dragonfly_dsp PUBLIC
    "${TP_DIR}/dragonfly-dsp/common"
)
target_compile_definitions(olms_dragonfly_dsp PUBLIC
    LIBFV3_FLOAT
)
set_target_properties(olms_dragonfly_dsp PROPERTIES
    CXX_STANDARD 14
    CXX_STANDARD_REQUIRED ON
)
target_compile_options(olms_dragonfly_dsp PRIVATE -O3 -fPIC -w)

# Compile Freeverb3 C++14 wrapper TU separately so rest of core stays strict C++20
add_library(olms_fx_rack OBJECT src/fx/stereo_fx_rack.cpp)
set_target_properties(olms_fx_rack PROPERTIES
    CXX_STANDARD 14
    CXX_STANDARD_REQUIRED ON
)
target_include_directories(olms_fx_rack PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${TP_DIR}/signalsmith-dsp/include"
    "${TP_DIR}/dragonfly-dsp/common"
)
target_compile_definitions(olms_fx_rack PRIVATE LIBFV3_FLOAT)
target_compile_options(olms_fx_rack PRIVATE -O3 -fPIC -fno-rtti -w)

# ---------------------------------------------------------------------------
# Lean plugin host library (shared by olms-engine and olms-plugin-sandbox)
# ---------------------------------------------------------------------------
add_library(olms_plugin_hosts STATIC
    src/plugins/clap_host.cpp
    src/plugins/lv2_host.cpp
)
target_include_directories(olms_plugin_hosts PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${TP_DIR}/clap/include"
    "${TP_DIR}/readerwriterqueue"
)
target_compile_options(olms_plugin_hosts PRIVATE
    -fno-exceptions
    -fno-rtti
    -Wall
    -Wextra
)
target_link_libraries(olms_plugin_hosts PUBLIC
    PkgConfig::LILV
    PkgConfig::LV2
    ${CMAKE_DL_LIBS}
    Threads::Threads
)

# ---------------------------------------------------------------------------
# Out-of-process plugin sandbox binary (lean, zero JACK/LSP/Highway deps)
# ---------------------------------------------------------------------------
add_executable(olms-plugin-sandbox
    src/sandbox/sandbox_worker_main.cpp
    src/rt/crash_handler.cpp
)
target_compile_options(olms-plugin-sandbox PRIVATE
    -fno-exceptions
    -fno-rtti
    -Wall
    -Wextra
)
target_link_libraries(olms-plugin-sandbox PRIVATE
    olms_plugin_hosts
)
target_link_options(olms-plugin-sandbox PRIVATE -rdynamic)

# ---------------------------------------------------------------------------
# OLMS Engine Core (lean C++20, no exceptions, no RTTI)
# ---------------------------------------------------------------------------
add_library(olms_engine_core STATIC
    src/rt/crash_handler.cpp
    src/graph/futex_worker.cpp
    src/control/console_state.cpp
    src/control/shm_meter_bridge.cpp
    src/control/insert_manager.cpp
    src/control/osc_adapter.cpp
    src/control/control_hub_server.cpp
    src/sandbox/sandbox_host.cpp
    src/dsp/tpt_svf.cpp
    src/dsp/channel_strip.cpp
    src/dsp/bus_strip.cpp
    src/matrix/sparse_matrix.cpp
    $<TARGET_OBJECTS:olms_fx_rack>
    src/recorder/rf64_recorder.cpp
    src/recorder/rf64_player.cpp
    src/graph/mixer_engine.cpp
    src/backend/dummy_backend.cpp
    src/backend/jack_backend.cpp
)
target_include_directories(olms_engine_core PUBLIC
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${TP_DIR}/signalsmith-dsp/include"
    "${TP_DIR}/readerwriterqueue"
    "${TP_DIR}/crill/include"
    "${TP_DIR}/clap/include"
)
target_compile_options(olms_engine_core PRIVATE
    -fno-exceptions
    -fno-rtti
    -Wall
    -Wextra
)
if(OLMS_ENABLE_RTSAN)
    target_compile_options(olms_engine_core PUBLIC -Wfunction-effects)
endif()

target_link_libraries(olms_engine_core PUBLIC
    olms_lsp_dsp
    olms_dragonfly_dsp
    olms_plugin_hosts
    PkgConfig::HWY
    PkgConfig::JACK
    PkgConfig::LIBLO
    Threads::Threads
)

# ---------------------------------------------------------------------------
# Clean-room in-tree test CLAP plugins (Gate 3 CI only)
# ---------------------------------------------------------------------------
add_library(olms_test_gain SHARED tests/plugins/olms_test_gain_clap.cpp)
set_target_properties(olms_test_gain PROPERTIES
    PREFIX ""
    SUFFIX ".clap"
    OUTPUT_NAME "olms_test_gain"
    CXX_VISIBILITY_PRESET hidden
)
target_include_directories(olms_test_gain PRIVATE "${TP_DIR}/clap/include")
target_compile_options(olms_test_gain PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)

add_library(olms_test_fault SHARED tests/plugins/olms_test_fault_clap.cpp)
set_target_properties(olms_test_fault PROPERTIES
    PREFIX ""
    SUFFIX ".clap"
    OUTPUT_NAME "olms_test_fault"
    CXX_VISIBILITY_PRESET hidden
)
target_include_directories(olms_test_fault PRIVATE "${TP_DIR}/clap/include")
target_compile_options(olms_test_fault PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)

# ---------------------------------------------------------------------------
# Executables
# ---------------------------------------------------------------------------
add_executable(olms-engine src/main.cpp)
target_compile_options(olms-engine PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(olms-engine PRIVATE olms_engine_core)
target_link_options(olms-engine PRIVATE -rdynamic)
add_dependencies(olms-engine olms-plugin-sandbox)

add_executable(test_rtsan tests/test_rtsan.cpp)
target_compile_options(test_rtsan PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_rtsan PRIVATE olms_engine_core)
add_dependencies(test_rtsan olms-plugin-sandbox olms_test_gain)

add_executable(test_dsp_quality tests/test_dsp_quality.cpp)
target_compile_options(test_dsp_quality PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_dsp_quality PRIVATE olms_engine_core PkgConfig::SNDFILE)

add_executable(test_concurrency tests/test_concurrency.cpp)
target_compile_options(test_concurrency PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_concurrency PRIVATE olms_engine_core PkgConfig::SNDFILE)

add_executable(test_gate2_console tests/test_gate2_console.cpp)
target_compile_options(test_gate2_console PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_gate2_console PRIVATE olms_engine_core PkgConfig::SNDFILE)

add_executable(test_gate25_topology tests/test_gate25_topology.cpp)
target_compile_options(test_gate25_topology PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_gate25_topology PRIVATE olms_engine_core PkgConfig::SNDFILE)

add_executable(test_gate3_plugins tests/test_gate3_plugins.cpp)
target_compile_options(test_gate3_plugins PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_gate3_plugins PRIVATE olms_engine_core)
add_dependencies(test_gate3_plugins olms_test_gain)

add_executable(test_gate3_sandbox tests/test_gate3_sandbox.cpp)
target_compile_options(test_gate3_sandbox PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_gate3_sandbox PRIVATE olms_engine_core)
add_dependencies(test_gate3_sandbox olms-plugin-sandbox olms_test_gain olms_test_fault)

add_executable(test_gate3_control tests/test_gate3_control.cpp)
target_compile_options(test_gate3_control PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_gate3_control PRIVATE olms_engine_core)
add_dependencies(test_gate3_control olms-plugin-sandbox olms_test_gain)

# P3-01 lean --dsp-node remote insert worker (zero Ardour, zero 48ch mixer)
add_executable(olms-dsp-node src/dsp_node_main.cpp)
target_include_directories(olms-dsp-node PRIVATE
    "${CMAKE_CURRENT_SOURCE_DIR}/src"
    "${TP_DIR}/clap/include"
    "${TP_DIR}/readerwriterqueue"
)
target_compile_options(olms-dsp-node PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(olms-dsp-node PRIVATE
    olms_plugin_hosts
    olms_engine_core
    PkgConfig::JACK
    PkgConfig::LIBLO
    Threads::Threads
)
target_link_options(olms-dsp-node PRIVATE -rdynamic)
add_dependencies(olms-dsp-node olms-plugin-sandbox)

# P3-01 NetInsertGuard unit + RTSan test
add_executable(test_p3_net_insert tests/test_p3_net_insert.cpp)
target_include_directories(test_p3_net_insert PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(test_p3_net_insert PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)

# P3-01 Block 4C: plugin-rack 44.1/48/88.2/96 kHz + Peak Headroom unit test
add_executable(test_p3_plugin_rack tests/test_p3_plugin_rack.cpp)
target_include_directories(test_p3_plugin_rack PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(test_p3_plugin_rack PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_p3_plugin_rack PRIVATE olms_engine_core)

# ADR-014 FOH/MON Split, Dual-Desk & DSP Farm latency guardrail test
add_executable(test_adr014_foh_mon_split tests/test_adr014_foh_mon_split.cpp)
target_include_directories(test_adr014_foh_mon_split PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(test_adr014_foh_mon_split PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_adr014_foh_mon_split PRIVATE olms_engine_core)

# Block 3: Gate/Comp Sidechain, Key Listen, Ducking & Tempo-Synced Delay tests
add_executable(test_sidechain_and_tempo tests/test_sidechain_and_tempo.cpp)
target_include_directories(test_sidechain_and_tempo PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/src")
target_compile_options(test_sidechain_and_tempo PRIVATE -fno-exceptions -fno-rtti -Wall -Wextra)
target_link_libraries(test_sidechain_and_tempo PRIVATE olms_engine_core)

