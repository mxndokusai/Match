#include <arpa/inet.h>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <random>
#include <string>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>

// Mock Exchange.
// Generates random FIX 4.4 NewOrderSingle and OrderCancelRequests,
// and blasts them at the matching engine over a TCP connection.
//
// Usage: ./exchange [--host H] [--port N] [--count N] [--rate N]
//   --host   target host   (default: 127.0.0.1)
//   --port   target port   (default: 9999)
//   --count  messages to send before exiting (default: 100000, 0=forever)
//   --rate   target msg/s, 0=unlimited (default: 0)

// FIX helpers.
static std::string build_fix(const std::string &body) {
  // Use adjacent string literals so \x01 is not consumed into the next
  // hex digit (e.g. "\x019" would be 0x19, not SOH + '9').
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

// Send all bytes; returns false on error.
static bool send_all(int fd, const std::string &s) {
  const char *p = s.data();
  std::size_t n = s.size();
  while (n > 0) {
    const ssize_t sent = ::send(fd, p, n, MSG_NOSIGNAL);
    if (sent <= 0)
      return false;
    p += sent;
    n -= static_cast<std::size_t>(sent);
  }
  return true;
}

// TCP helpers.
static int connect_tcp(const char *host, uint16_t port) {
  const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
  if (fd < 0)
    return -1;
  int one = 1;
  setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (::inet_pton(AF_INET, host, &addr.sin_addr) <= 0) {
    ::close(fd);
    return -1;
  }
  if (::connect(fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) < 0) {
    ::close(fd);
    return -1;
  }
  return fd;
}

int main(int argc, char **argv) {
  const char *host = "127.0.0.1";
  uint16_t port = 9999;
  uint64_t count = 100'000;
  uint64_t rate = 0;

  for (int i = 1; i + 1 < argc; ++i) {
    if (std::strcmp(argv[i], "--host") == 0)
      host = argv[i + 1];
    else if (std::strcmp(argv[i], "--port") == 0)
      port = static_cast<uint16_t>(std::atoi(argv[i + 1]));
    else if (std::strcmp(argv[i], "--count") == 0)
      count = std::strtoull(argv[i + 1], nullptr, 10);
    else if (std::strcmp(argv[i], "--rate") == 0)
      rate = std::strtoull(argv[i + 1], nullptr, 10);
  }

  // Connect with retry backoff.
  int fd = -1;
  for (int attempt = 0; attempt < 10 && fd < 0; ++attempt) {
    fd = connect_tcp(host, port);
    if (fd < 0) {
      std::fprintf(stderr, "Connect failed (attempt %d/10), retrying...\n",
                   attempt + 1);
      std::this_thread::sleep_for(std::chrono::milliseconds(500));
    }
  }
  if (fd < 0) {
    std::fprintf(stderr, "Could not connect to %s:%u\n", host, port);
    return 1;
  }
  std::printf("Connected to %s:%u\n", host, port);

  // FIX Logon (35=A).
  const std::string logon_body = "35=A\x01"
                                 "49=EXCHANGE\x01"
                                 "56=ENGINE\x01"
                                 "34=1\x01"
                                 "98=0\x01"
                                 "108=30\x01";
  if (!send_all(fd, build_fix(logon_body))) {
    std::fprintf(stderr, "Failed to send Logon\n");
    ::close(fd);
    return 1;
  }

  // Random generators.
  std::mt19937 rng(std::random_device{}());
  std::uniform_int_distribution<int> side_dist(0, 1); // 0=Buy 1=Sell.
  std::uniform_int_distribution<int> price_dist(95, 105);
  std::uniform_int_distribution<int> qty_dist(1, 100);
  std::uniform_int_distribution<int> type_dist(0, 4); // 0=market, 1-4=limit.

  // Track ClOrdIDs of resting limit orders for cancellation.
  std::deque<uint64_t> pending_ids;
  constexpr std::size_t MAX_PENDING = 256;

  uint64_t seqnum = 2; // 1 was used by Logon
  uint64_t sent = 0;

  auto start = std::chrono::steady_clock::now();
  auto last_report = start;
  uint64_t last_sent = 0;

  const auto interval = (rate > 0)
                            ? std::chrono::nanoseconds(1'000'000'000ULL / rate)
                            : std::chrono::nanoseconds(0);
  auto next_send = std::chrono::steady_clock::now();

  const uint64_t limit = (count == 0) ? UINT64_MAX : count;

  for (uint64_t i = 0; i < limit; ++i) {
    if (rate > 0) {
      next_send += interval;
      const auto now = std::chrono::steady_clock::now();
      if (now < next_send)
        std::this_thread::sleep_until(next_send);
    }

    const uint64_t clordid_num = i + 2; // Start from 2 (1 = logon seqnum).
    const char side_ch = side_dist(rng) ? '2' : '1'; // '1'=Buy '2'=Sell.
    const int qty = qty_dist(rng);
    const bool is_market = (type_dist(rng) == 0);

    std::string body;
    body.reserve(128);
    body += "35=D\x01";
    body += "49=EXCHANGE\x01"
            "56=ENGINE\x01";
    body += "34=";
    body += std::to_string(seqnum++);
    body += "\x01";
    body += "11=";
    body += std::to_string(clordid_num);
    body += "\x01";
    body += "55=AAPL\x01";
    body += "54=";
    body += side_ch;
    body += "\x01";
    body += "38=";
    body += std::to_string(qty);
    body += "\x01";

    if (is_market) {
      body += "40=1\x01"; // OrdType=Market.
    } else {
      const int price = price_dist(rng);
      body += "40=2\x01"; // OrdType=Limit.
      body += "44=";
      body += std::to_string(price);
      body += "\x01";
      if (pending_ids.size() < MAX_PENDING)
        pending_ids.push_back(clordid_num);
    }

    if (!send_all(fd, build_fix(body)))
      break;
    ++sent;

    // Every 10 messages send a cancel for the oldest resting limit.
    if (!pending_ids.empty() && i % 10 == 9) {
      const uint64_t orig = pending_ids.front();
      pending_ids.pop_front();
      std::string cbody;
      cbody.reserve(128);
      cbody += "35=F\x01";
      cbody += "49=EXCHANGE\x01"
               "56=ENGINE\x01";
      cbody += "34=";
      cbody += std::to_string(seqnum++);
      cbody += "\x01";
      cbody += "11=C";
      cbody += std::to_string(seqnum);
      cbody += "\x01";
      cbody += "41="; // OrigClOrdID.
      cbody += std::to_string(orig);
      cbody += "\x01";
      cbody += "55=AAPL\x01";
      cbody += "54=1\x01"; // Side (ignored by engine for cancel lookup).
      if (!send_all(fd, build_fix(cbody)))
        break;
      ++sent;
    }

    // Print throughput every second.
    const auto now = std::chrono::steady_clock::now();
    if (now - last_report >= std::chrono::seconds(1)) {
      const double elapsed =
          std::chrono::duration<double>(now - last_report).count();
      std::printf("sent=%-10llu  rate=%.0f msg/s\n", (unsigned long long)sent,
                  static_cast<double>(sent - last_sent) / elapsed);
      std::fflush(stdout);
      last_sent = sent;
      last_report = now;
    }
  }

  const auto end = std::chrono::steady_clock::now();
  const double total_sec = std::chrono::duration<double>(end - start).count();
  std::printf("\nDone: %llu messages in %.3fs (%.0f msg/s avg)\n",
              (unsigned long long)sent, total_sec,
              static_cast<double>(sent) / total_sec);

  ::close(fd);
  return 0;
}
