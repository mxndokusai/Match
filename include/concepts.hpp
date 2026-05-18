#pragma once

#include <concepts>
#include <coroutine>
#include <type_traits>
#include <types.hpp>

// Concepts for order book API.

// Satisfy OrderConcept by carrying fields the engine reads during matching.
template <typename T>
concept OrderConcept = requires(T &o) {
  { o.id } -> std::convertible_to<OrderId>;
  { o.qty } -> std::convertible_to<Quantity>;
  { o.filled } -> std::convertible_to<Quantity>;
  { o.side } -> std::convertible_to<Side>;
  { o.sym } -> std::convertible_to<SymbolId>;
  { o.remaining() } -> std::convertible_to<Quantity>;
  { o.is_filled() } -> std::convertible_to<bool>;
};

// Anything callable with a Fill.
template <typename T>
concept FillCallbackConcept = requires(T &cb, const Fill &f) {
  { cb(f) };
};

// Called with an OrderId when a maker is fully filled, so the caller can drop
// it from any external indexes (cancel map).
template <typename T>
concept EraseCallbackConcept = requires(T &cb, OrderId id) {
  { cb(id) };
};

// ExecutionPolicy.
// Callable invoked once per pending fill, before the fill is committed.
// May mutate the fill (reduce quantity) or signal rejection.
//
// Sync: returns void. Called inline, matching loop continues.
// Async: returns an Awaitable. Matching coroutine co_awaits it before
// committing the fill.
//
// ExecutionDecision.
// In/out parameter that policy reads and writes. Holds a fill in flight, the
// policy can clamp qty or reject it outright.
struct ExecutionDecision {
  OrderId maker_id;
  OrderId taker_id;
  SymbolId sym;
  Price price;
  Quantity qty;
  bool rejected = false;
};

template <typename T>
concept SyncExecutionPolicy = requires(T &p, ExecutionDecision &d) {
  { p(d) } -> std::same_as<void>;
};

// Detects anything with await_ready/suspend/resume (coroutine awaitable).
template <typename T>
concept AwaitableConcept = requires(T &a, std::coroutine_handle<> h) {
  { a.await_ready() } -> std::convertible_to<bool>;
  { a.await_suspend(h) };
  { a.await_resume() };
};

template <typename T>
concept AsyncExecutionPolicy = requires(T &p, ExecutionDecision &d) {
  { p(d) } -> AwaitableConcept;
};

// A policy is valid if it is sync OR async.
// Used as constraint on matching coroutine's template parameter.
template <typename T>
concept ExecutionPolicyConcept =
    SyncExecutionPolicy<T> || AsyncExecutionPolicy<T>;
