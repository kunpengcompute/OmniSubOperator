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
# keyHasher plugin (hash_keys_velox_plugin)
#
# Loading scheme: a DT_NEEDED dependency on the host libvelox.so binds the
# plugin's velox references directly; the loader matches the SONAME against
# the already-loaded libvelox.so instance (the JVM loads it RTLD_LOCAL, so a
# lazy "resolved from host" plugin dies with a symbol lookup error). The
# kernel sources are compiled into the plugin (self-contained .so).
#
# Requires -DVELOX_LIBRARY=<dir>/libvelox.so; the target is SKIPPED with a
# status message when it is not provided so the plugin above still builds.
if(VELOX_LIBRARY AND EXISTS "${VELOX_LIBRARY}")
    set(OMNI_SUBOP_KEYHASHER_CORE_DIR
        "${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/common/keyhasher")
    add_library(hash_keys_velox_plugin SHARED
        HashKeysBatchVeloxPlugin.cpp
        ${OMNI_SUBOP_KEYHASHER_CORE_DIR}/hash_keys_batch.cpp
        ${OMNI_SUBOP_KEYHASHER_CORE_DIR}/hash_keys_rows_batch.cpp)
    target_compile_features(hash_keys_velox_plugin PRIVATE cxx_std_17)
    target_include_directories(hash_keys_velox_plugin PRIVATE
        ${CMAKE_CURRENT_SOURCE_DIR}/../..)
    if(NOT TARGET velox_exec)
        target_include_directories(hash_keys_velox_plugin PRIVATE ${VELOX_ROOT})
    endif()
    target_compile_definitions(hash_keys_velox_plugin PRIVATE
        OMNI_SUBOP_BUILD OMNI_SUBOP_INLINE_CORE)
    target_link_libraries(hash_keys_velox_plugin PRIVATE dl "${VELOX_LIBRARY}")
    target_compile_options(hash_keys_velox_plugin PRIVATE -O3)
    set_target_properties(hash_keys_velox_plugin
        PROPERTIES PREFIX "lib"
                   OUTPUT_NAME "hash_keys_velox_plugin"
                   POSITION_INDEPENDENT_CODE ON)
else()
    message(STATUS
        "hash_keys_velox_plugin skipped: pass -DVELOX_LIBRARY=<dir>/libvelox.so "
        "to build it")
endif()
