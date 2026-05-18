#pragma once

#include <array>
#include <codec.hpp>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <memory>
#include <span>

namespace exchange {

class Session;

// Produces a fully-constructed Session for each new TCP connection.
// Both epoll Gateway and IoUringGateway use this alias.
using SessionFactory =
    std::function<std::unique_ptr<Session>(uint64_t session_id, int client_fd)>;

// Per-session recv ring buffer.
//
// TCP doesn't preserve message boundaries: one recv() can return half a
// frame, three frames, or any byte-aligned slice. The session keeps a
// fixed-size buffer between recvs to hold the partial-frame tail. After
// the codec runs, any unconsumed bytes are compacted to the front so the
// next recv has contiguous space to write into.
//
// Fixed size is intentional: a per-session unbounded buffer is a DOS
// vector. If a client sends garbage that never frames into a complete
// message, the buffer fills up and the session is disconnected by the
// gateway. RECV_BUF_SIZE should be a few times the largest expected
// message; for FIX 4.4 a generous bound is ~4 KiB per message, so 16 KiB
// gives slack for a few messages in flight.
class RecvBuffer {
public:
  static constexpr std::size_t SIZE = 16 * 1024;

  // Pointer to where the next recv() should write. May be NULL if the
  // buffer is full (caller should disconnect).
  std::byte *writable_ptr() noexcept {
    return (end_ < SIZE) ? data_.data() + end_ : nullptr;
  }
  std::size_t writable_space() const noexcept { return SIZE - end_; }

  // Tell the buffer that `n` bytes have been written via writable_ptr().
  void advance_write(std::size_t n) noexcept { end_ += n; }

  // Contiguous span of unparsed bytes, for the codec to consume.
  std::span<const std::byte> readable() const noexcept {
    return {data_.data() + begin_, end_ - begin_};
  }

  // Codec consumed `n` bytes. Advance the read cursor; compact if we've
  // drifted far enough that recv has no room.
  void advance_read(std::size_t n) noexcept {
    begin_ += n;
    // Compact when at least half the buffer is empty headroom. The
    // threshold is arbitrary; the goal is to avoid memmoving on every
    // consume while still avoiding the buffer ever filling on a slow
    // drain.
    if (begin_ > SIZE / 2) {
      const std::size_t remaining = end_ - begin_;
      std::memmove(data_.data(), data_.data() + begin_, remaining);
      begin_ = 0;
      end_ = remaining;
    }
  }

  bool full() const noexcept { return end_ == SIZE && begin_ == 0; }
  void reset() noexcept {
    begin_ = 0;
    end_ = 0;
  }

private:
  std::array<std::byte, SIZE> data_{};
  std::size_t begin_ = 0;
  std::size_t end_ = 0;
};

// Abstract Session.
//
// A session is one logical client connection. Subclasses provide the
// transport (TcpSession over a TCP fd; could later be UnixSession,
// UdpMulticastSession, etc.). The base class owns the codec and the recv
// ring buffer.
//
// Sessions are non-copyable, non-movable; the gateway holds them by
// unique_ptr.
class Session {
public:
  Session(uint64_t id, std::unique_ptr<InboundCodec> inbound,
          std::unique_ptr<OutboundCodec> outbound = nullptr)
      : id_(id), inbound_(std::move(inbound)), outbound_(std::move(outbound)) {}

  virtual ~Session() = default;
  Session(const Session &) = delete;
  Session &operator=(const Session &) = delete;
  Session(Session &&) = delete;
  Session &operator=(Session &&) = delete;

  [[nodiscard]] uint64_t id() const noexcept { return id_; }
  [[nodiscard]] InboundCodec *inbound() noexcept { return inbound_.get(); }
  [[nodiscard]] OutboundCodec *outbound() noexcept { return outbound_.get(); }
  RecvBuffer &recv_buffer() noexcept { return rx_; }

  // The fd the gateway should register with epoll. -1 means "no fd"
  // (e.g. an in-memory session for tests).
  [[nodiscard]] virtual int fd() const noexcept = 0;

  // Called by the gateway when the fd is readable. Must:
  //   1. read available bytes into rx_,
  //   2. run inbound_->parse_into(...) against the buffer,
  //   3. return false to signal the gateway to disconnect (EOF, error,
  //      buffer full, codec fatal_error).
  // The sink is forwarded into the codec.
  virtual bool handle_readable(const CommandSink &sink) = 0;

  // Called by the gateway during shutdown or when handle_readable
  // returned false.
  virtual void close() noexcept = 0;

protected:
  uint64_t id_;
  std::unique_ptr<InboundCodec> inbound_;
  std::unique_ptr<OutboundCodec> outbound_;
  RecvBuffer rx_;
};

} // namespace exchange
