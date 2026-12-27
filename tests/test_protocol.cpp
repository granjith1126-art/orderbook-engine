// test_protocol.cpp - every message type survives encode -> decode, and
// broken or partial input is handled safely.
#include <gtest/gtest.h>

#include "obe/net/protocol.hpp"

namespace obe::net {
namespace {

// Encode, decode, and re-encode; the two byte strings must be identical.
void roundtrip(const Message& m) {
  std::vector<std::uint8_t> bytes;
  encode(m, bytes);
  ASSERT_EQ(bytes.size(), wire_size(bytes[0]));
  const DecodeResult r = decode(bytes);
  ASSERT_EQ(r.status, DecodeResult::Status::Ok);
  EXPECT_EQ(r.consumed, bytes.size());
  EXPECT_EQ(r.message.index(), m.index());
  std::vector<std::uint8_t> again;
  encode(r.message, again);
  EXPECT_EQ(again, bytes);
}

TEST(Protocol, EveryMessageTypeRoundTrips) {
  roundtrip(NewLimit{Side::Sell, 42, 245035, 100});
  roundtrip(NewMarket{Side::Buy, 7, 1'000'000});
  roundtrip(CancelReq{UINT64_MAX});
  roundtrip(ModifyReq{9, 1, 2});
  roundtrip(Accepted{1});
  roundtrip(Rejected{RejectReason::PriceOutOfRange, 3});
  roundtrip(Rested{4, 5, 6});
  roundtrip(Fill{Side::Buy, true, 8, 9, 10});
  roundtrip(Cancelled{11, 12});
  roundtrip(TopOfBookMsg{100, 1, 105, 2});
  roundtrip(TradePrint{Side::Sell, 101, 3});
  roundtrip(NewIceberg{Side::Buy, 1, 100, 500, 50});
  roundtrip(NewStop{Side::Sell, 2, 99, 98, 10});
  roundtrip(StopTriggered{2});
}

TEST(Protocol, FieldsAreDecodedCorrectly) {
  std::vector<std::uint8_t> bytes;
  encode(NewLimit{Side::Sell, 42, 245035, 100}, bytes);
  const auto m = std::get<NewLimit>(decode(bytes).message);
  EXPECT_EQ(m.side, Side::Sell);
  EXPECT_EQ(m.id, 42u);
  EXPECT_EQ(m.price, 245035);
  EXPECT_EQ(m.qty, 100);
}

TEST(Protocol, PartialMessageNeedsMoreBytes) {
  std::vector<std::uint8_t> bytes;
  encode(NewLimit{Side::Buy, 1, 2, 3}, bytes);
  for (std::size_t n = 0; n < bytes.size(); ++n) {
    EXPECT_EQ(decode(std::span(bytes.data(), n)).status, DecodeResult::Status::NeedMore) << n;
  }
}

TEST(Protocol, TwoMessagesBackToBack) {
  std::vector<std::uint8_t> bytes;
  encode(CancelReq{1}, bytes);
  encode(Accepted{2}, bytes);
  const auto first = decode(bytes);
  ASSERT_EQ(first.status, DecodeResult::Status::Ok);
  const auto second = decode(std::span(bytes).subspan(first.consumed));
  ASSERT_EQ(second.status, DecodeResult::Status::Ok);
  EXPECT_EQ(std::get<Accepted>(second.message).id, 2u);
}

TEST(Protocol, GarbageIsInvalid) {
  const std::vector<std::uint8_t> unknown_type{99, 0, 0, 0};
  EXPECT_EQ(decode(unknown_type).status, DecodeResult::Status::Invalid);

  std::vector<std::uint8_t> bad_side;
  encode(NewMarket{Side::Buy, 1, 1}, bad_side);
  bad_side[1] = 7;  // side must be 0 or 1
  EXPECT_EQ(decode(bad_side).status, DecodeResult::Status::Invalid);
}

}  // namespace
}  // namespace obe::net
