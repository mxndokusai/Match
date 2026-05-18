# Match

Low-latency order book and matching engine in C++20. Three threads: an io_uring gateway, a single-threaded matching engine, and a stats reader. The MPSC queue is the only synchronisation boundary between producers and the engine; seqlocks are the only path for readers to observe book state.

## Architecture

```
  exchange (mock client)
       │ TCP / FIX 4.4
       ▼
  ┌─────────────────────┐
  │  IoUringGateway     │  IORING_OP_ACCEPT + IORING_OP_RECV, one ring
  │  (io_uring_session) │  FixInboundCodec zero-copy field walk
  └──────────┬──────────┘
             │ Command  (wait-free MPSC push)
             ▼
  ┌─────────────────────┐
  │  Engine thread      │  TypedEngine<lambda> - fill callback inlines
  │  (engine.hpp)       │  Arena + Book + FlatHashMap, no malloc on hot path
  └──────────┬──────────┘
             │ seqlock store (TopOfBook) after each mutation
             ▼
  ┌─────────────────────┐
  │  Stats thread       │  seqlock.load() - no book access, no lock
  └─────────────────────┘
```

## Notes

- **io_uring gateway** - a single ring handles accept and all recv I/O. One `io_uring_submit` per batch of CQEs, versus two syscalls per message on the epoll path.
- **TypedEngine<FillCb>** - fill callback is a concrete template parameter; inlines completely. `Engine<>` alias uses `std::function` and is kept for tests only.
- **MPSC** - Disruptor-style sequence-barrier ring. Producers claim slots via wait-free `fetch_add`; consumer spins on `slot.seq`. Both head and tail are `alignas(64)` to prevent false sharing.
- **Arena** - 1M `LimitOrder` slots pre-allocated at startup, threaded into a free list through `LimitOrder::next`. O(1) alloc/free, zero `malloc` on the matching path.
- **Book** - flat `std::array<PriceLevel, MaxTicks>` indexed by tick number. O(1) price lookup, 2–6× faster than `std::map` on point operations. Each `PriceLevel` is an intrusive doubly-linked FIFO; cancel is O(1) unlink.
- **Limit-vs-limit matching** - incoming limit orders pre-match against the opposite side (via `Book::match_limit`) before resting. Stops as soon as the maker's best price no longer crosses the taker's limit.
- **FlatHashMap** - open-addressed cancel index (`OrderId → LimitOrder*`). Each `Slot` is `alignas(64)`, fitting key + value + hash in one cache line. Fibonacci hash (`id × 11400714819323198485`) for better bucket dispersion.
- **Seqlock** - writer (matching thread only) bumps an even→odd→even sequence around a `data_` copy. Readers retry if `seq` is odd or changes across the copy. `alignas(64)` on both `seq_` and `data_` prevents the reader from sharing a line with the writer.
- **SPSC logger** - engine drops log events onto a lock-free ring; a background thread drains and formats them via `std::visit`. Hot path never blocks; the ring silently drops on full.
- **Symbol** - 8-byte value type compared as `uint64_t`; fits in a register, no heap.
- **CRTP `OrderBase<Derived>`** - zero-vtable `format()` hidden friend; `Derived::log()` dispatched at compile time.
- **Zero-copy FIX parsing** - `FixInboundCodec` walks fields as `string_view` into the live `RecvBuffer`; no per-message allocation.
- **No exceptions, no RTTI** - enforced by `-fno-exceptions -fno-rtti`.

## Build

```bash
# Build.
cmake -B build -S . && cmake --build build -j

# Test.
ctest --test-dir build --output-on-failure

# Demo.
./build/main --port 9999
./build/exchange --port 9999 --count 100000 --rate 50000

# Bench.
./build/bench/bench_engine
./build/bench/bench_gateway
```
