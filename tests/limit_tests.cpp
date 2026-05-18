#include <arena.hpp>
#include <book.hpp>
#include <engine.hpp>
#include <gtest/gtest.h>
#include <types.hpp>
#include <vector>

// Helpers.
static Command make_limit(SymbolId sym, OrderId id, Price px, Quantity qty,
                          Side side, uint64_t ts = 0) {
  Command c{};
  c.type = CmdType::AddLimit;
  c.sym = sym;
  c.limit = {id, px, qty, 0, side, sym, ts};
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

// Book::match_limit unit tests (bypass engine/MPSC).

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

TEST(MatchLimit, BidCrossesAsk) {
  BookFixture f;
  f.add(1, 100, 10, Side::Ask); // resting ask at 100

  MarketOrder mo{};
  mo.id = 9;
  mo.qty = 10;
  mo.side = Side::Bid;

  std::vector<Fill> fills;
  Quantity rem = f.book.match_limit(
      mo, /*limit_px=*/105, [&](const Fill &fi) { fills.push_back(fi); },
      [](OrderId) {});
  EXPECT_EQ(rem, 0u);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].price, 100);
  EXPECT_EQ(fills[0].qty, 10u);
}

TEST(MatchLimit, AskCrossesBid) {
  BookFixture f;
  f.add(1, 200, 20, Side::Bid); // resting bid at 200

  MarketOrder mo{};
  mo.id = 9;
  mo.qty = 20;
  mo.side = Side::Ask;

  std::vector<Fill> fills;
  Quantity rem = f.book.match_limit(
      mo, /*limit_px=*/195, [&](const Fill &fi) { fills.push_back(fi); },
      [](OrderId) {});
  EXPECT_EQ(rem, 0u);
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].price, 200);
}

TEST(MatchLimit, PriceConstraintPreventsOvercross) {
  // Ask at 110 is above the bid limit of 105: should NOT match.
  BookFixture f;
  f.add(1, 110, 10, Side::Ask);

  MarketOrder mo{};
  mo.id = 9;
  mo.qty = 10;
  mo.side = Side::Bid;

  std::vector<Fill> fills;
  Quantity rem = f.book.match_limit(
      mo, /*limit_px=*/105, [&](const Fill &fi) { fills.push_back(fi); },
      [](OrderId) {});
  EXPECT_EQ(rem, 10u); // nothing matched
  EXPECT_TRUE(fills.empty());
  EXPECT_EQ(f.book.qty_at(110, Side::Ask), 10u); // ask survives
}

TEST(MatchLimit, PartialCrossLeavesRemainder) {
  BookFixture f;
  f.add(1, 100, 5, Side::Ask); // only 5 available at 100

  MarketOrder mo{};
  mo.id = 9;
  mo.qty = 10;
  mo.side = Side::Bid;

  std::vector<Fill> fills;
  Quantity rem = f.book.match_limit(
      mo, /*limit_px=*/105, [&](const Fill &fi) { fills.push_back(fi); },
      [](OrderId) {});
  EXPECT_EQ(rem, 5u); // 10 - 5 = 5 unfilled
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].qty, 5u);
}

TEST(MatchLimit, StopsAtFirstNonCrossingLevel) {
  // Asks at 100 (crosses bid@105) and 110 (does not cross).
  BookFixture f;
  f.add(1, 100, 5, Side::Ask);
  f.add(2, 110, 10, Side::Ask);

  MarketOrder mo{};
  mo.id = 9;
  mo.qty = 20;
  mo.side = Side::Bid;

  std::vector<Fill> fills;
  Quantity rem = f.book.match_limit(
      mo, /*limit_px=*/105, [&](const Fill &fi) { fills.push_back(fi); },
      [](OrderId) {});
  EXPECT_EQ(rem, 15u); // only 5 matched (from ask@100)
  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].price, 100);
  EXPECT_EQ(f.book.qty_at(110, Side::Ask), 10u); // ask@110 survives
}

// Engine integration tests (AddLimit triggering limit-vs-limit).

static Engine<> make_engine(std::vector<Fill> *out = nullptr) {
  return Engine<>([out](const Fill &f) {
    if (out)
      out->push_back(f);
  });
}

TEST(LimitVsLimit, IncomingBidCrossesRestingAsk) {
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto sid = eng.add_symbol("AAPL").value();

  // Rest an ask at 100.
  eng.submit(make_limit(sid, 1, 100, 10, Side::Ask));
  eng.run_once();
  EXPECT_EQ(eng.best_ask(sid), 100);

  // New bid at 105 should cross the ask at 100.
  eng.submit(make_limit(sid, 2, 105, 10, Side::Bid));
  eng.run_once();

  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].price, 100); // fills at maker price
  EXPECT_EQ(fills[0].qty, 10u);
  EXPECT_EQ(fills[0].maker_id, 1u);
  EXPECT_EQ(fills[0].taker_id, 2u);
  EXPECT_EQ(eng.best_ask(sid), -1); // ask consumed
  EXPECT_EQ(eng.best_bid(sid), -1); // bid also fully consumed
}

TEST(LimitVsLimit, IncomingAskCrossesRestingBid) {
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 200, 15, Side::Bid));
  eng.run_once();

  eng.submit(make_limit(sid, 2, 195, 15, Side::Ask));
  eng.run_once();

  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].price, 200); // maker price
  EXPECT_EQ(fills[0].qty, 15u);
  EXPECT_EQ(eng.best_bid(sid), -1);
  EXPECT_EQ(eng.best_ask(sid), -1);
}

TEST(LimitVsLimit, NoCrossWhenSpreadIsPositive) {
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 10, Side::Ask));
  eng.submit(make_limit(sid, 2, 95, 10, Side::Bid)); // bid < ask: no cross
  eng.run_once();

  EXPECT_TRUE(fills.empty());
  EXPECT_EQ(eng.best_ask(sid), 100);
  EXPECT_EQ(eng.best_bid(sid), 95);
}

TEST(LimitVsLimit, PartialCrossLeavesRemaindersOnBothSides) {
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 5, Side::Ask)); // only 5 available
  eng.run_once();

  eng.submit(make_limit(sid, 2, 105, 10, Side::Bid)); // wants 10
  eng.run_once();

  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].qty, 5u);
  EXPECT_EQ(eng.best_ask(sid), -1);  // ask fully consumed
  EXPECT_EQ(eng.best_bid(sid), 105); // bid has 5 remaining
  EXPECT_EQ(eng.qty_at(sid, 105, Side::Bid), 5u);
}

TEST(LimitVsLimit, IncomingOrderSweepsMultipleLevels) {
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 98, 10, Side::Ask));
  eng.submit(make_limit(sid, 2, 99, 10, Side::Ask));
  eng.submit(make_limit(sid, 3, 100, 10, Side::Ask));
  eng.run_once();

  // Bid at 100 should sweep all three ask levels.
  eng.submit(make_limit(sid, 4, 100, 30, Side::Bid));
  eng.run_once();

  ASSERT_EQ(fills.size(), 3u);
  EXPECT_EQ(fills[0].price, 98);
  EXPECT_EQ(fills[1].price, 99);
  EXPECT_EQ(fills[2].price, 100);
  EXPECT_EQ(eng.best_ask(sid), -1);
  EXPECT_EQ(eng.best_bid(sid), -1);
}

TEST(LimitVsLimit, PriceBoundaryRespected) {
  // Bid at 99 should NOT cross ask at 100.
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 10, Side::Ask));
  eng.run_once();

  eng.submit(make_limit(sid, 2, 99, 10, Side::Bid));
  eng.run_once();

  EXPECT_TRUE(fills.empty());
  EXPECT_EQ(eng.best_ask(sid), 100);
  EXPECT_EQ(eng.best_bid(sid), 99);
}

TEST(LimitVsLimit, FullyFilledTakerNotAddedToBook) {
  std::vector<Fill> fills;
  auto eng = make_engine(&fills);
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 20, Side::Ask));
  eng.run_once();

  // Bid exactly matches the ask: both should be consumed.
  eng.submit(make_limit(sid, 2, 100, 20, Side::Bid));
  eng.run_once();

  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].qty, 20u);
  EXPECT_EQ(eng.best_bid(sid), -1); // taker was NOT added to book
  EXPECT_EQ(eng.best_ask(sid), -1);
}

TEST(LimitVsLimit, CancelAfterPartialCrossReducesBookQty) {
  auto eng = make_engine();
  auto sid = eng.add_symbol("AAPL").value();

  eng.submit(make_limit(sid, 1, 100, 5, Side::Ask));
  eng.run_once();

  // Bid for 20, only 5 matches: 15 rests at 105.
  eng.submit(make_limit(sid, 2, 105, 20, Side::Bid));
  eng.run_once();

  EXPECT_EQ(eng.qty_at(sid, 105, Side::Bid), 15u);

  // Cancel the resting remainder.
  eng.submit(make_cancel(sid, 2, 105, Side::Bid));
  eng.run_once();

  EXPECT_EQ(eng.best_bid(sid), -1);
}
