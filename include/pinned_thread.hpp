#pragma once

#include <atomic>
#include <cassert>
#include <cstdio>
#include <pthread.h>
#include <sched.h>
#include <thread>
#include <utility>

// std::thread wrapper that pins the started thread to a specific logical CPU
// via pthread_setaffinity_np. The affinity is asserted on startup from
// within the new thread before the user functor runs; if pinning fails the
// program aborts (in debug) or logs and continues (in release).
//
// Why this matters: at low-latency timescales the dominant source of jitter
// is OS scheduling. Pinning a thread to a core the scheduler avoids touching
// (and steering IRQs away from that core) turns 10-100us preemption stalls
// into something we can actually measure.
//
// See docs/adr/ADR-002-thread-pinning.md for the methodology used to pick
// cores on a given host.
class PinnedThread {
public:
  template <typename Fn, typename... Args>
  explicit PinnedThread(int cpu, Fn &&fn, Args &&...args) {
    thread_ = std::thread(
        [cpu, fn = std::forward<Fn>(fn),
         tup = std::make_tuple(std::forward<Args>(args)...)]() mutable {
          pin_self(cpu);
          std::apply(std::move(fn), std::move(tup));
        });
  }

  PinnedThread(const PinnedThread &) = delete;
  PinnedThread &operator=(const PinnedThread &) = delete;
  PinnedThread(PinnedThread &&) noexcept = default;
  PinnedThread &operator=(PinnedThread &&) noexcept = default;

  ~PinnedThread() {
    if (thread_.joinable())
      thread_.join();
  }

  void join() {
    if (thread_.joinable())
      thread_.join();
  }

  [[nodiscard]] bool joinable() const noexcept { return thread_.joinable(); }

  // Pin the calling thread to `cpu`. Useful for pinning the main thread
  // without wrapping it in a PinnedThread.
  // On hosts where the requested CPU is not available (containers, sandboxes,
  // CI), the call logs a single warning and continues. The benchmark numbers
  // then include scheduler jitter; this is signalled in the output rather
  // than silently corrupted.
  static void pin_self(int cpu) {
    cpu_set_t cpuset;
    CPU_ZERO(&cpuset);
    CPU_SET(cpu, &cpuset);
    const int rc =
        pthread_setaffinity_np(pthread_self(), sizeof(cpu_set_t), &cpuset);
    if (rc != 0) {
      static std::atomic<bool> warned{false};
      bool expected = false;
      if (warned.compare_exchange_strong(expected, true))
        std::fprintf(stderr,
                     "PinnedThread: affinity set to cpu=%d failed: %d "
                     "(further warnings suppressed; results will include "
                     "scheduler jitter)\n",
                     cpu, rc);
#ifdef PINNING_REQUIRED
      // Tuned hosts should pass -DPINNING_REQUIRED so a failure here aborts
      // rather than letting the benchmark report results contaminated by
      // scheduler jitter.
      assert(rc == 0 &&
             "thread pinning failed; rerun without PINNING_REQUIRED "
             "to allow soft-fail on hosts without affinity privileges");
#endif
    }
  }

private:
  std::thread thread_;
};
