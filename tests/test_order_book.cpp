// test_order_book.cpp - unit tests for the matching rules.
//
// The tests are "typed tests": each one runs against every order book type in
// `BookTypes`. Adding a new version to that list runs this whole suite
// against it too.
#include <gtest/gtest.h>

#include "obe/order_book_concept.hpp"
#include "obe/sim/order_generator.hpp"
#include "obe/v1/order_book.hpp"
#include "obe/v2/order_book.hpp"
#include "obe/v3/order_book.hpp"
#include "obe/v4/order_book.hpp"
#include "recording_listener.hpp"

namespace obe {
namespace {

using test::RecordingListener;

static_assert(OrderBook<v1::OrderBook>, "v1 must satisfy the OrderBook concept");
static_assert(OrderBook<v2::OrderBook>, "v2 must satisfy the OrderBook concept");
static_assert(OrderBook<v3::OrderBook>, "v3 must satisfy the OrderBook concept");
static_assert(OrderBook<v4::OrderBook>, "v4 must satisfy the OrderBook concept");

template <class Book>
class OrderBookTest : public ::testing::Test {
 protected:
  RecordingListener events;
  Book book{events};
};

using BookTypes = ::testing::Types<v1::OrderBook, v2::OrderBook, v3::OrderBook, v4::OrderBook>;
TYPED_TEST_SUITE(OrderBookTest, BookTypes);

// Shorthand used throughout.
constexpr Side BUY  = Side::Buy;
constexpr Side SELL = Side::Sell;

void expect_trade(const Trade& t, OrderId taker, OrderId maker, Side taker_side, Price px, Qty qty) {
  EXPECT_EQ(t.taker_id, taker);
  EXPECT_EQ(t.maker_id, maker);
  EXPECT_EQ(t.taker_side, taker_side);
  EXPECT_EQ(t.price, px);
  EXPECT_EQ(t.qty, qty);
}

// ---------------------------------------------------------------------------
// Basics
// ---------------------------------------------------------------------------

TYPED_TEST(OrderBookTest, EmptyBookHasNoBestPrices) {
  EXPECT_FALSE(this->book.best_bid().has_value());
  EXPECT_FALSE(this->book.best_ask().has_value());
  EXPECT_EQ(this->book.order_count(), 0u);
  EXPECT_EQ(this->book.top_of_book(), TopOfBook{});
}

TYPED_TEST(OrderBookTest, NonCrossingOrdersRest) {
  EXPECT_TRUE(this->book.add_limit(1, BUY, 100, 10));
  EXPECT_TRUE(this->book.add_limit(2, SELL, 105, 7));

  EXPECT_EQ(this->book.best_bid(), 100);
  EXPECT_EQ(this->book.best_ask(), 105);
  EXPECT_EQ(this->book.order_count(), 2u);
  EXPECT_TRUE(this->events.trades.empty());
  ASSERT_EQ(this->events.rested.size(), 2u);
  EXPECT_EQ(this->events.rested[1].qty, 7);
}

TYPED_TEST(OrderBookTest, BestBidIsHighestAndBestAskIsLowest) {
  this->book.add_limit(1, BUY, 99, 1);
  this->book.add_limit(2, BUY, 101, 1);
  this->book.add_limit(3, BUY, 100, 1);
  this->book.add_limit(4, SELL, 110, 1);
  this->book.add_limit(5, SELL, 108, 1);
  this->book.add_limit(6, SELL, 109, 1);
  EXPECT_EQ(this->book.best_bid(), 101);
  EXPECT_EQ(this->book.best_ask(), 108);
  EXPECT_EQ(this->book.level_count(BUY), 3u);
  EXPECT_EQ(this->book.level_count(SELL), 3u);
}

TYPED_TEST(OrderBookTest, VolumeAtAggregatesSamePrice) {
  this->book.add_limit(1, BUY, 100, 10);
  this->book.add_limit(2, BUY, 100, 15);
  this->book.add_limit(3, BUY, 99, 4);
  EXPECT_EQ(this->book.volume_at(BUY, 100), 25);
  EXPECT_EQ(this->book.volume_at(BUY, 99), 4);
  EXPECT_EQ(this->book.volume_at(BUY, 98), 0);
  EXPECT_EQ(this->book.volume_at(SELL, 100), 0);
  EXPECT_EQ(this->book.level_count(BUY), 2u);
}

// ---------------------------------------------------------------------------
// Matching
// ---------------------------------------------------------------------------

TYPED_TEST(OrderBookTest, FullFillAtMakerPrice) {
  this->book.add_limit(1, SELL, 100, 10);
  this->book.add_limit(2, BUY, 105, 10);  // willing to pay more than the ask

  ASSERT_EQ(this->events.trades.size(), 1u);
  expect_trade(this->events.trades[0], 2, 1, BUY, 100, 10);  // trades at 100, not 105
  EXPECT_EQ(this->book.order_count(), 0u);
  EXPECT_FALSE(this->book.best_ask().has_value());
  EXPECT_FALSE(this->book.best_bid().has_value());
}

TYPED_TEST(OrderBookTest, TakerPartiallyFilledRestsRemainder) {
  this->book.add_limit(1, SELL, 100, 4);
  this->book.add_limit(2, BUY, 100, 10);

  ASSERT_EQ(this->events.trades.size(), 1u);
  expect_trade(this->events.trades[0], 2, 1, BUY, 100, 4);
  EXPECT_EQ(this->book.best_bid(), 100);
  EXPECT_EQ(this->book.volume_at(BUY, 100), 6);
  EXPECT_FALSE(this->book.best_ask().has_value());
  ASSERT_EQ(this->events.rested.size(), 2u);
  EXPECT_EQ(this->events.rested[1].id, 2u);
  EXPECT_EQ(this->events.rested[1].qty, 6);
}

TYPED_TEST(OrderBookTest, MakerPartiallyFilledKeepsRemainder) {
  this->book.add_limit(1, BUY, 100, 10);
  this->book.add_limit(2, SELL, 100, 3);

  ASSERT_EQ(this->events.trades.size(), 1u);
  expect_trade(this->events.trades[0], 2, 1, SELL, 100, 3);
  EXPECT_EQ(this->book.volume_at(BUY, 100), 7);
  EXPECT_EQ(this->book.order_count(), 1u);
}

TYPED_TEST(OrderBookTest, NoTradeWhenPricesDoNotCross) {
  this->book.add_limit(1, SELL, 101, 10);
  this->book.add_limit(2, BUY, 100, 10);
  EXPECT_TRUE(this->events.trades.empty());
  EXPECT_EQ(this->book.order_count(), 2u);
}

TYPED_TEST(OrderBookTest, PricePriorityBetterPriceFillsFirst) {
  this->book.add_limit(1, SELL, 102, 5);
  this->book.add_limit(2, SELL, 101, 5);  // better (cheaper) ask, arrived later
  this->book.add_limit(3, BUY, 102, 5);

  ASSERT_EQ(this->events.trades.size(), 1u);
  expect_trade(this->events.trades[0], 3, 2, BUY, 101, 5);
  EXPECT_EQ(this->book.best_ask(), 102);
}

TYPED_TEST(OrderBookTest, TimePriorityAtSamePrice) {
  this->book.add_limit(1, BUY, 100, 5);
  this->book.add_limit(2, BUY, 100, 5);
  this->book.add_limit(3, BUY, 100, 5);
  this->book.add_limit(4, SELL, 100, 7);

  ASSERT_EQ(this->events.trades.size(), 2u);
  expect_trade(this->events.trades[0], 4, 1, SELL, 100, 5);  // oldest first
  expect_trade(this->events.trades[1], 4, 2, SELL, 100, 2);
  EXPECT_EQ(this->book.volume_at(BUY, 100), 8);  // 3 left on #2, 5 on #3
}

TYPED_TEST(OrderBookTest, SweepsMultipleLevelsUpToLimit) {
  this->book.add_limit(1, SELL, 100, 5);
  this->book.add_limit(2, SELL, 101, 5);
  this->book.add_limit(3, SELL, 102, 5);
  this->book.add_limit(4, SELL, 103, 5);
  this->book.add_limit(5, BUY, 102, 20);  // can take 100, 101, 102 but not 103

  ASSERT_EQ(this->events.trades.size(), 3u);
  expect_trade(this->events.trades[0], 5, 1, BUY, 100, 5);
  expect_trade(this->events.trades[1], 5, 2, BUY, 101, 5);
  expect_trade(this->events.trades[2], 5, 3, BUY, 102, 5);
  EXPECT_EQ(this->book.best_bid(), 102);           // remaining 5 rests at 102
  EXPECT_EQ(this->book.volume_at(BUY, 102), 5);
  EXPECT_EQ(this->book.best_ask(), 103);
  EXPECT_EQ(this->book.level_count(SELL), 1u);     // emptied levels are removed
}

TYPED_TEST(OrderBookTest, SellSweepsBidsFromHighestDown) {
  this->book.add_limit(1, BUY, 100, 5);
  this->book.add_limit(2, BUY, 99, 5);
  this->book.add_limit(3, BUY, 98, 5);
  this->book.add_limit(4, SELL, 99, 8);

  ASSERT_EQ(this->events.trades.size(), 2u);
  expect_trade(this->events.trades[0], 4, 1, SELL, 100, 5);
  expect_trade(this->events.trades[1], 4, 2, SELL, 99, 3);
  EXPECT_EQ(this->book.best_bid(), 99);
  EXPECT_EQ(this->book.volume_at(BUY, 99), 2);
  EXPECT_FALSE(this->book.best_ask().has_value());
}

// ---------------------------------------------------------------------------
// Market orders
// ---------------------------------------------------------------------------

TYPED_TEST(OrderBookTest, MarketOrderTakesBestPricesAtAnyPrice) {
  this->book.add_limit(1, SELL, 100, 5);
  this->book.add_limit(2, SELL, 150, 5);
  EXPECT_TRUE(this->book.add_market(3, BUY, 8));

  ASSERT_EQ(this->events.trades.size(), 2u);
  expect_trade(this->events.trades[0], 3, 1, BUY, 100, 5);
  expect_trade(this->events.trades[1], 3, 2, BUY, 150, 3);
  EXPECT_EQ(this->book.volume_at(SELL, 150), 2);
  EXPECT_TRUE(this->events.cancelled.empty());
}

TYPED_TEST(OrderBookTest, MarketOrderRemainderIsCancelledNeverRests) {
  this->book.add_limit(1, BUY, 100, 4);
  EXPECT_TRUE(this->book.add_market(2, SELL, 10));

  ASSERT_EQ(this->events.trades.size(), 1u);
  ASSERT_EQ(this->events.cancelled.size(), 1u);
  EXPECT_EQ(this->events.cancelled[0].id, 2u);
  EXPECT_EQ(this->events.cancelled[0].remaining, 6);
  EXPECT_EQ(this->book.order_count(), 0u);
  EXPECT_FALSE(this->book.best_ask().has_value());
}

TYPED_TEST(OrderBookTest, MarketOrderOnEmptyBookIsCancelled) {
  EXPECT_TRUE(this->book.add_market(1, BUY, 10));
  EXPECT_TRUE(this->events.trades.empty());
  ASSERT_EQ(this->events.cancelled.size(), 1u);
  EXPECT_EQ(this->events.cancelled[0].remaining, 10);
  EXPECT_EQ(this->book.order_count(), 0u);
}

// ---------------------------------------------------------------------------
// Cancel
// ---------------------------------------------------------------------------

TYPED_TEST(OrderBookTest, CancelRemovesOrderAndEmptyLevel) {
  this->book.add_limit(1, BUY, 100, 10);
  EXPECT_TRUE(this->book.cancel(1));
  EXPECT_EQ(this->book.order_count(), 0u);
  EXPECT_EQ(this->book.level_count(BUY), 0u);
  ASSERT_EQ(this->events.cancelled.size(), 1u);
  EXPECT_EQ(this->events.cancelled[0].remaining, 10);
}

TYPED_TEST(OrderBookTest, CancelMiddleOfQueuePreservesOthersOrder) {
  this->book.add_limit(1, SELL, 100, 1);
  this->book.add_limit(2, SELL, 100, 1);
  this->book.add_limit(3, SELL, 100, 1);
  EXPECT_TRUE(this->book.cancel(2));
  this->book.add_limit(4, BUY, 100, 2);

  ASSERT_EQ(this->events.trades.size(), 2u);
  EXPECT_EQ(this->events.trades[0].maker_id, 1u);
  EXPECT_EQ(this->events.trades[1].maker_id, 3u);
}

TYPED_TEST(OrderBookTest, CancelPartiallyFilledOrderReportsRemainder) {
  this->book.add_limit(1, BUY, 100, 10);
  this->book.add_limit(2, SELL, 100, 4);
  EXPECT_TRUE(this->book.cancel(1));
  EXPECT_EQ(this->events.cancelled.back().remaining, 6);
}

TYPED_TEST(OrderBookTest, CancelUnknownOrFilledOrderIsRejected) {
  EXPECT_FALSE(this->book.cancel(42));
  this->book.add_limit(1, BUY, 100, 5);
  this->book.add_limit(2, SELL, 100, 5);  // fully fills #1
  EXPECT_FALSE(this->book.cancel(1));
  EXPECT_TRUE(this->book.add_limit(3, BUY, 90, 5));
  EXPECT_TRUE(this->book.cancel(3));
  EXPECT_FALSE(this->book.cancel(3));  // double cancel

  ASSERT_EQ(this->events.rejected.size(), 3u);
  for (const auto& r : this->events.rejected) {
    EXPECT_EQ(r.reason, RejectReason::UnknownOrderId);
  }
}

// ---------------------------------------------------------------------------
// Modify
// ---------------------------------------------------------------------------

TYPED_TEST(OrderBookTest, ModifyReduceQtyKeepsTimePriority) {
  this->book.add_limit(1, BUY, 100, 10);
  this->book.add_limit(2, BUY, 100, 10);
  EXPECT_TRUE(this->book.modify(1, 100, 4));  // shrink: stays first in queue
  EXPECT_EQ(this->book.volume_at(BUY, 100), 14);

  this->book.add_limit(3, SELL, 100, 5);
  ASSERT_EQ(this->events.trades.size(), 2u);
  expect_trade(this->events.trades[0], 3, 1, SELL, 100, 4);
  expect_trade(this->events.trades[1], 3, 2, SELL, 100, 1);
}

TYPED_TEST(OrderBookTest, ModifyIncreaseQtyLosesTimePriority) {
  this->book.add_limit(1, BUY, 100, 10);
  this->book.add_limit(2, BUY, 100, 10);
  EXPECT_TRUE(this->book.modify(1, 100, 20));  // grow: goes to back of queue
  EXPECT_EQ(this->book.volume_at(BUY, 100), 30);

  this->book.add_limit(3, SELL, 100, 5);
  ASSERT_EQ(this->events.trades.size(), 1u);
  EXPECT_EQ(this->events.trades[0].maker_id, 2u);
}

TYPED_TEST(OrderBookTest, ModifyPriceMovesOrderBetweenLevels) {
  this->book.add_limit(1, BUY, 100, 10);
  EXPECT_TRUE(this->book.modify(1, 101, 10));
  EXPECT_EQ(this->book.volume_at(BUY, 100), 0);
  EXPECT_EQ(this->book.volume_at(BUY, 101), 10);
  EXPECT_EQ(this->book.level_count(BUY), 1u);
  EXPECT_EQ(this->book.order_count(), 1u);
  ASSERT_EQ(this->events.modified.size(), 1u);
  EXPECT_EQ(this->events.modified[0].price, 101);
}

TYPED_TEST(OrderBookTest, ModifyPriceThatCrossesTradesImmediately) {
  this->book.add_limit(1, SELL, 105, 6);
  this->book.add_limit(2, BUY, 100, 10);
  EXPECT_TRUE(this->book.modify(2, 105, 10));

  ASSERT_EQ(this->events.trades.size(), 1u);
  expect_trade(this->events.trades[0], 2, 1, BUY, 105, 6);
  EXPECT_EQ(this->book.volume_at(BUY, 105), 4);
  EXPECT_FALSE(this->book.best_ask().has_value());
}

TYPED_TEST(OrderBookTest, ModifyRejectsUnknownIdAndBadValues) {
  EXPECT_FALSE(this->book.modify(9, 100, 5));
  this->book.add_limit(1, BUY, 100, 10);
  EXPECT_FALSE(this->book.modify(1, 100, 0));
  EXPECT_FALSE(this->book.modify(1, 0, 5));
  EXPECT_EQ(this->book.volume_at(BUY, 100), 10);  // unchanged

  ASSERT_EQ(this->events.rejected.size(), 3u);
  EXPECT_EQ(this->events.rejected[0].reason, RejectReason::UnknownOrderId);
  EXPECT_EQ(this->events.rejected[1].reason, RejectReason::InvalidQuantity);
  EXPECT_EQ(this->events.rejected[2].reason, RejectReason::InvalidPrice);
}

// ---------------------------------------------------------------------------
// Validation
// ---------------------------------------------------------------------------

TYPED_TEST(OrderBookTest, RejectsInvalidRequests) {
  EXPECT_FALSE(this->book.add_limit(1, BUY, 100, 0));
  EXPECT_FALSE(this->book.add_limit(2, BUY, 100, -5));
  EXPECT_FALSE(this->book.add_limit(3, BUY, 0, 5));
  EXPECT_FALSE(this->book.add_market(4, SELL, 0));
  EXPECT_TRUE(this->book.add_limit(5, BUY, 100, 5));
  EXPECT_FALSE(this->book.add_limit(5, SELL, 200, 5));  // duplicate live id
  EXPECT_FALSE(this->book.add_market(5, SELL, 5));      // duplicate live id

  ASSERT_EQ(this->events.rejected.size(), 6u);
  EXPECT_EQ(this->events.rejected[0].reason, RejectReason::InvalidQuantity);
  EXPECT_EQ(this->events.rejected[1].reason, RejectReason::InvalidQuantity);
  EXPECT_EQ(this->events.rejected[2].reason, RejectReason::InvalidPrice);
  EXPECT_EQ(this->events.rejected[3].reason, RejectReason::InvalidQuantity);
  EXPECT_EQ(this->events.rejected[4].reason, RejectReason::DuplicateOrderId);
  EXPECT_EQ(this->events.rejected[5].reason, RejectReason::DuplicateOrderId);
  EXPECT_EQ(this->book.order_count(), 1u);
  EXPECT_TRUE(this->events.trades.empty());
}

// ---------------------------------------------------------------------------
// Market data (top of book)
// ---------------------------------------------------------------------------

TYPED_TEST(OrderBookTest, TopOfBookEventsOnlyWhenTopChanges) {
  this->book.add_limit(1, BUY, 100, 10);   // new best bid      -> event
  this->book.add_limit(2, BUY, 99, 10);    // deeper level      -> no event
  this->book.add_limit(3, BUY, 100, 5);    // best bid qty grew -> event
  this->book.add_limit(4, SELL, 105, 3);   // new best ask      -> event

  ASSERT_EQ(this->events.tobs.size(), 3u);
  EXPECT_EQ(this->events.tobs[0], (TopOfBook{100, 10, 0, 0}));
  EXPECT_EQ(this->events.tobs[1], (TopOfBook{100, 15, 0, 0}));
  EXPECT_EQ(this->events.tobs[2], (TopOfBook{100, 15, 105, 3}));
  EXPECT_EQ(this->book.top_of_book(), (TopOfBook{100, 15, 105, 3}));
}

TYPED_TEST(OrderBookTest, OneTopOfBookEventPerRequestEvenAfterManyTrades) {
  this->book.add_limit(1, SELL, 100, 1);
  this->book.add_limit(2, SELL, 101, 1);
  this->book.add_limit(3, SELL, 102, 1);
  this->events.clear();
  this->book.add_market(4, BUY, 3);
  EXPECT_EQ(this->events.trades.size(), 3u);
  ASSERT_EQ(this->events.tobs.size(), 1u);
  EXPECT_EQ(this->events.tobs[0], TopOfBook{});
}

// ---------------------------------------------------------------------------
// Randomised stress test: run a long realistic stream and check invariants
// that must hold after every single request.
// ---------------------------------------------------------------------------

// Listener that counts trades and checks each one is well formed.
class AccountingListener final : public EventListener {
 public:
  void on_trade(const Trade& t) override {
    traded_volume += t.qty;
    ++trades;
    last_trade_ok = t.qty > 0 && t.price > 0 && t.taker_id != t.maker_id;
    all_trades_ok = all_trades_ok && last_trade_ok;
  }
  Qty         traded_volume = 0;
  std::size_t trades = 0;
  bool        last_trade_ok = true;
  bool        all_trades_ok = true;
};

TYPED_TEST(OrderBookTest, RandomStreamKeepsInvariants) {
  AccountingListener acct;
  TypeParam stress_book{acct};
  sim::OrderGenerator gen({.seed = 7});

  for (int i = 0; i < 200'000; ++i) {
    const sim::Command cmd = gen.next();
    sim::apply(stress_book, cmd);

    // The book must never be left crossed: if bid >= ask they should have traded.
    const auto bid = stress_book.best_bid();
    const auto ask = stress_book.best_ask();
    if (bid && ask) {
      ASSERT_LT(*bid, *ask) << "book crossed after request " << i;
    }
    // Top-of-book must agree with the per-level query.
    const TopOfBook tob = stress_book.top_of_book();
    if (bid) {
      ASSERT_EQ(tob.bid_qty, stress_book.volume_at(Side::Buy, *bid));
    }
    if (ask) {
      ASSERT_EQ(tob.ask_qty, stress_book.volume_at(Side::Sell, *ask));
    }
  }
  EXPECT_TRUE(acct.all_trades_ok);
  EXPECT_GT(acct.trades, 1000u) << "the generator should produce plenty of trades";
  EXPECT_GT(stress_book.order_count(), 0u);
}

}  // namespace
}  // namespace obe
