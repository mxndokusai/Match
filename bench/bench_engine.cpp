#include <atomic>
#include <benchmark/benchmark.h>
#include <cstdint>
#include <engine.hpp>
#include <list>
#include <map>
#include <pinned_thread.hpp>
#include <types.hpp>
#include <unordered_map>
#include <vector>

namespace {

constexpr int CONSUMER_CPU = 2;
constexpr int PRODUCER_CPU = 4;

struct NaiveOrder {
  OrderId id;
  Price price;
  Quantity qty;
  Quantity filled;
  Side side;
  Quantity remaining() const noexcept { return qty - filled; }
  bool is_filled() const noexcept { return filled >= qty; }
};

using NaiveFillCb = void (*)(const Fill &);

// NaiveBook.
// - std::map<Price, std::list<Order>>, two sides.
class NaiveBook {
public:
  explicit NaiveBook(SymbolId sym) : sym_(sym) {}

  void add_limit(const NaiveOrder &o) {
    auto &side_map = (o.side == Side::Bid) ? bids_ : asks_;
    auto &lst = side_map[o.price];
    lst.push_back(o);
    auto it = std::prev(lst.end());
    id_index_[o.id] = {o.price, o.side, it};
  }

  void cancel(OrderId id) {
    auto idx_it = id_index_.find(id);
    if (idx_it == id_index_.end())
      return;
    auto &side_map = (idx_it->second.side == Side::Bid) ? bids_ : asks_;
    auto map_it = side_map.find(idx_it->second.price);
    if (map_it != side_map.end()) {
      map_it->second.erase(idx_it->second.it);
      if (map_it->second.empty())
        side_map.erase(map_it);
    }
    id_index_.erase(idx_it);
  }

  template <typename FillCb>
  Quantity match_market(NaiveOrder &mo, FillCb &&fill_cb) {
    auto &maker_map = (mo.side == Side::Bid) ? asks_ : bids_;

    while (mo.remaining() > 0 && !maker_map.empty()) {
      // Bids match from highest ask up (asks_.begin); asks match from
      // highest bid down (bids_.rbegin).
      auto it = (mo.side == Side::Bid) ? maker_map.begin()
                                       : std::prev(maker_map.end());
      auto &lst = it->second;
      auto &maker = lst.front();
      const Quantity fill = std::min(mo.remaining(), maker.remaining());
      fill_cb(Fill{maker.id, mo.id, sym_, maker.price, fill});
      mo.filled += fill;
      maker.filled += fill;
      if (maker.is_filled()) {
        id_index_.erase(maker.id);
        lst.pop_front();
        if (lst.empty())
          maker_map.erase(it);
      }
    }
    return mo.remaining();
  }

private:
  struct IdEntry {
    Price price;
    Side side;
    std::list<NaiveOrder>::iterator it;
  };
  SymbolId sym_;
  std::map<Price, std::list<NaiveOrder>> bids_;
  std::map<Price, std::list<NaiveOrder>> asks_;
  std::unordered_map<OrderId, IdEntry> id_index_;
};

// UnorderedBook.
// - std::unordered_map<Price, std::list<Order>>.
// - Best-price tracked separately and a linear scan to refresh.
class UnorderedBook {
public:
  explicit UnorderedBook(SymbolId sym) : sym_(sym) {}

  void add_limit(const NaiveOrder &o) {
    auto &side_map = (o.side == Side::Bid) ? bids_ : asks_;
    auto &lst = side_map[o.price];
    lst.push_back(o);
    auto it = std::prev(lst.end());
    id_index_[o.id] = {o.price, o.side, it};
    update_best(o.side, o.price);
  }

  void cancel(OrderId id) {
    auto idx_it = id_index_.find(id);
    if (idx_it == id_index_.end())
      return;
    const Price px = idx_it->second.price;
    const Side s = idx_it->second.side;
    auto &side_map = (s == Side::Bid) ? bids_ : asks_;
    auto map_it = side_map.find(px);
    if (map_it != side_map.end()) {
      map_it->second.erase(idx_it->second.it);
      if (map_it->second.empty()) {
        side_map.erase(map_it);
        if ((s == Side::Bid ? best_bid_ : best_ask_) == px)
          refresh_best(s);
      }
    }
    id_index_.erase(idx_it);
  }

  template <typename FillCb>
  Quantity match_market(NaiveOrder &mo, FillCb &&fill_cb) {
    const Side maker_side = (mo.side == Side::Bid) ? Side::Ask : Side::Bid;
    auto &maker_map = (maker_side == Side::Bid) ? bids_ : asks_;

    while (mo.remaining() > 0 && !maker_map.empty()) {
      Price best = (maker_side == Side::Bid) ? best_bid_ : best_ask_;
      auto it = maker_map.find(best);
      if (it == maker_map.end()) {
        refresh_best(maker_side);
        continue;
      }
      auto &lst = it->second;
      auto &maker = lst.front();
      const Quantity fill = std::min(mo.remaining(), maker.remaining());
      fill_cb(Fill{maker.id, mo.id, sym_, maker.price, fill});
      mo.filled += fill;
      maker.filled += fill;
      if (maker.is_filled()) {
        id_index_.erase(maker.id);
        lst.pop_front();
        if (lst.empty()) {
          maker_map.erase(it);
          refresh_best(maker_side);
        }
      }
    }
    return mo.remaining();
  }

private:
  void update_best(Side s, Price px) {
    if (s == Side::Bid) {
      if (best_bid_ < 0 || px > best_bid_)
        best_bid_ = px;
    } else {
      if (best_ask_ < 0 || px < best_ask_)
        best_ask_ = px;
    }
  }
  // Linear scan over the entire hash map to find the next best price.
  void refresh_best(Side s) {
    auto &m = (s == Side::Bid) ? bids_ : asks_;
    if (m.empty()) {
      (s == Side::Bid ? best_bid_ : best_ask_) = -1;
      return;
    }
    Price best = m.begin()->first;
    for (const auto &kv : m) {
      if (s == Side::Bid) {
        if (kv.first > best)
          best = kv.first;
      } else {
        if (kv.first < best)
          best = kv.first;
      }
    }
    (s == Side::Bid ? best_bid_ : best_ask_) = best;
  }

  struct IdEntry {
    Price price;
    Side side;
    std::list<NaiveOrder>::iterator it;
  };
  SymbolId sym_;
  std::unordered_map<Price, std::list<NaiveOrder>> bids_;
  std::unordered_map<Price, std::list<NaiveOrder>> asks_;
  std::unordered_map<OrderId, IdEntry> id_index_;
  Price best_bid_ = -1;
  Price best_ask_ = -1;
};

// SortedVecBook.
// - std::vector<PriceLevel> sorted by price, binary searched on insert.
class SortedVecBook {
public:
  explicit SortedVecBook(SymbolId sym) : sym_(sym) {}

  void add_limit(const NaiveOrder &o) {
    auto &v = (o.side == Side::Bid) ? bids_ : asks_;
    auto it =
        std::lower_bound(v.begin(), v.end(), o.price,
                         [](const Lvl &lvl, Price p) { return lvl.price < p; });
    if (it == v.end() || it->price != o.price) {
      it = v.insert(it, Lvl{o.price, {}});
    }
    it->orders.push_back(o);
    auto oit = std::prev(it->orders.end());
    id_index_[o.id] = {o.price, o.side, oit};
  }

  void cancel(OrderId id) {
    auto idx_it = id_index_.find(id);
    if (idx_it == id_index_.end())
      return;
    auto &v = (idx_it->second.side == Side::Bid) ? bids_ : asks_;
    auto lvl_it =
        std::lower_bound(v.begin(), v.end(), idx_it->second.price,
                         [](const Lvl &lvl, Price p) { return lvl.price < p; });
    if (lvl_it != v.end() && lvl_it->price == idx_it->second.price) {
      lvl_it->orders.erase(idx_it->second.it);
      if (lvl_it->orders.empty())
        v.erase(lvl_it);
    }
    id_index_.erase(idx_it);
  }

  template <typename FillCb>
  Quantity match_market(NaiveOrder &mo, FillCb &&fill_cb) {
    auto &v = (mo.side == Side::Bid) ? asks_ : bids_;
    while (mo.remaining() > 0 && !v.empty()) {
      // Bids match against asks from front (lowest); asks against bids
      // from back (highest).
      auto it = (mo.side == Side::Bid) ? v.begin() : std::prev(v.end());
      auto &maker = it->orders.front();
      const Quantity fill = std::min(mo.remaining(), maker.remaining());
      fill_cb(Fill{maker.id, mo.id, sym_, maker.price, fill});
      mo.filled += fill;
      maker.filled += fill;
      if (maker.is_filled()) {
        id_index_.erase(maker.id);
        it->orders.pop_front();
        if (it->orders.empty())
          v.erase(it);
      }
    }
    return mo.remaining();
  }

private:
  struct Lvl {
    Price price;
    std::list<NaiveOrder> orders;
  };
  struct IdEntry {
    Price price;
    Side side;
    std::list<NaiveOrder>::iterator it;
  };
  SymbolId sym_;
  std::vector<Lvl> bids_;
  std::vector<Lvl> asks_;
  std::unordered_map<OrderId, IdEntry> id_index_;
};

// Per-book benchmark templates, templated on book type.
template <typename BookT> struct BookOps;

// Specialisation for Match's tick-indexed Book.
template <std::size_t MaxTicks, int64_t TickSize>
struct BookOps<Book<MaxTicks, TickSize>> {
  using BookT = Book<MaxTicks, TickSize>;
  Arena<> arena;
  BookT book;
  std::unordered_map<OrderId, LimitOrder *> id_index;

  BookOps() : book(0, arena) {}

  void add(const NaiveOrder &o) {
    LimitOrder *l = arena.alloc();
    *l = {};
    l->id = o.id;
    l->price = o.price;
    l->qty = o.qty;
    l->side = o.side;
    [[maybe_unused]] bool ok = book.add_limit(l);
    id_index[o.id] = l;
  }
  void cancel(OrderId id) {
    auto it = id_index.find(id);
    if (it == id_index.end())
      return;
    book.cancel(it->second);
    id_index.erase(it);
  }
  template <typename Fn> Quantity match(NaiveOrder &mo, Fn &&cb) {
    MarketOrder m{};
    m.id = mo.id;
    m.qty = mo.qty;
    m.side = mo.side;
    auto erase_cb = [this](OrderId id) { id_index.erase(id); };
    auto leftover = book.match_market(m, cb, erase_cb);
    mo.filled = mo.qty - leftover;
    return leftover;
  }
};

template <> struct BookOps<NaiveBook> {
  NaiveBook book;
  BookOps() : book(0) {}
  void add(const NaiveOrder &o) { book.add_limit(o); }
  void cancel(OrderId id) { book.cancel(id); }
  template <typename Fn> Quantity match(NaiveOrder &mo, Fn &&cb) {
    return book.match_market(mo, std::forward<Fn>(cb));
  }
};

template <> struct BookOps<UnorderedBook> {
  UnorderedBook book;
  BookOps() : book(0) {}
  void add(const NaiveOrder &o) { book.add_limit(o); }
  void cancel(OrderId id) { book.cancel(id); }
  template <typename Fn> Quantity match(NaiveOrder &mo, Fn &&cb) {
    return book.match_market(mo, std::forward<Fn>(cb));
  }
};

template <> struct BookOps<SortedVecBook> {
  SortedVecBook book;
  BookOps() : book(0) {}
  void add(const NaiveOrder &o) { book.add_limit(o); }
  void cancel(OrderId id) { book.cancel(id); }
  template <typename Fn> Quantity match(NaiveOrder &mo, Fn &&cb) {
    return book.match_market(mo, std::forward<Fn>(cb));
  }
};

// Workload: AddLimit.
// Spread prices across 32 ticks so we exercise multiple price levels.
// Periodically tear down the book to avoid unbounded growth (in particular
// the arena would exhaust on the optimised Book<>).
template <typename BookT> void BM_Book_AddLimit(benchmark::State &state) {
  PinnedThread::pin_self(CONSUMER_CPU);
  constexpr int BATCH = 1 << 14; // 16k adds, then reset.
  auto ops = std::make_unique<BookOps<BookT>>();
  uint64_t id = 1;
  int in_batch = 0;
  for (auto _ : state) {
    NaiveOrder o{id, 100 + static_cast<Price>(id % 32), 10, 0, Side::Bid};
    ops->add(o);
    ++id;
    if (++in_batch >= BATCH) {
      state.PauseTiming();
      ops = std::make_unique<BookOps<BookT>>();
      in_batch = 0;
      id = 1;
      state.ResumeTiming();
    }
    benchmark::ClobberMemory();
  }
}

// Workload: Cancel.
// Pre-populate 65k orders across 1024 price levels; cancel one per iter.
// When all 65k are cancelled, rebuild from scratch (the alternative -
// refilling - would unboundedly grow the id_index and the arena).
template <typename BookT> void BM_Book_Cancel(benchmark::State &state) {
  PinnedThread::pin_self(CONSUMER_CPU);
  constexpr int POP = 1 << 16;
  auto ops = std::make_unique<BookOps<BookT>>();
  auto rebuild = [&] {
    ops = std::make_unique<BookOps<BookT>>();
    for (int i = 0; i < POP; ++i) {
      NaiveOrder o{static_cast<OrderId>(i + 1),
                   1000 + static_cast<Price>(i % 1024), 10, 0, Side::Bid};
      ops->add(o);
    }
  };
  rebuild();

  uint64_t id = 1;
  for (auto _ : state) {
    ops->cancel(id);
    ++id;
    if (id > POP) {
      state.PauseTiming();
      rebuild();
      id = 1;
      state.ResumeTiming();
    }
    benchmark::ClobberMemory();
  }
}

// Workload: MatchMarket / depth = N.
// Pre-populate enough asks at N distinct prices; sweep all N per iter.
// Periodically rebuild to keep memory bounded.
template <typename BookT> void BM_Book_MatchMarket(benchmark::State &state) {
  PinnedThread::pin_self(CONSUMER_CPU);
  const int depth = static_cast<int>(state.range(0));
  constexpr int BATCH_MULT = 4096;

  auto ops = std::make_unique<BookOps<BookT>>();
  uint64_t fills = 0;
  auto cb = [&fills](const Fill &) { ++fills; };

  auto rebuild = [&] {
    ops = std::make_unique<BookOps<BookT>>();
    OrderId next_id = 1;
    for (int i = 0; i < depth * BATCH_MULT; ++i) {
      NaiveOrder o{next_id++, 100 + static_cast<Price>(i % depth), 1, 0,
                   Side::Ask};
      ops->add(o);
    }
  };
  rebuild();
  int remaining = depth * BATCH_MULT;

  OrderId market_id = 1ull << 40;
  for (auto _ : state) {
    NaiveOrder mo{market_id++, 0, static_cast<Quantity>(depth), 0, Side::Bid};
    ops->match(mo, cb);
    remaining -= depth;
    if (remaining < depth) {
      state.PauseTiming();
      rebuild();
      remaining = depth * BATCH_MULT;
      state.ResumeTiming();
    }
    benchmark::ClobberMemory();
  }
  state.counters["depth"] = depth;
  state.counters["fills_per_op"] =
      static_cast<double>(fills) / state.iterations();
}

// Register the workloads for all four book types.
BENCHMARK(BM_Book_AddLimit<NaiveBook>)->Unit(benchmark::kNanosecond);
BENCHMARK(BM_Book_AddLimit<UnorderedBook>)->Unit(benchmark::kNanosecond);
BENCHMARK(BM_Book_AddLimit<SortedVecBook>)->Unit(benchmark::kNanosecond);
BENCHMARK(BM_Book_AddLimit<Book<>>)->Unit(benchmark::kNanosecond);

BENCHMARK(BM_Book_Cancel<NaiveBook>)->Unit(benchmark::kNanosecond);
BENCHMARK(BM_Book_Cancel<UnorderedBook>)->Unit(benchmark::kNanosecond);
BENCHMARK(BM_Book_Cancel<SortedVecBook>)->Unit(benchmark::kNanosecond);
BENCHMARK(BM_Book_Cancel<Book<>>)->Unit(benchmark::kNanosecond);

BENCHMARK(BM_Book_MatchMarket<NaiveBook>)
    ->Arg(1)
    ->Arg(4)
    ->Arg(16)
    ->Arg(64)
    ->Unit(benchmark::kNanosecond);
BENCHMARK(BM_Book_MatchMarket<UnorderedBook>)
    ->Arg(1)
    ->Arg(4)
    ->Arg(16)
    ->Arg(64)
    ->Unit(benchmark::kNanosecond);
BENCHMARK(BM_Book_MatchMarket<SortedVecBook>)
    ->Arg(1)
    ->Arg(4)
    ->Arg(16)
    ->Arg(64)
    ->Unit(benchmark::kNanosecond);
BENCHMARK(BM_Book_MatchMarket<Book<>>)
    ->Arg(1)
    ->Arg(4)
    ->Arg(16)
    ->Arg(64)
    ->Unit(benchmark::kNanosecond);

// Full engine benchmarks exercising the entire pipeline.
struct CountingFill {
  uint64_t *counter;
  void operator()(const Fill &) const noexcept { ++*counter; }
};

using BenchEngine = TypedEngine<CountingFill>;

Command make_add(SymbolId sym, OrderId id, Price px, Quantity qty, Side s) {
  Command c{};
  c.type = CmdType::AddLimit;
  c.sym = sym;
  c.limit = {id, px, qty, 0, s, sym, 0};
  return c;
}

Command make_cancel(SymbolId sym, OrderId id, Price px, Side s) {
  Command c{};
  c.type = CmdType::Cancel;
  c.sym = sym;
  c.cancel = {id, px, s, 0};
  return c;
}

Command make_market_buy(SymbolId sym, OrderId id, Quantity qty) {
  Command c{};
  c.type = CmdType::MarketBuy;
  c.sym = sym;
  c.market = {id, 0, qty, 0, Side::Bid, sym, 0};
  return c;
}

void BM_Engine_AddLimit(benchmark::State &state) {
  PinnedThread::pin_self(CONSUMER_CPU);
  uint64_t fills = 0;
  BenchEngine eng(CountingFill{&fills});
  auto sid = eng.add_symbol("BENCH").value();
  uint64_t id = 1;
  for (auto _ : state) {
    eng.dispatch_direct(make_add(sid, id, 100 + (id % 32), 10, Side::Bid));
    ++id;
    benchmark::ClobberMemory();
  }
}
BENCHMARK(BM_Engine_AddLimit)->Unit(benchmark::kNanosecond);

void BM_Engine_Cancel(benchmark::State &state) {
  PinnedThread::pin_self(CONSUMER_CPU);
  constexpr int POP = 1 << 16;
  uint64_t fills = 0;
  BenchEngine eng(CountingFill{&fills});
  auto sid = eng.add_symbol("BENCH").value();
  for (int i = 0; i < POP; ++i)
    eng.dispatch_direct(make_add(sid, i + 1, 1000 + (i % 1024), 10, Side::Bid));
  uint64_t id = 1;
  for (auto _ : state) {
    eng.dispatch_direct(
        make_cancel(sid, id, 1000 + ((id - 1) % 1024), Side::Bid));
    ++id;
    if (id > POP) {
      state.PauseTiming();
      for (int i = 0; i < POP; ++i)
        eng.dispatch_direct(
            make_add(sid, id + i, 1000 + (i % 1024), 10, Side::Bid));
      state.ResumeTiming();
    }
    benchmark::ClobberMemory();
  }
}
BENCHMARK(BM_Engine_Cancel)->Unit(benchmark::kNanosecond);

void BM_Engine_MatchMarket(benchmark::State &state) {
  PinnedThread::pin_self(CONSUMER_CPU);
  const int depth = static_cast<int>(state.range(0));
  uint64_t fills = 0;
  BenchEngine eng(CountingFill{&fills});
  auto sid = eng.add_symbol("BENCH").value();

  auto seed_asks = [&](OrderId &next, int count) {
    for (int i = 0; i < count; ++i)
      eng.dispatch_direct(
          make_add(sid, next++, 100 + (i % depth), 1, Side::Ask));
  };

  OrderId next_id = 1;
  seed_asks(next_id, depth * 4096);
  OrderId market_id = 1ull << 40;
  int remaining = depth * 4096;
  for (auto _ : state) {
    eng.dispatch_direct(make_market_buy(sid, market_id++, depth));
    remaining -= depth;
    if (remaining < depth) {
      state.PauseTiming();
      seed_asks(next_id, depth * 4096);
      remaining = depth * 4096;
      state.ResumeTiming();
    }
    benchmark::ClobberMemory();
  }
  state.counters["depth"] = depth;
  state.counters["fills_per_op"] =
      static_cast<double>(fills) / state.iterations();
}
BENCHMARK(BM_Engine_MatchMarket)
    ->Arg(1)
    ->Arg(4)
    ->Arg(16)
    ->Arg(64)
    ->Unit(benchmark::kNanosecond);

void BM_Engine_E2E(benchmark::State &state) {
  PinnedThread::pin_self(CONSUMER_CPU);
  const int mix = static_cast<int>(state.range(0));
  uint64_t fills = 0;
  BenchEngine eng(CountingFill{&fills});
  auto sid = eng.add_symbol("BENCH").value();

  std::atomic<bool> stop{false};
  PinnedThread producer(PRODUCER_CPU, [&] {
    uint64_t id = 1;
    while (!stop.load(std::memory_order_relaxed)) {
      if (mix == 1 && (id & 7) == 0)
        eng.submit(make_market_buy(sid, id, 1));
      else
        eng.submit(make_add(sid, id, 100 + (id % 32), 10,
                            (id & 1) ? Side::Bid : Side::Ask));
      ++id;
    }
  });
  for (auto _ : state) {
    benchmark::DoNotOptimize(eng.run_once(64));
    benchmark::ClobberMemory();
  }
  stop.store(true, std::memory_order_release);
  while (!eng.empty())
    eng.run_once(1024);
  state.counters["mix"] = mix;
}
BENCHMARK(BM_Engine_E2E)->Arg(0)->Arg(1)->Unit(benchmark::kNanosecond);

} // namespace

BENCHMARK_MAIN();
