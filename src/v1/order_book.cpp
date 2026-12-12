// v1/order_book.cpp - implementation of the simple std::map order book.
// Read the header first: it explains the rules and the data structures.
#include "obe/v1/order_book.hpp"

#include <algorithm>
#include <iterator>

namespace obe::v1 {

OrderBook::OrderBook(EventListener& listener) : listener_(listener) {}

// ===========================================================================
// Requests
// ===========================================================================

bool OrderBook::add_limit(OrderId id, Side side, Price price, Qty qty) {
  // 1. Validate. A rejected request must not change the book at all.
  if (qty <= 0) {
    listener_.on_rejected(id, RejectReason::InvalidQuantity);
    return false;
  }
  if (price <= 0) {
    listener_.on_rejected(id, RejectReason::InvalidPrice);
    return false;
  }
  if (index_.contains(id)) {
    listener_.on_rejected(id, RejectReason::DuplicateOrderId);
    return false;
  }

  // 2. Trade against the other side for as long as prices cross.
  //    A buy matches asks; a sell matches bids.
  Qty remaining = qty;
  if (side == Side::Buy) {
    match(asks_, id, side, price, remaining);
  } else {
    match(bids_, id, side, price, remaining);
  }

  // 3. Whatever could not trade now waits in the book.
  if (remaining > 0) {
    rest(id, side, price, remaining);
  }

  // 4. Tell market data about a new best bid/ask, if it changed.
  publish_top_of_book_if_changed();
  return true;
}

bool OrderBook::add_market(OrderId id, Side side, Qty qty) {
  if (qty <= 0) {
    listener_.on_rejected(id, RejectReason::InvalidQuantity);
    return false;
  }
  if (index_.contains(id)) {
    listener_.on_rejected(id, RejectReason::DuplicateOrderId);
    return false;
  }

  // No price limit: std::nullopt means "accept any price".
  Qty remaining = qty;
  if (side == Side::Buy) {
    match(asks_, id, side, std::nullopt, remaining);
  } else {
    match(bids_, id, side, std::nullopt, remaining);
  }

  // A market order never rests. If the other side ran out, the rest is
  // cancelled. (Real exchanges often add price-band protection here so a
  // large market order cannot sweep to absurd prices; see README roadmap.)
  if (remaining > 0) {
    listener_.on_cancelled(id, remaining);
  }

  publish_top_of_book_if_changed();
  return true;
}

bool OrderBook::cancel(OrderId id) {
  auto found = index_.find(id);
  if (found == index_.end()) {
    // Never existed, already fully filled, or already cancelled.
    listener_.on_rejected(id, RejectReason::UnknownOrderId);
    return false;
  }

  const Locator loc = found->second;  // copy: remove() erases the map entry
  const Qty remaining = loc.it->qty;
  remove(id, loc);

  listener_.on_cancelled(id, remaining);
  publish_top_of_book_if_changed();
  return true;
}

bool OrderBook::modify(OrderId id, Price new_price, Qty new_qty) {
  auto found = index_.find(id);
  if (found == index_.end()) {
    listener_.on_rejected(id, RejectReason::UnknownOrderId);
    return false;
  }
  if (new_qty <= 0) {
    // To remove an order, use cancel(). Rejecting keeps the API unambiguous.
    listener_.on_rejected(id, RejectReason::InvalidQuantity);
    return false;
  }
  if (new_price <= 0) {
    listener_.on_rejected(id, RejectReason::InvalidPrice);
    return false;
  }

  const Locator loc = found->second;
  Order& order = *loc.it;
  listener_.on_modified(id, new_price, new_qty);

  // Case 1: same price and not bigger -> shrink in place, keep queue position.
  if (new_price == loc.price && new_qty <= order.qty) {
    const Qty reduction = order.qty - new_qty;
    order.qty = new_qty;
    if (loc.side == Side::Buy) {
      bids_.find(loc.price)->second.total_qty -= reduction;
    } else {
      asks_.find(loc.price)->second.total_qty -= reduction;
    }
    publish_top_of_book_if_changed();
    return true;
  }

  // Case 2: lose priority = remove, then re-enter as a fresh limit order with
  // the same id. It goes through matching, because the new price may cross.
  const Side side = loc.side;
  remove(id, loc);

  Qty remaining = new_qty;
  if (side == Side::Buy) {
    match(asks_, id, side, new_price, remaining);
  } else {
    match(bids_, id, side, new_price, remaining);
  }
  if (remaining > 0) {
    rest(id, side, new_price, remaining);
  }

  publish_top_of_book_if_changed();
  return true;
}

// ===========================================================================
// Matching core
// ===========================================================================

template <class OppositeMap>
void OrderBook::match(OppositeMap& opposite, OrderId taker_id, Side taker_side,
                      std::optional<Price> limit, Qty& remaining) {
  // Walk the opposite side from its best price outward.
  while (remaining > 0 && !opposite.empty()) {
    auto level_it = opposite.begin();          // best price on the other side
    const Price level_price = level_it->first;

    // Stop as soon as the best opposite price is worse than our limit.
    // Buyer: willing to pay up to `limit`, so it trades with asks <= limit.
    // Seller: willing to sell down to `limit`, so it trades with bids >= limit.
    if (limit.has_value()) {
      const bool crosses = (taker_side == Side::Buy) ? (level_price <= *limit)
                                                     : (level_price >= *limit);
      if (!crosses) {
        break;
      }
    }

    // Fill against the orders at this price, oldest first (time priority).
    Level& level = level_it->second;
    while (remaining > 0 && !level.orders.empty()) {
      Order& maker = level.orders.front();
      const Qty fill = std::min(remaining, maker.qty);

      remaining       -= fill;
      maker.qty       -= fill;
      level.total_qty -= fill;

      listener_.on_trade(Trade{taker_id, maker.id, taker_side, level_price, fill});

      if (maker.qty == 0) {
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

// ===========================================================================
// Helpers
// ===========================================================================

void OrderBook::rest(OrderId id, Side side, Price price, Qty qty) {
  // Generic lambda: works for both BidMap and AskMap.
  auto append = [&](auto& side_map) {
    // try_emplace creates an empty Level if this price is new.
    Level& level = side_map.try_emplace(price).first->second;
    level.orders.push_back(Order{id, side, price, qty});  // back of the queue
    level.total_qty += qty;
    index_.emplace(id, Locator{side, price, std::prev(level.orders.end())});
  };

  if (side == Side::Buy) {
    append(bids_);
  } else {
    append(asks_);
  }
  listener_.on_order_rested(id, side, price, qty);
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
