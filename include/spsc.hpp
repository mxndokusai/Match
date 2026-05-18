#pragma once
#include <array>
#include <atomic>
#include <bit>
#include <cassert>

template <typename T, std::size_t Size> class Spsc {
  static_assert(Size >= 2, "Size must be at least 2");
  // Note that here we assume Size is relatively small, <= 2^12 or so.
  // This prevents the stack from getting blown up especially if T is large.
  // Not using a static_assert here, just a reminder.

public:
  Spsc() = default;

  // Producer.
  template <typename... Args> void emplace(Args &&...args) {
    static_assert(std::is_constructible<T, Args &&...>::value,
                  "T must be constructible with Args&&...");
    size_t write = writeIdx.load(std::memory_order_relaxed);
    size_t nextWrite = (write + 1) & MASK;
    // Wait until queue is not full.
    while (nextWrite == readIdxCache)
      readIdxCache = readIdx.load(std::memory_order_acquire);
    // Construct element in-place.
    new (&slots[write + PAD]) T(std::forward<Args>(args)...);
    // Publish the new write index.
    writeIdx.store(nextWrite, std::memory_order_release);
  }

  template <typename... Args> bool try_emplace(Args &&...args) {
    static_assert(std::is_constructible<T, Args &&...>::value,
                  "T must be constructible with Args&&...");
    size_t write = writeIdx.load(std::memory_order_relaxed);
    size_t nextWrite = (write + 1) & MASK;
    // Check if queue is full.
    if (nextWrite == readIdxCache) {
      readIdxCache = readIdx.load(std::memory_order_acquire);
      if (nextWrite == readIdxCache)
        return false;
    }
    new (&slots[write + PAD]) T(std::forward<Args>(args)...);
    writeIdx.store(nextWrite, std::memory_order_release);
    return true;
  }

  void push(const T &v) { emplace(v); }
  void push(T &&v) { emplace(std::move(v)); }
  bool try_push(const T &v) { return try_emplace(v); }
  bool try_push(T &&v) { return try_emplace(std::move(v)); }

  // Consumer.
  T *front() {
    size_t read = readIdx.load(std::memory_order_relaxed);
    // Check if queue is empty.
    if (read == writeIdxCache) {
      writeIdxCache = writeIdx.load(std::memory_order_acquire);
      // Queue is empty.
      if (writeIdxCache == read)
        return nullptr;
    }
    return &slots[read + PAD];
  }

  void pop() {
    static_assert(std::is_nothrow_destructible<T>::value,
                  "T must be nothrow destructible");
    size_t read = readIdx.load(std::memory_order_relaxed);
    assert(writeIdx.load(std::memory_order_acquire) != read &&
           "pop() called on empty queue");
    // Destroy element.
    // slots[read + PAD].~T();
    std::destroy_at(&slots[read + PAD]);
    // Publish new read index.
    readIdx.store((read + 1) & MASK, std::memory_order_release);
  }

  bool empty() const {
    return readIdx.load(std::memory_order_relaxed) ==
           writeIdx.load(std::memory_order_acquire);
  }

private:
  static constexpr size_t CACHE_LINE = 64;
  static constexpr size_t PAD = (CACHE_LINE - 1) / sizeof(T) + 1;
  // Round up (Size + 1) to account for the sentinel slot.
  static constexpr size_t CAPACITY = std::bit_ceil(Size + 1);
  static constexpr size_t MASK = CAPACITY - 1;
  std::array<T, CAPACITY + 2 * PAD> slots;
  alignas(CACHE_LINE) std::atomic<size_t> writeIdx{0};
  alignas(CACHE_LINE) size_t readIdxCache{0};
  alignas(CACHE_LINE) std::atomic<size_t> readIdx{0};
  alignas(CACHE_LINE) size_t writeIdxCache{0};
};
