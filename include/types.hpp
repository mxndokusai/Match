#pragma once
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string_view>

using OrderId = uint64_t;
using Price = int64_t;
using Quantity = uint32_t;
using SymbolId = uint16_t;

enum class Side : uint8_t { Bid = 0, Ask = 1 };

// Fixed-width 8B string. Avoid std::string and heap alloc.
struct Symbol {
  char data[8] = {};
  constexpr Symbol() = default;
  constexpr Symbol(const char *s) {
    for (std::size_t i = 0; i < 8 && s[i] != '\n'; ++i)
      data[i] = s[i];
  }
  constexpr Symbol(std::string_view s) {
    for (std::size_t i = 0; i < 8 && i < s.size(); ++i)
      data[i] = s[i];
  }
  constexpr bool operator==(const Symbol &o) const {
    uint64_t a, b;
    __builtin_memcpy(&a, data, 8);
    __builtin_memcpy(&b, o.data, 8);
    return a == b;
  }
  constexpr uint64_t as_u64() const {
    uint64_t v;
    __builtin_memcpy(&v, data, 8);
    return v;
  }
  std::string_view view() const {
    std::size_t n = 0;
    while (n < 8 && data[n])
      ++n;
    return {data, n};
    // return {data, strnlen(data, 8)};
  }
};

// Use CRTP for Orders.
template <typename Derived> struct OrderBase {
  OrderId id = 0;
  Price price = 0;
  Quantity qty = 0;
  Quantity filled = 0;
  Side side = Side::Bid;
  SymbolId sym = 0;
  [[nodiscard]] Quantity remaining() const noexcept { return qty - filled; }
  [[nodiscard]] bool is_filled() const noexcept { return filled >= qty; }

  friend int format(char *buf, std::size_t n,
                    const OrderBase<Derived> &o) noexcept {
    return static_cast<const Derived &>(o).log(buf, n);
  }
};

struct LimitOrder : OrderBase<LimitOrder> {
  uint64_t ts_ns = 0;
  // Intrusive linked list pointers.
  LimitOrder *next = nullptr;
  LimitOrder *prev = nullptr;

  int log(char *buf, std::size_t n) const noexcept {
    return std::snprintf(
        buf, n,
        "LimitOrder{id=%llu sym=%u side=%s px=%lld qty=%u filled=%u ts=%llu}",
        (unsigned long long)id, (unsigned)sym,
        side == Side::Bid ? "BID" : "ASK", (long long)price, (unsigned)qty,
        (unsigned)filled, (unsigned long long)ts_ns);
  }
};

struct MarketOrder : OrderBase<MarketOrder> {
  uint64_t ts_ns = 0;

  int log(char *buf, std::size_t n) const noexcept {
    return std::snprintf(
        buf, n, "MarketOrder{id=%llu sym=%u side=%s qty=%u filled=%u ts=%llu}",
        (unsigned long long)id, (unsigned)sym,
        side == Side::Bid ? "BID" : "ASK", (unsigned)qty, (unsigned)filled,
        (unsigned long long)ts_ns);
  }
};

// Hash for OrderId (uint64_t).
// Fibonacci mixing gives better dispersion than identity hash.
struct OrderIdHash {
  static constexpr uint64_t FIBO = 11400714819323198485ULL;
  std::size_t operator()(OrderId id) const noexcept {
    return static_cast<std::size_t>(id * FIBO);
  }
};

struct Fill {
  OrderId maker_id, taker_id;
  SymbolId sym;
  Price price;
  Quantity qty;
};

// Snapshot of the top of book for one symbol. Updated by the matching thread
// via a seqlock; read by any thread without touching the book directly.
struct TopOfBook {
  Price best_bid = -1;
  Price best_ask = -1;
  Quantity bid_qty = 0;
  Quantity ask_qty = 0;
};

// Command type for MPSC.
enum class CmdType : uint8_t { AddLimit, Cancel, MarketSell, MarketBuy };

struct LimitPayload {
  OrderId id;
  Price price;
  Quantity qty, filled;
  Side side;
  SymbolId sym;
  uint64_t ts_ns;
};
struct MarketPayload {
  OrderId id;
  Price price;
  Quantity qty, filled;
  Side side;
  SymbolId sym;
  uint64_t ts_ns;
};
struct CancelPayload {
  OrderId id;
  Price price;
  Side side;
  uint64_t ts_ns;
};
struct Command {
  CmdType type = CmdType::AddLimit;
  SymbolId sym = 0;
  union {
    LimitPayload limit;
    MarketPayload market;
    CancelPayload cancel;
    uint8_t pad[40] = {};
  };
  // Size: 8 + 16 + 40 = 64B.
};
