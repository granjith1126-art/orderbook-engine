// v1/order_book.cpp - implementation of the simple std::map order book.
// Read the header first: it explains the rules and the data structures.
#include "obe/v1/order_book.hpp"

#include <algorithm>
#include <iterator>

namespace obe::v1 {

OrderBook::OrderBook(EventListener& listener, StpPolicy stp) : listener_(listener), stp_(stp) {}

bool OrderBook::reject(OrderId id, RejectReason reason) {
  listener_.on_rejected(id, reason);
  return false;
}

// ===========================================================================
// Requests
// ===========================================================================

bool OrderBook::add_limit(OrderId id, Side side, Price price, Qty qty, OwnerId owner) {
  // 1. Validate. A rejected request must not change the book at all.
  if (qty <= 0) return reject(id, RejectReason::InvalidQuantity);
  if (price <= 0) return reject(id, RejectReason::InvalidPrice);
  if (is_live(id)) return reject(id, RejectReason::DuplicateOrderId);

  // 2. Trade against the other side for as long as prices cross, and
  // 3. put whatever could not trade into the book.
  execute({id, side, price, qty, owner});

  // 4. Trigger stop orders, and tell market data about a new best bid/ask.
  finish_request();
  return true;
}

bool OrderBook::add_market(OrderId id, Side side, Qty qty, OwnerId owner) {
  if (qty <= 0) return reject(id, RejectReason::InvalidQuantity);
  if (is_live(id)) return reject(id, RejectReason::DuplicateOrderId);

  // No price limit: std::nullopt means "accept any price".
  execute({id, side, std::nullopt, qty, owner});
  finish_request();
  return true;
}

bool OrderBook::add_iceberg(OrderId id, Side side, Price price, Qty qty, Qty visible, OwnerId owner) {
  if (qty <= 0 || visible <= 0) return reject(id, RejectReason::InvalidQuantity);
  if (price <= 0) return reject(id, RejectReason::InvalidPrice);
  if (is_live(id)) return reject(id, RejectReason::DuplicateOrderId);

  execute({id, side, price, qty, owner, visible});
  finish_request();
  return true;
}

bool OrderBook::add_stop(OrderId id, Side side, Price stop_price, Qty qty, OwnerId owner) {
  if (qty <= 0) return reject(id, RejectReason::InvalidQuantity);
  if (stop_price <= 0) return reject(id, RejectReason::InvalidPrice);
  return accept_stop({stop_price, {id, side, std::nullopt, qty, owner}});
}

bool OrderBook::add_stop_limit(OrderId id, Side side, Price stop_price, Price limit_price, Qty qty,
                               OwnerId owner) {
  if (qty <= 0) return reject(id, RejectReason::InvalidQuantity);
  if (stop_price <= 0 || limit_price <= 0) return reject(id, RejectReason::InvalidPrice);
  return accept_stop({stop_price, {id, side, limit_price, qty, owner}});
}

bool OrderBook::cancel(OrderId id) {
  if (auto stop = stop_index_.find(id); stop != stop_index_.end()) {
    const Qty qty = stop->second->order.remaining;
    erase_stop(id);
    listener_.on_cancelled(id, qty);
    return true;  // a waiting stop is not in the book, so the best prices are unchanged
  }

  auto found = index_.find(id);
  if (found == index_.end()) {
    // Never existed, already fully filled, or already cancelled.
    return reject(id, RejectReason::UnknownOrderId);
  }

  const Locator loc = found->second;  // copy: remove() erases the map entry
  const Qty remaining = loc.it->qty + loc.it->hidden;
  remove(id, loc);

  listener_.on_cancelled(id, remaining);
  publish_top_of_book_if_changed();
  return true;
}

bool OrderBook::modify(OrderId id, Price new_price, Qty new_qty) {
  if (stop_index_.contains(id)) return reject(id, RejectReason::StopNotModifiable);
  auto found = index_.find(id);
  if (found == index_.end()) return reject(id, RejectReason::UnknownOrderId);
  // To remove an order, use cancel(). Rejecting keeps the API unambiguous.
  if (new_qty <= 0) return reject(id, RejectReason::InvalidQuantity);
  if (new_price <= 0) return reject(id, RejectReason::InvalidPrice);

  const Locator loc = found->second;
  Order& order = *loc.it;
  const Qty open = order.qty + order.hidden;
  listener_.on_modified(id, new_price, new_qty);

  // Case 1: same price and not bigger -> shrink in place, keep queue position.
  if (new_price == loc.price && new_qty <= open) {
    const Qty from_hidden  = std::min(open - new_qty, order.hidden);
    const Qty from_visible = open - new_qty - from_hidden;
    order.hidden -= from_hidden;
    order.qty    -= from_visible;
    if (loc.side == Side::Buy) {
      bids_.find(loc.price)->second.total_qty -= from_visible;
    } else {
      asks_.find(loc.price)->second.total_qty -= from_visible;
    }
    publish_top_of_book_if_changed();
    return true;
  }

  // Case 2: lose priority = remove, then re-enter as a fresh limit order with
  // the same id. It goes through matching, because the new price may cross.
  const Incoming again{id, loc.side, new_price, new_qty, order.owner, order.visible};
  remove(id, loc);
  execute(again);
  finish_request();
  return true;
}

// ===========================================================================
// Matching core
// ===========================================================================

void OrderBook::execute(Incoming order) {
  // A buy matches asks; a sell matches bids.
  if (order.side == Side::Buy) {
    match(asks_, order);
  } else {
    match(bids_, order);
  }
  if (order.remaining == 0) return;

  if (order.limit.has_value()) {
    rest(order);
  } else {
    // A market order never rests. If the other side ran out, the rest is
    // cancelled. (Real exchanges often add price-band protection here so a
    // large market order cannot sweep to absurd prices.)
    listener_.on_cancelled(order.id, order.remaining);
  }
}

template <class OppositeMap>
void OrderBook::match(OppositeMap& opposite, Incoming& taker) {
  // Walk the opposite side from its best price outward.
  while (taker.remaining > 0 && !opposite.empty()) {
    auto level_it = opposite.begin();          // best price on the other side
    const Price level_price = level_it->first;

    // Stop as soon as the best opposite price is worse than our limit.
    // Buyer: willing to pay up to `limit`, so it trades with asks <= limit.
    // Seller: willing to sell down to `limit`, so it trades with bids >= limit.
    if (taker.limit.has_value()) {
      const bool crosses = (taker.side == Side::Buy) ? (level_price <= *taker.limit)
                                                     : (level_price >= *taker.limit);
      if (!crosses) {
        break;
      }
    }

    // Fill against the orders at this price, oldest first (time priority).
    Level& level = level_it->second;
    while (taker.remaining > 0 && !level.orders.empty()) {
      Order& maker = level.orders.front();
      if (stp_ != StpPolicy::Off && taker.owner != kNoOwner && taker.owner == maker.owner) {
        prevent_self_trade(level, taker, level_price);
        continue;
      }

      const Qty fill = std::min(taker.remaining, maker.qty);
      taker.remaining -= fill;
      maker.qty       -= fill;
      level.total_qty -= fill;

      listener_.on_trade(Trade{taker.id, maker.id, taker.side, level_price, fill});
      last_trade_ = level_price;
      trade_low_  = std::min(trade_low_.value_or(level_price), level_price);
      trade_high_ = std::max(trade_high_.value_or(level_price), level_price);

      if (maker.qty == 0 && maker.hidden > 0) {
        refresh_iceberg(level);
      } else if (maker.qty == 0) {
        // Maker fully filled: forget it. Erase from the index BEFORE
        // pop_front, because pop_front destroys `maker`.
        index_.erase(maker.id);
        level.orders.pop_front();
      }
      // else: the taker is fully filled and the loop ends; the maker keeps
      // its place at the front of the queue with a smaller quantity.
    }

    // An empty price level must disappear, so begin() is again the best price.
    if (level.orders.empty()) {
      opposite.erase(level_it);
    }
  }
}

void OrderBook::prevent_self_trade(Level& level, Incoming& taker, Price price) {
  const Order maker = level.orders.front();  // copy: it may be removed below
  listener_.on_self_trade_prevented(taker.id, maker.id, price);

  if (stp_ == StpPolicy::CancelOldest || stp_ == StpPolicy::CancelBoth) {
    level.total_qty -= maker.qty;
    index_.erase(maker.id);
    level.orders.pop_front();
    listener_.on_cancelled(maker.id, maker.qty + maker.hidden);
  }
  if (stp_ == StpPolicy::CancelNewest || stp_ == StpPolicy::CancelBoth) {
    listener_.on_cancelled(taker.id, taker.remaining);
    taker.remaining = 0;  // ends the matching loop, and nothing rests
  }
}

void OrderBook::refresh_iceberg(Level& level) {
  Order& order = level.orders.front();
  order.qty = std::min(order.visible, order.hidden);
  order.hidden -= order.qty;
  level.total_qty += order.qty;
  listener_.on_iceberg_refreshed(order.id, order.side, order.price, order.qty, order.hidden);
  // To the back of the queue. splice moves the list node itself, so the
  // iterator stored in index_ stays valid.
  level.orders.splice(level.orders.end(), level.orders, level.orders.begin());
}

// ===========================================================================
// Stop orders
// ===========================================================================

bool OrderBook::accept_stop(const Stop& stop) {
  const Incoming& order = stop.order;
  if (is_live(order.id)) return reject(order.id, RejectReason::DuplicateOrderId);
  listener_.on_stop_accepted(order.id, order.side, stop.stop_price, order.remaining);

  const bool reached = last_trade_.has_value() && (order.side == Side::Buy ? *last_trade_ >= stop.stop_price
                                                                           : *last_trade_ <= stop.stop_price);
  if (reached) {
    listener_.on_stop_triggered(order.id);
    execute(order);
    finish_request();
    return true;
  }

  StopQueue& queue = (order.side == Side::Buy) ? buy_stops_[stop.stop_price] : sell_stops_[stop.stop_price];
  queue.push_back(stop);
  stop_index_.emplace(order.id, std::prev(queue.end()));
  return true;
}

void OrderBook::erase_stop(OrderId id) {
  const auto it = stop_index_.find(id)->second;
  auto erase_from = [&](auto& stops) {
    auto queue = stops.find(it->stop_price);
    queue->second.erase(it);
    if (queue->second.empty()) stops.erase(queue);
  };
  if (it->order.side == Side::Buy) {
    erase_from(buy_stops_);
  } else {
    erase_from(sell_stops_);
  }
  stop_index_.erase(id);
}

void OrderBook::trigger_stops() {
  // One stop at a time, because each can trade and so reach further stops.
  // Buy stops go before sell stops; within a side, the price reached first and
  // then the oldest. Every pass removes one stop, so the loop always ends.
  while (trade_low_.has_value()) {
    Incoming order;
    if (!buy_stops_.empty() && buy_stops_.begin()->first <= *trade_high_) {
      order = buy_stops_.begin()->second.front().order;
    } else if (!sell_stops_.empty() && sell_stops_.begin()->first >= *trade_low_) {
      order = sell_stops_.begin()->second.front().order;
    } else {
      break;
    }
    erase_stop(order.id);
    listener_.on_stop_triggered(order.id);
    execute(order);
  }
  trade_low_.reset();
  trade_high_.reset();
}

void OrderBook::finish_request() {
  trigger_stops();
  publish_top_of_book_if_changed();
}

// ===========================================================================
// Helpers
// ===========================================================================

void OrderBook::rest(const Incoming& in) {
  const Price price = *in.limit;
  const Qty   shown = (in.visible > 0) ? std::min(in.visible, in.remaining) : in.remaining;
  // Generic lambda: works for both BidMap and AskMap.
  auto append = [&](auto& side_map) {
    // try_emplace creates an empty Level if this price is new.
    Level& level = side_map.try_emplace(price).first->second;
    level.orders.push_back(  // back of the queue
        Order{in.id, in.side, price, shown, in.owner, in.remaining - shown, in.visible});
    level.total_qty += shown;
    index_.emplace(in.id, Locator{in.side, price, std::prev(level.orders.end())});
  };

  if (in.side == Side::Buy) {
    append(bids_);
  } else {
    append(asks_);
  }
  listener_.on_order_rested(in.id, in.side, price, shown);
}

void OrderBook::remove(OrderId id, const Locator& loc) {
  auto erase_from = [&](auto& side_map) {
    auto level_it = side_map.find(loc.price);
    Level& level = level_it->second;
    level.total_qty -= loc.it->qty;
    level.orders.erase(loc.it);  // O(1): we already hold the iterator
    if (level.orders.empty()) {
      side_map.erase(level_it);
    }
  };

  if (loc.side == Side::Buy) {
    erase_from(bids_);
  } else {
    erase_from(asks_);
  }
  // Erase from the index last: callers may pass a reference into index_.
  index_.erase(id);
}

void OrderBook::publish_top_of_book_if_changed() {
  const TopOfBook now = top_of_book();
  if (now != last_tob_) {
    last_tob_ = now;
    listener_.on_top_of_book(now);
  }
}

// ===========================================================================
// Queries
// ===========================================================================

std::optional<Price> OrderBook::best_bid() const {
  if (bids_.empty()) return std::nullopt;
  return bids_.begin()->first;
}

std::optional<Price> OrderBook::best_ask() const {
  if (asks_.empty()) return std::nullopt;
  return asks_.begin()->first;
}

TopOfBook OrderBook::top_of_book() const {
  TopOfBook tob;
  if (!bids_.empty()) {
    tob.bid_price = bids_.begin()->first;
    tob.bid_qty   = bids_.begin()->second.total_qty;
  }
  if (!asks_.empty()) {
    tob.ask_price = asks_.begin()->first;
    tob.ask_qty   = asks_.begin()->second.total_qty;
  }
  return tob;
}

Qty OrderBook::volume_at(Side side, Price price) const {
  if (side == Side::Buy) {
    auto it = bids_.find(price);
    return it == bids_.end() ? 0 : it->second.total_qty;
  }
  auto it = asks_.find(price);
  return it == asks_.end() ? 0 : it->second.total_qty;
}

std::vector<LevelInfo> OrderBook::depth(Side side, std::size_t max_levels) const {
  std::vector<LevelInfo> out;
  auto collect = [&](const auto& side_map) {
    for (const auto& [price, level] : side_map) {
      if (out.size() == max_levels) break;
      out.push_back(LevelInfo{price, level.total_qty, level.orders.size()});
    }
  };
  if (side == Side::Buy) {
    collect(bids_);
  } else {
    collect(asks_);
  }
  return out;
}

}  // namespace obe::v1
