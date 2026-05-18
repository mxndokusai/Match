#pragma once

#include <cstddef>
#include <cstdint>

// Logging configs.
static constexpr bool ENABLE_LOGGING = true;
static constexpr size_t LOG_RING_CAPACITY = 1 << 10;

// Fibonacci hashing.
static constexpr uint64_t FIBO = 11400714819323198485ULL;

// Constants for symbol flatmap.
static constexpr size_t INITIAL_CAPACITY = 16;
static constexpr double MAX_LOAD_FACTOR = 0.75;
static constexpr double MAX_TOMBSTONE_RATIO = 0.25;
static constexpr size_t EMPTY_HASH = 0;
static constexpr size_t TOMBSTONE_HASH = 1;
