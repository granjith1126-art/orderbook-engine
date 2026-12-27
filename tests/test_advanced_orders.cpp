// test_advanced_orders.cpp - self-trade prevention, iceberg orders and stop
// orders, on every book version that has them (v1 and v4).
//
// Rule-by-rule tests first, then a random stream that mixes everything and
// checks after the fact that no share was lost, invented or traded with itself.
// (test_differential.cpp also requires v1 and v4 to agree event by event.)
#include <gtest/gtest.h>

#include <map>

#include "obe/order_book_concept.hpp"
#include "obe/sim/order_generator.hpp"
#include "obe/v1/order_book.hpp"
#include "obe/v4/order_book.hpp"
#include "recording_listener.hpp"

namespace obe {
namespace {

static_assert(AdvancedOrderBook<v1::OrderBook>);
static_assert(AdvancedOrderBook<v4::OrderBook>);

constexpr Side BUY  = Side::Buy;
constexpr Side SELL = Side::Sell;

template <class Book>
class AdvancedOrdersTest : public ::testing::Test {
 protected:
  test::RecordingListener events;
  Book book{events};

  // One line per trade: "taker<-maker qty@price".
  std::string trades() const {
    std::string s;
    for (const Trade& t : events.trades) {
      if (!s.empty()) s += ", ";
      s += std::to_string(t.taker_id) + "<-" + std::to_string(t.maker_id) + " " + std::to_string(t.qty) + "@" +
           std::to_string(t.price);
    }
    return s;
  }
};
using BookTypes = ::testing::Types<v1::OrderBook, v4::OrderBook>;
TYPED_TEST_SUITE(AdvancedOrdersTest, BookTypes);

// ---------------------------------------------------------------------------
// Self-trade prevention
// ---------------------------------------------------------------------------

// Resting asks at 100: #1 (owner 7, 10 shares), then #2 (owner 8, 10 shares).
// Owner 7 then buys 15 at 100 with order #3.
template <class Book>
struct SelfTradeScenario {
  test::RecordingListener events;
  Book book;
  explicit SelfTradeScenario(StpPolicy policy) : book(events, policy) {
    book.add_limit(1, SELL, 100, 10, 7);
    book.add_limit(2, SELL, 100, 10, 8);
    book.add_limit(3, BUY, 100, 15, 7);
  }
};

TYPED_TEST(AdvancedOrdersTest, StpOffLetsThemTrade) {
  SelfTradeScenario<TypeParam> s(StpPolicy::Off);
  ASSERT_EQ(s.events.trades.size(), 2u);
  EXPECT_EQ(s.events.trades[0].maker_id, 1u);
  EXPECT_TRUE(s.events.prevented.empty());
}

TYPED_TEST(AdvancedOrdersTest, StpCancelNewestStopsTheIncomingOrder) {
  SelfTradeScenario<TypeParam> s(StpPolicy::CancelNewest);
  EXPECT_TRUE(s.events.trades.empty());
  ASSERT_EQ(s.events.prevented.size(), 1u);
  EXPECT_EQ(s.events.prevented[0].taker, 3u);
  EXPECT_EQ(s.events.prevented[0].maker, 1u);
  ASSERT_EQ(s.events.cancelled.size(), 1u);
  EXPECT_EQ(s.events.cancelled[0].id, 3u);
  EXPECT_EQ(s.events.cancelled[0].remaining, 15);
  EXPECT_EQ(s.book.volume_at(SELL, 100), 20);
  EXPECT_FALSE(s.book.best_bid());  // it must not rest and cross the book
}

TYPED_TEST(AdvancedOrdersTest, StpCancelOldestRemovesTheRestingOrderAndCarriesOn) {
  SelfTradeScenario<TypeParam> s(StpPolicy::CancelOldest);
  ASSERT_EQ(s.events.cancelled.size(), 1u);
  EXPECT_EQ(s.events.cancelled[0].id, 1u);
  EXPECT_EQ(s.events.cancelled[0].remaining, 10);
  ASSERT_EQ(s.events.trades.size(), 1u);
  EXPECT_EQ(s.events.trades[0].maker_id, 2u);
  EXPECT_EQ(s.events.trades[0].qty, 10);
  EXPECT_FALSE(s.book.best_ask());
  EXPECT_EQ(s.book.volume_at(BUY, 100), 5);
}

TYPED_TEST(AdvancedOrdersTest, StpCancelBothRemovesBoth) {
  SelfTradeScenario<TypeParam> s(StpPolicy::CancelBoth);
  EXPECT_TRUE(s.events.trades.empty());
  ASSERT_EQ(s.events.cancelled.size(), 2u);
  EXPECT_EQ(s.events.cancelled[0].id, 1u);
  EXPECT_EQ(s.events.cancelled[1].id, 3u);
  EXPECT_EQ(s.book.volume_at(SELL, 100), 10);
  EXPECT_EQ(s.book.order_count(), 1u);
}

TYPED_TEST(AdvancedOrdersTest, StpKeepsTradesMadeBeforeMeetingTheOwnOrder) {
  TypeParam stp_book{this->events, StpPolicy::CancelNewest};
  stp_book.add_limit(1, SELL, 100, 4, 8);
  stp_book.add_limit(2, SELL, 101, 5, 7);
  stp_book.add_market(3, BUY, 10, 7);
  EXPECT_EQ(this->trades(), "3<-1 4@100");
  ASSERT_EQ(this->events.cancelled.size(), 1u);  // once, not again as a market remainder
  EXPECT_EQ(this->events.cancelled[0].remaining, 6);
}

TYPED_TEST(AdvancedOrdersTest, StpIgnoresOrdersWithoutAnOwner) {
  TypeParam stp_book{this->events, StpPolicy::CancelBoth};
  stp_book.add_limit(1, SELL, 100, 5);
  stp_book.add_limit(2, BUY, 100, 5);
  EXPECT_EQ(this->trades(), "2<-1 5@100");
}

TYPED_TEST(AdvancedOrdersTest, StpAppliesToARepricedOrder) {
  TypeParam stp_book{this->events, StpPolicy::CancelOldest};
  stp_book.add_limit(1, SELL, 105, 5, 7);
  stp_book.add_limit(2, BUY, 100, 5, 7);
  stp_book.modify(2, 105, 5);
  EXPECT_TRUE(this->events.trades.empty());
  EXPECT_EQ(stp_book.best_bid(), 105);
  EXPECT_FALSE(stp_book.best_ask());
}

TYPED_TEST(AdvancedOrdersTest, StpCancelReportsTheHiddenPartOfAnIceberg) {
  TypeParam stp_book{this->events, StpPolicy::CancelOldest};
  stp_book.add_iceberg(1, SELL, 100, 50, 10, 7);
  stp_book.add_limit(2, BUY, 100, 5, 7);
  ASSERT_EQ(this->events.cancelled.size(), 1u);
  EXPECT_EQ(this->events.cancelled[0].remaining, 50);
}

// ---------------------------------------------------------------------------
// Iceberg orders
// ---------------------------------------------------------------------------

TYPED_TEST(AdvancedOrdersTest, IcebergShowsOnlyTheVisiblePart) {
  this->book.add_iceberg(1, SELL, 100, 50, 10);
  EXPECT_EQ(this->book.volume_at(SELL, 100), 10);
  EXPECT_EQ(this->book.top_of_book().ask_qty, 10);
  ASSERT_EQ(this->events.rested.size(), 1u);
  EXPECT_EQ(this->events.rested[0].qty, 10);
}

TYPED_TEST(AdvancedOrdersTest, IcebergGoesToTheBackOfTheQueueWhenItRefreshes) {
  this->book.add_iceberg(1, SELL, 100, 25, 10);
  this->book.add_limit(2, SELL, 100, 10);
  this->book.add_limit(3, BUY, 100, 40);
  EXPECT_EQ(this->trades(), "3<-1 10@100, 3<-2 10@100, 3<-1 10@100, 3<-1 5@100");
  ASSERT_EQ(this->events.refreshed.size(), 2u);
  EXPECT_EQ(this->events.refreshed[0].visible, 10);
  EXPECT_EQ(this->events.refreshed[0].hidden, 5);
  EXPECT_EQ(this->events.refreshed[1].visible, 5);
  EXPECT_EQ(this->events.refreshed[1].hidden, 0);
  EXPECT_EQ(this->book.volume_at(BUY, 100), 5);
  EXPECT_EQ(this->book.order_count(), 1u);
}

TYPED_TEST(AdvancedOrdersTest, IcebergTakesWithItsFullQuantity) {
  this->book.add_limit(1, SELL, 100, 30);
  this->book.add_iceberg(2, BUY, 100, 50, 5);
  EXPECT_EQ(this->trades(), "2<-1 30@100");
  EXPECT_EQ(this->book.volume_at(BUY, 100), 5);
  this->book.cancel(2);
  EXPECT_EQ(this->events.cancelled.at(0).remaining, 20);
}

TYPED_TEST(AdvancedOrdersTest, IcebergModify) {
  this->book.add_iceberg(1, SELL, 100, 50, 10);
  this->book.add_limit(2, SELL, 100, 1);
  this->book.modify(1, 100, 12);  // hidden 40 -> 2, still first in the queue
  EXPECT_EQ(this->book.volume_at(SELL, 100), 11);
  this->book.modify(1, 100, 7);  // now the visible part shrinks too
  EXPECT_EQ(this->book.volume_at(SELL, 100), 8);
  this->book.add_market(3, BUY, 1);
  EXPECT_EQ(this->events.trades.at(0).maker_id, 1u);

  this->book.modify(1, 101, 30);  // re-priced: still an iceberg showing 10
  EXPECT_EQ(this->book.volume_at(SELL, 101), 10);
  this->book.cancel(1);
  EXPECT_EQ(this->events.cancelled.at(0).remaining, 30);
}

// ---------------------------------------------------------------------------
// Stop orders
// ---------------------------------------------------------------------------

TYPED_TEST(AdvancedOrdersTest, StopWaitsOutsideTheBookUntilItsPriceTrades) {
  this->book.add_limit(1, SELL, 100, 5);
  this->book.add_limit(2, SELL, 105, 5);
  this->book.add_limit(3, SELL, 106, 5);
  this->book.add_stop(9, BUY, 105, 5);
  EXPECT_EQ(this->book.stop_count(), 1u);
  EXPECT_EQ(this->book.order_count(), 3u);
  EXPECT_FALSE(this->book.best_bid());

  this->book.add_market(4, BUY, 5);  // trades at 100: not reached
  EXPECT_TRUE(this->events.triggered.empty());
  this->book.add_market(5, BUY, 5);  // trades at 105: reached
  EXPECT_EQ(this->events.triggered, std::vector<OrderId>{9});
  EXPECT_EQ(this->trades(), "4<-1 5@100, 5<-2 5@105, 9<-3 5@106");
  EXPECT_EQ(this->book.stop_count(), 0u);
}

TYPED_TEST(AdvancedOrdersTest, StopLimitRestsAtItsLimitPrice) {
  this->book.add_limit(1, BUY, 100, 5);
  this->book.add_stop_limit(9, SELL, 100, 98, 7);
  this->book.add_market(2, SELL, 5);
  EXPECT_EQ(this->events.triggered, std::vector<OrderId>{9});
  EXPECT_EQ(this->book.best_ask(), 98);
  EXPECT_EQ(this->book.volume_at(SELL, 98), 7);
}

TYPED_TEST(AdvancedOrdersTest, StopsCascadeWithinOneRequestWithOneTopOfBookEvent) {
  for (OrderId i = 0; i < 4; ++i) this->book.add_limit(1 + i, BUY, 100 - Price(i), 5);
  this->book.add_stop(11, SELL, 99, 5);
  this->book.add_stop(10, SELL, 100, 5);
  this->book.add_stop(12, SELL, 98, 5);
  this->events.clear();
  this->book.add_market(5, SELL, 5);  // 100 trades -> #10 sells at 99 -> #11 at 98 -> #12 at 97
  EXPECT_EQ(this->events.triggered, (std::vector<OrderId>{10, 11, 12}));
  EXPECT_EQ(this->trades(), "5<-1 5@100, 10<-2 5@99, 11<-3 5@98, 12<-4 5@97");
  EXPECT_EQ(this->events.tobs.size(), 1u);
}

TYPED_TEST(AdvancedOrdersTest, StopsAtOnePriceTriggerInArrivalOrder) {
  this->book.add_limit(1, SELL, 100, 1);
  this->book.add_stop_limit(21, BUY, 100, 90, 1);
  this->book.add_stop_limit(20, BUY, 100, 90, 1);
  this->book.add_stop_limit(22, BUY, 99, 90, 1);  // reached first by a rising price
  this->book.add_market(2, BUY, 1);
  EXPECT_EQ(this->events.triggered, (std::vector<OrderId>{22, 21, 20}));
}

// A sweep from 100 to 102 also traded AT 100, so a sell stop at 100 triggers even
// though the last trade was higher.
TYPED_TEST(AdvancedOrdersTest, EveryPriceTradedInASweepCounts) {
  this->book.add_limit(1, SELL, 100, 1);
  this->book.add_limit(2, SELL, 102, 1);
  this->book.add_stop_limit(9, SELL, 100, 110, 1);
  this->book.add_market(3, BUY, 2);
  EXPECT_EQ(this->events.triggered, std::vector<OrderId>{9});
}

TYPED_TEST(AdvancedOrdersTest, StopAlreadyReachedTriggersImmediately) {
  this->book.add_limit(1, SELL, 100, 5);
  this->book.add_market(2, BUY, 2);
  this->book.add_stop(3, BUY, 99, 1);
  EXPECT_EQ(this->events.triggered, std::vector<OrderId>{3});
  EXPECT_EQ(this->events.trades.back().taker_id, 3u);
  this->book.add_stop(4, BUY, 101, 1);
  EXPECT_EQ(this->book.stop_count(), 1u);
}

TYPED_TEST(AdvancedOrdersTest, StopCanBeCancelledButNotModified) {
  this->book.add_stop(1, BUY, 105, 5);
  EXPECT_FALSE(this->book.modify(1, 106, 5));
  EXPECT_EQ(this->events.rejected.at(0).reason, RejectReason::StopNotModifiable);
  EXPECT_FALSE(this->book.add_limit(1, BUY, 100, 5));  // the id is in use
  EXPECT_EQ(this->events.rejected.at(1).reason, RejectReason::DuplicateOrderId);
  EXPECT_TRUE(this->book.cancel(1));
  EXPECT_EQ(this->events.cancelled.at(0).remaining, 5);
  EXPECT_EQ(this->book.stop_count(), 0u);
  EXPECT_FALSE(this->book.cancel(1));
}

TYPED_TEST(AdvancedOrdersTest, StopObeysSelfTradePrevention) {
  TypeParam stp_book{this->events, StpPolicy::CancelNewest};
  stp_book.add_limit(1, SELL, 100, 1, 8);
  stp_book.add_limit(2, SELL, 101, 5, 7);
  stp_book.add_stop(3, BUY, 100, 5, 7);
  stp_book.add_market(4, BUY, 1, 9);
  EXPECT_EQ(this->trades(), "4<-1 1@100");
  EXPECT_EQ(this->events.prevented.size(), 1u);
  EXPECT_EQ(stp_book.volume_at(SELL, 101), 5);
}

TYPED_TEST(AdvancedOrdersTest, InvalidRequestsAreRejected) {
  EXPECT_FALSE(this->book.add_iceberg(1, BUY, 100, 10, 0));
  EXPECT_FALSE(this->book.add_iceberg(1, BUY, 100, 0, 5));
  EXPECT_FALSE(this->book.add_iceberg(1, BUY, 0, 10, 5));
  EXPECT_FALSE(this->book.add_stop(1, BUY, 0, 5));
  EXPECT_FALSE(this->book.add_stop(1, BUY, 100, 0));
  EXPECT_FALSE(this->book.add_stop_limit(1, BUY, 100, 0, 5));
  EXPECT_FALSE(this->book.add_stop_limit(1, BUY, 100, 100, -1));
  EXPECT_EQ(this->events.rejected.size(), 7u);
  EXPECT_EQ(this->book.order_count() + this->book.stop_count(), 0u);
}

TEST(V4AdvancedOrders, StopsShareTheOrderPool) {
  test::RecordingListener events;
  v4::OrderBook book{events, v4::Config{.max_price = 1000, .max_orders = 2}};
  EXPECT_TRUE(book.add_limit(1, SELL, 100, 1));
  EXPECT_TRUE(book.add_stop_limit(2, BUY, 100, 90, 5));
  EXPECT_FALSE(book.add_stop(3, BUY, 100, 5));
  EXPECT_EQ(events.rejected.at(0).reason, RejectReason::BookFull);
  EXPECT_FALSE(book.add_stop(3, BUY, 1001, 5));
  EXPECT_FALSE(book.add_stop_limit(3, BUY, 100, 1001, 5));
  EXPECT_EQ(events.rejected.at(2).reason, RejectReason::PriceOutOfRange);
  EXPECT_TRUE(book.add_market(4, BUY, 1));  // triggers #2, which rests in its own old slot
  EXPECT_EQ(book.best_bid(), 90);
}

// ---------------------------------------------------------------------------
// Random stream with everything switched on
// ---------------------------------------------------------------------------

// Tracks the open quantity of every order from the events alone.
class Ledger final : public EventListener {
 public:
  void on_trade(const Trade& t) override {
    open[t.taker_id] -= t.qty;
    open[t.maker_id] -= t.qty;
    ++trades;
    if (owner[t.taker_id] == owner[t.maker_id]) ++self_trades;
  }
  void on_cancelled(OrderId id, Qty qty) override {
    EXPECT_EQ(open[id], qty) << "order " << id;
    open[id] = 0;
  }
  void on_modified(OrderId id, Price, Qty qty) override { open[id] = qty; }
  void on_self_trade_prevented(OrderId, OrderId, Price) override { ++prevented; }
  void on_iceberg_refreshed(OrderId, Side, Price, Qty, Qty) override { ++refreshed; }
  void on_stop_triggered(OrderId) override { ++triggered; }

  std::map<OrderId, Qty>     open;
  std::map<OrderId, OwnerId> owner;
  int trades = 0, self_trades = 0, prevented = 0, refreshed = 0, triggered = 0;
};

TYPED_TEST(AdvancedOrdersTest, NoShareIsLostAndNobodyTradesWithThemselves) {
  for (const StpPolicy policy : {StpPolicy::CancelNewest, StpPolicy::CancelOldest, StpPolicy::CancelBoth}) {
    Ledger ledger;
    TypeParam stp_book{ledger, policy};
    sim::OrderGenerator gen({.seed = 31, .owners = 5, .p_iceberg = 0.2, .p_stop = 0.1});
    for (int i = 0; i < 60'000; ++i) {
      const sim::Command c = gen.next();
      if (c.type != sim::CommandType::Cancel && c.type != sim::CommandType::Modify) {
        ledger.open[c.id] = c.qty;
        ledger.owner[c.id] = c.owner;
      }
      sim::apply(stp_book, c);
      const auto bid = stp_book.best_bid(), ask = stp_book.best_ask();
      if (bid && ask) {
        ASSERT_LT(*bid, *ask) << "book crossed after request " << i;
      }
    }
    // Exactly the orders with open quantity are still in the book or waiting.
    // Cancelling them checks each quantity, hidden parts included.
    std::size_t live = 0;
    for (const auto& [id, qty] : ledger.open) live += (qty != 0);
    EXPECT_EQ(live, stp_book.order_count() + stp_book.stop_count());
    for (const auto& [id, qty] : ledger.open) {
      if (qty != 0) {
        EXPECT_TRUE(stp_book.cancel(id));
      }
    }
    EXPECT_EQ(stp_book.top_of_book(), TopOfBook{});
    EXPECT_EQ(ledger.self_trades, 0);
    for (const int count : {ledger.trades, ledger.prevented, ledger.refreshed, ledger.triggered}) EXPECT_GT(count, 500);
  }
}

}  // namespace
}  // namespace obe
