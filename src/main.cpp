#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <engine.hpp>
#include <fix_codec.hpp>
#include <io_uring_session.hpp>
#include <logger.hpp>
#include <pinned_thread.hpp>
#include <tcp_session.hpp>

// Matching Engine + Gateway.
// Usage: ./main [--port N] [--gw-cpu N] [--eng-cpu N] [--stats-cpu N]
//   --port       listen port     (default: 9999)
//   --gw-cpu     gateway CPU     (default: 1)
//   --eng-cpu    engine CPU      (default: 2)
//   --stats-cpu  stats CPU       (default: 0)
//
// Gateway thread - io_uring accept + recv (single ring, no per-recv syscall).
// Engine thread  - drains MPSC, runs matching, updates seqlocks.
// Main thread    - reads seqlock, prints ToB without directly touching book.
//
// Thread pinning reduces scheduler-induced jitter. If the requested CPU is
// unavailable (container, CI), PinnedThread logs a warning and continues.

static std::atomic<bool> g_stop{false};
static void handle_sig(int) { g_stop.store(true, std::memory_order_relaxed); }

int main(int argc, char **argv) {
  uint16_t port = 9999;
  int gw_cpu = 1;
  int eng_cpu = 2;
  int stats_cpu = 0;

  for (int i = 1; i + 1 < argc; ++i) {
    if (std::strcmp(argv[i], "--port") == 0)
      port = static_cast<uint16_t>(std::atoi(argv[i + 1]));
    else if (std::strcmp(argv[i], "--gw-cpu") == 0)
      gw_cpu = std::atoi(argv[i + 1]);
    else if (std::strcmp(argv[i], "--eng-cpu") == 0)
      eng_cpu = std::atoi(argv[i + 1]);
    else if (std::strcmp(argv[i], "--stats-cpu") == 0)
      stats_cpu = std::atoi(argv[i + 1]);
  }

  std::signal(SIGINT, handle_sig);
  std::signal(SIGTERM, handle_sig);

  Logger::instance().start();

  std::atomic<uint64_t> fill_count{0};
  auto on_fill = [&fill_count](const Fill &) noexcept {
    fill_count.fetch_add(1, std::memory_order_relaxed);
  };
  TypedEngine<decltype(on_fill)> eng(std::move(on_fill));
  const SymbolId sid = eng.add_symbol("AAPL").value();

  exchange::IoUringGateway gw;
  if (!gw.listen(port)) {
    std::fprintf(stderr, "Failed to listen on port %u\n", port);
    return 1;
  }
  std::printf("Engine listening on :%u  (AAPL id=%u)  "
              "cpus: gw=%d eng=%d stats=%d\n",
              port, (unsigned)sid, gw_cpu, eng_cpu, stats_cpu);

  gw.set_command_sink([&](uint64_t, const Command &cmd) { eng.submit(cmd); });
  gw.set_session_factory(
      [](uint64_t id, int fd) -> std::unique_ptr<exchange::Session> {
        return std::make_unique<exchange::TcpSession>(
            id, fd, std::make_unique<exchange::FixInboundCodec>());
      });

  // Gateway thread: pinned to gw_cpu, runs io_uring loop.
  PinnedThread gw_thread(gw_cpu, [&] { gw.run(); });

  // Engine thread: pinned to eng_cpu, drains MPSC + updates seqlocks.
  PinnedThread eng_thread(eng_cpu, [&] {
    while (!g_stop.load(std::memory_order_relaxed)) {
      if (eng.run_once(512) == 0)
        std::this_thread::yield();
    }
    while (eng.run_once(512) > 0) // drain residual
      ;
  });

  // Stats loop on main thread, pinned to stats_cpu.
  // Reads seqlock, no book access, no lock, no MPSC round-trip.
  PinnedThread::pin_self(stats_cpu);
  uint64_t last_fills = 0;
  while (!g_stop.load(std::memory_order_relaxed)) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const uint64_t cur = fill_count.load(std::memory_order_relaxed);
    const TopOfBook tob = eng.tob(sid).load(); // seqlock read
    std::printf(
        "fills/s=%-8llu  bid=%-8lld  ask=%-8lld  bid_qty=%-6u  ask_qty=%-6u\n",
        (unsigned long long)(cur - last_fills), (long long)tob.best_bid,
        (long long)tob.best_ask, tob.bid_qty, tob.ask_qty);
    last_fills = cur;
  }

  gw.stop();
  gw_thread.join();
  eng_thread.join();
  Logger::instance().stop();
  return 0;
}
