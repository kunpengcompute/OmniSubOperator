# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
#
# OmniSubOperator velox plugin: libomni_subop_velox_plugin.so
#
# Build modes
# -----------
# A) As part of an OmniSubOperator build:
#      cmake -S OmniSubOperator -B build -DOMNI_SUBOP_BUILD_VELOX_PLUGIN=ON \
#            -DVELOX_ROOT=<velox repo root> [-DVELOX_BUILD_ROOT=...] \
#            [-DVELOX_DEPENDENCY_PREFIX=<deps prefix>]
#
# B) In-tree from a velox build (matches the fork's existing subOp plugins):
#      add_subdirectory(<OmniSubOperator>/src/plugins/velox <velox-build>/omni_subop)
#    The velox build provides global include directories and the `velox_exec`
#    target; the core library is picked up via find_package.
#
# The plugin intentionally does NOT link velox: velox symbols (including the
# RowContainer hook API) are resolved at load time from the host process, which
# must export its dynamic symbols. Only libomni_subop is linked.

cmake_minimum_required(VERSION 3.14)

project(omni_subop_velox_plugin LANGUAGES CXX)

# Inline the micro-operator core into the plugin translation unit. This removes
# the per-row cross-library callback overhead (accessor/sink calls become
# direct, devirtualizable calls in the same TU) and recovers most of the gap
# against an intrusive in-tree implementation. Turn OFF to keep the core in
# libomni_subop.so only.
option(OMNI_SUBOP_VELOX_PLUGIN_INLINE_CORE
       "Inline the micro-operator core into the velox plugin" ON)

if(TARGET omni_subop)
    set(OMNI_SUBOP_VELOX_PLUGIN_CORE omni_subop)
else()
    find_package(omni_suboperator CONFIG REQUIRED)
    set(OMNI_SUBOP_VELOX_PLUGIN_CORE omni_subop::omni_subop)
endif()

add_library(omni_subop_velox_plugin SHARED ExtractStringsBatchVeloxPlugin.cpp)
target_compile_features(omni_subop_velox_plugin PRIVATE cxx_std_17)
target_link_libraries(
    omni_subop_velox_plugin PRIVATE ${OMNI_SUBOP_VELOX_PLUGIN_CORE})

if(OMNI_SUBOP_VELOX_PLUGIN_INLINE_CORE)
    target_compile_definitions(
        omni_subop_velox_plugin PRIVATE OMNI_SUBOP_INLINE_CORE=1)
endif()

# dl_iterate_phdr / dlopen (used to promote the host velox library to the
# global symbol scope before the first call into it).
target_link_libraries(omni_subop_velox_plugin PRIVATE ${CMAKE_DL_LIBS})

if(TARGET velox_exec)
    # In-tree velox build: include directories come from velox's globals.
    message(
        STATUS
            "OmniSubOperator velox plugin: building inside a velox build tree")
else()
    if(NOT VELOX_ROOT)
        message(
            FATAL_ERROR
                "Standalone plugin build requires -DVELOX_ROOT=<velox repo root>")
    endif()
    target_include_directories(omni_subop_velox_plugin PRIVATE ${VELOX_ROOT})
    if(VELOX_BUILD_ROOT)
        target_include_directories(
            omni_subop_velox_plugin PRIVATE ${VELOX_BUILD_ROOT})
    endif()
    if(VELOX_DEPENDENCY_PREFIX)
        target_include_directories(
            omni_subop_velox_plugin PRIVATE ${VELOX_DEPENDENCY_PREFIX}/include)
    endif()
endif()

target_compile_options(omni_subop_velox_plugin PRIVATE -O3)
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(omni_subop_velox_plugin PRIVATE -Wall -Wextra)
endif()

set_target_properties(
    omni_subop_velox_plugin
    PROPERTIES PREFIX "lib"
               OUTPUT_NAME "omni_subop_velox_plugin"
               POSITION_INDEPENDENT_CODE ON
               # libomni_subop.so is installed next to this plugin; resolve it
               # via $ORIGIN so no LD_LIBRARY_PATH is required at runtime.
               INSTALL_RPATH "$ORIGIN")

if(NOT TARGET velox_exec)
    include(GNUInstallDirs)
    install(TARGETS omni_subop_velox_plugin DESTINATION ${CMAKE_INSTALL_PREFIX}/lib)
endif()

# ---------------------------------------------------------------------------
# rlev2 plugin (rlev2_velox_plugin) — nextBatch-skipPending micro-operator
#
# Self-contained .so: the kernel core is compiled in (OMNI_SUBOP_INLINE_CORE)
# and the plugin references no velox symbols — the RLEv2 hooks talk to the
# engine through the neutral C struct and are installed at load time via
# dlsym on the host libvelox.so (registerUdf runs from inside
# libvelox.so's UdfLoader, so the host is always already loaded). No
# DT_NEEDED on libvelox.so is required.
add_library(rlev2_velox_plugin SHARED
    Rlev2BatchVeloxPlugin.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/common/rlev2/rlev2_batch.cpp)
target_compile_features(rlev2_velox_plugin PRIVATE cxx_std_17)
target_include_directories(rlev2_velox_plugin PRIVATE
    ${CMAKE_CURRENT_SOURCE_DIR}/../..)
target_compile_definitions(rlev2_velox_plugin PRIVATE
    OMNI_SUBOP_BUILD OMNI_SUBOP_INLINE_CORE)
target_link_libraries(rlev2_velox_plugin PRIVATE ${CMAKE_DL_LIBS})
target_compile_options(rlev2_velox_plugin PRIVATE -O3)
if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)")
    # The inlined kernel core uses SVE intrinsics (see the root
    # CMakeLists note); the flag is target-scoped because a global one
    # breaks other targets that compile velox/xsimd headers.
    target_compile_options(rlev2_velox_plugin PRIVATE -march=armv8.2-a+sve)
endif()
if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(rlev2_velox_plugin PRIVATE -Wall -Wextra)
endif()
set_target_properties(rlev2_velox_plugin
    PROPERTIES PREFIX "lib"
               OUTPUT_NAME "rlev2_velox_plugin"
               POSITION_INDEPENDENT_CODE ON)

if(NOT TARGET velox_exec)
    include(GNUInstallDirs)
    install(TARGETS rlev2_velox_plugin DESTINATION ${CMAKE_INSTALL_PREFIX}/lib)
endif()
