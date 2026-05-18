#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <span>
#include <types.hpp>

// Codec abstractions.
//
// Split into two interfaces so the asymmetry between parsing untrusted
// bytes from the wire (InboundCodec) and serialising trusted internal
// data (OutboundCodec) is reflected in the type system. A concrete
// protocol implementation (FixCodec, SbeCodec) typically inherits from
// both, but a session is free to hold them separately - e.g. a
// market-data fan-out service has only an OutboundCodec.
//
// Both interfaces are virtual; the vtable hit is one indirect call per
// message, which is dwarfed by the parse cost itself (FIX is hundreds of
// ns to microseconds per message; SBE is tens of ns). Inside a concrete
// codec, all parsing must be non-virtual and inlined.

namespace exchange {

// The InboundCodec consumes bytes from a per-session ring buffer. It may
// produce zero, one, or many Commands per call (a single recv() can deliver
// half a frame, several frames, or one and a half). The codec tells the
// caller how many bytes it consumed so the ring buffer can advance.
//
// CommandSink: callback the codec invokes for each completed message.
// The session_id is the ID of the originating session, propagated by the
// session layer so the engine can route fills back to the right client
// later. For step 1 (no egress) the engine ignores it.
using CommandSink = std::function<void(uint64_t session_id, const Command &)>;

// Result of one parse_into() call.
struct ParseResult {
  // Bytes successfully consumed from the front of the input buffer. The
  // caller should advance its ring buffer by this much. May be less than
  // the input size if the buffer ends mid-frame; the unconsumed tail must
  // be retained and re-presented on the next call (concatenated with new
  // bytes).
  std::size_t bytes_consumed = 0;

  // Number of Commands emitted via the sink during this call.
  std::size_t commands_emitted = 0;

  // True if the codec detected an unrecoverable framing error (e.g. bad
  // FIX checksum, malformed SBE length prefix). The session should be
  // disconnected; the codec's internal state may be corrupted.
  bool fatal_error = false;
};

// InboundCodec.
// Decodes wire bytes, emitting Commands via a sink. The codec is expected to be
// stateless across calls (or to manage its own state internally - e.g. FIX
// sequence number tracking lives in the codec).
class InboundCodec {
public:
  virtual ~InboundCodec() = default;

  // Codec name for logging.
  [[nodiscard]] virtual std::string_view name() const noexcept = 0;

  // session_id is opaque to the codec; it just passes it through to the sink so
  // the gateway can route. FIX session-level state (Logon, sequence numbers) is
  // also keyed off this id.
  virtual ParseResult parse_into(uint64_t session_id,
                                 std::span<const std::byte> bytes,
                                 const CommandSink &sink) = 0;
};

// OutboundCodec.
// Encode engine outputs (Fill, future Reject/Ack) into wire bytes. Writes into
// a caller-provided buffer to avoid allocation on the fill path. Returns the
// number of bytes written or 0 if the buffer was too small (caller should flush
// and retry).
class OutboundCodec {
public:
  virtual ~OutboundCodec() = default;
  [[nodiscard]] virtual std::string_view name() const noexcept = 0;

  // Encode a Fill into a byte buffer. Returns bytes written, or 0 on overflow.
  virtual std::size_t encode_fill(const Fill &fill,
                                  std::span<std::byte> out) = 0;
};

} // namespace exchange
