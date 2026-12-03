# Copyright (c) Huawei Technologies Co., Ltd. 2026. All rights reserved.
#
# One executable per tests/<op>Test.cpp; new micro-operator tests are picked
# up automatically.
#
# Two harness styles are supported and detected from the source:
#
#   1. self-contained: the file ships its own main() (and, typically, a small
#      CHECK_* macro set). Linked against libomni_subop only, registered as a
#      single CTest case.
#   2. gtest: the file includes <gtest/gtest.h> and defines TEST() cases.
#      Linked against the gtest_main target resolved by OmniSubOpGTest.cmake,
#      and every TEST becomes its own CTest case.
#
# GoogleTest is only provisioned when at least one test needs it: see
# cmake/OmniSubOpGTest.cmake for the provider selection
# (OMNI_SUBOP_GTEST_PROVIDER = auto | system | fetch).

file(GLOB OMNI_SUBOP_TEST_SOURCES CONFIGURE_DEPENDS
        ${CMAKE_CURRENT_SOURCE_DIR}/*Test.cpp)

# First pass: which tests are gtest-based? This decides whether GoogleTest has
# to be provisioned at all, so a self-contained test set keeps zero external
# dependencies.
set(OMNI_SUBOP_GTEST_TESTS "")
foreach(test_source IN LISTS OMNI_SUBOP_TEST_SOURCES)
    file(READ ${test_source} _omni_subop_test_source)
    if(_omni_subop_test_source MATCHES "gtest/gtest\\.h")
        list(APPEND OMNI_SUBOP_GTEST_TESTS ${test_source})
    endif()
endforeach()

if(OMNI_SUBOP_GTEST_TESTS)
    include(OmniSubOpGTest)
    omni_subop_provide_gtest()
    include(GoogleTest) # CMake module providing gtest_discover_tests()
endif()

foreach(test_source IN LISTS OMNI_SUBOP_TEST_SOURCES)
    get_filename_component(test_name ${test_source} NAME_WE)
    add_executable(${test_name} ${test_source})
    if(test_name MATCHES "^Md5Batch")
        target_sources(
            ${test_name} PRIVATE
            ${CMAKE_CURRENT_SOURCE_DIR}/../src/kernel/Md5Context.cpp)
        target_compile_definitions(${test_name} PRIVATE OMNI_SUBOP_BUILD=1)
    endif()
    target_link_libraries(${test_name} PRIVATE omni_subop::omni_subop)
    if(TARGET omni_subop_isal_crypto)
        target_link_libraries(${test_name} PRIVATE omni_subop_isal_crypto)
    endif()

    if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
        target_compile_options(${test_name} PRIVATE -Wall -Wextra)
    endif()

    if(test_source IN_LIST OMNI_SUBOP_GTEST_TESTS)
        target_link_libraries(${test_name} PRIVATE ${OMNI_SUBOP_GTEST_MAIN_TARGET})
        gtest_discover_tests(${test_name})
    else()
        add_test(NAME ${test_name} COMMAND ${test_name})
    endif()
endforeach()

add_executable(AbiCTest AbiCTest.c)
target_link_libraries(AbiCTest PRIVATE omni_subop::omni_subop)
set_target_properties(AbiCTest PROPERTIES C_STANDARD 11 C_STANDARD_REQUIRED ON)
add_test(NAME AbiCTest COMMAND AbiCTest)
