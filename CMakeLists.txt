cmake_minimum_required(VERSION 3.28)
project(match CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

add_compile_options(
  -O3 -march=native -funroll-loops
  -fno-exceptions -fno-rtti
  -Wall -Wextra -Wpedantic
)

find_package(Threads REQUIRED)

add_library(orderbook INTERFACE)

target_include_directories(orderbook INTERFACE
    $<BUILD_INTERFACE:${CMAKE_CURRENT_SOURCE_DIR}/include>
    $<INSTALL_INTERFACE:include>
)

target_link_libraries(orderbook INTERFACE Threads::Threads)

# Enable iouring.
find_library(LIBURING_LIB uring REQUIRED)
find_path(LIBURING_INCLUDE liburing.h REQUIRED)
target_compile_definitions(orderbook INTERFACE USE_IO_URING)
target_link_libraries(orderbook INTERFACE ${LIBURING_LIB})

# Matching Engine + Gateway.
add_executable(main src/main.cpp)
target_link_libraries(main PRIVATE orderbook)

# Mock Exchange.
add_executable(exchange src/exchange.cpp)
target_link_libraries(exchange PRIVATE orderbook)

# Google Test.
find_package(GTest QUIET)
enable_testing()
add_subdirectory(tests)

# Google Benchmark.
find_package(benchmark QUIET)
find_library(BENCHMARK_LIB benchmark)
find_library(BENCHMARK_MAIN_LIB benchmark_main)
add_subdirectory(bench)
