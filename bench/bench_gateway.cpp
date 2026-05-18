#include <benchmark/benchmark.h>
#include <codec.hpp>
#include <cstdio>
#include <cstring>
#include <fix_codec.hpp>
#include <pinned_thread.hpp>
#include <session.hpp>
#include <vector>

// End-to-end decode benchmark: raw bytes → RecvBuffer → FixInboundCodec →
// Command. Measures decode throughput (msg/s) and bytes/s.
//
// Two benchmarks:
//
//

namespace {

constexpr int BENCH_CPU = 2;
constexpr int N_MESSAGES = 10'000;

// Build a single valid FIX 4.4 NewOrderSingle message.
static std::string make_fix_msg(uint64_t id, bool limit, int price, int qty,
                                char side) {
  std::string body;
  body.reserve(128);
  body += "35=D\x01"
          "49=BENCH\x01"
          "56=ENGINE\x01";
  body += "34=" + std::to_string(id) + "\x01";
  body += "11=" + std::to_string(id) + "\x01";
  body += "55=AAPL\x01";
  body += "54=";
  body += side;
  body += "\x01";
  body += "38=" + std::to_string(qty) + "\x01";
  if (limit) {
    body += "40=2\x01";
    body += "44=" + std::to_string(price) + "\x01";
  } else {
    body += "40=1\x01";
  }

  std::string msg = "8=FIX.4.4\x01"
                    "9=" +
                    std::to_string(body.size()) + "\x01" + body;
  uint32_t sum = 0;
  for (unsigned char c : msg)
    sum += c;
  char cs[8];
  std::snprintf(cs, sizeof(cs), "10=%03u\x01", sum & 0xFF);
  return msg + cs;
}

// Build N_MESSAGES FIX messages into a contiguous byte buffer.
static std::vector<std::byte> build_corpus() {
  std::vector<std::byte> out;
  out.reserve(N_MESSAGES * 128);
  for (int i = 0; i < N_MESSAGES; ++i) {
    bool limit = (i % 5) != 0; // 80% limit, 20% market
    int price = 95 + (i % 11);
    int qty = 1 + (i % 100);
    char side = (i & 1) ? '2' : '1';
    auto m =
        make_fix_msg(static_cast<uint64_t>(i + 1), limit, price, qty, side);
    for (char c : m)
      out.push_back(static_cast<std::byte>(c));
  }
  return out;
}

// BM_Decode_ZeroCopy.
// Feeds corpus bytes in chunks into RecvBuffer, calls parse_into.
// Field values are string values into the RecvBuffer, no per-message allocatio.
// Chunk range parameter simulates different TCP recv sizes, small chunks stress
// message-reassembly path.
void BM_Decode_ZeroCopy(benchmark::State &state) {
  PinnedThread::pin_self(BENCH_CPU);
  const std::size_t chunk = static_cast<std::size_t>(state.range(0));
  const auto corpus = build_corpus();

  exchange::FixInboundCodec codec;
  uint64_t n_cmds = 0;
  exchange::CommandSink sink = [&n_cmds](uint64_t, const Command &) {
    ++n_cmds;
  };

  for (auto _ : state) {
    exchange::RecvBuffer rx;
    std::size_t pos = 0;
    while (pos < corpus.size()) {
      std::byte *dst = rx.writable_ptr();
      const std::size_t avail =
          std::min({rx.writable_space(), chunk, corpus.size() - pos});
      std::memcpy(dst, corpus.data() + pos, avail);
      rx.advance_write(avail);
      pos += avail;
      auto r = codec.parse_into(1, rx.readable(), sink);
      rx.advance_read(r.bytes_consumed);
    }
    benchmark::ClobberMemory();
  }

  state.counters["msg/s"] = benchmark::Counter(
      static_cast<double>(N_MESSAGES) * static_cast<double>(state.iterations()),
      benchmark::Counter::kIsRate);
  state.SetBytesProcessed(static_cast<int64_t>(corpus.size()) *
                          static_cast<int64_t>(state.iterations()));
}

// BM_Decode_CopyBody.
// Identical framing loop but copies each message body into a std::string before
// field-walking. Models codecs that require owned or null-terminated message
// buffers. Isolaetes allocation + copy cost vs zero-copy.
void BM_Decode_CopyBody(benchmark::State &state) {
  PinnedThread::pin_self(BENCH_CPU);
  const auto corpus = build_corpus();
  const std::string_view buf(reinterpret_cast<const char *>(corpus.data()),
                             corpus.size());

  static constexpr std::string_view PREFIX = "8=FIX.4.4\x01";
  static constexpr std::size_t CS_LEN = 7; // "10=NNN\x01"

  uint64_t n_fields = 0;

  for (auto _ : state) {
    std::size_t cursor = 0;
    while (cursor + PREFIX.size() <= buf.size()) {
      if (buf.substr(cursor, PREFIX.size()) != PREFIX)
        break;
      const std::size_t ap = cursor + PREFIX.size();
      if (buf[ap] != '9' || buf[ap + 1] != '=')
        break;
      const std::size_t bl_start = ap + 2;
      const std::size_t bl_soh = buf.find('\x01', bl_start);
      if (bl_soh == std::string_view::npos)
        break;
      uint64_t body_len = 0;
      for (char c : buf.substr(bl_start, bl_soh - bl_start))
        body_len = body_len * 10 + static_cast<uint64_t>(c - '0');
      const std::size_t body_start = bl_soh + 1;
      const std::size_t body_end = body_start + body_len;
      if (body_end + CS_LEN > buf.size())
        break;

      // THE COPY: heap-allocate the message body. This is what zero-copy
      // avoids.
      std::string body(buf.data() + body_start, body_len);

      // Field-walk the copy — same work as the zero-copy path.
      exchange::fix::for_each_field(
          body, [&n_fields](const exchange::fix::Field &) { ++n_fields; });

      cursor = body_end + CS_LEN;
    }
    benchmark::ClobberMemory();
  }

  state.counters["msg/s"] = benchmark::Counter(
      static_cast<double>(N_MESSAGES) * static_cast<double>(state.iterations()),
      benchmark::Counter::kIsRate);
  state.counters["fields/msg"] =
      benchmark::Counter(static_cast<double>(n_fields) /
                         static_cast<double>(N_MESSAGES * state.iterations()));
}

} // namespace

// ZeroCopy at three chunk sizes: 128 (many partial messages), 4096 (~MTU),
// 65536 (large recv, stresses parse path).
BENCHMARK(BM_Decode_ZeroCopy)
    ->Arg(128)
    ->Arg(4096)
    ->Arg(65536)
    ->Unit(benchmark::kMicrosecond);

// Copy-body: no chunk parameter, walks the full corpus directly.
BENCHMARK(BM_Decode_CopyBody)->Unit(benchmark::kMicrosecond);

BENCHMARK_MAIN();
