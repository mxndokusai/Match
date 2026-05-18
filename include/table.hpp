#pragma once

#include <concepts.hpp>
#include <types.hpp>

template <std::size_t MaxSymbols = 64, std::size_t TableSize = 128>
class Table {
  static_assert((TableSize & (TableSize - 1)) == 0,
                "TableSize must be power of 2");
  static_assert(TableSize >= MaxSymbols * 2, "Load factor must be <= 0.5");

  static constexpr std::size_t EMPTY = SIZE_MAX;
  static constexpr std::size_t MASK = TableSize - 1;
  struct Entry {
    uint64_t key = 0;
    std::size_t idx = EMPTY;
  };

public:
  Table() noexcept { entries_.fill({}); }

  [[nodiscard]] std::optional<SymbolId> insert(Symbol sym) noexcept {
    if (count_ >= MaxSymbols)
      return std::nullopt;
    const SymbolId id = static_cast<SymbolId>(count_);
    symbols_[count_++] = sym;
    // Open-addressed insert.
    std::size_t slot = fib_slot(sym.as_u64());
    while (entries_[slot].idx != EMPTY)
      slot = (slot + 1) & MASK;
    entries_[slot] = {sym.as_u64(), id};
    return id;
  }

  [[nodiscard]] std::optional<SymbolId> find(Symbol sym) const noexcept {
    std::size_t slot = fib_slot(sym.as_u64());
    for (;;) {
      const Entry &e = entries_[slot];
      if (e.idx == EMPTY)
        return std::nullopt;
      if (e.key == sym.as_u64())
        return static_cast<SymbolId>(e.idx);
      slot = (slot + 1) & MASK;
    }
  }

  [[nodiscard]] Symbol operator[](SymbolId id) const noexcept {
    return symbols_[id];
  }

  [[nodiscard]] std::size_t size() const noexcept { return count_; }

private:
  [[nodiscard]] std::size_t fib_slot(uint64_t key) const noexcept {
    return static_cast<std::size_t>((key * FIBO) >>
                                    (64 - __builtin_ctz(TableSize)));
  }
  std::array<Entry, TableSize> entries_{};
  std::array<Symbol, MaxSymbols> symbols_{};
  std::size_t count_ = 0;
};
