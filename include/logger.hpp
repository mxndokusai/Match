#pragma once

#include <atomic>
#include <chrono>
#include <constants.hpp>
#include <cstdio>
#include <ctime>
#include <spsc.hpp>
#include <thread>
#include <types.hpp>
#include <variant>

struct AddEvent {
  OrderId id;
  SymbolId sym;
  Price price;
  Quantity qty;
  Side side;
  uint64_t ts_ns;
};

struct CancelEvent {
  OrderId id;
  SymbolId sym;
  uint64_t ts_ns;
};

struct FillEvent {
  OrderId maker_id;
  OrderId taker_id;
  SymbolId sym;
  Price price;
  Quantity qty;
  uint64_t ts_ns;
};

// Stack-allocated variant holding one log event.
using LogEvent = std::variant<AddEvent, CancelEvent, FillEvent>;

// Singleton proxy logger.
class Logger {
public:
  static Logger &instance() noexcept {
    static Logger inst;
    return inst;
  }

  Logger(const Logger &) = delete;
  Logger &operator=(const Logger &) = delete;

  template <typename Event> static void log(Event &&ev) noexcept {
    // Constexpr checks if logging is enabled at compile time.
    if constexpr (ENABLE_LOGGING) {
      instance().ring_.try_push(LogEvent{std::forward<Event>(ev)});
    }
  }

  void start() {
    if constexpr (!ENABLE_LOGGING)
      return;
    running_.store(true, std::memory_order_release);
    thread_ = std::thread([this] { run(); });
  }

  void stop() {
    if constexpr (!ENABLE_LOGGING)
      return;
    running_.store(false, std::memory_order_release);
    if (thread_.joinable())
      thread_.join();
  }

  ~Logger() { stop(); }

private:
  Logger() = default;

  void run() {
    LogEvent ev;
    while (running_.load(std::memory_order_acquire) || !ring_.empty()) {
      // Brief yield on empty ring.
      if (auto *front = ring_.front()) {
        ev = std::move(*front);
        ring_.pop();
        format(ev);
      } else {
        // Logger latency is not on the critical path.
        std::this_thread::yield();
      }
    }
    // Drain events.
    while (auto *front = ring_.front()) {
      ev = std::move(*front);
      ring_.pop();
      format(ev);
    }
  }

  static void format(const LogEvent &ev) noexcept {
    // Timestamp.
    const auto now = std::chrono::system_clock::now();
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(
                        now.time_since_epoch())
                        .count();

    // Happens off hot path.
    std::visit(
        [us](const auto &e) {
          using T = std::decay_t<decltype(e)>;

          if constexpr (std::is_same_v<T, AddEvent>) {
            std::printf(
                "[%lld us] ADD    id=%-10llu sym=%u side=%s px=%-8lld qty=%u\n",
                (long long)us, (unsigned long long)e.id, (unsigned)e.sym,
                e.side == Side::Bid ? "BID" : "ASK", (long long)e.price,
                (unsigned)e.qty);

          } else if constexpr (std::is_same_v<T, CancelEvent>) {
            std::printf("[%lld us] CANCEL id=%-10llu sym=%u\n", (long long)us,
                        (unsigned long long)e.id, (unsigned)e.sym);

          } else if constexpr (std::is_same_v<T, FillEvent>) {
            std::printf("[%lld us] FILL   maker=%-8llu taker=%-8llu sym=%u "
                        "px=%-8lld qty=%u\n",
                        (long long)us, (unsigned long long)e.maker_id,
                        (unsigned long long)e.taker_id, (unsigned)e.sym,
                        (long long)e.price, (unsigned)e.qty);
          }
        },
        ev);
  }

  Spsc<LogEvent, 1 << 10> ring_{};
  std::atomic<bool> running_{false};
  std::thread thread_;
};
