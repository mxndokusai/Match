// Integration test for the Gateway. Opens a real TCP listening socket,
// connects with a client, exchanges bytes, verifies the engine sees the
// expected Command.
//
// These tests bind to a fixed local port and run the gateway in a
// background thread. They're flaky territory: if the port is already in
// use, or if the test exits before sockets close, subsequent runs may
// fail with EADDRINUSE. Mitigations:
//   - SO_REUSEADDR is set by the Gateway::listen() code.
//   - Each test picks an ephemeral port by binding to 0 first... actually
//     no, the gateway API takes a port. We pick a fixed port per test
//     suite and accept the flakiness for now.

#include <gtest/gtest.h>

#include <fix_codec.hpp>
#include <gateway.hpp>
#include <sbe_codec.hpp>
#include <tcp_session.hpp>

#include <arpa/inet.h>
#include <atomic>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <vector>

using namespace exchange;
using namespace std::chrono_literals;

namespace {

constexpr uint16_t TEST_PORT_BASE = 18900;
std::atomic<uint16_t> next_port{TEST_PORT_BASE};

// Try binding to a sequence of ports until one succeeds. Returns the port
// the gateway is listening on.
struct GatewayHarness {
  Gateway gw;
  std::thread loop;
  uint16_t port = 0;
  std::vector<Command> received;
  std::mutex mu;

  CommandSink make_sink() {
    return [this](uint64_t, const Command &c) {
      std::lock_guard<std::mutex> lk(mu);
      received.push_back(c);
    };
  }

  bool start_with_fix() {
    gw.set_session_factory([](uint64_t sid,
                              int fd) -> std::unique_ptr<Session> {
      return std::make_unique<TcpSession>(sid, fd,
                                          std::make_unique<FixInboundCodec>());
    });
    gw.set_command_sink(make_sink());
    for (int tries = 0; tries < 32; ++tries) {
      port = next_port.fetch_add(1);
      if (gw.listen(port)) {
        loop = std::thread([this] { gw.run(); });
        return true;
      }
    }
    return false;
  }

  bool start_with_sbe() {
    gw.set_session_factory([](uint64_t sid,
                              int fd) -> std::unique_ptr<Session> {
      return std::make_unique<TcpSession>(sid, fd,
                                          std::make_unique<SbeInboundCodec>());
    });
    gw.set_command_sink(make_sink());
    for (int tries = 0; tries < 32; ++tries) {
      port = next_port.fetch_add(1);
      if (gw.listen(port)) {
        loop = std::thread([this] { gw.run(); });
        return true;
      }
    }
    return false;
  }

  ~GatewayHarness() {
    gw.stop();
    if (loop.joinable())
      loop.join();
  }

  // Connect a client socket and return its fd. Caller closes.
  int connect_client() {
    int cfd = ::socket(AF_INET, SOCK_STREAM, 0);
    EXPECT_GE(cfd, 0);
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(port);
    inet_pton(AF_INET, "127.0.0.1", &addr.sin_addr);
    // Allow a few retries: the loop may not yet be in epoll_wait when we
    // first call connect.
    for (int i = 0; i < 20; ++i) {
      if (::connect(cfd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) ==
          0)
        return cfd;
      std::this_thread::sleep_for(10ms);
    }
    EXPECT_TRUE(false) << "connect failed after retries";
    ::close(cfd);
    return -1;
  }

  // Wait up to `timeout` for `n` commands to arrive.
  bool wait_for(std::size_t n, std::chrono::milliseconds timeout = 1000ms) {
    auto deadline = std::chrono::steady_clock::now() + timeout;
    while (std::chrono::steady_clock::now() < deadline) {
      {
        std::lock_guard<std::mutex> lk(mu);
        if (received.size() >= n)
          return true;
      }
      std::this_thread::sleep_for(5ms);
    }
    return false;
  }
};

std::string make_fix_frame(std::string body_with_pipes) {
  std::string body = body_with_pipes;
  for (auto &c : body)
    if (c == '|')
      c = fix::SOH;
  std::string preamble = "8=FIX.4.4";
  preamble += fix::SOH;
  preamble += "9=" + std::to_string(body.size());
  preamble += fix::SOH;
  uint32_t sum = 0;
  for (char c : preamble)
    sum += static_cast<uint8_t>(c);
  for (char c : body)
    sum += static_cast<uint8_t>(c);
  sum &= 0xFF;
  char cs[8];
  std::snprintf(cs, sizeof(cs), "10=%03u", sum);
  std::string trailer = cs;
  trailer += fix::SOH;
  return preamble + body + trailer;
}

} // namespace

TEST(Gateway, FixSessionDeliversOneCommand) {
  GatewayHarness h;
  ASSERT_TRUE(h.start_with_fix());

  int cfd = h.connect_client();
  ASSERT_GE(cfd, 0);

  auto frame = make_fix_frame("35=D|11=ord1|55=ABC|54=1|38=100|40=2|44=50|");
  ASSERT_EQ(::send(cfd, frame.data(), frame.size(), 0),
            static_cast<ssize_t>(frame.size()));

  EXPECT_TRUE(h.wait_for(1));
  {
    std::lock_guard<std::mutex> lk(h.mu);
    ASSERT_EQ(h.received.size(), 1u);
    EXPECT_EQ(h.received[0].type, CmdType::AddLimit);
    EXPECT_EQ(h.received[0].limit.qty, 100u);
    EXPECT_EQ(h.received[0].limit.price, 50);
  }
  ::close(cfd);
}

TEST(Gateway, FixSessionHandlesSplitFrames) {
  // Send a frame in two TCP sends. The session's recv buffer must
  // accumulate; the codec must wait for the full frame.
  GatewayHarness h;
  ASSERT_TRUE(h.start_with_fix());
  int cfd = h.connect_client();
  ASSERT_GE(cfd, 0);

  auto frame = make_fix_frame("35=D|11=split|55=X|54=1|38=10|40=2|44=99|");
  const std::size_t split = frame.size() / 2;
  ASSERT_EQ(::send(cfd, frame.data(), split, 0), static_cast<ssize_t>(split));
  // Sleep so the server's epoll wakes with only the first half.
  std::this_thread::sleep_for(50ms);
  {
    std::lock_guard<std::mutex> lk(h.mu);
    EXPECT_EQ(h.received.size(), 0u) << "premature command emission";
  }
  ASSERT_EQ(::send(cfd, frame.data() + split, frame.size() - split, 0),
            static_cast<ssize_t>(frame.size() - split));
  EXPECT_TRUE(h.wait_for(1));
  ::close(cfd);
}

TEST(Gateway, SbeSessionDeliversCommand) {
  GatewayHarness h;
  ASSERT_TRUE(h.start_with_sbe());
  int cfd = h.connect_client();
  ASSERT_GE(cfd, 0);

  std::byte buf[sizeof(sbe::NewLimitMsg)];
  sbe::write_new_limit(buf, 7, 1000, 25, Side::Ask);
  ASSERT_EQ(::send(cfd, buf, sizeof(buf), 0),
            static_cast<ssize_t>(sizeof(buf)));

  EXPECT_TRUE(h.wait_for(1));
  {
    std::lock_guard<std::mutex> lk(h.mu);
    ASSERT_EQ(h.received.size(), 1u);
    EXPECT_EQ(h.received[0].type, CmdType::AddLimit);
    EXPECT_EQ(h.received[0].limit.id, 7u);
    EXPECT_EQ(h.received[0].limit.qty, 25u);
    EXPECT_EQ(h.received[0].limit.side, Side::Ask);
  }
  ::close(cfd);
}

TEST(Gateway, MultipleClientsIndependentSessions) {
  GatewayHarness h;
  ASSERT_TRUE(h.start_with_sbe());
  int c1 = h.connect_client();
  int c2 = h.connect_client();
  ASSERT_GE(c1, 0);
  ASSERT_GE(c2, 0);

  std::byte buf1[sizeof(sbe::NewLimitMsg)], buf2[sizeof(sbe::CancelMsg)];
  sbe::write_new_limit(buf1, 100, 50, 10, Side::Bid);
  sbe::write_cancel(buf2, 100, Side::Bid);

  ASSERT_EQ(::send(c1, buf1, sizeof(buf1), 0),
            static_cast<ssize_t>(sizeof(buf1)));
  ASSERT_EQ(::send(c2, buf2, sizeof(buf2), 0),
            static_cast<ssize_t>(sizeof(buf2)));

  EXPECT_TRUE(h.wait_for(2));
  {
    std::lock_guard<std::mutex> lk(h.mu);
    ASSERT_EQ(h.received.size(), 2u);
    // Order is timing-dependent; just check that one of each arrived.
    bool saw_add = false, saw_cancel = false;
    for (const auto &c : h.received) {
      if (c.type == CmdType::AddLimit)
        saw_add = true;
      if (c.type == CmdType::Cancel)
        saw_cancel = true;
    }
    EXPECT_TRUE(saw_add);
    EXPECT_TRUE(saw_cancel);
  }
  ::close(c1);
  ::close(c2);
}
