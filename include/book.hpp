#pragma once

#include <arena.hpp>
#include <concepts.hpp>
#include <generator.hpp>
#include <memory>
#include <seqlock.hpp>
#include <types.hpp>

// Intrusive FIFO doubly-linked list of LimitOrders at one price tick.
// Single-threaded ownership.
// Add: O(1). Pop: O(1). Cancel: O(1).
struct PriceLevel {
  LimitOrder *head = nullptr;
  LimitOrder *tail = nullptr;
  Quantity qty = 0;

  void push(LimitOrder *o) noexcept {
    o->next = nullptr;
    o->prev = tail;
    if (tail)
      tail->next = o;
    else
      head = o;
    tail = o;
    qty += o->remaining();
  }

  LimitOrder *pop() noexcept {
    if (!head)
      return nullptr;
    LimitOrder *o = head;
    head = o->next;
    if (head)
      head->prev = nullptr;
    else
      tail = nullptr;
    qty -= o->remaining();
    return o;
  }

  void unlink(LimitOrder *o, Arena<> &arena) noexcept {
    qty -= o->remaining();
    if (o->prev)
      o->prev->next = o->next;
    else
      head = o->next;
    if (o->next)
      o->next->prev = o->prev;
    else
      tail = o->prev;
    arena.free(o);
  }

  [[nodiscard]] bool empty() const noexcept { return head == nullptr; }
};

// Book, flat array of PriceLevel indexed by tick, one per symbol.
template <std::size_t MaxTicks = 1 << 14, int64_t TickSize = 1> class Book {
  static constexpr int NONE = -1;

public:
  explicit Book(SymbolId sym, Arena<> &arena) noexcept
      : sym_(sym), arena_(arena) {}

  [[nodiscard]] bool add_limit(LimitOrder *o) noexcept {
    const int tick = to_tick(o->price);
    if (tick < 0)
      return false;
    auto &lvl = side(o->side)[tick];
    lvl.push(o);
    update_best(o->side, tick);
    push_tob();
    return true;
  }

  void cancel(LimitOrder *o) noexcept {
    const int tick = to_tick(o->price);
    if (tick < 0)
      return;
    auto &lvl = side(o->side)[tick];
    lvl.unlink(o, arena_);
    if (lvl.empty())
      refresh_best(o->side);
    push_tob();
  }

  void set_tob(Seqlock<TopOfBook> *tob) noexcept { tob_ = tob; }

  template <FillCallbackConcept FillCb, EraseCallbackConcept EraseCb>
  Quantity match_market(MarketOrder &mo, FillCb &&fill_cb,
                        EraseCb &&erase_cb) noexcept {
    const Side maker_side = (mo.side == Side::Bid) ? Side::Ask : Side::Bid;
    int &best = best_of(maker_side);

    // Termination guaranteed: refresh_best() scans to the next non-empty tick
    // or sets best=NONE, so the inner `continue` always makes progress.
    while (mo.remaining() > 0 && best != NONE) {
      PriceLevel &lvl = side(maker_side)[best];
      if (lvl.empty()) {
        refresh_best(maker_side);
        continue;
      }
      LimitOrder *maker = lvl.head;
      const Quantity fill = std::min(mo.remaining(), maker->remaining());
      fill_cb(Fill{maker->id, mo.id, sym_, maker->price, fill});
      mo.filled += fill;
      maker->filled += fill;
      lvl.qty -= fill;
      if (maker->is_filled()) {
        // Notify caller to remove from id_map *before* arena frees the node.
        erase_cb(maker->id);
        lvl.pop();
        arena_.free(maker);
        if (lvl.empty())
          refresh_best(maker_side);
      }
    }
    push_tob();
    return mo.remaining();
  }

  // Price-constrained match: the new limit order is already represented by mo
  // (a MarketOrder proxy) and limit_px is its limit price. Matches against the
  // opposite side while the maker's best price does not exceed limit_px. Stops
  // as soon as the spread no longer crosses — a bid at 100 will NOT match an
  // ask at 105. Identical to match_market except for the crossing guard.
  template <FillCallbackConcept FillCb, EraseCallbackConcept EraseCb>
  Quantity match_limit(MarketOrder &mo, Price limit_px, FillCb &&fill_cb,
                       EraseCb &&erase_cb) noexcept {
    const Side maker_side = (mo.side == Side::Bid) ? Side::Ask : Side::Bid;
    int &best = best_of(maker_side);
    const int limit_tick = to_tick(limit_px);
    if (limit_tick < 0)
      return mo.remaining();

    while (mo.remaining() > 0 && best != NONE) {
      // Bid Must not pay more than limit.
      if (mo.side == Side::Bid && best > limit_tick)
        break;
      // Ask must not sell for less than limit.
      if (mo.side == Side::Ask && best < limit_tick)
        break;

      PriceLevel &lvl = side(maker_side)[best];
      if (lvl.empty()) {
        refresh_best(maker_side);
        continue;
      }
      LimitOrder *maker = lvl.head;
      const Quantity fill = std::min(mo.remaining(), maker->remaining());
      fill_cb(Fill{maker->id, mo.id, sym_, maker->price, fill});
      mo.filled += fill;
      maker->filled += fill;
      lvl.qty -= fill;
      if (maker->is_filled()) {
        erase_cb(maker->id);
        lvl.pop();
        arena_.free(maker);
        if (lvl.empty())
          refresh_best(maker_side);
      }
    }
    push_tob();
    return mo.remaining();
  }

  // Coroutine variant of match_market.
  //
  // Yields a Fill per execution and applies policy to each prospective
  // fill before committing it. The policy may clamp the fill quantity or
  // reject the fill entirely; rejections do not consume maker quantity
  // and stop further matching against that maker (we move to the next).
  //
  // Callers drive the coroutine by repeatedly calling .next() on the
  // returned generator; for each iteration that produces a value,
  // .value() is the committed Fill. EraseCb is invoked from inside the
  // coroutine before the maker is freed.
  template <ExecutionPolicyConcept Policy, EraseCallbackConcept EraseCb>
  Generator<Fill> match_market_co(MarketOrder *mo_ptr, Policy policy,
                                  EraseCb erase_cb) {
    MarketOrder &mo = *mo_ptr;
    const Side maker_side = (mo.side == Side::Bid) ? Side::Ask : Side::Bid;
    int &best = best_of(maker_side);

    while (mo.remaining() > 0 && best != NONE) {
      PriceLevel &lvl = side(maker_side)[best];
      if (lvl.empty()) {
        refresh_best(maker_side);
        continue;
      }
      LimitOrder *maker = lvl.head;
      const Quantity want = std::min(mo.remaining(), maker->remaining());

      ExecutionDecision d{maker->id, mo.id, sym_, maker->price, want, false};

      if constexpr (AsyncExecutionPolicy<Policy>)
        co_await policy(d);
      else
        policy(d);

      if (d.rejected || d.qty == 0) {
        // Policy refused this match. Skip the maker by unlinking it (treat
        // rejection as if the maker cannot trade with the taker right now)
        // and continue with the next maker at this level.
        // To prevent self-trading, promote the head past this maker
        // temporarily, but since the FIFO cannot be reordered without breaking
        // time priority, break out.
        // TODO: Might need to improve STP semantics.
        break;
      }

      mo.filled += d.qty;
      maker->filled += d.qty;
      lvl.qty -= d.qty;
      Fill out{maker->id, mo.id, sym_, maker->price, d.qty};

      if (maker->is_filled()) {
        erase_cb(maker->id);
        lvl.pop();
        arena_.free(maker);
        if (lvl.empty())
          refresh_best(maker_side);
      }
      co_yield out;
    }
  }

  [[nodiscard]] Price best_bid() const noexcept {
    return best_bid_ == NONE ? -1 : static_cast<Price>(best_bid_) * TickSize;
  }
  [[nodiscard]] Price best_ask() const noexcept {
    return best_ask_ == NONE ? -1 : static_cast<Price>(best_ask_) * TickSize;
  }
  [[nodiscard]] Quantity qty_at(Price px, Side s) const noexcept {
    const int t = to_tick(px);
    return (t < 0) ? 0 : side_c(s)[t].qty;
  }

private:
  [[nodiscard]] int to_tick(Price p) const noexcept {
    if (p < 0)
      return NONE;
    const Price t = p / TickSize;
    return (static_cast<std::size_t>(t) < MaxTicks) ? static_cast<int>(t)
                                                    : NONE;
  }

  PriceLevel *side(Side s) noexcept {
    return (s == Side::Bid) ? bids_.data() : asks_.data();
  }

  const PriceLevel *side_c(Side s) const noexcept {
    return (s == Side::Bid) ? bids_.data() : asks_.data();
  }

  int &best_of(Side s) noexcept {
    return (s == Side::Bid) ? best_bid_ : best_ask_;
  }

  void update_best(Side s, int tick) noexcept {
    int &b = best_of(s);
    if (s == Side::Bid) {
      if (tick > b)
        b = tick;
    } else {
      if (b == NONE || tick < b)
        b = tick;
    }
  }

  void refresh_best(Side s) noexcept {
    PriceLevel *lvls = side(s);
    if (s == Side::Bid) {
      int t = best_bid_;
      while (t >= 0 && lvls[t].empty())
        --t;
      best_bid_ = (t >= 0) ? t : NONE;
    } else {
      int t = best_ask_;
      const int M = static_cast<int>(MaxTicks);
      while (t < M && lvls[t].empty())
        ++t;
      best_ask_ = (t < M) ? t : NONE;
    }
  }

  void push_tob() noexcept {
    if (!tob_)
      return;
    TopOfBook snap{};
    snap.best_bid = best_bid();
    snap.best_ask = best_ask();
    snap.bid_qty = (best_bid_ != NONE) ? bids_[best_bid_].qty : 0;
    snap.ask_qty = (best_ask_ != NONE) ? asks_[best_ask_].qty : 0;
    tob_->store(snap);
  }

  SymbolId sym_;
  Arena<> &arena_;
  Seqlock<TopOfBook> *tob_ = nullptr;
  int best_bid_ = NONE;
  int best_ask_ = NONE;

  struct Levels {
    std::array<PriceLevel, MaxTicks> data;
  };
  std::unique_ptr<Levels> bids_storage_{new Levels{}};
  std::unique_ptr<Levels> asks_storage_{new Levels{}};

  std::array<PriceLevel, MaxTicks> &bids_ = bids_storage_->data;
  std::array<PriceLevel, MaxTicks> &asks_ = asks_storage_->data;
};
