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
#   src/plugins/        per-engine runtime plugins (e.g. the velox plugins)
#   tests/              standalone unit tests (no engine dependency; the harness
#                       style, self-contained or gtest, is detected per file)
#   benchmarks/         equivalent-output microbenchmarks
#   cmake/              CMake helper modules (GoogleTest provisioning)
#
# Adding a new micro-operator only requires dropping src/kernel/<op>.{h,cpp}
# and tests/<op>Test.cpp; the build picks them up automatically.

cmake_minimum_required(VERSION 3.14)

project(
    omni_suboperator
    VERSION 0.1.0
    DESCRIPTION "Engine-agnostic micro-operators shared by native engines"
    LANGUAGES C CXX)

include(GNUInstallDirs)
include(CMakePackageConfigHelpers)

# Helper modules shipped with the project (GoogleTest provisioning).
list(APPEND CMAKE_MODULE_PATH ${CMAKE_CURRENT_SOURCE_DIR}/cmake)

option(OMNI_SUBOP_BUILD_SHARED "Build libomni_subop as a shared library" ON)
option(OMNI_SUBOP_BUILD_TESTS "Build standalone micro-operator tests" ON)
option(OMNI_SUBOP_BUILD_BENCHMARKS "Build equivalent-output microbenchmarks" OFF)
option(OMNI_SUBOP_BUILD_VELOX_PLUGIN "Build the ESB velox plugin .so" OFF)
option(OMNI_SUBOP_BUILD_MD5_VELOX_PLUGIN "Build the MD5 velox plugin .so" OFF)
option(OMNI_SUBOP_BUILD_SORT_VELOX_PLUGIN "Build the sort velox plugin .so" OFF)
option(
    OMNI_SUBOP_ENABLE_ISAL_CRYPTO_MD5
    "Require ISA-L Crypto multi-buffer MD5; configure fails when it is missing"
    OFF)

if(OMNI_SUBOP_BUILD_SHARED)
    set(OMNI_SUBOP_LIBRARY_TYPE SHARED)
else()
    set(OMNI_SUBOP_LIBRARY_TYPE STATIC)
endif()

file(GLOB OMNI_SUBOP_KERNEL_SOURCES CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/*.cpp
        ${CMAKE_CURRENT_SOURCE_DIR}/src/kernel/*/*.cpp
        # Per-micro-operator subdirectories under src/kernel/common/<op>/
        # keep shared headers at common/ top level; the kernel sources of
        # each micro-operator live in its own directory (e.g.
        # common/keyhasher/*.cpp, common/rlev2/*.cpp). CONFIGURE_DEPENDS
        # picks up new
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
    # C-only users of the static C ABI still need the C++ implementation's
    # runtime libraries; shared builds resolve these inside libomni_subop.
    target_link_libraries(omni_subop INTERFACE
        "$<LINK_ONLY:${CMAKE_CXX_IMPLICIT_LINK_LIBRARIES}>")
endif()

set(OMNI_SUBOP_ISAL_CRYPTO_ENABLED OFF)
if(OMNI_SUBOP_ENABLE_ISAL_CRYPTO_MD5)
    # Second line of defence behind the FATAL_ERROR below: if the ISA-L
    # interface target is somehow not applied to omni_subop, Md5Core.h turns
    # that into a compile error instead of a silent scalar build.
    target_compile_definitions(
        omni_subop PRIVATE OMNI_SUBOP_WANT_ISAL_CRYPTO_MD5=1)

    find_path(
        OMNI_SUBOP_ISAL_CRYPTO_INCLUDE_DIR
        NAMES isa-l_crypto/md5_mb.h
        PATHS /usr/local/include /usr/include /opt/include)

    # The design requires private static linking. Restrict lookup to archives
    # so a co-installed libisal_crypto.so cannot silently introduce a runtime
    # dependency and fail in an otherwise valid deployment.
    set(_omni_subop_saved_suffixes ${CMAKE_FIND_LIBRARY_SUFFIXES})
    set(CMAKE_FIND_LIBRARY_SUFFIXES ".a")
    find_library(
        OMNI_SUBOP_ISAL_CRYPTO_LIBRARY
        NAMES isal_crypto libisal_crypto
        PATHS /usr/local/lib64 /usr/local/lib /usr/lib64 /usr/lib /opt/lib)
    set(CMAKE_FIND_LIBRARY_SUFFIXES ${_omni_subop_saved_suffixes})

    if(OMNI_SUBOP_ISAL_CRYPTO_INCLUDE_DIR AND OMNI_SUBOP_ISAL_CRYPTO_LIBRARY)
        set(OMNI_SUBOP_ISAL_CRYPTO_ENABLED ON)
        add_library(omni_subop_isal_crypto INTERFACE)
        target_include_directories(
            omni_subop_isal_crypto
            INTERFACE $<BUILD_INTERFACE:${OMNI_SUBOP_ISAL_CRYPTO_INCLUDE_DIR}>)
        target_link_libraries(
            omni_subop_isal_crypto
            INTERFACE $<BUILD_INTERFACE:${OMNI_SUBOP_ISAL_CRYPTO_LIBRARY}>)
        target_compile_definitions(
            omni_subop_isal_crypto INTERFACE $<BUILD_INTERFACE:OMNI_HAVE_ISAL_CRYPTO_MD5=1>)
        if(NOT OMNI_SUBOP_BUILD_SHARED)
            install(FILES ${OMNI_SUBOP_ISAL_CRYPTO_LIBRARY}
                DESTINATION ${CMAKE_INSTALL_LIBDIR}/omni_subop/private
                RENAME libisal_crypto.a)
            target_link_libraries(omni_subop_isal_crypto INTERFACE
                $<INSTALL_INTERFACE:$<INSTALL_PREFIX>/${CMAKE_INSTALL_LIBDIR}/omni_subop/private/libisal_crypto.a>)
            install(TARGETS omni_subop_isal_crypto EXPORT omni_suboperatorTargets)
        endif()
        target_link_libraries(omni_subop PRIVATE omni_subop_isal_crypto)
        if(OMNI_SUBOP_BUILD_SHARED AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
            target_link_options(omni_subop PRIVATE "LINKER:--exclude-libs,ALL")
        endif()
        message(
            STATUS
                "OmniSubOperator MD5: ISA-L enabled (${OMNI_SUBOP_ISAL_CRYPTO_LIBRARY})")
    else()
        # A missing ISA-L used to be a STATUS line followed by a silent scalar
        # build. That is how a baseline ended up measuring the wrong code path,
        # so an explicit ON now has to mean "must be present".
        message(
            FATAL_ERROR
                "OMNI_SUBOP_ENABLE_ISAL_CRYPTO_MD5=ON but the ISA-L Crypto MD5 "
                "static library was not found. Set "
                "OMNI_SUBOP_ISAL_CRYPTO_INCLUDE_DIR and "
                "OMNI_SUBOP_ISAL_CRYPTO_LIBRARY to the isa-l_crypto install, "
                "or configure with -DOMNI_SUBOP_ENABLE_ISAL_CRYPTO_MD5=OFF for "
                "a scalar-only build.")
    endif()
endif()

if(CMAKE_SYSTEM_PROCESSOR MATCHES "^(aarch64|arm64|ARM64)")
    target_compile_options(omni_subop PRIVATE -O3)
    # The rlev2 batch decode/skip kernel uses SVE intrinsics and SVE is
    # not part of the aarch64 baseline, so enable it for the library that
    # compiles kernel sources. Scalar fallbacks remain for non-SVE
    # builds (__ARM_FEATURE_SVE guards in rlev2_unpack.h / rlev2_core.h).
    # The flag is deliberately target-scoped: a global -march breaks
    # other consumers of velox/xsimd headers (the ESB plugin).
    target_compile_options(omni_subop PRIVATE -march=armv8.2-a+sve)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(omni_subop PRIVATE -O3 -Wall -Wextra)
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

# MD5 ships a CMake package so OmniOperator can consume the installed tree via
# find_package(omni_suboperator). ESB in-tree builds keep using the
# `omni_subop` target directly and do not depend on this install layout.
install(
    TARGETS omni_subop
    EXPORT omni_suboperatorTargets
    DESTINATION ${CMAKE_INSTALL_LIBDIR})
install(
    DIRECTORY src/kernel src/adapters
    DESTINATION ${CMAKE_INSTALL_INCLUDEDIR}
    FILES_MATCHING PATTERN "*.h")

install(
    EXPORT omni_suboperatorTargets
    FILE omni_suboperatorTargets.cmake
    NAMESPACE omni_subop::
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/omni_suboperator)
configure_package_config_file(
    cmake/omni_suboperatorConfig.cmake.in
    ${CMAKE_CURRENT_BINARY_DIR}/omni_suboperatorConfig.cmake
    INSTALL_DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/omni_suboperator)
write_basic_package_version_file(
    ${CMAKE_CURRENT_BINARY_DIR}/omni_suboperatorConfigVersion.cmake
    VERSION ${PROJECT_VERSION}
    COMPATIBILITY SameMajorVersion)
install(
    FILES
        ${CMAKE_CURRENT_BINARY_DIR}/omni_suboperatorConfig.cmake
        ${CMAKE_CURRENT_BINARY_DIR}/omni_suboperatorConfigVersion.cmake
    DESTINATION ${CMAKE_INSTALL_LIBDIR}/cmake/omni_suboperator)

if(OMNI_SUBOP_BUILD_TESTS)
    enable_testing()
    add_subdirectory(tests)
endif()

if(OMNI_SUBOP_BUILD_BENCHMARKS)
    add_subdirectory(benchmarks)
endif()

if(OMNI_SUBOP_BUILD_VELOX_PLUGIN OR OMNI_SUBOP_BUILD_MD5_VELOX_PLUGIN
   OR OMNI_SUBOP_BUILD_SORT_VELOX_PLUGIN)
    add_subdirectory(src/plugins/velox)
endif()
option(OMNI_SUBOP_BUILD_BENCH "Build the standalone micro-operator benchmark" OFF)

if(OMNI_SUBOP_BUILD_BENCH)
    # bench/ExtractStringsBench.cpp: kernel-only benchmark driving the C ABI
    # with C++ accessor/sink callbacks. No Arrow or Auron dependency.
    add_executable(omni_subop_bench bench/ExtractStringsBench.cpp)
    target_link_libraries(omni_subop_bench PRIVATE omni_subop::omni_subop)
    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(omni_subop_bench PRIVATE -Wall -Wextra)
    endif()
endif()
