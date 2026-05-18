#pragma once

#include <codec.hpp>
#include <cstdint>
#include <cstdio>
#include <cstring>

// Hand-rolled SBE-style binary codec.
//
//   struct FrameHeader {     // 8 bytes.
//     uint32_t length;       // Total frame length including header.
//     uint8_t  msg_type;     // 1=NewLimit, 2=NewMarket, 3=Cancel
//     uint8_t  side;         // 0=Bid, 1=Ask
//     uint16_t reserved;
//   };
//
//   struct NewLimitMsg {     // 32 bytes.
//     FrameHeader header;
//     uint64_t order_id;
//     int64_t  price;
//     uint32_t quantity;
//     uint32_t padding;
//   };
//
//   struct NewMarketMsg {    // 32 bytes.
//     FrameHeader header;
//     uint64_t order_id;
//     uint32_t quantity;
//     uint32_t padding;
//   };
//
//   struct CancelMsg {       // 16 bytes.
//     FrameHeader header;
//     uint64_t order_id;
//   };

namespace exchange {

namespace sbe {

enum class MsgType : uint8_t {
  NewLimit = 1,
  NewMarket = 2,
  Cancel = 3,
};

// Packed POD layouts. We rely on the host being little-endian and on the
// compiler honouring alignas(1) / pragma pack. These structs sit directly
// over the wire bytes via reinterpret_cast.
#pragma pack(push, 1)

struct FrameHeader {
  uint32_t length;
  uint8_t msg_type;
  uint8_t side; // 0=Bid, 1=Ask
  uint16_t reserved;
};
static_assert(sizeof(FrameHeader) == 8, "FrameHeader must be 8 bytes");

struct NewLimitMsg {
  FrameHeader header;
  uint64_t order_id;
  int64_t price;
  uint32_t quantity;
  uint32_t padding; // align to 8
};
static_assert(sizeof(NewLimitMsg) == 32, "NewLimitMsg must be 32 bytes");

struct NewMarketMsg {
  FrameHeader header;
  uint64_t order_id;
  uint32_t quantity;
  uint32_t padding;
};
static_assert(sizeof(NewMarketMsg) == 24, "NewMarketMsg must be 24 bytes");

struct CancelMsg {
  FrameHeader header;
  uint64_t order_id;
};
static_assert(sizeof(CancelMsg) == 16, "CancelMsg must be 16 bytes");

#pragma pack(pop)

} // namespace sbe

class SbeInboundCodec final : public InboundCodec {
public:
  [[nodiscard]] std::string_view name() const noexcept override {
    return "SBE/binary";
  }

  ParseResult parse_into(uint64_t session_id, std::span<const std::byte> bytes,
                         const CommandSink &sink) override {
    ParseResult r{};
    std::size_t cursor = 0;
    const std::size_t end = bytes.size();

    while (cursor + sizeof(sbe::FrameHeader) <= end) {
      const auto *hdr =
          reinterpret_cast<const sbe::FrameHeader *>(bytes.data() + cursor);
      const uint32_t flen = hdr->length;

      // Sanity check the length field against plausible bounds. A frame
      // longer than the recv buffer's chunk is either corruption or a
      // misframed stream; we bail rather than reinterpret garbage.
      if (flen < sizeof(sbe::FrameHeader) || flen > 4096) {
        std::fprintf(stderr,
                     "SbeInboundCodec[%lu]: implausible frame length %u\n",
                     session_id, flen);
        r.fatal_error = true;
        return r;
      }
      if (cursor + flen > end)
        break; // incomplete frame; wait for more bytes.

      const auto mt = static_cast<sbe::MsgType>(hdr->msg_type);
      const Side side = (hdr->side == 0) ? Side::Bid : Side::Ask;
      bool emitted = false;
      Command c{};
      c.sym = 0;

      switch (mt) {
      case sbe::MsgType::NewLimit: {
        if (flen != sizeof(sbe::NewLimitMsg) ||
            cursor + sizeof(sbe::NewLimitMsg) > bytes.size()) {
          r.fatal_error = true;
          return r;
        }
        const auto *m =
            reinterpret_cast<const sbe::NewLimitMsg *>(bytes.data() + cursor);
        c.type = CmdType::AddLimit;
        c.limit = {m->order_id,
                   static_cast<Price>(m->price),
                   static_cast<Quantity>(m->quantity),
                   0,
                   side,
                   0,
                   0};
        emitted = true;
        break;
      }
      case sbe::MsgType::NewMarket: {
        if (flen != sizeof(sbe::NewMarketMsg) ||
            cursor + sizeof(sbe::NewMarketMsg) > bytes.size()) {
          r.fatal_error = true;
          return r;
        }
        const auto *m =
            reinterpret_cast<const sbe::NewMarketMsg *>(bytes.data() + cursor);
        c.type = (side == Side::Bid) ? CmdType::MarketBuy : CmdType::MarketSell;
        c.market = {m->order_id, 0, static_cast<Quantity>(m->quantity), 0, side,
                    0,           0};
        emitted = true;
        break;
      }
      case sbe::MsgType::Cancel: {
        if (flen != sizeof(sbe::CancelMsg) ||
            cursor + sizeof(sbe::CancelMsg) > bytes.size()) {
          r.fatal_error = true;
          return r;
        }
        const auto *m =
            reinterpret_cast<const sbe::CancelMsg *>(bytes.data() + cursor);
        c.type = CmdType::Cancel;
        c.cancel = {m->order_id, 0, side, 0};
        emitted = true;
        break;
      }
      default:
        std::fprintf(stderr, "SbeInboundCodec[%lu]: unknown msg_type %u\n",
                     session_id, hdr->msg_type);
        r.fatal_error = true;
        return r;
      }

      if (emitted) {
        sink(session_id, c);
        ++r.commands_emitted;
      }
      cursor += flen;
      r.bytes_consumed = cursor;
    }

    return r;
  }
};

// Helper builders for constructing SBE frames.
namespace sbe {

inline std::size_t write_new_limit(std::byte *dst, OrderId id, Price px,
                                   Quantity qty, Side side) noexcept {
  auto *m = reinterpret_cast<NewLimitMsg *>(dst);
  *m = {};
  m->header.length = sizeof(NewLimitMsg);
  m->header.msg_type = static_cast<uint8_t>(MsgType::NewLimit);
  m->header.side = (side == Side::Bid) ? 0 : 1;
  m->order_id = id;
  m->price = px;
  m->quantity = qty;
  return sizeof(NewLimitMsg);
}

inline std::size_t write_new_market(std::byte *dst, OrderId id, Quantity qty,
                                    Side side) noexcept {
  auto *m = reinterpret_cast<NewMarketMsg *>(dst);
  *m = {};
  m->header.length = sizeof(NewMarketMsg);
  m->header.msg_type = static_cast<uint8_t>(MsgType::NewMarket);
  m->header.side = (side == Side::Bid) ? 0 : 1;
  m->order_id = id;
  m->quantity = qty;
  return sizeof(NewMarketMsg);
}

inline std::size_t write_cancel(std::byte *dst, OrderId id,
                                Side side) noexcept {
  auto *m = reinterpret_cast<CancelMsg *>(dst);
  *m = {};
  m->header.length = sizeof(CancelMsg);
  m->header.msg_type = static_cast<uint8_t>(MsgType::Cancel);
  m->header.side = (side == Side::Bid) ? 0 : 1;
  m->order_id = id;
  return sizeof(CancelMsg);
}

} // namespace sbe

} // namespace exchange
