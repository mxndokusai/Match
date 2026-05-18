#pragma once

#include <concepts.hpp>
#include <coroutine>
#include <types.hpp>

// ExecutionPolicy implementations.
//
// All three satisfy SyncExecutionPolicy (return void). The optional
// AsyncImmediate wrapper at the bottom turns any sync policy into an async one
// (returns an awaitable that does the work in await_suspend and immediately
// resumes the caller).

// Identity policy: never rejects, never clamps. Should compile to a no-op.
struct NoopExecutionPolicy {
  void operator()(ExecutionDecision &) const noexcept {}
};
static_assert(SyncExecutionPolicy<NoopExecutionPolicy>);

// Cap fill quantity at max_qty. Use for per-trade size limits or to
// model exchange-imposed lot caps.
struct MaxFillSizePolicy {
  Quantity max_qty;
  void operator()(ExecutionDecision &d) const noexcept {
    if (d.qty > max_qty)
      d.qty = max_qty;
  }
};
static_assert(SyncExecutionPolicy<MaxFillSizePolicy>);

// Self-trade prevention: reject a fill if the maker and taker share the
// same participant id. Real exchanges look this up via a side table from
// order id -> account; for the demo we encode the participant in the high
// bits of the order id.
struct SelfTradePreventionPolicy {
  // High 16 bits of the order id are the participant id in this demo.
  static constexpr uint64_t PARTICIPANT_SHIFT = 48;
  static uint16_t participant_of(OrderId id) noexcept {
    return static_cast<uint16_t>(id >> PARTICIPANT_SHIFT);
  }
  void operator()(ExecutionDecision &d) const noexcept {
    if (participant_of(d.maker_id) == participant_of(d.taker_id))
      d.rejected = true;
  }
};
static_assert(SyncExecutionPolicy<SelfTradePreventionPolicy>);

// AsyncImmediate<F>: wraps a sync callable into an awaitable. The work is
// done in await_suspend; await_ready returns false so the suspend point
// happens; await_suspend immediately resumes the caller. This is a
// degenerate async - the suspend/resume pair compiles down to a function
// call - but it lets the same matching coroutine accept truly async
// policies (e.g. one that posts to a risk service and resumes via callback)
// without changing the matching loop.
//
// TODO: for a real async policy, replace the await_suspend body with one that
// does not resume immediately - it stores the handle and resumes it later when
// the async work completes.
template <typename Sync> struct AsyncImmediate {
  Sync inner;

  struct Awaitable {
    Sync &inner;
    ExecutionDecision &d;
    bool await_ready() const noexcept { return false; }
    void await_suspend(std::coroutine_handle<> h) noexcept {
      inner(d);
      h.resume();
    }
    void await_resume() const noexcept {}
  };

  Awaitable operator()(ExecutionDecision &d) noexcept {
    return Awaitable{inner, d};
  }
};
// AsyncImmediate<NoopExecutionPolicy> satisfies the async concept.
static_assert(AsyncExecutionPolicy<AsyncImmediate<NoopExecutionPolicy>>);
