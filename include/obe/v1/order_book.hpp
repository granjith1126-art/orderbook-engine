// v1/order_book.hpp - the first, deliberately simple order book.
//
// Goal of v1: be obviously correct. It uses standard containers so every
// line is easy to follow. Later versions replace these containers with
// faster ones, and are checked against v1's behaviour.
//
// Matching rules (the same at real exchanges such as NSE):
//   * Price-time priority: a better price always trades first; at the same
//     price, the order that arrived earlier trades first (FIFO).
//   * Trades happen at the resting (maker) order's price.
//   * A limit order trades as much as it can at its limit price or better,
//     and the rest stays in the book.
//   * A market order trades at any price until filled or until the other
//     side is empty; any unfilled remainder is cancelled (it never rests).
//
// Three rules on top of that:
//   * Self-trade prevention: an order never trades with a resting order of the
//     same owner. The policy (see StpPolicy) says which of the two is cancelled.
//   * Iceberg order: a limit order that shows only part of its quantity. When
//     the visible part is used up, the next part appears at the BACK of the
//     queue: hiding size costs time priority.
//   * Stop order: waits outside the book until a trade happens at its stop
//     price or beyond (buy: at or above, sell: at or below). Then it enters as a
//     market order, or as a limit order if it has a limit price. Its trades can
//     trigger further stops, all within the same request.
//
// Data structures:
//
//   bids_: std::map<Price, Level, std::greater<>>   highest price first
//   asks_: std::map<Price, Level, std::less<>>      lowest price first
//          so begin() of either map is always the best price.
//
//   Level: { std::list<Order> orders;  Qty total_qty; }
//          list keeps arrival order (FIFO) and its iterators stay valid
//          when other elements are inserted or erased.
//
//   index_: std::unordered_map<OrderId, Locator>
//          finds any live order in O(1) for cancel/modify, by remembering
//          its side, its price and its iterator inside the level's list.
//
//   buy_stops_, sell_stops_: std::map<Price, std::list<Stop>>
//          waiting stop orders, the next one to trigger first.
//
// Complexity (n = number of price levels, typically small):
//   add (rests):  O(log n)   map lookup/insert
//   cancel:       O(1) to find + O(log n) only if the level becomes empty
//   match:        O(1) per fill
#pragma once

#include <cstddef>
#include <functional>
#include <list>
#include <map>
#include <optional>
#include <unordered_map>
#include <vector>

#include "obe/events.hpp"
#include "obe/types.hpp"

namespace obe::v1 {

// One aggregated price level, as seen in a depth/ladder view.
struct LevelInfo {
  Price       price;
  Qty         total_qty;
  std::size_t order_count;
};

class OrderBook {
 public:
  explicit OrderBook(EventListener& listener, StpPolicy stp = StpPolicy::Off);

  // The book holds iterators into itself, so copying it would be a bug.
  OrderBook(const OrderBook&) = delete;
  OrderBook& operator=(const OrderBook&) = delete;

  // ---- Requests (all return true if accepted, false if rejected) --------

  // Buy/sell up to `qty` at `price` or better; the remainder rests.
  bool add_limit(OrderId id, Side side, Price price, Qty qty, OwnerId owner = kNoOwner);

  // Buy/sell `qty` at any price; the remainder is cancelled.
  bool add_market(OrderId id, Side side, Qty qty, OwnerId owner = kNoOwner);

  // A limit order for `qty` that shows at most `visible` at a time. It trades
  // with its full quantity on arrival; only the resting part is hidden.
  bool add_iceberg(OrderId id, Side side, Price price, Qty qty, Qty visible, OwnerId owner = kNoOwner);

  // Wait for a trade at `stop_price` or beyond, then act as a market order / as
  // a limit order at `limit_price`. If the last trade is already there, it
  // triggers immediately.
  bool add_stop(OrderId id, Side side, Price stop_price, Qty qty, OwnerId owner = kNoOwner);
  bool add_stop_limit(OrderId id, Side side, Price stop_price, Price limit_price, Qty qty,
                      OwnerId owner = kNoOwner);

  // Remove a live order from the book, or a stop order that is still waiting.
  bool cancel(OrderId id);

  // Change a live order's price and/or remaining quantity.
  //  * Same price, smaller quantity  -> updated in place, KEEPS its time priority.
  //  * Anything else (new price, or larger quantity) -> LOSES priority: it is
  //    treated as a cancel followed by a new limit order with the same id,
  //    so it can trade immediately if the new price crosses the spread.
  // This mirrors real exchange rules: you cannot jump the queue by growing an order.
  // For an iceberg order the quantity is the total, and a reduction takes from
  // the hidden part first. A waiting stop order cannot be modified.
  bool modify(OrderId id, Price new_price, Qty new_qty);

  // ---- Queries ----------------------------------------------------------

  std::optional<Price> best_bid() const;
  std::optional<Price> best_ask() const;
  TopOfBook            top_of_book() const;

  // Total visible quantity at one price on one side (0 if none).
  Qty volume_at(Side side, Price price) const;

  std::size_t order_count() const { return index_.size(); }      // resting orders
  std::size_t stop_count() const { return stop_index_.size(); }  // waiting stop orders
  std::size_t level_count(Side side) const {
    return side == Side::Buy ? bids_.size() : asks_.size();
  }

  // Best `max_levels` levels of one side, best price first.
  std::vector<LevelInfo> depth(Side side, std::size_t max_levels) const;

 private:
  // A resting order. `qty` is the open (not yet filled) quantity others can see.
  struct Order {
    OrderId id;
    Side    side;
    Price   price;
    Qty     qty;
    OwnerId owner;
    Qty     hidden;   // iceberg: open quantity not shown yet. 0 for normal orders.
    Qty     visible;  // iceberg: how much to show at a time. 0 for normal orders.
  };

  // An order on its way in: new, modified, or a stop that just triggered.
  struct Incoming {
    OrderId              id;
    Side                 side;
    std::optional<Price> limit;  // empty for a market order
    Qty                  remaining;
    OwnerId              owner;
    Qty                  visible = 0;  // iceberg only
  };

  struct Stop {
    Price    stop_price;
    Incoming order;  // what it becomes when it triggers
  };

  struct Level {
    std::list<Order> orders;        // FIFO queue, front = oldest = first to fill
    Qty              total_qty = 0; // sum of orders[i].qty (visible), kept up to date
  };

  // Two map types that differ only in sort order (see top of file).
  using BidMap = std::map<Price, Level, std::greater<>>;
  using AskMap = std::map<Price, Level, std::less<>>;

  // Where a live order is, so cancel/modify can find it without searching.
  struct Locator {
    Side                       side;
    Price                      price;
    std::list<Order>::iterator it;
  };

  // Waiting stops, next to trigger first: a rising price reaches the LOWEST buy
  // stop first, a falling price the HIGHEST sell stop.
  using StopQueue    = std::list<Stop>;
  using BuyStopMap   = std::map<Price, StopQueue, std::less<>>;
  using SellStopMap  = std::map<Price, StopQueue, std::greater<>>;

  bool reject(OrderId id, RejectReason reason);
  bool is_live(OrderId id) const { return index_.contains(id) || stop_index_.contains(id); }

  // Match an order, then rest what is left (limit) or cancel it (market).
  void execute(Incoming order);

  // Trade `taker` against the opposite side, reducing taker.remaining.
  // Template so the same code serves both BidMap and AskMap.
  template <class OppositeMap>
  void match(OppositeMap& opposite, Incoming& taker);

  // `taker` met `level`'s first order and both have the same owner.
  void prevent_self_trade(Level& level, Incoming& taker, Price price);

  // The first order of `level` is an iceberg whose visible part is used up.
  void refresh_iceberg(Level& level);

  // Put a (possibly partially filled) limit order into its side of the book.
  void rest(const Incoming& order);

  bool accept_stop(const Stop& stop);
  void erase_stop(OrderId id);
  // Turn every stop reached by this request's trades into a live order.
  void trigger_stops();

  // The end of every request that can trade.
  void finish_request();

  // Take a live order out of the book (shared by cancel and modify).
  void remove(OrderId id, const Locator& loc);

  // Send on_top_of_book if best bid/ask changed since the last one we sent.
  void publish_top_of_book_if_changed();

  EventListener& listener_;
  StpPolicy      stp_;
  BidMap         bids_;
  AskMap         asks_;
  std::unordered_map<OrderId, Locator> index_;

  BuyStopMap  buy_stops_;
  SellStopMap sell_stops_;
  std::unordered_map<OrderId, StopQueue::iterator> stop_index_;
  std::optional<Price> last_trade_;           // price of the latest trade ever
  std::optional<Price> trade_low_, trade_high_;  // price range traded by the current request

  TopOfBook      last_tob_{};  // last top-of-book we told the listener about
};

}  // namespace obe::v1
