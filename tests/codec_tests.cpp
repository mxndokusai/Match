#include <gtest/gtest.h>

#include <fix_codec.hpp>
#include <sbe_codec.hpp>

#include <cstring>
#include <span>
#include <string>
#include <vector>

// Codec tests (FIX and SBE).
//
// Tested in isolation without other services.
// Bytes go in, Commands come out via sink callback.
//   - Happy path: one well-formed message in one buffer.
//   - Streaming: multiple messages concatenated.
//   - Partial frames: a message split across two parse_into() calls,
//     simulating the per-recv() reassembly that the session does.
//   - Malformed input: bad checksums, wrong lengths, unknown msg types.

using namespace exchange;

namespace {

// Helper: collect Commands from a codec into a vector.
struct CommandCollector {
  std::vector<std::pair<uint64_t, Command>> got;
  CommandSink sink() {
    return [this](uint64_t sid, const Command &c) { got.emplace_back(sid, c); };
  }
};

// Build a FIX 4.4 frame: prefix + body + checksum, with body_length and
// checksum computed correctly.
//
// Body is given as the contents between (and not including) the BodyLength
// SOH and the CheckSum field. Caller supplies "35=A|49=X|56=Y|34=1|..."
// with '|' for SOH, which we substitute.
std::string make_fix(std::string body_with_pipes) {
  std::string body = body_with_pipes;
  for (auto &c : body)
    if (c == '|')
      c = fix::SOH;

  std::string prefix = "8=FIX.4.4";
  prefix += fix::SOH;
  std::string blen = "9=" + std::to_string(body.size());
  blen += fix::SOH;

  std::string preamble = prefix + blen;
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

std::span<const std::byte> as_bytes(const std::string &s) {
  return {reinterpret_cast<const std::byte *>(s.data()), s.size()};
}

} // namespace

// FIX inbound codec.
TEST(FixCodec, ParsesNewOrderSingleLimit) {
  FixInboundCodec codec;
  CommandCollector cc;
  // BUY 100 @ 50 limit, symbol "ABC", ClOrdID "ord1".
  auto frame = make_fix("35=D|49=CLIENT|56=EX|34=2|52=20260517-12:00:00|"
                        "11=ord1|55=ABC|54=1|38=100|40=2|44=50|");
  auto r = codec.parse_into(42, as_bytes(frame), cc.sink());

  EXPECT_FALSE(r.fatal_error);
  EXPECT_EQ(r.bytes_consumed, frame.size());
  EXPECT_EQ(r.commands_emitted, 1u);
  ASSERT_EQ(cc.got.size(), 1u);
  EXPECT_EQ(cc.got[0].first, 42u);
  const Command &c = cc.got[0].second;
  EXPECT_EQ(c.type, CmdType::AddLimit);
  EXPECT_EQ(c.limit.qty, 100u);
  EXPECT_EQ(c.limit.price, 50);
  EXPECT_EQ(c.limit.side, Side::Bid);
}

TEST(FixCodec, ParsesNewOrderSingleMarketSell) {
  FixInboundCodec codec;
  CommandCollector cc;
  auto frame = make_fix("35=D|49=CLIENT|56=EX|34=3|52=20260517-12:00:00|"
                        "11=ord2|55=ABC|54=2|38=25|40=1|");
  auto r = codec.parse_into(7, as_bytes(frame), cc.sink());
  EXPECT_FALSE(r.fatal_error);
  ASSERT_EQ(cc.got.size(), 1u);
  EXPECT_EQ(cc.got[0].second.type, CmdType::MarketSell);
  EXPECT_EQ(cc.got[0].second.market.qty, 25u);
  EXPECT_EQ(cc.got[0].second.market.side, Side::Ask);
}

TEST(FixCodec, ParsesCancelRequest) {
  FixInboundCodec codec;
  CommandCollector cc;
  auto frame = make_fix("35=F|49=CLIENT|56=EX|34=4|52=20260517-12:00:00|"
                        "11=cxl1|41=ord1|55=ABC|54=1|");
  auto r = codec.parse_into(99, as_bytes(frame), cc.sink());
  EXPECT_FALSE(r.fatal_error);
  ASSERT_EQ(cc.got.size(), 1u);
  EXPECT_EQ(cc.got[0].second.type, CmdType::Cancel);
  // The OrderId in the Cancel command should equal hash("ord1") - the
  // same hash applied when ord1 was added.
  EXPECT_EQ(cc.got[0].second.cancel.id, fix::hash_clordid("ord1"));
}

TEST(FixCodec, MultipleMessagesInOneBuffer) {
  FixInboundCodec codec;
  CommandCollector cc;
  auto f1 = make_fix("35=D|11=a|55=X|54=1|38=10|40=2|44=100|");
  auto f2 = make_fix("35=D|11=b|55=X|54=2|38=5|40=2|44=101|");
  auto f3 = make_fix("35=F|11=c|41=a|55=X|54=1|");
  std::string combined = f1 + f2 + f3;

  auto r = codec.parse_into(1, as_bytes(combined), cc.sink());
  EXPECT_FALSE(r.fatal_error);
  EXPECT_EQ(r.bytes_consumed, combined.size());
  EXPECT_EQ(r.commands_emitted, 3u);
  ASSERT_EQ(cc.got.size(), 3u);
  EXPECT_EQ(cc.got[0].second.type, CmdType::AddLimit);
  EXPECT_EQ(cc.got[1].second.type, CmdType::AddLimit);
  EXPECT_EQ(cc.got[2].second.type, CmdType::Cancel);
}

TEST(FixCodec, PartialFrameWaits) {
  FixInboundCodec codec;
  CommandCollector cc;
  auto frame = make_fix("35=D|11=ord|55=X|54=1|38=10|40=2|44=100|");
  // Feed only the first half.
  const std::size_t half = frame.size() / 2;
  auto r = codec.parse_into(1, as_bytes(frame).first(half), cc.sink());
  EXPECT_FALSE(r.fatal_error);
  EXPECT_EQ(r.commands_emitted, 0u);
  EXPECT_EQ(r.bytes_consumed, 0u);

  // Feed the whole thing on the next call (simulating session-side
  // buffer accumulation).
  auto r2 = codec.parse_into(1, as_bytes(frame), cc.sink());
  EXPECT_FALSE(r2.fatal_error);
  EXPECT_EQ(r2.commands_emitted, 1u);
  EXPECT_EQ(r2.bytes_consumed, frame.size());
}

TEST(FixCodec, BadChecksumIsFatal) {
  FixInboundCodec codec;
  CommandCollector cc;
  auto frame = make_fix("35=D|11=ord|55=X|54=1|38=10|40=2|44=100|");
  // Corrupt one byte of the checksum (last 4 chars are "NNN\x01").
  frame[frame.size() - 2] = (frame[frame.size() - 2] == '0') ? '1' : '0';
  auto r = codec.parse_into(1, as_bytes(frame), cc.sink());
  EXPECT_TRUE(r.fatal_error);
  EXPECT_EQ(cc.got.size(), 0u);
}

TEST(FixCodec, LogonIsAcceptedNoCommand) {
  FixInboundCodec codec;
  CommandCollector cc;
  auto frame = make_fix("35=A|49=CLIENT|56=EX|34=1|52=20260517-12:00:00|"
                        "98=0|108=30|");
  auto r = codec.parse_into(1, as_bytes(frame), cc.sink());
  EXPECT_FALSE(r.fatal_error);
  EXPECT_EQ(r.commands_emitted, 0u);
  EXPECT_EQ(r.bytes_consumed, frame.size());
}

// SBE inbound codec.
TEST(SbeCodec, ParsesNewLimit) {
  SbeInboundCodec codec;
  CommandCollector cc;
  std::byte buf[sizeof(sbe::NewLimitMsg)];
  const auto n =
      sbe::write_new_limit(buf, /*id=*/123, /*px=*/4200, /*qty=*/77, Side::Bid);
  ASSERT_EQ(n, sizeof(sbe::NewLimitMsg));

  auto r = codec.parse_into(5, {buf, n}, cc.sink());
  EXPECT_FALSE(r.fatal_error);
  EXPECT_EQ(r.bytes_consumed, n);
  EXPECT_EQ(r.commands_emitted, 1u);
  ASSERT_EQ(cc.got.size(), 1u);
  EXPECT_EQ(cc.got[0].second.type, CmdType::AddLimit);
  EXPECT_EQ(cc.got[0].second.limit.id, 123u);
  EXPECT_EQ(cc.got[0].second.limit.price, 4200);
  EXPECT_EQ(cc.got[0].second.limit.qty, 77u);
  EXPECT_EQ(cc.got[0].second.limit.side, Side::Bid);
}

TEST(SbeCodec, ParsesNewMarketAsk) {
  SbeInboundCodec codec;
  CommandCollector cc;
  std::byte buf[sizeof(sbe::NewMarketMsg)];
  sbe::write_new_market(buf, 9, 50, Side::Ask);
  auto r = codec.parse_into(0, {buf, sizeof(sbe::NewMarketMsg)}, cc.sink());
  EXPECT_FALSE(r.fatal_error);
  ASSERT_EQ(cc.got.size(), 1u);
  EXPECT_EQ(cc.got[0].second.type, CmdType::MarketSell);
  EXPECT_EQ(cc.got[0].second.market.qty, 50u);
}

TEST(SbeCodec, ParsesCancel) {
  SbeInboundCodec codec;
  CommandCollector cc;
  std::byte buf[sizeof(sbe::CancelMsg)];
  sbe::write_cancel(buf, 42, Side::Bid);
  auto r = codec.parse_into(0, {buf, sizeof(sbe::CancelMsg)}, cc.sink());
  EXPECT_FALSE(r.fatal_error);
  ASSERT_EQ(cc.got.size(), 1u);
  EXPECT_EQ(cc.got[0].second.type, CmdType::Cancel);
  EXPECT_EQ(cc.got[0].second.cancel.id, 42u);
}

TEST(SbeCodec, ParsesMultipleFramesInOneBuffer) {
  SbeInboundCodec codec;
  CommandCollector cc;
  std::byte buf[sizeof(sbe::NewLimitMsg) + sizeof(sbe::NewMarketMsg) +
                sizeof(sbe::CancelMsg)];
  std::size_t off = 0;
  off += sbe::write_new_limit(buf + off, 1, 100, 10, Side::Bid);
  off += sbe::write_new_market(buf + off, 2, 5, Side::Ask);
  off += sbe::write_cancel(buf + off, 1, Side::Bid);

  auto r = codec.parse_into(0, {buf, off}, cc.sink());
  EXPECT_FALSE(r.fatal_error);
  EXPECT_EQ(r.commands_emitted, 3u);
  EXPECT_EQ(r.bytes_consumed, off);
  ASSERT_EQ(cc.got.size(), 3u);
  EXPECT_EQ(cc.got[0].second.type, CmdType::AddLimit);
  EXPECT_EQ(cc.got[1].second.type, CmdType::MarketSell);
  EXPECT_EQ(cc.got[2].second.type, CmdType::Cancel);
}

TEST(SbeCodec, PartialFrameWaits) {
  SbeInboundCodec codec;
  CommandCollector cc;
  std::byte buf[sizeof(sbe::NewLimitMsg)];
  sbe::write_new_limit(buf, 1, 100, 10, Side::Bid);
  // Feed only half the frame.
  auto r = codec.parse_into(0, {buf, sizeof(buf) / 2}, cc.sink());
  EXPECT_FALSE(r.fatal_error);
  EXPECT_EQ(r.commands_emitted, 0u);
  EXPECT_EQ(r.bytes_consumed, 0u);
  // Feed the whole thing.
  auto r2 = codec.parse_into(0, {buf, sizeof(buf)}, cc.sink());
  EXPECT_FALSE(r2.fatal_error);
  EXPECT_EQ(r2.commands_emitted, 1u);
}

TEST(SbeCodec, UnknownMsgTypeIsFatal) {
  SbeInboundCodec codec;
  CommandCollector cc;
  std::byte buf[sizeof(sbe::FrameHeader) + 8] = {};
  auto *h = reinterpret_cast<sbe::FrameHeader *>(buf);
  h->length = sizeof(buf);
  h->msg_type = 99;
  auto r = codec.parse_into(0, {buf, sizeof(buf)}, cc.sink());
  EXPECT_TRUE(r.fatal_error);
}
