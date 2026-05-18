#pragma once

#include <memory>
#include <types.hpp>

// Assume max ~1M orders inflight.
template <std::size_t Capacity = 1 << 20> class Arena {
public:
  Arena() : slab_(std::make_unique<LimitOrder[]>(Capacity)) {
    // Thread slab into a free list.
    for (std::size_t i = 0; i + 1 < Capacity; ++i)
      slab_[i].next = &slab_[i + 1];
    slab_[Capacity - 1].next = nullptr;
    free_head_ = &slab_[0];
  }

  // O(1) allocation via popping from free list.
  [[nodiscard]] LimitOrder *alloc() noexcept {
    if (!free_head_) [[unlikely]]
      return nullptr;
    LimitOrder *p = free_head_;
    free_head_ = p->next;
    p->next = p->prev = nullptr;
    ++live_;
    return p;
  }

  // O(1) free via pushing onto free list.
  void free(LimitOrder *p) noexcept {
    p->next = free_head_;
    p->prev = nullptr;
    free_head_ = p;
    --live_;
  }

  [[nodiscard]] std::size_t live() const noexcept { return live_; }
  [[nodiscard]] std::size_t avail() const noexcept { return Capacity - live_; }

private:
  std::unique_ptr<LimitOrder[]> slab_;
  LimitOrder *free_head_ = nullptr;
  std::size_t live_ = 0;
};
