#pragma once

#include <cerrno>
#include <cstdio>
#include <fcntl.h>
#include <session.hpp>
#include <sys/socket.h>
#include <unistd.h>

namespace exchange {

// TcpSession: a Session backed by a connected TCP socket.
//
// The fd is set non-blocking and is registered with the gateway's epoll
// instance as edge-triggered (EPOLLET). Edge-triggered means: we get one
// notification per *transition* to readable, so on each readable event we
// must drain the socket all the way to EAGAIN. Missing that drains is the
// canonical edge-triggered epoll bug; sessions go silent because their
// last bytes are sitting in the kernel buffer with no further wakeups.
class TcpSession final : public Session {
public:
  TcpSession(uint64_t id, int fd, std::unique_ptr<InboundCodec> inbound,
             std::unique_ptr<OutboundCodec> outbound = nullptr)
      : Session(id, std::move(inbound), std::move(outbound)), fd_(fd) {
    set_nonblocking(fd_);
  }

  ~TcpSession() override { close(); }

  [[nodiscard]] int fd() const noexcept override { return fd_; }

  bool handle_readable(const CommandSink &sink) override {
    // Drain to EAGAIN. With edge-triggered epoll this is mandatory.
    while (true) {
      std::byte *dst = rx_.writable_ptr();
      const std::size_t space = rx_.writable_space();
      if (!dst || space == 0) {
        // Buffer full and we have not yet consumed enough to compact.
        // The peer is sending faster than the codec can frame, or sending
        // garbage that never frames. Either way, disconnect.
        std::fprintf(stderr,
                     "TcpSession[%lu]: recv buffer full, disconnecting\n", id_);
        return false;
      }

      const ssize_t n = ::recv(fd_, dst, space, 0);
      if (n > 0) {
        rx_.advance_write(static_cast<std::size_t>(n));
        // Continue the loop: with edge-triggered epoll we may have more
        // data immediately available.
        continue;
      }
      if (n == 0) {
        // Peer closed.
        return false;
      }
      // n < 0
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        // Drained. Break out of the recv loop and run the codec on what
        // we have.
        break;
      }
      if (errno == EINTR)
        continue;
      // Real error.
      std::fprintf(stderr, "TcpSession[%lu]: recv error: %s\n", id_,
                   std::strerror(errno));
      return false;
    }

    // Hand the buffered bytes to the codec.
    auto readable = rx_.readable();
    if (readable.empty())
      return true;

    auto result = inbound_->parse_into(id_, readable, sink);
    rx_.advance_read(result.bytes_consumed);
    if (result.fatal_error) {
      std::fprintf(stderr,
                   "TcpSession[%lu]: codec reported fatal error, "
                   "disconnecting\n",
                   id_);
      return false;
    }
    return true;
  }

  void close() noexcept override {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

private:
  static void set_nonblocking(int fd) {
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags == -1)
      return;
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }

  int fd_;
};

} // namespace exchange
