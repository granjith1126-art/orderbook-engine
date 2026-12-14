// test_v2_specific.cpp - behaviour that only exists in v2: the fixed price
// range and tick grid, and best-price tracking across gaps in the array.
#include <gtest/gtest.h>

#include "obe/v2/order_book.hpp"
#include "recording_listener.hpp"

namespace obe::v2 {
namespace {

using test::RecordingListener;

TEST(V2OrderBook, RejectsPricesOutsideRangeOrOffTick) {
  RecordingListener events;
  OrderBook book{events, Config{.min_price = 1000, .max_price = 2000, .tick_size = 5}};

  EXPECT_FALSE(book.add_limit(1, Side::Buy, 995, 10));   // below range
  EXPECT_FALSE(book.add_limit(2, Side::Buy, 2005, 10));  // above range
  EXPECT_FALSE(book.add_limit(3, Side::Buy, 1502, 10));  // not on the 5-tick grid
  EXPECT_TRUE(book.add_limit(4, Side::Buy, 1000, 10));   // edges are allowed
  EXPECT_TRUE(book.add_limit(5, Side::Sell, 2000, 10));
  EXPECT_FALSE(book.modify(4, 2005, 10));                // modify is checked too

  ASSERT_EQ(events.rejected.size(), 4u);
  for (const auto& r : events.rejected) {
    EXPECT_EQ(r.reason, RejectReason::PriceOutOfRange);
  }
  EXPECT_EQ(book.best_bid(), 1000);
  EXPECT_EQ(book.best_ask(), 2000);
  EXPECT_EQ(book.volume_at(Side::Buy, 1502), 0);  // off-grid query is just 0
}

TEST(V2OrderBook, BestPriceSkipsEmptyLevelsWhenTopEmpties) {
  RecordingListener events;
  OrderBook book{events};
  book.add_limit(1, Side::Buy, 500, 1);
  book.add_limit(2, Side::Buy, 100, 1);  // 400 empty slots below the best
  book.add_limit(3, Side::Sell, 900, 1);
  book.add_limit(4, Side::Sell, 1500, 1);

  book.cancel(1);
  EXPECT_EQ(book.best_bid(), 100);
  book.cancel(3);
  EXPECT_EQ(book.best_ask(), 1500);
  book.cancel(2);
  book.cancel(4);
  EXPECT_FALSE(book.best_bid().has_value());
  EXPECT_FALSE(book.best_ask().has_value());

  // The book works normally again after being emptied.
  book.add_limit(5, Side::Sell, 700, 3);
  book.add_market(6, Side::Buy, 3);
  ASSERT_EQ(events.trades.size(), 1u);
  EXPECT_EQ(events.trades[0].price, 700);
}

TEST(V2OrderBook, DepthListsBestLevelsInOrder) {
  RecordingListener events;
  OrderBook book{events};
  book.add_limit(1, Side::Buy, 100, 1);
  book.add_limit(2, Side::Buy, 105, 2);
  book.add_limit(3, Side::Buy, 90, 3);
  const auto d = book.depth(Side::Buy, 2);
  ASSERT_EQ(d.size(), 2u);
  EXPECT_EQ(d[0].price, 105);
  EXPECT_EQ(d[1].price, 100);
  EXPECT_EQ(book.depth(Side::Sell, 5).size(), 0u);
}

}  // namespace
}  // namespace obe::v2
