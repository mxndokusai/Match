#include <arena.hpp>
#include <book.hpp>
#include <concepts.hpp>
#include <execution_policy.hpp>
#include <generator.hpp>
#include <gtest/gtest.h>
#include <types.hpp>
#include <vector>

// Tests for coroutine matching path and execution policies.

namespace {

using BookT = Book<>;

LimitOrder *make_resting(Arena<> &a, OrderId id, Price px, Quantity qty,
                         Side s) {
  LimitOrder *o = a.alloc();
  *o = {};
  o->id = id;
  o->price = px;
  o->qty = qty;
  o->side = s;
  return o;
}

MarketOrder make_market(OrderId id, Quantity qty, Side s) {
  MarketOrder mo{};
  mo.id = id;
  mo.qty = qty;
  mo.side = s;
  return mo;
}

} // namespace

// Concept satisfaction checks. Will run at compile time.
TEST(Concepts, OrderTypesSatisfyConcept) {
  static_assert(OrderConcept<LimitOrder>);
  static_assert(OrderConcept<MarketOrder>);
  SUCCEED();
}

TEST(Concepts, PoliciesSatisfyConcept) {
  static_assert(SyncExecutionPolicy<NoopExecutionPolicy>);
  static_assert(SyncExecutionPolicy<MaxFillSizePolicy>);
  static_assert(SyncExecutionPolicy<SelfTradePreventionPolicy>);
  static_assert(AsyncExecutionPolicy<AsyncImmediate<NoopExecutionPolicy>>);
  static_assert(ExecutionPolicyConcept<NoopExecutionPolicy>);
  static_assert(ExecutionPolicyConcept<AsyncImmediate<MaxFillSizePolicy>>);
  SUCCEED();
}

// Coroutine matching with the noop policy must produce the same fills as the
// callback-based matcher.
TEST(MatchCoro, NoopPolicyMatchesCallbackBehavior) {
  Arena<> a;
  BookT book(0, a);
  (void)book.add_limit(make_resting(a, 1, 100, 10, Side::Ask));
  (void)book.add_limit(make_resting(a, 2, 100, 5, Side::Ask));

  MarketOrder mo = make_market(99, 12, Side::Bid);
  std::vector<Fill> fills;

  auto gen = book.match_market_co(&mo, NoopExecutionPolicy{}, [](OrderId) {});
  while (gen.next())
    fills.push_back(gen.value());

  ASSERT_EQ(fills.size(), 2u);
  EXPECT_EQ(fills[0].maker_id, 1u);
  EXPECT_EQ(fills[0].qty, 10u);
  EXPECT_EQ(fills[1].maker_id, 2u);
  EXPECT_EQ(fills[1].qty, 2u);
  EXPECT_EQ(mo.remaining(), 0u);
}

// MaxFillSizePolicy clamps the per-fill quantity. A 12-unit market order
// against a single 20-unit maker, with max_qty=4, should produce three
// fills of 4 each.
TEST(MatchCoro, MaxFillSizeClampsEachFill) {
  Arena<> a;
  BookT book(0, a);
  (void)book.add_limit(make_resting(a, 1, 100, 20, Side::Ask));

  MarketOrder mo = make_market(99, 12, Side::Bid);
  std::vector<Quantity> qtys;

  auto gen = book.match_market_co(&mo, MaxFillSizePolicy{4}, [](OrderId) {});
  while (gen.next())
    qtys.push_back(gen.value().qty);

  ASSERT_EQ(qtys.size(), 3u);
  EXPECT_EQ(qtys[0], 4u);
  EXPECT_EQ(qtys[1], 4u);
  EXPECT_EQ(qtys[2], 4u);
  EXPECT_EQ(mo.remaining(), 0u);
}

// SelfTradePreventionPolicy: maker and taker share participant -> rejected.
// Encode participant in high 16 bits of order id.
TEST(MatchCoro, SelfTradePreventionRejects) {
  Arena<> a;
  BookT book(0, a);
  constexpr uint64_t PART_A = 0x1ULL << 48;

  (void)book.add_limit(make_resting(a, PART_A | 1, 100, 10, Side::Ask));

  MarketOrder mo = make_market(PART_A | 99, 5, Side::Bid);
  std::vector<Fill> fills;

  auto gen =
      book.match_market_co(&mo, SelfTradePreventionPolicy{}, [](OrderId) {});
  while (gen.next())
    fills.push_back(gen.value());

  EXPECT_EQ(fills.size(), 0u);
  EXPECT_EQ(mo.remaining(), 5u); // nothing executed
  // Maker still resting.
  EXPECT_EQ(book.qty_at(100, Side::Ask), 10u);
}

// SelfTradePreventionPolicy: different participants -> fills normally.
TEST(MatchCoro, SelfTradePreventionAllowsDifferentParticipants) {
  Arena<> a;
  BookT book(0, a);
  constexpr uint64_t PART_A = 0x1ULL << 48;
  constexpr uint64_t PART_B = 0x2ULL << 48;

  (void)book.add_limit(make_resting(a, PART_A | 1, 100, 10, Side::Ask));

  MarketOrder mo = make_market(PART_B | 99, 5, Side::Bid);
  std::vector<Fill> fills;

  auto gen =
      book.match_market_co(&mo, SelfTradePreventionPolicy{}, [](OrderId) {});
  while (gen.next())
    fills.push_back(gen.value());

  ASSERT_EQ(fills.size(), 1u);
  EXPECT_EQ(fills[0].qty, 5u);
  EXPECT_EQ(mo.remaining(), 0u);
}

// AsyncImmediate<Policy>: the matching coroutine must compile and run
// against an async policy. Result should match the synchronous version.
TEST(MatchCoro, AsyncImmediatePolicyProducesSameFills) {
  Arena<> a;
  BookT book(0, a);
  (void)book.add_limit(make_resting(a, 1, 100, 20, Side::Ask));

  MarketOrder mo = make_market(99, 12, Side::Bid);
  std::vector<Quantity> qtys;

  AsyncImmediate<MaxFillSizePolicy> policy{MaxFillSizePolicy{4}};
  auto gen = book.match_market_co(&mo, std::move(policy), [](OrderId) {});
  while (gen.next())
    qtys.push_back(gen.value().qty);

  ASSERT_EQ(qtys.size(), 3u);
  EXPECT_EQ(qtys[0], 4u);
  EXPECT_EQ(qtys[1], 4u);
  EXPECT_EQ(qtys[2], 4u);
}

// Erase callback is invoked from inside the coroutine when a maker is
// fully filled.
TEST(MatchCoro, EraseCallbackFiresOnFullFill) {
  Arena<> a;
  BookT book(0, a);
  (void)book.add_limit(make_resting(a, 1, 100, 10, Side::Ask));

  MarketOrder mo = make_market(99, 10, Side::Bid);
  std::vector<OrderId> erased;

  auto gen =
      book.match_market_co(&mo, NoopExecutionPolicy{},
                           [&erased](OrderId id) { erased.push_back(id); });
  while (gen.next()) {
  }

  ASSERT_EQ(erased.size(), 1u);
  EXPECT_EQ(erased[0], 1u);
}
