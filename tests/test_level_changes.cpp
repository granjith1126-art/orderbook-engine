// test_level_changes.cpp - the stream that feeds the FPGA module.
#include <gtest/gtest.h>

#include <map>

#include "obe/sim/level_changes.hpp"
#include "obe/sim/order_generator.hpp"
#include "obe/v1/order_book.hpp"
#include "obe/v4/order_book.hpp"

namespace obe {
namespace {

// Rebuild the book from the changes alone. After every request the best bid and
// ask must be the book's, and no level may ever go below zero.
template <class Book>
void rebuild_and_compare(StpPolicy stp) {
  sim::LevelChanges changes;
  Book book{changes, stp};
  sim::OrderGenerator orders({.seed = 11, .owners = 5, .p_iceberg = 0.2, .p_stop = 0.1});

  std::map<Price, Qty> bids, asks;
  std::size_t used = 0;
  for (int i = 0; i < 100'000; ++i) {
    sim::apply(book, orders.next());
    changes.end_request(book);
    for (; used < changes.all().size(); ++used) {
      const auto& c = changes.all()[used];
      auto& side = c.side == Side::Buy ? bids : asks;
      ASSERT_GT(c.qty, 0);
      const Qty now = side[c.price] += c.add ? c.qty : -c.qty;
      ASSERT_GE(now, 0) << "request " << i;
      if (now == 0) side.erase(c.price);
      ASSERT_EQ(c.last, used + 1 == changes.all().size()) << "request " << i;
    }
    TopOfBook top;
    if (!bids.empty()) top.bid_price = bids.rbegin()->first, top.bid_qty = bids.rbegin()->second;
    if (!asks.empty()) top.ask_price = asks.begin()->first, top.ask_qty = asks.begin()->second;
    ASSERT_EQ(top, book.top_of_book()) << "request " << i;
  }
  EXPECT_EQ(bids.size(), book.level_count(Side::Buy));
  EXPECT_EQ(asks.size(), book.level_count(Side::Sell));
}

TEST(LevelChanges, RebuildTheBookV1) { rebuild_and_compare<v1::OrderBook>(StpPolicy::Off); }
TEST(LevelChanges, RebuildTheBookV4) { rebuild_and_compare<v4::OrderBook>(StpPolicy::Off); }
TEST(LevelChanges, RebuildTheBookWithSelfTradePrevention) {
  for (const auto stp : {StpPolicy::CancelNewest, StpPolicy::CancelOldest, StpPolicy::CancelBoth}) {
    rebuild_and_compare<v4::OrderBook>(stp);
  }
}

TEST(LevelChanges, ATradeThatRestsIsOneRequest) {
  sim::LevelChanges changes;
  v4::BasicOrderBook<sim::LevelChanges> book{changes};
  book.add_limit(1, Side::Sell, 100, 10);
  changes.end_request(book);
  book.add_limit(2, Side::Buy, 101, 25);  // takes 10 at 100, the other 15 rest at 101
  changes.end_request(book);
  book.cancel(99);                        // rejected: no change
  changes.end_request(book);

  const auto& c = changes.all();
  ASSERT_EQ(c.size(), 3u);
  EXPECT_TRUE(c[0].last);
  EXPECT_TRUE(c[1].side == Side::Sell && !c[1].add && c[1].price == 100 && c[1].qty == 10 && !c[1].last);
  EXPECT_TRUE(c[2].side == Side::Buy && c[2].add && c[2].price == 101 && c[2].qty == 15 && c[2].last);
}

}  // namespace
}  // namespace obe
