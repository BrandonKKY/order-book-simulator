# Limit order book simulator — three targets, C++17, zero external deps.
cmake_minimum_required(VERSION 3.14)
project(order_book_simulator LANGUAGES CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

# Default to an optimized build; benchmarks are meaningless in Debug.
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
  set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

find_package(Threads REQUIRED)

# --- sanitizers (opt-in) -----------------------------------------------------
# AddressSanitizer: supported by MSVC (/fsanitize=address) and clang/gcc.
# ThreadSanitizer: clang/gcc ONLY — MSVC has no TSan; the option warns and is
# ignored there (documented in PROGRESS_REPORT.md, not silently swallowed).
option(LOB_ENABLE_ASAN "Build with AddressSanitizer" OFF)
option(LOB_ENABLE_TSAN "Build with ThreadSanitizer (clang/gcc only)" OFF)
if(LOB_ENABLE_ASAN)
  if(MSVC)
    add_compile_options(/fsanitize=address)
  else()
    add_compile_options(-fsanitize=address -fno-omit-frame-pointer)
    add_link_options(-fsanitize=address)
  endif()
endif()
if(LOB_ENABLE_TSAN)
  if(MSVC)
    message(WARNING "ThreadSanitizer is not supported by MSVC; LOB_ENABLE_TSAN ignored. Use clang/gcc (e.g. on Linux) for a TSan run.")
  else()
    add_compile_options(-fsanitize=thread -fno-omit-frame-pointer)
    add_link_options(-fsanitize=thread)
  endif()
endif()

add_library(orderbook STATIC
  src/OrderBook.cpp
  src/MatchingEngine.cpp
  src/MarketSimulator.cpp
  src/OrderFlowMetrics.cpp
)
target_include_directories(orderbook PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)

if(MSVC)
  target_compile_options(orderbook PRIVATE /W4)
else()
  target_compile_options(orderbook PRIVATE -Wall -Wextra)
endif()

# 1) the runnable demo
add_executable(order_book_sim examples/main.cpp)
target_link_libraries(order_book_sim PRIVATE orderbook)

# 2) the 12-test correctness gate (exits non-zero on any failure)
add_executable(correctness_test tests/correctness_test.cpp)
target_link_libraries(correctness_test PRIVATE orderbook)

# 3) throughput + memory benchmarks
add_executable(benchmark_main benchmarks/benchmark_main.cpp)
target_link_libraries(benchmark_main PRIVATE orderbook)
if(WIN32)
  target_link_libraries(benchmark_main PRIVATE psapi)  # GetProcessMemoryInfo
endif()

# 4) the concurrency correctness gate (exits non-zero on any failure)
add_executable(concurrent_stress_test tests/concurrent_stress_test.cpp)
target_link_libraries(concurrent_stress_test PRIVATE orderbook Threads::Threads)

# 5) per-operation latency percentiles (single-threaded vs locked vs contended)
add_executable(latency_benchmark benchmarks/latency_benchmark.cpp)
target_link_libraries(latency_benchmark PRIVATE orderbook Threads::Threads)

enable_testing()
add_test(NAME correctness COMMAND correctness_test)
add_test(NAME concurrent COMMAND concurrent_stress_test)
