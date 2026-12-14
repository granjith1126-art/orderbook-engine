// v2/order_book.cpp - array-of-levels order book. Read the header first.
//
// The request handlers (add_limit, add_market, cancel, modify) follow exactly
// the same steps as v1: validate, match, rest, publish. Only the way price
// levels are found and the way the best price is tracked are different.
#include "obe/v2/order_book.hpp"

#include <algorithm>
#include <iterator>

namespace obe::v2 {

OrderBook::OrderBook(EventListener& listener, Config config)
    : listener_(listener),
      cfg_(config),
      num_levels_(static_cast<std::size_t>((config.max_price - config.min_price) / config.tick_size) + 1),
      bids_(num_levels_),
      asks_(num_levels_) {}

bool OrderBook::valid_price(Price p) const {
  return p >= cfg_.min_price && p <= cfg_.max_price && (p - cfg_.min_price) % cfg_.tick_size == 0;
}

// ===========================================================================
// Requests
// ===========================================================================

bool OrderBook::add_limit(OrderId id, Side side, Price price, Qty qty) {
  // Same checks, in the same order, as v1 so both report identical rejects.
  if (qty <= 0) {
    listener_.on_rejected(id, RejectReason::InvalidQuantity);
    return false;
  }
  if (price <= 0) {
    listener_.on_rejected(id, RejectReason::InvalidPrice);
    return false;
  }
  if (!valid_price(price)) {  // new in v2: the array has a fixed range
    listener_.on_rejected(id, RejectReason::PriceOutOfRange);
    return false;
  }
  if (index_.contains(id)) {
    listener_.on_rejected(id, RejectReason::DuplicateOrderId);
    return false;
  }

  Qty remaining = qty;
  match(id, side, to_index(price), remaining);
  if (remaining > 0) {
    rest(id, side, price, remaining);
  }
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

  Qty remaining = qty;
  match(id, side, std::nullopt, remaining);
  if (remaining > 0) {
    listener_.on_cancelled(id, remaining);
  }
  publish_top_of_book_if_changed();
  return true;
}

bool OrderBook::cancel(OrderId id) {
  auto found = index_.find(id);
  if (found == index_.end()) {
    listener_.on_rejected(id, RejectReason::UnknownOrderId);
    return false;
  }
  const Locator loc = found->second;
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
    listener_.on_rejected(id, RejectReason::InvalidQuantity);
    return false;
  }
  if (new_price <= 0) {
    listener_.on_rejected(id, RejectReason::InvalidPrice);
    return false;
  }
  if (!valid_price(new_price)) {
    listener_.on_rejected(id, RejectReason::PriceOutOfRange);
    return false;
  }

  const Locator loc = found->second;
  Order& order = *loc.it;
  listener_.on_modified(id, new_price, new_qty);

  // Same price and not bigger: shrink in place and keep queue position.
  if (new_price == order.price && new_qty <= order.qty) {
    const Qty reduction = order.qty - new_qty;
    order.qty = new_qty;
    auto& levels = (loc.side == Side::Buy) ? bids_ : asks_;
    levels[loc.level].total_qty -= reduction;
    publish_top_of_book_if_changed();
    return true;
  }

  // Otherwise lose priority: remove and re-enter as a fresh limit order.
  const Side side = loc.side;
  remove(id, loc);
  Qty remaining = new_qty;
  match(id, side, to_index(new_price), remaining);
  if (remaining > 0) {
    rest(id, side, new_price, remaining);
  }
  publish_top_of_book_if_changed();
  return true;
}

// ===========================================================================
// Matching core
// ===========================================================================

void OrderBook::match(OrderId taker_id, Side taker_side, std::optional<std::size_t> limit_index,
                      Qty& remaining) {
  // A buyer trades with asks, a seller with bids.
  const Side maker_side = opposite(taker_side);
  auto& levels = (maker_side == Side::Sell) ? asks_ : bids_;
  std::ptrdiff_t& best = (maker_side == Side::Sell) ? best_ask_ : best_bid_;
  std::size_t& live_levels = (maker_side == Side::Sell) ? live_ask_levels_ : live_bid_levels_;

  while (remaining > 0 && best != kNone) {
    const auto idx = static_cast<std::size_t>(best);

    // Price check, done on indexes: a higher index is a higher price.
    if (limit_index.has_value()) {
      const bool crosses = (taker_side == Side::Buy) ? (idx <= *limit_index) : (idx >= *limit_index);
      if (!crosses) {
        break;
      }
    }

    Level& level = levels[idx];
    const Price level_price = to_price(idx);
    while (remaining > 0 && !level.orders.empty()) {
      Order& maker = level.orders.front();
      const Qty fill = std::min(remaining, maker.qty);

      remaining -= fill;
      maker.qty -= fill;
      level.total_qty -= fill;

      listener_.on_trade(Trade{taker_id, maker.id, taker_side, level_price, fill});

      if (maker.qty == 0) {
        index_.erase(maker.id);
        level.orders.pop_front();
      }
    }

    if (level.orders.empty()) {
      --live_levels;
      refresh_best_after_empty(maker_side);  // moves `best` to the next level
    }
  }
}

// ===========================================================================
// Helpers
// ===========================================================================

void OrderBook::rest(OrderId id, Side side, Price price, Qty qty) {
  const std::size_t idx = to_index(price);
  auto& levels = (side == Side::Buy) ? bids_ : asks_;
  Level& level = levels[idx];

  if (level.orders.empty()) {
    // A new price level comes alive. It may be the new best price.
    if (side == Side::Buy) {
      ++live_bid_levels_;
      if (best_bid_ == kNone || static_cast<std::ptrdiff_t>(idx) > best_bid_) {
        best_bid_ = static_cast<std::ptrdiff_t>(idx);
      }
    } else {
      ++live_ask_levels_;
      if (best_ask_ == kNone || static_cast<std::ptrdiff_t>(idx) < best_ask_) {
        best_ask_ = static_cast<std::ptrdiff_t>(idx);
      }
    }
  }

  level.orders.push_back(Order{id, side, price, qty});
  level.total_qty += qty;
  index_.emplace(id, Locator{side, idx, std::prev(level.orders.end())});
  listener_.on_order_rested(id, side, price, qty);
}

void OrderBook::remove(OrderId id, Locator loc) {
  auto& levels = (loc.side == Side::Buy) ? bids_ : asks_;
  Level& level = levels[loc.level];
  level.total_qty -= loc.it->qty;
  level.orders.erase(loc.it);
  index_.erase(id);

  if (level.orders.empty()) {
    const auto idx = static_cast<std::ptrdiff_t>(loc.level);
    if (loc.side == Side::Buy) {
      --live_bid_levels_;
      if (idx == best_bid_) refresh_best_after_empty(Side::Buy);
    } else {
      --live_ask_levels_;
      if (idx == best_ask_) refresh_best_after_empty(Side::Sell);
    }
  }
}

void OrderBook::refresh_best_after_empty(Side side) {
  if (side == Side::Buy) {
    if (live_bid_levels_ == 0) {  // nothing left: no need to scan
      best_bid_ = kNone;
      return;
    }
    // Bids: the next best is the next LOWER price with orders.
    std::ptrdiff_t i = best_bid_ - 1;
    while (bids_[static_cast<std::size_t>(i)].orders.empty()) --i;
    best_bid_ = i;
  } else {
    if (live_ask_levels_ == 0) {
      best_ask_ = kNone;
      return;
    }
    // Asks: the next best is the next HIGHER price with orders.
    std::ptrdiff_t i = best_ask_ + 1;
    while (asks_[static_cast<std::size_t>(i)].orders.empty()) ++i;
    best_ask_ = i;
  }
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
  if (best_bid_ == kNone) return std::nullopt;
  return to_price(static_cast<std::size_t>(best_bid_));
}

std::optional<Price> OrderBook::best_ask() const {
  if (best_ask_ == kNone) return std::nullopt;
  return to_price(static_cast<std::size_t>(best_ask_));
}

TopOfBook OrderBook::top_of_book() const {
  TopOfBook tob;
  if (best_bid_ != kNone) {
    tob.bid_price = to_price(static_cast<std::size_t>(best_bid_));
    tob.bid_qty   = bids_[static_cast<std::size_t>(best_bid_)].total_qty;
  }
  if (best_ask_ != kNone) {
    tob.ask_price = to_price(static_cast<std::size_t>(best_ask_));
    tob.ask_qty   = asks_[static_cast<std::size_t>(best_ask_)].total_qty;
  }
  return tob;
}

Qty OrderBook::volume_at(Side side, Price price) const {
  if (!valid_price(price)) return 0;
  const auto& levels = (side == Side::Buy) ? bids_ : asks_;
  return levels[to_index(price)].total_qty;
}

std::vector<LevelInfo> OrderBook::depth(Side side, std::size_t max_levels) const {
  std::vector<LevelInfo> out;
  if (side == Side::Buy) {
    for (std::ptrdiff_t i = best_bid_; i >= 0 && out.size() < max_levels; --i) {
      const Level& l = bids_[static_cast<std::size_t>(i)];
      if (!l.orders.empty()) out.push_back({to_price(static_cast<std::size_t>(i)), l.total_qty, l.orders.size()});
      if (out.size() == live_bid_levels_) break;
    }
  } else if (best_ask_ != kNone) {
    for (auto i = static_cast<std::size_t>(best_ask_); i < num_levels_ && out.size() < max_levels; ++i) {
      const Level& l = asks_[i];
      if (!l.orders.empty()) out.push_back({to_price(i), l.total_qty, l.orders.size()});
      if (out.size() == live_ask_levels_) break;
    }
  }
  return out;
}

}  // namespace obe::v2
