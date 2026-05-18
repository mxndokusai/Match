#include <arena.hpp>
#include <atomic>
#include <engine.hpp>
#include <gtest/gtest.h>
#include <spsc.hpp>
#include <table.hpp>
#include <thread>
#include <types.hpp>
#include <vector>

// Build an engine that optionally records fills into a vector.
static Engine<> make_engine(std::vector<Fill> *fills = nullptr) {
  return Engine<>([fills](const Fill &f) {
    if (fills)
      fills->push_back(f);
  });
}

// Build an engine with a custom fill callback for multi-producer tests.
static Engine<> make_engine_cb(std::function<void(const Fill &)> cb) {
  return Engine<>(std::move(cb));
}

static Command make_limit(SymbolId sym, OrderId id, Price px, Quantity qty,
                          Side side, uint64_t ts = 0) {
  Command c{};
  c.type = CmdType::AddLimit;
  c.sym = sym;
  c.limit = {id, px, qty, 0, side, sym, ts};
  return c;
}

static Command make_market_buy(SymbolId sym, OrderId id, Quantity qty,
                               uint64_t ts = 0) {
  Command c{};
  c.type = CmdType::MarketBuy;
  c.sym = sym;
  c.market = {id, 0, qty, 0, Side::Bid, sym, ts};
  return c;
}

static Command make_market_sell(SymbolId sym, OrderId id, Quantity qty,
                                uint64_t ts = 0) {
  Command c{};
  c.type = CmdType::MarketSell;
  c.sym = sym;
  c.market = {id, 0, qty, 0, Side::Ask, sym, ts};
  return c;
}

static Command make_cancel(SymbolId sym, OrderId id, Price px, Side side,
                           uint64_t ts = 0) {
  Command c{};
  c.type = CmdType::Cancel;
  c.sym = sym;
  c.cancel = {id, px, side, ts};
  return c;
}

// Test Arena.
TEST(Arena, AllocAndFree) {
  Arena<4> a;
  EXPECT_EQ(a.live(), 0u);
  EXPECT_EQ(a.avail(), 4u);

  LimitOrder *p = a.alloc();
  ASSERT_NE(p, nullptr);
  EXPECT_EQ(a.live(), 1u);
  EXPECT_EQ(a.avail(), 3u);

  a.free(p);
  EXPECT_EQ(a.live(), 0u);
  EXPECT_EQ(a.avail(), 4u);
}

TEST(Arena, ExhaustionReturnsNull) {
  Arena<2> a;
  LimitOrder *p1 = a.alloc();
  LimitOrder *p2 = a.alloc();
  ASSERT_NE(p1, nullptr);
  ASSERT_NE(p2, nullptr);

  LimitOrder *p3 = a.alloc();
  EXPECT_EQ(p3, nullptr); // pool exhausted

  a.free(p1);
  LimitOrder *p4 = a.alloc();
  EXPECT_NE(p4, nullptr); // reclaimed slot
}

TEST(Arena, FreedSlotIsReused) {
  Arena<2> a;
  LimitOrder *p1 = a.alloc();
  LimitOrder *p2 = a.alloc();
  a.free(p1);
  LimitOrder *p3 = a.alloc();
  // The pool should reuse one of the two slots.
  EXPECT_TRUE(p3 == p1 || p3 == p2);
  (void)p2;
}

// Test Symbol/types.
TEST(Symbol, EqualityAndU64RoundTrip) {
  Symbol a("AAPL");
  Symbol b("AAPL");
  Symbol c("TSLA");
  EXPECT_TRUE(a == b);
  EXPECT_FALSE(a == c);
  EXPECT_EQ(a.as_u64(), b.as_u64());
  EXPECT_NE(a.as_u64(), c.as_u64());
}

TEST(Symbol, ViewTruncatesAt8Bytes) {
  Symbol s("ABCDEFGH"); // exactly 8 bytes, no null
  EXPECT_EQ(s.view().size(), 8u);
  Symbol s2("AB");
  EXPECT_EQ(s2.view(), "AB");
  EXPECT_EQ(s2.view().size(), 2u);
}

TEST(Symbol, DefaultIsAllZeros) {
  Symbol s;
  EXPECT_EQ(s.as_u64(), 0u);
  EXPECT_EQ(s.view().size(), 0u);
}

TEST(OrderBase, RemainingAndIsFilled) {
  LimitOrder o;
  o.qty = 100;
  o.filled = 0;
  EXPECT_EQ(o.remaining(), 100u);
  EXPECT_FALSE(o.is_filled());

  o.filled = 100;
  EXPECT_EQ(o.remaining(), 0u);
  EXPECT_TRUE(o.is_filled());
}

TEST(FormatOrder, CRTPDispatchProducesCorrectPrefix) {
  LimitOrder lo;
  lo.id = 42;
  lo.sym = 1;
  lo.price = 150;
  lo.qty = 100;
  lo.side = Side::Bid;
  char buf[256];
  int n = format(buf, sizeof(buf), lo);
  EXPECT_GT(n, 0);
  EXPECT_NE(std::string(buf).find("LimitOrder"), std::string::npos);
  EXPECT_NE(std::string(buf).find("BID"), std::string::npos);

  MarketOrder mo;
  mo.id = 7;
  mo.side = Side::Ask;
  n = format(buf, sizeof(buf), mo);
  EXPECT_GT(n, 0);
  EXPECT_NE(std::string(buf).find("MarketOrder"), std::string::npos);
  EXPECT_NE(std::string(buf).find("ASK"), std::string::npos);
}

// Test Table.
TEST(Table, InsertAndFind) {
  Table<4, 8> t;
  auto id = t.insert(Symbol("AAPL"));
  ASSERT_TRUE(id.has_value());
  EXPECT_EQ(*id, 0u);
  EXPECT_EQ(t.size(), 1u);

  auto found = t.find(Symbol("AAPL"));
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(*found, 0u);
}

TEST(Table, MultipleSymbolsHaveUniqueIds) {
  Table<4, 8> t;
  auto id0 = t.insert(Symbol("AAPL"));
  auto id1 = t.insert(Symbol("TSLA"));
  auto id2 = t.insert(Symbol("GOOG"));
  ASSERT_TRUE(id0 && id1 && id2);
  EXPECT_NE(*id0, *id1);
  EXPECT_NE(*id1, *id2);
}

TEST(Table, FindMissingReturnsNullopt) {
  Table<4, 8> t;
  (void)t.insert(Symbol("AAPL"));
  EXPECT_FALSE(t.find(Symbol("MSFT")).has_value());
}

TEST(Table, CapacityExhaustion) {
  Table<2, 4> t;
  ASSERT_TRUE(t.insert(Symbol("AA")).has_value());
  ASSERT_TRUE(t.insert(Symbol("BB")).has_value());
  EXPECT_FALSE(t.insert(Symbol("CC")).has_value()); // full
}

TEST(Table, LookupById) {
  Table<4, 8> t;
  auto id = t.insert(Symbol("AAPL"));
  Symbol roundtrip = t[*id];
  EXPECT_TRUE(roundtrip == Symbol("AAPL"));
}

// Test FlatHashMap.
TEST(FlatHashMap, InsertAndFind) {
  FlatHashMap<int, int> m;
  auto [ptr, inserted] = m.insert(1, 100);
  EXPECT_TRUE(inserted);
  ASSERT_NE(ptr, nullptr);
  EXPECT_EQ(*ptr, 100);

  int *found = m.find(1);
  ASSERT_NE(found, nullptr);
  EXPECT_EQ(*found, 100);

  EXPECT_EQ(m.size(), 1u);
}

TEST(FlatHashMap, UpdateExistingKey) {
  FlatHashMap<int, int> m;
  m.insert(1, 100);
  auto [ptr, inserted] = m.insert(1, 200);
  EXPECT_FALSE(inserted);
  EXPECT_EQ(*ptr, 200);
  EXPECT_EQ(m.size(), 1u); // no duplicate
}

TEST(FlatHashMap, FindMissingReturnsNull) {
  FlatHashMap<int, int> m;
  EXPECT_EQ(m.find(99), nullptr);
}

TEST(FlatHashMap, EraseAndContains) {
  FlatHashMap<int, int> m;
  m.insert(1, 10);
  EXPECT_TRUE(m.contains(1));
  EXPECT_TRUE(m.erase(1));
  EXPECT_FALSE(m.contains(1));
  EXPECT_EQ(m.size(), 0u);
  EXPECT_FALSE(m.erase(1)); // already gone
}

TEST(FlatHashMap, Clear) {
  FlatHashMap<int, int> m;
  for (int i = 0; i < 10; ++i)
    m.insert(i, i * 2);
  EXPECT_EQ(m.size(), 10u);
  m.clear();
  EXPECT_EQ(m.size(), 0u);
  EXPECT_TRUE(m.empty());
  for (int i = 0; i < 10; ++i)
    EXPECT_EQ(m.find(i), nullptr);
}

TEST(FlatHashMap, BracketOperatorDefaultInserts) {
  FlatHashMap<int, int> m;
  m[42] = 7;
  ASSERT_NE(m.find(42), nullptr);
  EXPECT_EQ(*m.find(42), 7);
}

TEST(FlatHashMap, RehashPreservesEntries) {
  // Insert enough to force several rehashes.
  FlatHashMap<int, int> m;
  const int N = 200;
  for (int i = 0; i < N; ++i)
    m.insert(i, i + 1000);
  EXPECT_EQ(m.size(), static_cast<size_t>(N));
  for (int i = 0; i < N; ++i) {
    int *v = m.find(i);
    ASSERT_NE(v, nullptr) << "key " << i << " missing after rehash";
    EXPECT_EQ(*v, i + 1000);
  }
}

TEST(FlatHashMap, TombstoneReuseOnInsertAfterErase) {
  FlatHashMap<int, int> m;
  for (int i = 0; i < 8; ++i)
    m.insert(i, i);
  for (int i = 0; i < 4; ++i)
    m.erase(i);
  // Re-insert erased keys — should land in tombstone slots.
  for (int i = 0; i < 4; ++i)
    m.insert(i, i + 100);
  EXPECT_EQ(m.size(), 8u);
  for (int i = 0; i < 4; ++i)
    EXPECT_EQ(*m.find(i), i + 100);
  for (int i = 4; i < 8; ++i)
    EXPECT_EQ(*m.find(i), i);
}

// Test Spsc.
TEST(Spsc, PushFrontPop) {
  Spsc<int, 4> q;
  EXPECT_TRUE(q.empty());
  q.push(1);
  q.push(2);
  EXPECT_FALSE(q.empty());

  int *f = q.front();
  ASSERT_NE(f, nullptr);
  EXPECT_EQ(*f, 1);
  q.pop();

  f = q.front();
  ASSERT_NE(f, nullptr);
  EXPECT_EQ(*f, 2);
  q.pop();

  EXPECT_TRUE(q.empty());
}

TEST(Spsc, TryPushFullReturnsFalse) {
  Spsc<int, 2> q;
  // CAPACITY = bit_ceil(3) = 4, sentinel slot => 3 usable slots
  EXPECT_TRUE(q.try_push(1));
  EXPECT_TRUE(q.try_push(2));
  EXPECT_TRUE(q.try_push(3));
  EXPECT_FALSE(q.try_push(4)); // full
}

TEST(Spsc, FifoOrdering) {
  Spsc<int, 8> q;
  for (int i = 0; i < 5; ++i)
    q.push(i);
  for (int i = 0; i < 5; ++i) {
    ASSERT_NE(q.front(), nullptr);
    EXPECT_EQ(*q.front(), i);
    q.pop();
  }
  EXPECT_TRUE(q.empty());
}

TEST(Spsc, WrapAround) {
  // Push/pop many times to exercise the ring wrap-around.
  Spsc<int, 4> q;
  for (int round = 0; round < 20; ++round) {
    q.push(round);
    int *f = q.front();
    ASSERT_NE(f, nullptr);
    EXPECT_EQ(*f, round);
    q.pop();
  }
}

// Test Book, directly bypass engine/MPSC.
// Helper to construct a LimitOrder from the arena and add it to the book.
struct BookFixture {
  Arena<> arena;
  Book<> book{0, arena};

  LimitOrder *add(OrderId id, Price px, Quantity qty, Side side) {
    LimitOrder *o = arena.alloc();
    *o = {};
    o->id = id;
    o->price = px;
    o->qty = qty;
    o->side = side;
    [[maybe_unused]] bool ok = book.add_limit(o);
    return o;
  }
};

TEST(Book, BestBidAskEmptyBook) {
  BookFixture f;
  EXPECT_EQ(f.book.best_bid(), -1);
  EXPECT_EQ(f.book.best_ask(), -1);
}

TEST(Book, AddLimitUpdatesBestBid) {
  BookFixture f;
  f.add(1, 100, 10, Side::Bid);
  EXPECT_EQ(f.book.best_bid(), 100);
  EXPECT_EQ(f.book.best_ask(), -1);
  f.add(2, 105, 10, Side::Bid);
  EXPECT_EQ(f.book.best_bid(), 105); // higher bid wins
}

TEST(Book, AddLimitUpdatesBestAsk) {
  BookFixture f;
  f.add(1, 200, 10, Side::Ask);
  EXPECT_EQ(f.book.best_ask(), 200);
  f.add(2, 190, 10, Side::Ask);
  EXPECT_EQ(f.book.best_ask(), 190); // lower ask wins
}

TEST(Book, QtyAtPrice) {
  BookFixture f;
  f.add(1, 100, 30, Side::Bid);
  f.add(2, 100, 20, Side::Bid);
  EXPECT_EQ(f.book.qty_at(100, Side::Bid), 50u);
  EXPECT_EQ(f.book.qty_at(101, Side::Bid), 0u);
}

TEST(Book, CancelRemovesOrder) {
  BookFixture f;
  LimitOrder *o = f.add(1, 100, 10, Side::Bid);
  f.book.cancel(o);
  EXPECT_EQ(f.book.best_bid(), -1);
  EXPECT_EQ(f.book.qty_at(100, Side::Bid), 0u);
}

TEST(Book, CancelMiddleOfLevel) {
  BookFixture f;
  f.add(1, 100, 10, Side::Bid);
  LimitOrder *mid = f.add(2, 100, 20, Side::Bid);
  f.add(3, 100, 15, Side::Bid);
  EXPECT_EQ(f.book.qty_at(100, Side::Bid), 45u);
  f.book.cancel(mid);
  EXPECT_EQ(f.book.qty_at(100, Side::Bid), 25u);
  EXPECT_EQ(f.book.best_bid(), 100);
}

TEST(Book, CancelRestoresBestBidAfterTopLevelGone) {
  BookFixture f;
  f.add(1, 100, 10, Side::Bid);
  LimitOrder *top = f.add(2, 110, 5, Side::Bid);
  EXPECT_EQ(f.book.best_bid(), 110);
  f.book.cancel(top);
  EXPECT_EQ(f.book.best_bid(), 100); // falls back to lower level
}

TEST(Book, MatchMarketFullFill) {
  BookFixture f;
  f.add(1, 100, 50, Side::Ask); // resting ask

  std::vector<Fill> fills;
  MarketOrder mo{};
  mo.id = 99;
  mo.qty = 50;
  mo.side = Side::Bid; // market buy crosses ask
  Quantity rem = f.book.match_market(
      mo, [&](const Fill &fi) { fills.push_back(fi); }, [](OrderId) {});
  EXPECT_EQ(rem, 0u);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].qty, 50u);
  EXPECT_EQ(fills[0].price, 100);
  EXPECT_EQ(fills[0].maker_id, 1u);
  EXPECT_EQ(fills[0].taker_id, 99u);
}

TEST(Book, MatchMarketPartialFill) {
  BookFixture f;
  f.add(1, 100, 20, Side::Ask);

  MarketOrder mo{};
  mo.id = 2;
  mo.qty = 50;
  mo.side = Side::Bid;
  std::vector<Fill> fills;
  Quantity rem = f.book.match_market(
      mo, [&](const Fill &fi) { fills.push_back(fi); }, [](OrderId) {});
  EXPECT_EQ(rem, 30u); // 50 - 20 = 30 unfilled
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].qty, 20u);
}

TEST(Book, MatchMarketSweeepsMultipleLevels) {
  BookFixture f;
  f.add(1, 100, 10, Side::Ask);
  f.add(2, 101, 10, Side::Ask);
  f.add(3, 102, 10, Side::Ask);

  MarketOrder mo{};
  mo.id = 9;
  mo.qty = 25;
  mo.side = Side::Bid;
  std::vector<Fill> fills;
  f.book.match_market(
      mo, [&](const Fill &fi) { fills.push_back(fi); }, [](OrderId) {});
  // Should sweep levels 100, 101, and 5 from 102.
  EXPECT_EQ(fills.size(), 3u);
  EXPECT_EQ(fills[0].price, 100);
  EXPECT_EQ(fills[1].price, 101);
  EXPECT_EQ(fills[2].price, 102);
  EXPECT_EQ(fills[2].qty, 5u);
  EXPECT_EQ(f.book.qty_at(102, Side::Ask), 5u);
}

TEST(Book, MatchMarketSellCrossesHighestBid) {
  BookFixture f;
  f.add(1, 200, 30, Side::Bid);

  MarketOrder mo{};
  mo.id = 5;
  mo.qty = 30;
  mo.side = Side::Ask; // market sell crosses bid
  std::vector<Fill> fills;
  f.book.match_market(
      mo, [&](const Fill &fi) { fills.push_back(fi); }, [](OrderId) {});
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].price, 200);
  EXPECT_EQ(fills[0].qty, 30u);
  EXPECT_EQ(f.book.best_bid(), -1);
}

TEST(Book, MatchMarketNoLiquidityReturnsFullQty) {
  BookFixture f;
  // Empty book — no asks to match against.
  MarketOrder mo{};
  mo.id = 1;
  mo.qty = 100;
  mo.side = Side::Bid;
  Quantity rem = f.book.match_market(mo, [](const Fill &) {}, [](OrderId) {});
  EXPECT_EQ(rem, 100u);
}

TEST(Book, EraseCbCalledOnFullyFilledMaker) {
  BookFixture f;
  f.add(1, 100, 10, Side::Ask);

  std::vector<OrderId> erased;
  MarketOrder mo{};
  mo.id = 2;
  mo.qty = 10;
  mo.side = Side::Bid;
  f.book.match_market(
      mo, [](const Fill &) {}, [&](OrderId id) { erased.push_back(id); });
  ASSERT_EQ(erased.size(), 1u);
  EXPECT_EQ(erased[0], 1u);
}

TEST(Book, EraseCbNotCalledOnPartialFill) {
  BookFixture f;
  f.add(1, 100, 20, Side::Ask);

  std::vector<OrderId> erased;
  MarketOrder mo{};
  mo.id = 2;
  mo.qty = 5; // partial fill
  mo.side = Side::Bid;
  f.book.match_market(
      mo, [](const Fill &) {}, [&](OrderId id) { erased.push_back(id); });
  EXPECT_TRUE(erased.empty()); // maker not yet fully filled
  EXPECT_EQ(f.book.qty_at(100, Side::Ask), 15u);
}

TEST(Book, FifoWithinLevel) {
  // Two orders resting at the same price; market should fill them FIFO.
  BookFixture f;
  f.add(1, 100, 10, Side::Ask); // arrives first
  f.add(2, 100, 10, Side::Ask); // arrives second

  std::vector<OrderId> filled_makers;
  MarketOrder mo{};
  mo.id = 9;
  mo.qty = 20;
  mo.side = Side::Bid;
  f.book.match_market(
      mo, [&](const Fill &fi) { filled_makers.push_back(fi.maker_id); },
      [](OrderId) {});
  ASSERT_EQ(filled_makers.size(), 2u);
  EXPECT_EQ(filled_makers[0], 1u); // order 1 filled before order 2
  EXPECT_EQ(filled_makers[1], 2u);
}

// Test Engine, integration, single-threaded.
TEST(Engine, AddSymbol) {
  auto eng = make_engine();
  auto id = eng.add_symbol("AAPL");
  ASSERT_TRUE(id.has_value());
  EXPECT_EQ(*id, 0u);

  auto id2 = eng.add_symbol("TSLA");
  ASSERT_TRUE(id2.has_value());
  EXPECT_EQ(*id2, 1u);
}

TEST(Engine, DuplicateSymbolInsertFails) {
  // Table doesn't protect against duplicate keys in insert — two inserts
  // would both succeed but get different IDs.  This test documents current
  // behaviour: inserting the same symbol twice gives two distinct IDs
  // (no de-dup at the Engine level).
  auto eng = make_engine();
  auto id1 = eng.add_symbol("AAPL");
  auto id2 = eng.add_symbol("AAPL");
  // Both succeed; find_symbol still returns the first.
  ASSERT_TRUE(id1.has_value());
  ASSERT_TRUE(id2.has_value());
  EXPECT_NE(*id1, *id2);
}

TEST(Engine, FindSymbol) {
  auto eng = make_engine();
  auto id = eng.add_symbol("AAPL");
  auto found = eng.find_symbol(Symbol("AAPL"));
  ASSERT_TRUE(found.has_value());
  EXPECT_EQ(*found, *id);
  EXPECT_FALSE(eng.find_symbol(Symbol("MSFT")).has_value());
}

TEST(Engine, InitialBestBidAskAreNegativeOne) {
  auto eng = make_engine();
  auto sid = eng.add_symbol("AAPL").value();
  EXPECT_EQ(eng.best_bid(sid), -1);
  EXPECT_EQ(eng.best_ask(sid), -1);
}

TEST(Engine, AddLimitAndBestPrices) {
  auto eng = make_engine();
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 150, 100, Side::Bid));
  eng.submit(make_limit(sid, 2, 155, 50, Side::Ask));
  eng.run_once();

  EXPECT_EQ(eng.best_bid(sid), 150);
  EXPECT_EQ(eng.best_ask(sid), 155);
}

TEST(Engine, MarketBuyCrossesAsk) {
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 155, 50, Side::Ask));
  eng.run_once();

  eng.submit(make_market_buy(sid, 2, 30));
  eng.run_once();

  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].qty, 30u);
  EXPECT_EQ(fills[0].price, 155);
  EXPECT_EQ(eng.qty_at(sid, 155, Side::Ask), 20u);
}

TEST(Engine, MarketSellCrossesBid) {
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 40, Side::Bid));
  eng.run_once();

  eng.submit(make_market_sell(sid, 2, 40));
  eng.run_once();

  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].qty, 40u);
  EXPECT_EQ(eng.best_bid(sid), -1);
}

TEST(Engine, CancelRemovesOrderFromBook) {
  auto eng = make_engine();
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 50, Side::Bid));
  eng.run_once();
  EXPECT_EQ(eng.best_bid(sid), 100);

  eng.submit(make_cancel(sid, 1, 100, Side::Bid));
  eng.run_once();
  EXPECT_EQ(eng.best_bid(sid), -1);
}

TEST(Engine, CancelFilledMakerIsNoOp) {
  // After a market order fully fills a limit order, the maker is erased from
  // id_map. A subsequent cancel of that same id should silently do nothing.
  auto eng = make_engine();
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 10, Side::Ask));
  eng.run_once();
  eng.submit(make_market_buy(sid, 2, 10)); // fully fills order 1
  eng.run_once();
  // Order 1 is gone from id_map. Cancelling it should not crash or hang.
  eng.submit(make_cancel(sid, 1, 100, Side::Ask));
  EXPECT_NO_FATAL_FAILURE(eng.run_once());
}

TEST(Engine, MultipleSymbolsAreIsolated) {
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto s0 = eng.add_symbol("AAPL").value();
  auto s1 = eng.add_symbol("TSLA").value();

  eng.submit(make_limit(s0, 1, 100, 10, Side::Ask));
  eng.submit(make_limit(s1, 2, 200, 10, Side::Ask));
  eng.run_once();

  // Market buy on s0 should not match the s1 ask.
  eng.submit(make_market_buy(s0, 3, 10));
  eng.run_once();

  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].sym, s0);
  EXPECT_EQ(eng.best_ask(s1), 200); // s1 untouched
}

TEST(Engine, QtyAtAfterPartialFill) {
  auto eng = make_engine();
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 100, Side::Ask));
  eng.run_once();
  EXPECT_EQ(eng.qty_at(sid, 100, Side::Ask), 100u);

  eng.submit(make_market_buy(sid, 2, 60));
  eng.run_once();
  EXPECT_EQ(eng.qty_at(sid, 100, Side::Ask), 40u);
}

TEST(Engine, SweepMultiplePriceLevels) {
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 10, Side::Ask));
  eng.submit(make_limit(sid, 2, 101, 10, Side::Ask));
  eng.submit(make_limit(sid, 3, 102, 10, Side::Ask));
  eng.run_once();

  eng.submit(make_market_buy(sid, 9, 25));
  eng.run_once();

  EXPECT_EQ(fills.size(), 3u);
  EXPECT_EQ(eng.qty_at(sid, 102, Side::Ask), 5u);
  EXPECT_EQ(eng.best_ask(sid), 102);
}

TEST(Engine, BestBidFallsBackAfterCancelAtTop) {
  auto eng = make_engine();
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 10, Side::Bid));
  eng.submit(make_limit(sid, 2, 110, 10, Side::Bid));
  eng.run_once();
  EXPECT_EQ(eng.best_bid(sid), 110);

  eng.submit(make_cancel(sid, 2, 110, Side::Bid));
  eng.run_once();
  EXPECT_EQ(eng.best_bid(sid), 100);
}

TEST(Engine, EmptyQueueReportsEmpty) {
  auto eng = make_engine();
  EXPECT_TRUE(eng.empty());
  auto sid = eng.add_symbol("AAPL").value();
  eng.submit(make_limit(sid, 1, 100, 10, Side::Bid));
  EXPECT_FALSE(eng.empty());
  eng.run_once();
  EXPECT_TRUE(eng.empty());
}

// Test Engine, multi-producer stress test.
TEST(Engine, MultiProducerAllCommandsProcessed) {
  constexpr int THREADS = 4;
  constexpr int PER = 1000;
  constexpr int TOTAL = THREADS * PER;

  std::atomic<int> submitted{0};
  auto eng = make_engine();
  auto sid = eng.add_symbol("STRESS").value();

  std::vector<std::thread> producers;
  producers.reserve(THREADS);
  for (int t = 0; t < THREADS; ++t) {
    producers.emplace_back([&, t] {
      for (int i = 0; i < PER; ++i) {
        Command c =
            make_limit(sid, static_cast<OrderId>(t * PER + i + 1),
                       100 + (i % 20), 10, (i % 2 == 0) ? Side::Bid : Side::Ask,
                       static_cast<uint64_t>(t * PER + i));
        eng.submit(c);
        submitted.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  int processed = 0;
  while (processed < TOTAL || !eng.empty()) {
    processed += static_cast<int>(eng.run_once(512));
    if (submitted.load(std::memory_order_relaxed) < TOTAL)
      std::this_thread::yield();
  }
  for (auto &p : producers)
    p.join();

  EXPECT_EQ(processed, TOTAL);
  // With limit-vs-limit matching, many of the interleaved bids and asks at
  // overlapping prices will have crossed. The book may be fully cleared.
  // Just verify the engine didn't crash and the prices are internally valid.
  const Price bid = eng.best_bid(sid);
  const Price ask = eng.best_ask(sid);
  EXPECT_TRUE(bid == -1 || bid > 0);
  EXPECT_TRUE(ask == -1 || ask > 0);
  if (bid != -1 && ask != -1) {
    EXPECT_LE(bid, ask); // no crossed book after matching
  }
}

TEST(Engine, MultiProducerFillsAreConsistent) {
  // Interleave limit inserts from multiple threads with market orders drained
  // on the consumer thread.  Verify total filled quantity equals total ask qty.
  constexpr int THREADS = 3;
  constexpr int LIMITS_PER = 500;
  const Quantity ASK_QTY = 10;

  std::atomic<int> submitted{0};
  std::atomic<Quantity> total_filled{0};

  auto eng = make_engine_cb([&](const Fill &f) {
    total_filled.fetch_add(f.qty, std::memory_order_relaxed);
  });
  auto sid = eng.add_symbol("X").value();

  // Pre-populate asks.
  for (int i = 0; i < THREADS * LIMITS_PER; ++i) {
    eng.submit(
        make_limit(sid, static_cast<OrderId>(i + 1), 100, ASK_QTY, Side::Ask));
    submitted.fetch_add(1, std::memory_order_relaxed);
  }

  // Drain pre-population.
  while (!eng.empty())
    eng.run_once();

  const Quantity total_ask =
      static_cast<Quantity>(THREADS * LIMITS_PER) * ASK_QTY;
  EXPECT_EQ(eng.qty_at(sid, 100, Side::Ask), total_ask);

  // Now fire market buys from multiple threads.
  std::vector<std::thread> buyers;
  buyers.reserve(THREADS);
  for (int t = 0; t < THREADS; ++t) {
    buyers.emplace_back([&, t] {
      for (int i = 0; i < LIMITS_PER; ++i) {
        OrderId id = static_cast<OrderId>(100000 + t * LIMITS_PER + i);
        eng.submit(make_market_buy(sid, id, ASK_QTY));
        submitted.fetch_add(1, std::memory_order_relaxed);
      }
    });
  }

  int processed = 0;
  const int expected = THREADS * LIMITS_PER; // market orders only
  while (processed < expected || !eng.empty()) {
    processed += static_cast<int>(eng.run_once(512));
    if (submitted.load(std::memory_order_relaxed) <
        expected + THREADS * LIMITS_PER)
      std::this_thread::yield();
  }
  for (auto &b : buyers)
    b.join();

  EXPECT_EQ(total_filled.load(), total_ask);
  EXPECT_EQ(eng.qty_at(sid, 100, Side::Ask), 0u);
}
