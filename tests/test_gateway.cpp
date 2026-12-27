// test_gateway.cpp - the gateway's routing, id mapping and bookkeeping,
// tested without any sockets.
#include <gtest/gtest.h>

#include <type_traits>
#include <variant>

#include "obe/net/gateway.hpp"
#include "obe/sim/order_generator.hpp"

namespace obe::net {
namespace {

// Helpers: send one request, and decode everything a client has received.
void send(Gateway& gw, ClientId c, const Message& m) {
  std::vector<std::uint8_t> bytes;
  encode(m, bytes);
  ASSERT_TRUE(gw.on_bytes(c, bytes));
}

std::vector<Message> received(Gateway& gw, ClientId c) {
  const auto bytes = gw.take_output(c);
  std::vector<Message> out;
  std::size_t pos = 0;
  while (pos < bytes.size()) {
    const auto r = decode(std::span(bytes).subspan(pos));
    EXPECT_EQ(r.status, DecodeResult::Status::Ok);
    if (r.status != DecodeResult::Status::Ok) break;
    out.push_back(r.message);
    pos += r.consumed;
  }
  return out;
}

template <class T>
std::vector<T> only(const std::vector<Message>& msgs) {
  std::vector<T> out;
  for (const auto& m : msgs) {
    if (auto p = std::get_if<T>(&m)) out.push_back(*p);
  }
  return out;
}

TEST(Gateway, RoutesPrivateReportsAndBroadcastsMarketData) {
  Gateway gw;
  gw.on_connect(1);
  gw.on_connect(2);
  gw.on_connect(3);  // a market-data watcher that never trades

  send(gw, 1, NewLimit{Side::Sell, 10, 500, 7});
  send(gw, 2, NewLimit{Side::Buy, 10, 505, 5});  // same client id 10 is fine: different client

  const auto a = received(gw, 1);
  const auto b = received(gw, 2);
  const auto c = received(gw, 3);

  // Seller: accepted, rested, then filled as maker.
  ASSERT_EQ(only<Rested>(a).size(), 1u);
  ASSERT_EQ(only<Fill>(a).size(), 1u);
  EXPECT_TRUE(only<Fill>(a)[0].is_maker);
  EXPECT_EQ(only<Fill>(a)[0].id, 10u);
  EXPECT_EQ(only<Fill>(a)[0].qty, 5);

  // Buyer: filled as taker at the seller's price, accepted, nothing rests.
  ASSERT_EQ(only<Fill>(b).size(), 1u);
  EXPECT_FALSE(only<Fill>(b)[0].is_maker);
  EXPECT_EQ(only<Fill>(b)[0].price, 500);
  EXPECT_EQ(only<Accepted>(b).size(), 1u);
  EXPECT_TRUE(only<Rested>(b).empty());

  // Everyone sees the public trade print and top-of-book updates; the
  // watcher sees no private messages.
  for (const auto* msgs : {&a, &b, &c}) {
    EXPECT_EQ(only<TradePrint>(*msgs).size(), 1u);
    EXPECT_FALSE(only<TopOfBookMsg>(*msgs).empty());
  }
  EXPECT_TRUE(only<Fill>(c).empty());
  EXPECT_EQ(gw.book().volume_at(Side::Sell, 500), 2);
}

TEST(Gateway, CancelModifyAndUnknownIds) {
  Gateway gw;
  gw.on_connect(1);
  gw.on_connect(2);
  send(gw, 1, NewLimit{Side::Buy, 1, 100, 10});
  received(gw, 1);

  send(gw, 2, CancelReq{1});  // client 2 cannot cancel client 1's order
  ASSERT_EQ(only<Rejected>(received(gw, 2)).size(), 1u);

  send(gw, 1, ModifyReq{1, 100, 4});  // shrink in place
  EXPECT_EQ(gw.book().volume_at(Side::Buy, 100), 4);
  send(gw, 1, ModifyReq{1, 102, 4});  // re-price
  EXPECT_EQ(gw.book().volume_at(Side::Buy, 102), 4);
  send(gw, 1, CancelReq{1});
  const auto msgs = received(gw, 1);
  ASSERT_EQ(only<Cancelled>(msgs).size(), 1u);
  EXPECT_EQ(only<Cancelled>(msgs)[0].qty, 4);
  EXPECT_EQ(gw.book().order_count(), 0u);

  send(gw, 1, CancelReq{1});  // already gone
  ASSERT_EQ(only<Rejected>(received(gw, 1)).size(), 1u);
}

TEST(Gateway, BookRejectsAreReportedWithClientId) {
  Gateway gw;
  gw.on_connect(1);
  send(gw, 1, NewLimit{Side::Buy, 77, 100, 0});
  const auto rej = only<Rejected>(received(gw, 1));
  ASSERT_EQ(rej.size(), 1u);
  EXPECT_EQ(rej[0].id, 77u);
  EXPECT_EQ(rej[0].reason, RejectReason::InvalidQuantity);
}

TEST(Gateway, HugeQuantitiesAreRejectedBeforeTheyCanOverflow) {
  Gateway gw;
  gw.on_connect(1);
  send(gw, 1, NewLimit{Side::Buy, 1, 100, INT64_MAX});
  send(gw, 1, NewLimit{Side::Buy, 2, 100, kMaxOrderQty});
  send(gw, 1, ModifyReq{2, 100, kMaxOrderQty + 1});
  const auto rej = only<Rejected>(received(gw, 1));
  ASSERT_EQ(rej.size(), 2u);
  EXPECT_EQ(rej[1].reason, RejectReason::InvalidQuantity);
  EXPECT_EQ(gw.book().volume_at(Side::Buy, 100), kMaxOrderQty);
}

TEST(Gateway, DisconnectCancelsRestingOrders) {
  Gateway gw;
  gw.on_connect(1);
  gw.on_connect(2);
  send(gw, 1, NewLimit{Side::Buy, 1, 100, 10});
  send(gw, 1, NewLimit{Side::Sell, 2, 110, 10});
  send(gw, 2, NewLimit{Side::Buy, 1, 99, 10});
  EXPECT_EQ(gw.book().order_count(), 3u);
  gw.on_disconnect(1);
  EXPECT_EQ(gw.book().order_count(), 1u);
  EXPECT_EQ(gw.book().best_bid(), 99);
}

TEST(Gateway, SplitAndMergedPacketsAreReassembled) {
  Gateway gw;
  gw.on_connect(1);
  std::vector<std::uint8_t> bytes;
  encode(NewLimit{Side::Buy, 1, 100, 1}, bytes);
  encode(NewLimit{Side::Buy, 2, 101, 1}, bytes);
  encode(NewLimit{Side::Buy, 3, 102, 1}, bytes);
  // Deliver in awkward 7-byte pieces, as TCP is allowed to.
  for (std::size_t i = 0; i < bytes.size(); i += 7) {
    const std::size_t n = std::min<std::size_t>(7, bytes.size() - i);
    ASSERT_TRUE(gw.on_bytes(1, std::span(bytes).subspan(i, n)));
  }
  EXPECT_EQ(gw.book().order_count(), 3u);
  EXPECT_EQ(gw.book().best_bid(), 102);
}

TEST(Gateway, GarbageDisconnects) {
  Gateway gw;
  gw.on_connect(1);
  const std::vector<std::uint8_t> junk{200, 1, 2, 3};
  EXPECT_FALSE(gw.on_bytes(1, junk));
}

// Two clients replay random streams; after every request, the number of
// orders the gateway thinks are live must equal what the book holds.
class GatewayRandom : public ::testing::TestWithParam<StpPolicy> {};
TEST_P(GatewayRandom, BookkeepingStaysInSync) {
  Gateway gw{GetParam()};
  gw.on_connect(1);
  gw.on_connect(2);
  sim::OrderGenerator g1({.seed = 21, .p_iceberg = 0.2, .p_stop = 0.1});
  sim::OrderGenerator g2({.seed = 22, .p_iceberg = 0.2, .p_stop = 0.1});
  auto to_msg = [](const sim::Command& c) -> Message {
    switch (c.type) {
      case sim::CommandType::AddLimit:     return NewLimit{c.side, c.id, c.price, c.qty};
      case sim::CommandType::AddMarket:    return NewMarket{c.side, c.id, c.qty};
      case sim::CommandType::Cancel:       return CancelReq{c.id};
      case sim::CommandType::Modify:       return ModifyReq{c.id, c.price, c.qty};
      case sim::CommandType::AddIceberg:   return NewIceberg{c.side, c.id, c.price, c.qty, c.extra};
      case sim::CommandType::AddStop:
      case sim::CommandType::AddStopLimit: return NewStop{c.side, c.id, c.extra, c.price, c.qty};
    }
    return CancelReq{0};
  };
  std::size_t fills = 0;
  for (int i = 0; i < 50'000; ++i) {
    send(gw, 1, to_msg(g1.next()));
    send(gw, 2, to_msg(g2.next()));
    for (ClientId c : {1u, 2u}) fills += only<Fill>(received(gw, c)).size();
    ASSERT_EQ(gw.tracked_live_orders(), gw.book().order_count() + gw.book().stop_count()) << "after step " << i;
  }
  EXPECT_GT(fills, 1000u);
  gw.on_disconnect(1);
  gw.on_disconnect(2);
  EXPECT_EQ(gw.book().order_count(), 0u);
  EXPECT_EQ(gw.book().stop_count(), 0u);
  EXPECT_EQ(gw.tracked_live_orders(), 0u);
}
INSTANTIATE_TEST_SUITE_P(Policies, GatewayRandom,
                         ::testing::Values(StpPolicy::Off, StpPolicy::CancelNewest, StpPolicy::CancelOldest,
                                           StpPolicy::CancelBoth),
                         [](const auto& param) { return std::string(to_string(param.param)); });

TEST(Gateway, SelfTradePreventionTreatsEachClientAsOneOwner) {
  Gateway gw{StpPolicy::CancelOldest};
  gw.on_connect(1);
  gw.on_connect(2);
  send(gw, 1, NewLimit{Side::Sell, 1, 100, 5});
  send(gw, 1, NewLimit{Side::Buy, 2, 100, 5});  // own order: #1 is cancelled, #2 rests
  const auto a = received(gw, 1);
  EXPECT_TRUE(only<Fill>(a).empty());
  ASSERT_EQ(only<Cancelled>(a).size(), 1u);
  EXPECT_EQ(only<Cancelled>(a)[0].id, 1u);
  send(gw, 2, NewLimit{Side::Sell, 1, 100, 5});  // somebody else: trades
  EXPECT_EQ(only<Fill>(received(gw, 2)).size(), 1u);
}

TEST(Gateway, IcebergHidesItsSizeFromTheMarket) {
  Gateway gw;
  gw.on_connect(1);
  gw.on_connect(2);
  send(gw, 1, NewIceberg{Side::Sell, 1, 100, 50, 10});
  EXPECT_EQ(only<TopOfBookMsg>(received(gw, 2)).at(0).ask_qty, 10);
  send(gw, 2, NewMarket{Side::Buy, 1, 15});
  EXPECT_EQ(only<TopOfBookMsg>(received(gw, 2)).at(0).ask_qty, 5);
  const auto rested = only<Rested>(received(gw, 1));
  ASSERT_EQ(rested.size(), 2u);  // on entry, and when the second part appeared
  send(gw, 1, CancelReq{1});
  EXPECT_EQ(only<Cancelled>(received(gw, 1)).at(0).qty, 35);
}

TEST(Gateway, StopOrderReportsAndDisconnect) {
  Gateway gw;
  gw.on_connect(1);
  gw.on_connect(2);
  send(gw, 2, NewLimit{Side::Sell, 1, 100, 5});
  send(gw, 1, NewStop{Side::Buy, 1, 100, 0, 3});    // market order once 100 trades
  send(gw, 1, NewStop{Side::Buy, 2, 200, 210, 3});  // never reached
  EXPECT_EQ(only<Accepted>(received(gw, 1)).size(), 2u);
  EXPECT_EQ(gw.book().stop_count(), 2u);

  send(gw, 2, NewMarket{Side::Buy, 2, 1});
  const auto a = received(gw, 1);
  ASSERT_EQ(only<StopTriggered>(a).size(), 1u);
  EXPECT_EQ(only<StopTriggered>(a)[0].id, 1u);
  EXPECT_EQ(only<Fill>(a).at(0).qty, 3);
  gw.on_disconnect(1);
  EXPECT_EQ(gw.book().stop_count(), 0u);
}

}  // namespace
}  // namespace obe::net
