#pragma once

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <functional>
#include <memory>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <session.hpp>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <tcp_session.hpp>
#include <unistd.h>
#include <unordered_map>

namespace exchange {

// Epoll-based gateway.
// The production binary (src/main.cpp) uses IoUringGateway
// (io_uring_session.hpp) which amortises syscall cost across batches of CQEs.

// Gateway.
// TCP-listening server that accepts client connections, runs an edge-triggered
// epoll loop, and forwards parsed Commands to engine.
// Single-threaded, one epoll loop, one accept(), all session I/O on same
// thread.
// TODO: Move matching engine to its own pinned thread and have gateway submit()
// across MPSC.
class Gateway {
public:
  Gateway() {
    epfd_ = epoll_create1(EPOLL_CLOEXEC);
    if (epfd_ < 0) {
      std::fprintf(stderr, "Gateway: epoll_create1 failed: %s\n",
                   std::strerror(errno));
      std::abort();
    }
  }

  ~Gateway() {
    stop();
    if (epfd_ >= 0)
      ::close(epfd_);
    if (listen_fd_ >= 0)
      ::close(listen_fd_);
  }

  Gateway(const Gateway &) = delete;
  Gateway &operator=(const Gateway &) = delete;

  // Bind and listen on the given port.
  [[nodiscard]] bool listen(uint16_t port) {
    listen_fd_ =
        ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0)
      return false;
    int one = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    // TCP_NODELAY: disable Nagle so small messages aren't held back by
    // the kernel waiting to coalesce. Critical for any low-latency
    // protocol. Set on accepted client fds too; we set it here for
    // completeness even though listen sockets don't carry data.
    setsockopt(listen_fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) <
        0) {
      std::fprintf(stderr, "Gateway: bind(%u) failed: %s\n", port,
                   std::strerror(errno));
      return false;
    }
    if (::listen(listen_fd_, 64) < 0)
      return false;

    // Register listen fd with epoll. Level-triggered for the listen fd
    // is simpler and equivalent in correctness; we use ET everywhere
    // else for performance.
    epoll_event ev{};
    ev.events = EPOLLIN | EPOLLET;
    ev.data.u64 = LISTEN_TOKEN;
    if (epoll_ctl(epfd_, EPOLL_CTL_ADD, listen_fd_, &ev) < 0) {
      std::fprintf(stderr, "Gateway: epoll_ctl(listen) failed: %s\n",
                   std::strerror(errno));
      return false;
    }
    return true;
  }

  void set_session_factory(SessionFactory f) { factory_ = std::move(f); }
  void set_command_sink(CommandSink s) { sink_ = std::move(s); }

  // Run the event loop until stop() is called.
  void run() {
    constexpr int MAX_EVENTS = 64;
    epoll_event events[MAX_EVENTS];
    while (!stop_.load(std::memory_order_relaxed)) {
      const int n = epoll_wait(epfd_, events, MAX_EVENTS, 100 /* ms */);
      if (n < 0) {
        if (errno == EINTR)
          continue;
        std::fprintf(stderr, "Gateway: epoll_wait error: %s\n",
                     std::strerror(errno));
        return;
      }
      for (int i = 0; i < n; ++i) {
        if (events[i].data.u64 == LISTEN_TOKEN) {
          accept_connections();
        } else {
          handle_session_event(events[i]);
        }
      }
    }
  }

  void stop() noexcept { stop_.store(true, std::memory_order_relaxed); }

  // Number of currently-connected sessions. Test/diagnostic helper.
  [[nodiscard]] std::size_t session_count() const noexcept {
    return sessions_.size();
  }

private:
  static constexpr uint64_t LISTEN_TOKEN = static_cast<uint64_t>(-1);

  void accept_connections() {
    // Edge-triggered: drain accept queue.
    while (true) {
      sockaddr_in caddr{};
      socklen_t clen = sizeof(caddr);
      const int cfd =
          ::accept4(listen_fd_, reinterpret_cast<sockaddr *>(&caddr), &clen,
                    SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (cfd < 0) {
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          break;
        if (errno == EINTR)
          continue;
        std::fprintf(stderr, "Gateway: accept4 error: %s\n",
                     std::strerror(errno));
        break;
      }
      int one = 1;
      setsockopt(cfd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

      const uint64_t sid = next_session_id_++;
      if (!factory_) {
        std::fprintf(stderr,
                     "Gateway: no SessionFactory set; closing connection\n");
        ::close(cfd);
        continue;
      }
      auto session = factory_(sid, cfd);
      if (!session) {
        ::close(cfd);
        continue;
      }

      epoll_event ev{};
      ev.events = EPOLLIN | EPOLLET | EPOLLRDHUP;
      ev.data.u64 = sid;
      if (epoll_ctl(epfd_, EPOLL_CTL_ADD, cfd, &ev) < 0) {
        std::fprintf(stderr, "Gateway: epoll_ctl(add session) failed: %s\n",
                     std::strerror(errno));
        ::close(cfd);
        continue;
      }
      sessions_.emplace(sid, std::move(session));
    }
  }

  void handle_session_event(const epoll_event &ev) {
    auto it = sessions_.find(ev.data.u64);
    if (it == sessions_.end())
      return;
    Session *s = it->second.get();

    bool keep = true;
    if (ev.events & (EPOLLERR | EPOLLHUP | EPOLLRDHUP)) {
      keep = false;
    } else if (ev.events & EPOLLIN) {
      keep = s->handle_readable(sink_);
    }
    if (!keep) {
      // epoll_ctl(DEL) is implicit on fd close; we still close
      // explicitly via session destructor.
      sessions_.erase(it);
    }
  }

  int epfd_ = -1;
  int listen_fd_ = -1;
  uint64_t next_session_id_ = 1;
  std::unordered_map<uint64_t, std::unique_ptr<Session>> sessions_;
  SessionFactory factory_;
  CommandSink sink_;
  std::atomic<bool> stop_{false};
};

} // namespace exchange
