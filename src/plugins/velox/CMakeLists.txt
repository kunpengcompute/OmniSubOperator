# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
#
# OmniSubOperator velox plugins:
#   libomni_subop_velox_plugin.so        ESB string-extraction hook
#   libomni_subop_velox_md5_plugin.so    MD5 ordinary/fused hooks
#   libomni_subop_velox_sort_plugin.so   sort micro-operator hooks
#
# Build modes
# -----------
# A) As part of an OmniSubOperator build:
#      cmake -S OmniSubOperator -B build -DOMNI_SUBOP_BUILD_VELOX_PLUGIN=ON \
#            -DVELOX_ROOT=<velox repo root> [-DVELOX_BUILD_ROOT=...] \
#            [-DVELOX_DEPENDENCY_PREFIX=<deps prefix>]
#      The MD5 plugin is selected with -DOMNI_SUBOP_BUILD_MD5_VELOX_PLUGIN=ON
#      and the sort plugin with -DOMNI_SUBOP_BUILD_SORT_VELOX_PLUGIN=ON.
#
# B) In-tree from a velox build (matches the fork's existing subOp plugins):
#      add_subdirectory(<OmniSubOperator>/src/plugins/velox <velox-build>/omni_subop)
#    The velox build provides global include directories and the `velox_exec`
#    target; the core library is picked up via find_package.
#
# The plugins intentionally do NOT link velox: velox symbols (including the
# RowContainer, MD5 hook and sort seam APIs) are resolved at load time from
# the host process, which must export its dynamic symbols. Only libomni_subop
# is linked.

cmake_minimum_required(VERSION 3.14)

project(omni_subop_velox_plugins LANGUAGES CXX)

# Inline the micro-operator core into the plugin translation unit. This removes
# the per-row cross-library callback overhead (accessor/sink calls become
# direct, devirtualizable calls in the same TU) and recovers most of the gap
# against an intrusive in-tree implementation. Turn OFF to keep the core in
# libomni_subop.so only.
option(OMNI_SUBOP_VELOX_PLUGIN_INLINE_CORE
       "Inline the ESB micro-operator core into the velox plugin" ON)
option(OMNI_SUBOP_MD5_VELOX_PLUGIN_INLINE_CORE
       "Inline the MD5 micro-operator core into the velox MD5 plugin" ON)
option(OMNI_SUBOP_MD5_VELOX_PLUGIN_TRACE
       "Emit one-time MD5 experiment trace messages" OFF)

if(TARGET omni_subop)
    set(OMNI_SUBOP_VELOX_PLUGIN_CORE omni_subop)
else()
    find_package(omni_suboperator CONFIG REQUIRED)
    set(OMNI_SUBOP_VELOX_PLUGIN_CORE omni_subop::omni_subop)
endif()

if(OMNI_SUBOP_BUILD_VELOX_PLUGIN)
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
endif()

if(OMNI_SUBOP_BUILD_MD5_VELOX_PLUGIN)
    # The MD5 plugin is a separate DSO: both plugins export the Gluten plugin
    # entry points (registerUdf/getNumUdf/...) and must not be linked together.
    set(OMNI_SUBOP_MD5_PLUGIN_SOURCES Md5VeloxRegistration.cpp)
    if(OMNI_SUBOP_MD5_VELOX_PLUGIN_INLINE_CORE)
        list(APPEND OMNI_SUBOP_MD5_PLUGIN_SOURCES
            ${CMAKE_CURRENT_SOURCE_DIR}/../../kernel/Md5Context.cpp)
    endif()
    add_library(
        omni_subop_velox_md5_plugin SHARED
        ${OMNI_SUBOP_MD5_PLUGIN_SOURCES})
    target_compile_features(omni_subop_velox_md5_plugin PRIVATE cxx_std_17)
    target_link_libraries(omni_subop_velox_md5_plugin PRIVATE ${CMAKE_DL_LIBS})
    if(OMNI_SUBOP_MD5_VELOX_PLUGIN_TRACE)
        target_compile_definitions(
            omni_subop_velox_md5_plugin PRIVATE OMNI_SUBOP_TRACE=1)
    endif()

    if(OMNI_SUBOP_MD5_VELOX_PLUGIN_INLINE_CORE)
        target_include_directories(
            omni_subop_velox_md5_plugin
            PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/../../)
        target_compile_definitions(
            omni_subop_velox_md5_plugin
            PRIVATE OMNI_SUBOP_INLINE_CORE=1)
    else()
        target_link_libraries(
            omni_subop_velox_md5_plugin
            PRIVATE ${OMNI_SUBOP_VELOX_PLUGIN_CORE})
    endif()
    if(OMNI_SUBOP_MD5_VELOX_PLUGIN_INLINE_CORE AND TARGET omni_subop_isal_crypto)
        target_link_libraries(
            omni_subop_velox_md5_plugin PRIVATE omni_subop_isal_crypto)
    endif()
    if(VELOX_LIBRARY)
        target_link_libraries(
            omni_subop_velox_md5_plugin
            PRIVATE ${VELOX_LIBRARY})
    endif()

    if(NOT TARGET velox_exec)
        if(NOT VELOX_ROOT)
            message(
                FATAL_ERROR
                    "Standalone MD5 plugin build requires -DVELOX_ROOT=<velox repo root>")
        endif()
        target_include_directories(
            omni_subop_velox_md5_plugin PRIVATE ${VELOX_ROOT})
        if(VELOX_BUILD_ROOT)
            target_include_directories(
                omni_subop_velox_md5_plugin PRIVATE ${VELOX_BUILD_ROOT})
        endif()
        if(VELOX_DEPENDENCY_PREFIX)
            target_include_directories(
                omni_subop_velox_md5_plugin
                PRIVATE
                ${VELOX_DEPENDENCY_PREFIX}/include)
        endif()
    endif()

    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(
            omni_subop_velox_md5_plugin PRIVATE -O3 -Wall -Wextra)
        target_link_options(
            omni_subop_velox_md5_plugin PRIVATE "LINKER:--exclude-libs,ALL")
    endif()

    set_target_properties(
        omni_subop_velox_md5_plugin
        PROPERTIES PREFIX "lib"
                   OUTPUT_NAME "omni_subop_velox_md5_plugin"
                   POSITION_INDEPENDENT_CODE ON
                   INSTALL_RPATH "$ORIGIN")

    include(GNUInstallDirs)
    install(
        TARGETS omni_subop_velox_md5_plugin
        DESTINATION ${CMAKE_INSTALL_LIBDIR})
endif()

if(OMNI_SUBOP_BUILD_SORT_VELOX_PLUGIN)
    # The sort plugin is a separate DSO for the same reason as the MD5 plugin:
    # every plugin owns its own Gluten UDF entry points. It links only
    # libomni_subop (the sort kernels) and the dl functions used to promote the
    # host velox library to the global symbol scope before the first call.
    add_library(omni_subop_velox_sort_plugin SHARED SortVeloxPlugin.cpp)
    target_compile_features(omni_subop_velox_sort_plugin PRIVATE cxx_std_17)
    target_link_libraries(
        omni_subop_velox_sort_plugin
        PRIVATE ${OMNI_SUBOP_VELOX_PLUGIN_CORE} ${CMAKE_DL_LIBS})

    if(OMNI_SUBOP_VELOX_PLUGIN_INLINE_CORE)
        target_compile_definitions(
            omni_subop_velox_sort_plugin PRIVATE OMNI_SUBOP_INLINE_CORE=1)
    endif()

    if(NOT TARGET velox_exec)
        if(NOT VELOX_ROOT)
            message(
                FATAL_ERROR
                    "Standalone sort plugin build requires -DVELOX_ROOT=<velox repo root>")
        endif()
        target_include_directories(
            omni_subop_velox_sort_plugin PRIVATE ${VELOX_ROOT})
        if(VELOX_BUILD_ROOT)
            target_include_directories(
                omni_subop_velox_sort_plugin PRIVATE ${VELOX_BUILD_ROOT})
        endif()
        if(VELOX_DEPENDENCY_PREFIX)
            target_include_directories(
                omni_subop_velox_sort_plugin
                PRIVATE ${VELOX_DEPENDENCY_PREFIX}/include)
        endif()
    endif()

    target_compile_options(omni_subop_velox_sort_plugin PRIVATE -O3)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(
            omni_subop_velox_sort_plugin PRIVATE -Wall -Wextra)
    endif()

    set_target_properties(
        omni_subop_velox_sort_plugin
        PROPERTIES PREFIX "lib"
                   OUTPUT_NAME "omni_subop_velox_sort_plugin"
                   POSITION_INDEPENDENT_CODE ON
                   # libomni_subop.so is installed next to this plugin; resolve
                   # it via $ORIGIN so no LD_LIBRARY_PATH is required at runtime.
                   INSTALL_RPATH "$ORIGIN")

    if(NOT TARGET velox_exec)
        include(GNUInstallDirs)
        # Next to libomni_subop, which the $ORIGIN rpath resolves.
        install(
            TARGETS omni_subop_velox_sort_plugin
            DESTINATION ${CMAKE_INSTALL_LIBDIR})
    endif()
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
