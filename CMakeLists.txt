cmake_minimum_required(VERSION 3.24)
if(POLICY CMP0167)
  cmake_policy(SET CMP0167 NEW)
endif()
project(depthbook VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 23)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

option(DEPTHBOOK_WERROR "Treat warnings as errors in project targets (dev)" OFF)
option(DEPTHBOOK_ENABLE_ASAN "Enable AddressSanitizer" OFF)
option(DEPTHBOOK_ENABLE_UBSAN "Enable UndefinedBehaviorSanitizer" OFF)
option(DEPTHBOOK_NATIVE "Compile project targets with -march=native" OFF)
option(DEPTHBOOK_BUILD_LIVE "Build the live Binance client (needs Boost and OpenSSL)" ON)
option(DEPTHBOOK_BUILD_BENCHMARKS "Build benchmarks" ON)

include(FetchContent)

# ---------------------------------------------------------------- dependencies
FetchContent_Declare(simdjson
  GIT_REPOSITORY https://github.com/simdjson/simdjson.git
  GIT_TAG v3.12.3
  GIT_SHALLOW TRUE
  SYSTEM)
set(SIMDJSON_DEVELOPER_MODE OFF CACHE BOOL "" FORCE)
FetchContent_MakeAvailable(simdjson)

if(DEPTHBOOK_BUILD_LIVE)
  find_package(Boost 1.83 CONFIG REQUIRED)
  find_package(OpenSSL REQUIRED)
endif()

# ---------------------------------------------------------------- warnings
function(depthbook_target_defaults target)
  if(CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(${target} PRIVATE
      -Wall -Wextra -Wpedantic -Wconversion -Wsign-conversion -Wshadow
      -Wnon-virtual-dtor -Wold-style-cast -Wcast-align -Wnull-dereference
      -fopenmp-simd) # honours "#pragma omp simd"; no OpenMP runtime
    if(DEPTHBOOK_WERROR)
      target_compile_options(${target} PRIVATE -Werror)
    endif()
  endif()
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    # Catch2 / Google Benchmark use __COUNTER__, which recent Clang flags as a
    # C2y extension under -Wpedantic.
    target_compile_options(${target} PRIVATE -Wno-c2y-extensions -Wno-unknown-warning-option)
  endif()
  if(DEPTHBOOK_ENABLE_ASAN)
    target_compile_options(${target} PRIVATE -fsanitize=address -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=address)
  endif()
  if(DEPTHBOOK_ENABLE_UBSAN)
    target_compile_options(${target} PRIVATE -fsanitize=undefined -fno-sanitize-recover=all
      -fno-omit-frame-pointer)
    target_link_options(${target} PRIVATE -fsanitize=undefined)
  endif()
endfunction()

# ---------------------------------------------------------------- core library
# Everything that touches market data (numeric parsing, message parsing, book
# structures, sync state machine) lives here and is testable offline.
add_library(depthbook_core src/depth_parser.cpp)
target_include_directories(depthbook_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/src)
target_link_libraries(depthbook_core PUBLIC simdjson::simdjson)
depthbook_target_defaults(depthbook_core)

# ---------------------------------------------------------------- live client
if(DEPTHBOOK_BUILD_LIVE)
  add_executable(depthbook_live src/live.cpp)
  target_link_libraries(depthbook_live PRIVATE depthbook_core Boost::headers OpenSSL::SSL OpenSSL::Crypto)
  target_compile_definitions(depthbook_live PRIVATE BOOST_ASIO_NO_DEPRECATED)
  depthbook_target_defaults(depthbook_live)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "GNU")
    # GCC's -Wnull-dereference fires inside inlined Boost.Asio internals.
    target_compile_options(depthbook_live PRIVATE -Wno-null-dereference)
  endif()
endif()

# ---------------------------------------------------------------- tests
include(CTest)
if(BUILD_TESTING)
  FetchContent_Declare(Catch2
    GIT_REPOSITORY https://github.com/catchorg/Catch2.git
    GIT_TAG v3.8.1
    GIT_SHALLOW TRUE
    SYSTEM)
  FetchContent_MakeAvailable(Catch2)
  add_executable(depthbook_tests
    tests/alloc_counter.cpp
    tests/test_fixed_point.cpp
    tests/test_parser.cpp
    tests/test_book.cpp
    tests/test_sync.cpp
    tests/test_alloc.cpp
    tests/test_capture.cpp)
  target_include_directories(depthbook_tests PRIVATE benchmarks)
  target_link_libraries(depthbook_tests PRIVATE depthbook_core Catch2::Catch2WithMain)
  target_compile_definitions(depthbook_tests PRIVATE
    DEPTHBOOK_TEST_DATA_DIR="${CMAKE_CURRENT_SOURCE_DIR}/tests/data"
    DEPTHBOOK_CAPTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/captures")
  depthbook_target_defaults(depthbook_tests)
  include(${catch2_SOURCE_DIR}/extras/Catch.cmake)
  catch_discover_tests(depthbook_tests)
endif()

# ---------------------------------------------------------------- benchmarks
if(DEPTHBOOK_BUILD_BENCHMARKS)
  FetchContent_Declare(googlebenchmark
    GIT_REPOSITORY https://github.com/google/benchmark.git
    GIT_TAG v1.9.4
    GIT_SHALLOW TRUE
    SYSTEM)
  set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_WERROR OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googlebenchmark)
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang")
    target_compile_options(benchmark PRIVATE -Wno-c2y-extensions)
    target_compile_options(benchmark_main PRIVATE -Wno-c2y-extensions)
  endif()

  add_executable(depthbook_bench benchmarks/bench_components.cpp)
  target_link_libraries(depthbook_bench PRIVATE depthbook_core benchmark::benchmark_main)
  target_compile_definitions(depthbook_bench PRIVATE
    DEPTHBOOK_CAPTURE_DIR="${CMAKE_CURRENT_SOURCE_DIR}/data/captures")
  depthbook_target_defaults(depthbook_bench)

  add_executable(depthbook_replay benchmarks/replay.cpp tests/alloc_counter.cpp)
  target_include_directories(depthbook_replay PRIVATE tests)
  target_link_libraries(depthbook_replay PRIVATE depthbook_core)
  target_compile_definitions(depthbook_replay PRIVATE
    DEPTHBOOK_CAPTURE_DIR_DEFAULT="${CMAKE_CURRENT_SOURCE_DIR}/data/captures/btcusdt")
  depthbook_target_defaults(depthbook_replay)

  if(DEPTHBOOK_NATIVE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
    target_compile_options(depthbook_bench PRIVATE -march=native)
    target_compile_options(depthbook_replay PRIVATE -march=native)
  endif()
endif()

if(DEPTHBOOK_NATIVE AND CMAKE_CXX_COMPILER_ID MATCHES "GNU|Clang")
  target_compile_options(depthbook_core PRIVATE -march=native)
  if(DEPTHBOOK_BUILD_LIVE)
    target_compile_options(depthbook_live PRIVATE -march=native)
  endif()
endif()
