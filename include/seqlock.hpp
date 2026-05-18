#pragma once

#include <atomic>
#include <cstdint>

// Seqlock.
// - seq is even when idle, odd while write is in progress.
// - Reader checks sequ before and after copying data, if either is odd or the
//   two differ, a write raced the read and the reader retries.

// T must be trivially copyable (the data copy is not atomic; correctness
// comes from the retry protocol, not from T's copy being indivisible).
template <typename T> class Seqlock {
public:
  void store(const T &val) noexcept {
    seq_.fetch_add(1, std::memory_order_release); // Odd, write in progress.
    data_ = val;
    seq_.fetch_add(1, std::memory_order_release); // Even, write done.
  }

  // Returns false if a concurrent write was detected; caller should retry.
  [[nodiscard]] bool try_load(T &out) const noexcept {
    const uint64_t s1 = seq_.load(std::memory_order_acquire);
    if (s1 & 1)
      return false;
    out = data_;
    // Fence ensures the data_ load above completes before the second seq read.
    std::atomic_thread_fence(std::memory_order_acquire);
    return seq_.load(std::memory_order_relaxed) == s1;
  }

  // Spin until a consistent snapshot is obtained.
  [[nodiscard]] T load() const noexcept {
    T out{};
    while (!try_load(out))
      ;
    return out;
  }

private:
  alignas(64) std::atomic<uint64_t> seq_{0};
  alignas(64) T data_{};
};
