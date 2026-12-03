add_executable(
    Md5MicroBenchmark
    Md5MicroBenchmark.cpp
    ${CMAKE_CURRENT_SOURCE_DIR}/../src/kernel/Md5Context.cpp)

target_compile_features(Md5MicroBenchmark PRIVATE cxx_std_17)
target_compile_definitions(Md5MicroBenchmark PRIVATE OMNI_SUBOP_BUILD=1)
target_link_libraries(
    Md5MicroBenchmark PRIVATE omni_subop::omni_subop)

if(TARGET omni_subop_isal_crypto)
    target_link_libraries(
        Md5MicroBenchmark PRIVATE omni_subop_isal_crypto)
endif()

if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(Md5MicroBenchmark PRIVATE -O3 -Wall -Wextra)
endif()
