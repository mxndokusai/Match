#pragma once

#include <codec.hpp>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>
#include <string_view>

// FIX 4.4 codec.
//
// Supported inbound messages:
//   - Logon (35=A)                 [accepted, no acknowledgement yet]
//   - NewOrderSingle (35=D)        -> Command{AddLimit | MarketBuy |
//   MarketSell}
//   - OrderCancelRequest (35=F)    -> Command{Cancel}
//
// Wire format reminder (FIX 4.4):
//   <tag>=<value>\x01<tag>=<value>\x01...
//   First field is always 8=FIX.4.4
//   Second field is always 9=<body_length>
//   Last field is always 10=<checksum>
//   Checksum is sum-of-bytes mod 256, formatted as 3 ASCII digits.
//
// Parser is a hand-rolled state machine over the SOH-delimited fields.
// We do not validate every tag value (e.g. we don't check that 49/56
// match the expected sender/target); a real exchange would, but those
// are session-level policies, not codec concerns.
//
// Validate:
// - BodyLength matches actual body byte count (catches truncation)
// - Checksum is correct (catches corruption)
// - Required fields for the message type are present
//
// Deferred:
//   - Session-level state (sequence numbers, gap fill, resend requests).
//     These need to live somewhere - probably a SessionState struct held
//     by the gateway and looked up by session_id. Step 2 work.
//   - OrigClOrdID -> internal OrderId mapping. For now we hash the
//     ClOrdID string into a u64. A real exchange assigns its own
//     monotonic OrderID and keeps a side table.

namespace exchange {

namespace fix {

inline constexpr char SOH = '\x01';

// Hash a ClOrdID string into the internal OrderId space. FNV-1a 64-bit.
// Used both to derive AddLimit's OrderId from ClOrdID, and to look up the
// canceller's OrigClOrdID. Stable across sessions: two adds from
// different sessions with the same ClOrdID would collide. Okay for now.
// TODO: map ClOrdID + SenderCompID -> internal OrderID.
inline OrderId hash_clordid(std::string_view s) noexcept {
  uint64_t h = 0xcbf29ce484222325ULL;
  for (unsigned char c : s) {
    h ^= c;
    h *= 0x100000001b3ULL;
  }
  return h;
}

// Parse a positive integer from s into out.
// Returns false on non-digit input.
inline bool parse_uint(std::string_view s, uint64_t &out) noexcept {
  if (s.empty())
    return false;
  uint64_t v = 0;
  for (char c : s) {
    if (c < '0' || c > '9')
      return false;
    v = v * 10 + static_cast<uint64_t>(c - '0');
  }
  out = v;
  return true;
}

// Find the next SOH starting at `pos` in `buf`. Returns std::string_view::npos
// if none.
inline std::size_t find_soh(std::string_view buf, std::size_t pos) noexcept {
  for (std::size_t i = pos; i < buf.size(); ++i)
    if (buf[i] == SOH)
      return i;
  return std::string_view::npos;
}

// One parsed FIX field: tag (numeric) and value (string view into the
// source buffer; no copy).
struct Field {
  uint32_t tag;
  std::string_view value;
};

// Walk fields in `body`. Calls `fn(tag, value)` for each tag=value pair.
// Returns true if the body was well-formed (every field had `=`, was
// SOH-terminated, and tag was numeric).
template <typename Fn>
inline bool for_each_field(std::string_view body, Fn &&fn) noexcept {
  std::size_t i = 0;
  while (i < body.size()) {
    // Find '='.
    std::size_t eq = i;
    while (eq < body.size() && body[eq] != '=')
      ++eq;
    if (eq == body.size())
      return false; // no '=' before end
    std::string_view tag_str = body.substr(i, eq - i);
    uint64_t tag = 0;
    if (!parse_uint(tag_str, tag))
      return false;
    // Value runs from eq+1 to next SOH.
    const std::size_t soh = find_soh(body, eq + 1);
    if (soh == std::string_view::npos)
      return false; // unterminated field
    std::string_view value = body.substr(eq + 1, soh - eq - 1);
    fn(Field{static_cast<uint32_t>(tag), value});
    i = soh + 1;
  }
  return true;
}

} // namespace fix

// Inbound FIX 4.4 codec.
class FixInboundCodec final : public InboundCodec {
public:
  [[nodiscard]] std::string_view name() const noexcept override {
    return "FIX.4.4";
  }

  ParseResult parse_into(uint64_t session_id, std::span<const std::byte> bytes,
                         const CommandSink &sink) override {
    ParseResult r{};
    std::string_view buf(reinterpret_cast<const char *>(bytes.data()),
                         bytes.size());
    std::size_t cursor = 0;

    while (cursor < buf.size()) {
      // A complete FIX message starts with "8=FIX.4.4\x01", followed by
      // "9=<bodylen>\x01", then <bodylen> bytes of body, then
      // "10=<3digits>\x01".
      static constexpr std::string_view PREFIX = "8=FIX.4.4\x01";
      if (buf.size() - cursor < PREFIX.size())
        break; // Not enough bytes for prefix; wait for more.
      if (buf.substr(cursor, PREFIX.size()) != PREFIX) {
        // First field is wrong, flag fatal and disconnect session.
        // If resync by scanning for next "8=" this hides bugs in clients.
        std::fprintf(
            stderr,
            "FixInboundCodec[%lu]: missing/wrong BeginString at offset %zu\n",
            session_id, cursor);
        r.fatal_error = true;
        return r;
      }
      const std::size_t after_prefix = cursor + PREFIX.size();

      // Parse the BodyLength field (9=...\x01).
      if (buf.size() - after_prefix < 3)
        break; // Need at least "9=N\x01".
      if (buf[after_prefix] != '9' || buf[after_prefix + 1] != '=') {
        std::fprintf(stderr, "FixInboundCodec[%lu]: missing BodyLength tag\n",
                     session_id);
        r.fatal_error = true;
        return r;
      }
      const std::size_t bl_value_start = after_prefix + 2;
      const std::size_t bl_soh = fix::find_soh(buf, bl_value_start);
      if (bl_soh == std::string_view::npos)
        break; // Wait for more bytes.
      uint64_t body_length = 0;
      if (!fix::parse_uint(buf.substr(bl_value_start, bl_soh - bl_value_start),
                           body_length)) {
        r.fatal_error = true;
        return r;
      }

      // Body runs from bl_soh+1 for body_length bytes. After the body
      // there must be a CheckSum field "10=XYZ\x01" (7 bytes exactly).
      const std::size_t body_start = bl_soh + 1;
      const std::size_t body_end = body_start + body_length;
      static constexpr std::size_t CHECKSUM_FIELD_LEN = 7;
      if (buf.size() < body_end + CHECKSUM_FIELD_LEN)
        break; // Wait for more bytes.

      // Validate checksum field shape "10=XYZ\x01".
      auto cs_field = buf.substr(body_end, CHECKSUM_FIELD_LEN);
      if (cs_field.size() != CHECKSUM_FIELD_LEN || cs_field[0] != '1' ||
          cs_field[1] != '0' || cs_field[2] != '=' ||
          cs_field[CHECKSUM_FIELD_LEN - 1] != fix::SOH) {
        std::fprintf(stderr, "FixInboundCodec[%lu]: malformed CheckSum field\n",
                     session_id);
        r.fatal_error = true;
        return r;
      }

      // Verify checksum: sum of all bytes from message start up to (but
      // not including) the "10=" field, mod 256.
      const std::size_t cs_input_len = body_end - cursor;
      uint32_t sum = 0;
      for (std::size_t i = 0; i < cs_input_len; ++i)
        sum += static_cast<uint8_t>(buf[cursor + i]);
      const uint32_t expected = sum & 0xFF;
      uint64_t got = 0;
      if (!fix::parse_uint(cs_field.substr(3, 3), got) || got != expected) {
        std::fprintf(stderr,
                     "FixInboundCodec[%lu]: checksum mismatch (got %lu, "
                     "expected %u)\n",
                     session_id, got, expected);
        r.fatal_error = true;
        return r;
      }

      // Frame validated. Hand the body to the per-message dispatcher.
      auto body = buf.substr(body_start, body_length);
      if (dispatch(session_id, body, sink))
        ++r.commands_emitted;

      const std::size_t frame_size = body_end + CHECKSUM_FIELD_LEN - cursor;
      cursor += frame_size;
      r.bytes_consumed = cursor;
    }

    return r;
  }

private:
  // Dispatch a message body (everything between the BodyLength SOH and the
  // CheckSum field) into a typed handler based on MsgType (tag 35).
  //
  // Returns true if a Command was emitted to the sink, false otherwise
  // (e.g. Logon, malformed message we chose to skip without disconnecting).
  bool dispatch(uint64_t session_id, std::string_view body,
                const CommandSink &sink) {
    // Pre-scan for MsgType (tag 35). Required to be the third field per
    // FIX spec, but we don't enforce order; we just find it.
    std::string_view msg_type;
    fix::for_each_field(body, [&](const fix::Field &f) {
      if (f.tag == 35)
        msg_type = f.value;
    });
    if (msg_type.empty())
      return false;

    if (msg_type == "A")
      return handle_logon(session_id, body);
    if (msg_type == "D")
      return handle_new_order_single(session_id, body, sink);
    if (msg_type == "F")
      return handle_order_cancel_request(session_id, body, sink);
    // Unknown / unsupported MsgType.
    // By right send back BusinessMessageReject (35=j), ignore here.
    return false;
  }

  bool handle_logon(uint64_t session_id, std::string_view body) {
    // For step 1 we accept any Logon. Session-state tracking (sequence
    // numbers, expected sender/target, heartbeat interval) is deferred.
    (void)session_id;
    (void)body;
    return false;
  }

  // NewOrderSingle (35=D).
  //   11 = ClOrdID (string)
  //   55 = Symbol  (string)
  //   54 = Side    ('1' = Buy, '2' = Sell)
  //   38 = OrderQty
  //   40 = OrdType ('1' = Market, '2' = Limit)
  //   44 = Price   (decimal, required for Limit)
  bool handle_new_order_single(uint64_t session_id, std::string_view body,
                               const CommandSink &sink) {
    std::string_view clordid, sym, side_str, ordtype_str, price_str;
    uint64_t qty = 0;
    bool qty_seen = false, qty_ok = true;

    fix::for_each_field(body, [&](const fix::Field &f) {
      switch (f.tag) {
      case 11:
        clordid = f.value;
        break;
      case 55:
        sym = f.value;
        break;
      case 54:
        side_str = f.value;
        break;
      case 38:
        qty_seen = true;
        qty_ok = fix::parse_uint(f.value, qty);
        break;
      case 40:
        ordtype_str = f.value;
        break;
      case 44:
        price_str = f.value;
        break;
      default:
        break;
      }
    });

    if (clordid.empty() || sym.empty() || side_str.size() != 1 ||
        ordtype_str.size() != 1 || !qty_seen || !qty_ok || qty == 0) {
      std::fprintf(stderr,
                   "FixInboundCodec[%lu]: NewOrderSingle missing required "
                   "fields\n",
                   session_id);
      return false;
    }

    const Side side = (side_str[0] == '1') ? Side::Bid : Side::Ask;
    const OrderId oid = fix::hash_clordid(clordid);

    // TODO: Symbology lookup.
    // Symbol lookup is the engine's responsibility, so the codec does not know
    // about Symbol -> SymbolId mapping. Currently ignore tag 55 and emit on
    // SymbolId (the engine's single benchmark symbol). Real exchange should
    // have symbology lookup keyed on tag 55.
    (void)sym;
    const SymbolId sid = 0;

    Command c{};
    c.sym = sid;

    if (ordtype_str[0] == '2') {
      // Limit order.
      uint64_t px = 0;
      if (price_str.empty() || !fix::parse_uint(price_str, px)) {
        std::fprintf(stderr,
                     "FixInboundCodec[%lu]: limit order missing valid Price\n",
                     session_id);
        return false;
      }
      c.type = CmdType::AddLimit;
      c.limit = {
          oid, static_cast<Price>(px), static_cast<Quantity>(qty), 0, side, sid,
          0};
    } else if (ordtype_str[0] == '1') {
      // Market order.
      c.type = (side == Side::Bid) ? CmdType::MarketBuy : CmdType::MarketSell;
      c.market = {oid, 0, static_cast<Quantity>(qty), 0, side, sid, 0};
    } else {
      std::fprintf(stderr, "FixInboundCodec[%lu]: unsupported OrdType '%c'\n",
                   session_id, ordtype_str[0]);
      return false;
    }

    sink(session_id, c);
    return true;
  }

  // OrderCancelRequest (35=F).
  //   11 = ClOrdID     (This request's own ID)
  //   41 = OrigClOrdID (ID of request to cancel)
  //   55 = Symbol
  //   54 = Side
  bool handle_order_cancel_request(uint64_t session_id, std::string_view body,
                                   const CommandSink &sink) {
    std::string_view orig_clordid, sym, side_str;
    fix::for_each_field(body, [&](const fix::Field &f) {
      switch (f.tag) {
      case 41:
        orig_clordid = f.value;
        break;
      case 55:
        sym = f.value;
        break;
      case 54:
        side_str = f.value;
        break;
      default:
        break;
      }
    });
    if (orig_clordid.empty() || side_str.size() != 1) {
      std::fprintf(stderr,
                   "FixInboundCodec[%lu]: OrderCancelRequest missing "
                   "required fields\n",
                   session_id);
      return false;
    }
    (void)sym;

    Command c{};
    c.type = CmdType::Cancel;
    c.sym = 0;
    c.cancel = {fix::hash_clordid(orig_clordid), 0,
                (side_str[0] == '1') ? Side::Bid : Side::Ask, 0};
    sink(session_id, c);
    return true;
  }
};

} // namespace exchange
