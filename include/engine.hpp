#pragma once

#include <array>
#include <book.hpp>
#include <flatmap.hpp>
#include <functional>
#include <logger.hpp>
#include <memory>
#include <mpsc.hpp>
#include <optional>
#include <seqlock.hpp>
#include <table.hpp>
#include <types.hpp>
#include <vector>

// Engine templated on the type of the fill callback.
//
// When FillCb is a concrete callable (lambda, function pointer, struct
// with operator()) the entire dispatch hot path inlines and there is no
// virtual / std::function indirection on a fill.
//
// Engine<> alias erases callback via std::function.
// Use TypedEngine directly for better fill throughput.
template <typename FillCb, std::size_t MaxSymbols = 64,
          std::size_t MaxTicks = 1 << 14, Price TickSize = 1>
class TypedEngine {
  using BookT = Book<MaxTicks, TickSize>;
  using IdMap = FlatHashMap<OrderId, LimitOrder *, OrderIdHash>;

public:
  using FillCallback = FillCb;

  explicit TypedEngine(FillCb on_fill) : on_fill_(std::move(on_fill)) {}

  [[nodiscard]] std::optional<SymbolId> add_symbol(const char *sym) {
    return add_symbol(Symbol(sym));
  }

  [[nodiscard]] std::optional<SymbolId> add_symbol(Symbol sym) {
    auto id = syms_.insert(sym);
    if (!id)
      return std::nullopt;
    books_.push_back(std::make_unique<BookT>(*id, arena_));
    books_.back()->set_tob(&tob_locks_[*id]);
    return id;
  }

  [[nodiscard]] std::optional<SymbolId> find_symbol(Symbol sym) const noexcept {
    return syms_.find(sym);
  }

  // Producer-side: blocking submit. Always succeeds.
  bool submit(const Command &cmd) noexcept { return mpsc_.push(cmd); }

  // Producer-side: non-blocking submit, returns false on back-pressure.
  [[nodiscard]] bool try_submit(const Command &cmd) noexcept {
    return mpsc_.try_push(cmd);
  }

  // Consumer-side: drain up to batch commands and dispatch them.
  std::size_t run_once(std::size_t batch = 256) noexcept {
    return mpsc_.drain([this](const Command &cmd) { dispatch(cmd); }, batch);
  }

  [[nodiscard]] Price best_bid(SymbolId sym) const noexcept {
    return book(sym).best_bid();
  }
  [[nodiscard]] Price best_ask(SymbolId sym) const noexcept {
    return book(sym).best_ask();
  }
  [[nodiscard]] Quantity qty_at(SymbolId sym, Price px, Side s) const noexcept {
    return book(sym).qty_at(px, s);
  }
  [[nodiscard]] bool empty() const noexcept { return mpsc_.empty(); }
  [[nodiscard]] const Table<MaxSymbols, MaxSymbols * 2> &
  symbols() const noexcept {
    return syms_;
  }

  // Read-only seqlock for the top of book of a symbol.
  // Safe to call from any thread without touching the book.
  [[nodiscard]] const Seqlock<TopOfBook> &tob(SymbolId id) const noexcept {
    return tob_locks_[id];
  }

  // For benchmarks: dispatch a command immediately (bypassing the queue).
  // Single-threaded only.
  void dispatch_direct(const Command &cmd) noexcept { dispatch(cmd); }

private:
  void dispatch(const Command &cmd) noexcept {
    if (cmd.sym >= static_cast<SymbolId>(books_.size()))
      return;
    BookT &bk = book(cmd.sym);

    switch (cmd.type) {
    case CmdType::AddLimit: {
      LimitOrder *o = arena_.alloc();
      if (!o) [[unlikely]]
        return;
      *o = {};
      o->id = cmd.limit.id;
      o->price = cmd.limit.price;
      o->qty = cmd.limit.qty;
      o->side = cmd.limit.side;
      o->sym = cmd.limit.sym;
      o->ts_ns = cmd.limit.ts_ns;

      // Pre-match against the opposite side before resting (limit-vs-limit).
      {
        MarketOrder mo{};
        mo.id = o->id;
        mo.qty = o->qty;
        mo.side = o->side;
        mo.sym = o->sym;
        mo.ts_ns = o->ts_ns;
        bk.match_limit(
            mo, o->price,
            [this, &mo](const Fill &f) {
              on_fill_(f);
              Logger::log(FillEvent{f.maker_id, f.taker_id, f.sym, f.price,
                                    f.qty, mo.ts_ns});
            },
            [this](OrderId id) { id_map_.erase(id); });
        o->filled = mo.filled;
      }

      if (o->is_filled()) {
        arena_.free(o);
        return;
      }

      if (!bk.add_limit(o)) [[unlikely]] {
        arena_.free(o);
        return;
      }
      id_map_.insert(o->id, o);
      Logger::log(AddEvent{o->id, o->sym, o->price, o->qty, o->side, o->ts_ns});
      break;
    }

    case CmdType::Cancel: {
      LimitOrder **ptr = id_map_.find(cmd.cancel.id);
      if (!ptr) [[unlikely]]
        return;
      LimitOrder *o = *ptr;
      id_map_.erase(cmd.cancel.id);
      Logger::log(CancelEvent{o->id, o->sym, cmd.cancel.ts_ns});
      bk.cancel(o);
      break;
    }

    case CmdType::MarketBuy:
    case CmdType::MarketSell: {
      MarketOrder mo{};
      mo.id = cmd.market.id;
      mo.qty = cmd.market.qty;
      mo.side = cmd.market.side;
      mo.sym = cmd.market.sym;
      mo.ts_ns = cmd.market.ts_ns;
      bk.match_market(
          mo,
          [this, &mo](const Fill &f) {
            on_fill_(f);
            Logger::log(FillEvent{f.maker_id, f.taker_id, f.sym, f.price, f.qty,
                                  mo.ts_ns});
          },
          [this](OrderId id) { id_map_.erase(id); });
      break;
    }
    }
  }

  BookT &book(SymbolId id) noexcept { return *books_[id]; }
  const BookT &book(SymbolId id) const noexcept { return *books_[id]; }

  FillCb on_fill_;
  Arena<> arena_;
  Mpsc<> mpsc_;
  Table<MaxSymbols, MaxSymbols * 2> syms_;
  std::vector<std::unique_ptr<BookT>> books_;
  IdMap id_map_;
  // One seqlock per symbol slot. Fixed array so addresses are stable.
  // Book holds a pointer into this array.
  std::array<Seqlock<TopOfBook>, MaxSymbols> tob_locks_{};
};

// Backwards-compatible alias. Uses std::function so the callback type is
// erased and the engine constructor takes any callable. Use TypedEngine
// directly to avoid the std::function hop on the fill path.
template <std::size_t MaxSymbols = 64, std::size_t MaxTicks = 1 << 14,
          Price TickSize = 1>
using Engine = TypedEngine<std::function<void(const Fill &)>, MaxSymbols,
                           MaxTicks, TickSize>;
