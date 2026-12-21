# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
#
# OmniSubOperator: shared micro-operator library for native engines
# (velox / OmniOperator).
#
# Layout
# ------
#   src/kernel/common/  shared declarations used by every micro-operator
#                       (export macros, error codes)
#   src/kernel/         engine-agnostic micro-operator implementations (one C
#                       ABI header + one translation unit per micro-operator)
#   src/adapters/       per-engine adapters (header-only; included by the
#                       engines)
#   src/plugins/        per-engine runtime plugins (e.g. the velox plugin .so)
#   tests/              standalone unit tests (no engine dependency; the harness
#                       style, self-contained or gtest, is detected per file)
#   cmake/              CMake helper modules (GoogleTest provisioning)
#
# Adding a new micro-operator only requires dropping src/kernel/<op>.{h,cpp}
# and tests/<op>Test.cpp; the build picks them up automatically.

cmake_minimum_required(VERSION 3.14)

project(
    omni_suboperator
    VERSION 0.1.0
    DESCRIPTION "Engine-agnostic micro-operators shared by native engines"
    LANGUAGES CXX)

# Helper modules shipped with the project (GoogleTest provisioning).
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)

option(OMNI_SUBOP_BUILD_SHARED "Build libomni_subop as a shared library" ON)
option(OMNI_SUBOP_BUILD_TESTS "Build standalone micro-operator tests" ON)
option(OMNI_SUBOP_BUILD_VELOX_PLUGIN "Build the velox plugin .so" OFF)

if(OMNI_SUBOP_BUILD_SHARED)
    set(OMNI_SUBOP_LIBRARY_TYPE SHARED)
else()
    set(OMNI_SUBOP_LIBRARY_TYPE STATIC)
endif()

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

file(GLOB OMNI_SUBOP_KERNEL_SOURCES CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/*/*.cpp
        # Per-micro-operator subdirectories under src/kernel/common/<op>/
        # keep shared headers at common/ top level; the kernel sources of
        # each micro-operator live in its own directory (e.g.
        # common/keyhasher/*.cpp). CONFIGURE_DEPENDS picks up new
        # micro-operators dropped there with zero CMake edits.
        ${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/*/*/*.cpp)

add_library(omni_subop ${OMNI_SUBOP_LIBRARY_TYPE} ${OMNI_SUBOP_KERNEL_SOURCES})
add_library(omni_subop::omni_subop ALIAS omni_subop)

target_compile_features(omni_subop PUBLIC cxx_std_17)

# The repository layout is preserved on install
# (<prefix>/include/kernel/..., <prefix>/include/adapters/...), so engines
# include "kernel/extract_strings_batch.h" / "adapters/<engine>/...".
target_include_directories(
    omni_subop
    PUBLIC $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/src>
           $<INSTALL_INTERFACE:${CMAKE_INSTALL_INCLUDEDIR}>)

if(OMNI_SUBOP_BUILD_SHARED)
    target_compile_definitions(omni_subop PRIVATE OMNI_SUBOP_BUILD=1)
else()
    # Static build: consumers must see plain declarations.
    target_compile_definitions(omni_subop PUBLIC OMNI_SUBOP_STATIC=1)
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)")
    target_compile_options(omni_subop PRIVATE -O3)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(omni_subop PRIVATE -Wall -Wextra)
endif()

set_target_properties(
    omni_subop
    PROPERTIES CXX_VISIBILITY_PRESET hidden
               VISIBILITY_INLINES_HIDDEN YES
               OUTPUT_NAME "omni_subop"
               POSITION_INDEPENDENT_CODE ON)

# The C ABI has no name mangling, so a header/library version mismatch would
# otherwise corrupt memory silently. Engines and this library are released
# together, so the guard is applied at build/link/load time instead of a
# runtime version handshake: SOVERSION makes the SONAME libomni_subop.so.<n>,
# so linking against (or dlopen'ing) a library built for another ABI major
# version fails loudly instead of running with a stale struct layout.
# Keep this in sync with the ABI version documented for the micro-operator
# (currently v5: BLOCKED kind, isNull/isNullRun, args.flags, result.blockedRows).
set_target_properties(omni_subop PROPERTIES SOVERSION 5)

install(TARGETS omni_subop DESTINATION ${CMAKE_INSTALL_PREFIX}/lib)
install(DIRECTORY src/kernel src/adapters
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h")

if(OMNI_SUBOP_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(OMNI_SUBOP_BUILD_VELOX_PLUGIN)
    add_subdirectory(src/plugins/velox)
endif()
option(OMNI_SUBOP_BUILD_BENCH "Build the standalone micro-operator benchmark" OFF)

if(OMNI_SUBOP_BUILD_BENCH)
    # bench/<op>Bench.cpp: drives the kernel with C++ callbacks over the same
    # rows the Auron adapter benchmark (src/adapters/auron) uses from Rust.
    add_executable(omni_subop_bench bench/ExtractStringsBench.cpp)
    target_link_libraries(omni_subop_bench PRIVATE omni_subop::omni_subop)

    # bench/AuronAdapterBench.cpp: the Auron adapter entry itself (compiled in from
    # the sources), on either of its two kernel paths.
    add_executable(omni_subop_auron_bench
        bench/AuronAdapterBench.cpp
        src/adapters/auron/omni_subop_auron.cpp)
    target_include_directories(omni_subop_auron_bench PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/src)
    target_link_libraries(omni_subop_auron_bench PRIVATE omni_subop::omni_subop)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(omni_subop_bench PRIVATE -Wall -Wextra)
    endif()
endif()
