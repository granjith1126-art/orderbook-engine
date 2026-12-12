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
  explicit OrderBook(EventListener& listener);

  // The book holds iterators into itself, so copying it would be a bug.
  OrderBook(const OrderBook&) = delete;
  OrderBook& operator=(const OrderBook&) = delete;

  // ---- Requests (all return true if accepted, false if rejected) --------

  // Buy/sell up to `qty` at `price` or better; the remainder rests.
  bool add_limit(OrderId id, Side side, Price price, Qty qty);

  // Buy/sell `qty` at any price; the remainder is cancelled.
  bool add_market(OrderId id, Side side, Qty qty);

  // Remove a live order from the book.
  bool cancel(OrderId id);

  // Change a live order's price and/or remaining quantity.
  //  * Same price, smaller quantity  -> updated in place, KEEPS its time priority.
  //  * Anything else (new price, or larger quantity) -> LOSES priority: it is
  //    treated as a cancel followed by a new limit order with the same id,
  //    so it can trade immediately if the new price crosses the spread.
  // This mirrors real exchange rules: you cannot jump the queue by growing an order.
  bool modify(OrderId id, Price new_price, Qty new_qty);

  // ---- Queries ----------------------------------------------------------

  std::optional<Price> best_bid() const;
  std::optional<Price> best_ask() const;
  TopOfBook            top_of_book() const;

  // Total resting quantity at one price on one side (0 if none).
  Qty volume_at(Side side, Price price) const;

  std::size_t order_count() const { return index_.size(); }
  std::size_t level_count(Side side) const {
    return side == Side::Buy ? bids_.size() : asks_.size();
  }

  // Best `max_levels` levels of one side, best price first.
  std::vector<LevelInfo> depth(Side side, std::size_t max_levels) const;

 private:
  // A resting order. `qty` is the quantity still open (not yet filled).
  struct Order {
    OrderId id;
    Side    side;
    Price   price;
    Qty     qty;
  };

  struct Level {
    std::list<Order> orders;        // FIFO queue, front = oldest = first to fill
    Qty              total_qty = 0; // sum of orders[i].qty, kept up to date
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

  // Trade `remaining` against the opposite side. `limit` is empty for market
  // orders. Template so the same code serves both BidMap and AskMap.
  template <class OppositeMap>
  void match(OppositeMap& opposite, OrderId taker_id, Side taker_side,
             std::optional<Price> limit, Qty& remaining);

  // Put a (possibly partially filled) limit order into its side of the book.
  void rest(OrderId id, Side side, Price price, Qty qty);

  // Take a live order out of the book (shared by cancel and modify).
  void remove(OrderId id, const Locator& loc);

  // Send on_top_of_book if best bid/ask changed since the last one we sent.
  void publish_top_of_book_if_changed();

  EventListener& listener_;
  BidMap         bids_;
  AskMap         asks_;
  std::unordered_map<OrderId, Locator> index_;
  TopOfBook      last_tob_{};  // last top-of-book we told the listener about
};

}  // namespace obe::v1
