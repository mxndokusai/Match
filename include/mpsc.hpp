#pragma once

#include <atomic>
#include <memory>
#include <optional>
#include <types.hpp>

// CPU pause / yield hint, kept out of the hot loop for readability.
static inline void cpu_relax() noexcept {
#if defined(__i386__) || defined(__x86_64__)
  __asm__ volatile("pause" ::: "memory");
#elif defined(__aarch64__)
  __asm__ volatile("yield" ::: "memory");
#else
#endif
}

// MPSC ring buffer.
// Multiple producers enqueue Commands, one matching thread dequeues them.
//
// Producers claim a slot via wait-free fetch_add on tail_, then publish by
// writing seq = pos + 1. Consumer spins on slot.seq == head_ + 1 to detect
// ready, then advances seq to head_ + Capacity to release the slot back to
// producers.
template <std::size_t Capacity = 1 << 14> class Mpsc {
  static_assert((Capacity & (Capacity - 1)) == 0, "Must be power of 2");
  static constexpr std::size_t MASK = Capacity - 1;

  struct alignas(64) Slot {
    Command cmd;
    std::atomic<int64_t> seq{0};
  };

public:
  Mpsc() : slots_(new Slot[Capacity]) {
    for (std::size_t i = 0; i < Capacity; ++i)
      slots_[i].seq.store(static_cast<int64_t>(i), std::memory_order_relaxed);
  }

  // Blocking push. Always returns true; the [[nodiscard]] bool return is
  // kept so it composes the same way as try_push at call sites that do not
  // care which one is used.
  bool push(const Command &cmd) noexcept {
    const int64_t pos = tail_.fetch_add(1, std::memory_order_relaxed);
    Slot &slot = slots_[pos & MASK];
    while (slot.seq.load(std::memory_order_acquire) != pos)
      cpu_relax();
    slot.cmd = cmd;
    slot.seq.store(pos + 1, std::memory_order_release);
    return true;
  }

  // Non-blocking push with a bounded retry budget. Returns false if the
  // claimed slot has not been released by the consumer within `max_spin`
  // iterations.
  [[nodiscard]] bool try_push(const Command &cmd, int max_spin = 64) noexcept {
    const int64_t pos = tail_.fetch_add(1, std::memory_order_relaxed);
    Slot &slot = slots_[pos & MASK];
    for (int i = 0; i < max_spin; ++i) {
      if (slot.seq.load(std::memory_order_acquire) == pos) {
        slot.cmd = cmd;
        slot.seq.store(pos + 1, std::memory_order_release);
        return true;
      }
      cpu_relax();
    }
    return false;
  }

  [[nodiscard]] std::optional<Command> pop() noexcept {
    Slot &slot = slots_[head_ & MASK];
    int64_t seq = slot.seq.load(std::memory_order_acquire);
    if (seq != head_ + 1)
      return std::nullopt;
    Command cmd = slot.cmd;
    slot.seq.store(head_ + static_cast<int64_t>(Capacity),
                   std::memory_order_release);
    ++head_;
    return cmd;
  }

  template <typename Fn>
  std::size_t drain(Fn &&fn, std::size_t max = Capacity) noexcept {
    std::size_t n = 0;
    while (n < max) {
      auto opt = pop();
      if (!opt)
        break;
      fn(*opt);
      ++n;
    }
    return n;
  }

  [[nodiscard]] bool empty() const noexcept {
    const Slot &slot = slots_[head_ & MASK];
    return slot.seq.load(std::memory_order_acquire) != head_ + 1;
  }

private:
  std::unique_ptr<Slot[]> slots_;
  alignas(64) std::atomic<int64_t> tail_{0};
  alignas(64) int64_t head_{0};
};
