// events.hpp - everything the order book tells the outside world.
//
// The book never prints or sends anything itself. Instead it calls methods
// on an EventListener that the caller supplies. That keeps the matching
// logic separate from I/O: the demo prints events, the tests record them,
// the benchmark ignores them, and a future market-data publisher could send
// them over the network, all without touching the book.
#pragma once

#include "obe/types.hpp"

namespace obe {

// One execution between an incoming (aggressive) order and a resting order.
struct Trade {
  OrderId taker_id;   // the incoming order that crossed the spread
  OrderId maker_id;   // the order that was already resting in the book
  Side    taker_side; // BUY means the taker lifted the offer, SELL means it hit the bid
  Price   price;      // always the maker's (resting) price
  Qty     qty;        // quantity executed in this trade
};

// Best bid and best ask (the "top of book" / level-1 market data).
// A side with no orders has price 0 and qty 0.
struct TopOfBook {
  Price bid_price = 0;
  Qty   bid_qty   = 0;  // total quantity at the best bid price
  Price ask_price = 0;
  Qty   ask_qty   = 0;  // total quantity at the best ask price

  friend bool operator==(const TopOfBook&, const TopOfBook&) = default;
};

// Receives events from the book. Override only what you need; the default
// implementations do nothing.
//
// Note for later versions: virtual calls cost a few nanoseconds each. A
// faster design passes the listener as a template parameter so the compiler
// can inline the calls. v1 keeps the virtual interface because it is the
// easiest to read.
class EventListener {
 public:
  virtual ~EventListener() = default;

  // A limit order (or the unfilled part of one) was added to the book. For an
  // iceberg order, `qty` is only the visible part.
  virtual void on_order_rested(OrderId /*id*/, Side /*side*/, Price /*price*/, Qty /*qty*/) {}
  // A live order's price/quantity was changed by modify(). Sent before any
  // trades the modify causes. If the order lost priority and still has
  // quantity left after matching, on_order_rested follows with its new state.
  virtual void on_modified(OrderId /*id*/, Price /*new_price*/, Qty /*new_qty*/) {}
  // Two orders traded.
  virtual void on_trade(const Trade& /*trade*/) {}
  // An order left the book without trading: explicit cancel, or the unfilled
  // remainder of a market order that found no more liquidity, or self-trade
  // prevention. For an iceberg order the quantity includes the hidden part.
  virtual void on_cancelled(OrderId /*id*/, Qty /*remaining_qty*/) {}
  // An incoming order met a resting order of the same owner and did not trade
  // with it. on_cancelled follows for each order the policy removes.
  virtual void on_self_trade_prevented(OrderId /*taker_id*/, OrderId /*maker_id*/, Price /*price*/) {}
  // The visible part of an iceberg order was used up and the next part became
  // visible, at the back of the queue. `hidden_qty` is what is still hidden:
  // report it to the owner only, never in public market data.
  virtual void on_iceberg_refreshed(OrderId /*id*/, Side /*side*/, Price /*price*/, Qty /*visible_qty*/,
                                    Qty /*hidden_qty*/) {}
  // A stop order was accepted and waits, outside the book, for its trigger price.
  virtual void on_stop_accepted(OrderId /*id*/, Side /*side*/, Price /*stop_price*/, Qty /*qty*/) {}
  // A stop order triggered. From here it is a normal market or limit order, so
  // its trades, rest or cancel events follow.
  virtual void on_stop_triggered(OrderId /*id*/) {}
  // A request was refused and nothing in the book changed.
  virtual void on_rejected(OrderId /*id*/, RejectReason /*reason*/) {}
  // Best bid or best ask (price or quantity) changed. Sent at most once per
  // request, after all of its trades.
  virtual void on_top_of_book(const TopOfBook& /*tob*/) {}
};

// A listener that ignores everything. Used by the benchmark.
class NullListener final : public EventListener {};

}  // namespace obe
