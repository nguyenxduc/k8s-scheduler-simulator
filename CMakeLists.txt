cmake_minimum_required(VERSION 3.24)
project(ksim VERSION 0.1.0 LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

option(KSIM_BUILD_TESTS "Build unit tests" ON)
option(KSIM_BUILD_BENCH "Build benchmarks" OFF)

include(FetchContent)
FetchContent_Declare(nlohmann_json
  URL https://github.com/nlohmann/json/releases/download/v3.11.3/json.tar.xz
  DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
FetchContent_MakeAvailable(nlohmann_json)

# Warnings as errors on our own targets only, never on fetched dependencies.
function(ksim_set_warnings target)
  if(MSVC)
    target_compile_options(${target} PRIVATE /W4 /WX /permissive-)
  else()
    target_compile_options(${target} PRIVATE -Wall -Wextra -Wpedantic -Werror)
  endif()
endfunction()

add_library(ksim_core STATIC
  src/types.cpp
  src/cluster_state.cpp
  src/event_queue.cpp
  src/scheduling_queue.cpp
  src/plugins.cpp
  src/node_search.cpp
  src/config.cpp
  src/trace.cpp
  src/generator.cpp
  src/histogram.cpp
  src/metrics.cpp
  src/scheduler.cpp
  src/simulator.cpp
  src/preemption.cpp
  src/packing.cpp
  src/thread_pool.cpp
  src/autoscaler.cpp
  src/kube_mapping.cpp
  src/playground.cpp
)
target_include_directories(ksim_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(ksim_core PUBLIC nlohmann_json::nlohmann_json)
ksim_set_warnings(ksim_core)

add_subdirectory(apps)

if(KSIM_BUILD_TESTS)
  FetchContent_Declare(googletest
    URL https://github.com/google/googletest/archive/refs/tags/v1.15.2.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(gtest_force_shared_crt ON CACHE BOOL "" FORCE)
  set(INSTALL_GTEST OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(googletest)
  enable_testing()
  add_subdirectory(tests)
endif()

if(KSIM_BUILD_BENCH)
  FetchContent_Declare(benchmark
    URL https://github.com/google/benchmark/archive/refs/tags/v1.9.1.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  set(BENCHMARK_ENABLE_TESTING OFF CACHE BOOL "" FORCE)
  set(BENCHMARK_ENABLE_INSTALL OFF CACHE BOOL "" FORCE)
  FetchContent_MakeAvailable(benchmark)
  add_subdirectory(bench)
endif()
