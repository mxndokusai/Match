#pragma once

#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <liburing.h>
#include <memory>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <session.hpp>
#include <sys/socket.h>
#include <unistd.h>
#include <unordered_map>

namespace exchange {

// IoUringGateway: drop-in replacement for Gateway using io_uring for all I/O.
//
// Replaces epoll_wait + recv with a single io_uring completion ring:
//   IORING_OP_ACCEPT — kernel notifies on new connection (no accept() poll)
//   IORING_OP_RECV   — kernel delivers bytes directly into RecvBuffer
//
// vs. epoll + recv:
//   epoll path:  epoll_wait (syscall) → readable → recv (syscall) per message
//   io_uring:    submit SQE batch (one syscall) → drain CQEs (no extra syscall)
//
// The benchmark in bench/bench_gateway.cpp measures end-to-end decode
// throughput; a separate bench_io_uring_vs_epoll target would measure
// gateway I/O latency apples-to-apples.
//
// Limitation: closing a session cancels no in-flight SQEs. If the fd is
// reused by a new connection before the cancelled recv CQE completes, the
// stale CQE is discarded (session_id mismatch). For production, submit
// IORING_OP_CANCEL before closing the fd.
class IoUringGateway {
public:
  static constexpr unsigned RING_DEPTH = 256;

  IoUringGateway() {
    if (io_uring_queue_init(RING_DEPTH, &ring_, 0) < 0) {
      std::fprintf(stderr, "IoUringGateway: io_uring_queue_init failed\n");
      std::abort();
    }
  }

  ~IoUringGateway() {
    stop();
    io_uring_queue_exit(&ring_);
    if (listen_fd_ >= 0)
      ::close(listen_fd_);
  }

  IoUringGateway(const IoUringGateway &) = delete;
  IoUringGateway &operator=(const IoUringGateway &) = delete;

  [[nodiscard]] bool listen(uint16_t port) {
    listen_fd_ =
        ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0);
    if (listen_fd_ < 0)
      return false;
    int one = 1;
    setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    setsockopt(listen_fd_, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(port);
    if (::bind(listen_fd_, reinterpret_cast<sockaddr *>(&addr), sizeof(addr)) <
        0)
      return false;
    if (::listen(listen_fd_, 64) < 0)
      return false;
    return true;
  }

  void set_session_factory(SessionFactory f) { factory_ = std::move(f); }
  void set_command_sink(CommandSink s) { sink_ = std::move(s); }
  void stop() noexcept { stop_.store(true, std::memory_order_relaxed); }
  [[nodiscard]] std::size_t session_count() const noexcept {
    return sessions_.size();
  }

  void run() {
    submit_accept();
    io_uring_submit(&ring_);

    while (!stop_.load(std::memory_order_relaxed)) {
      io_uring_cqe *cqe;
      struct __kernel_timespec ts {
        0, 100'000'000
      }; // 100 ms timeout
      if (io_uring_wait_cqe_timeout(&ring_, &cqe, &ts) < 0)
        continue; // -ETIME or -EINTR; check stop_ flag

      // Drain all ready CQEs in one pass.
      unsigned head, count = 0;
      io_uring_for_each_cqe(&ring_, head, cqe) {
        on_cqe(cqe->user_data, cqe->res);
        ++count;
      }
      io_uring_cq_advance(&ring_, count);

      // Submit SQEs queued during CQE processing (accept re-arm + new recvs).
      io_uring_submit(&ring_);
    }
  }

private:
  // user_data encoding:
  //   ACCEPT_TAG (0)           — accept operation
  //   (1ULL<<63) | session_id  — recv operation for that session
  static constexpr uint64_t ACCEPT_TAG = 0;

  static uint64_t recv_tag(uint64_t sid) noexcept { return (1ULL << 63) | sid; }
  static bool is_recv(uint64_t tag) noexcept { return (tag >> 63) != 0; }
  static uint64_t sid_from_tag(uint64_t tag) noexcept {
    return tag & ~(1ULL << 63);
  }

  // Get an SQE slot, flushing the ring if it is full.
  io_uring_sqe *get_sqe() noexcept {
    io_uring_sqe *sqe = io_uring_get_sqe(&ring_);
    if (!sqe) [[unlikely]] {
      io_uring_submit(&ring_);
      sqe = io_uring_get_sqe(&ring_);
    }
    return sqe;
  }

  void submit_accept() {
    io_uring_sqe *sqe = get_sqe();
    if (!sqe)
      return;
    accept_addrlen_ = sizeof(accept_addr_);
    io_uring_prep_accept(sqe, listen_fd_,
                         reinterpret_cast<sockaddr *>(&accept_addr_),
                         &accept_addrlen_, SOCK_NONBLOCK | SOCK_CLOEXEC);
    sqe->user_data = ACCEPT_TAG;
  }

  void submit_recv(uint64_t sid, Session *s) {
    RecvBuffer &rx = s->recv_buffer();
    std::byte *dst = rx.writable_ptr();
    const std::size_t space = rx.writable_space();
    if (!dst || space == 0) {
      std::fprintf(stderr,
                   "IoUringGateway[%lu]: recv buffer full, disconnecting\n",
                   sid);
      sessions_.erase(sid);
      return;
    }
    io_uring_sqe *sqe = get_sqe();
    if (!sqe)
      return;
    io_uring_prep_recv(sqe, s->fd(), dst, space, 0);
    sqe->user_data = recv_tag(sid);
  }

  void on_cqe(uint64_t tag, int res) {
    if (!is_recv(tag))
      on_accept(res);
    else
      on_recv(sid_from_tag(tag), res);
  }

  void on_accept(int res) {
    // Re-arm accept immediately so the next connection is queued.
    submit_accept();

    if (res < 0) {
      if (res != -EINTR && res != -EAGAIN)
        std::fprintf(stderr, "IoUringGateway: accept error %d\n", res);
      return;
    }
    const int client_fd = res;
    int one = 1;
    setsockopt(client_fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

    if (!factory_) {
      ::close(client_fd);
      return;
    }
    const uint64_t sid = next_session_id_++;
    auto sess = factory_(sid, client_fd);
    if (!sess) {
      ::close(client_fd);
      return;
    }
    Session *sp = sess.get();
    sessions_.emplace(sid, std::move(sess));
    submit_recv(sid, sp);
  }

  void on_recv(uint64_t sid, int res) {
    auto it = sessions_.find(sid);
    if (it == sessions_.end())
      return; // session already removed (stale CQE after disconnect)

    if (res <= 0) {
      if (res < 0 && res != -EBADF && res != -ECANCELED)
        std::fprintf(stderr, "IoUringGateway[%lu]: recv error %d\n", sid, res);
      sessions_.erase(it);
      return;
    }

    Session *s = it->second.get();
    RecvBuffer &rx = s->recv_buffer();
    rx.advance_write(static_cast<std::size_t>(res));

    auto readable = rx.readable();
    if (!readable.empty()) {
      auto result = s->inbound()->parse_into(sid, readable, sink_);
      rx.advance_read(result.bytes_consumed);
      if (result.fatal_error) {
        sessions_.erase(it);
        return;
      }
    }

    // Re-arm recv for the next chunk.
    submit_recv(sid, s);
  }

  io_uring ring_{};
  int listen_fd_ = -1;
  sockaddr_in accept_addr_{};
  socklen_t accept_addrlen_ = sizeof(sockaddr_in);
  uint64_t next_session_id_ = 1;
  std::unordered_map<uint64_t, std::unique_ptr<Session>> sessions_;
  SessionFactory factory_;
  CommandSink sink_;
  std::atomic<bool> stop_{false};
};

} // namespace exchange
