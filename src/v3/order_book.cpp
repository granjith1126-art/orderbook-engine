// v3/order_book.cpp - preallocated pool + intrusive lists. Read the header first.
#include "obe/v3/order_book.hpp"

#include <algorithm>

namespace obe::v3 {

OrderBook::OrderBook(EventListener& listener, Config config)
    : listener_(listener),
      cfg_(config),
      num_levels_(static_cast<std::size_t>((config.max_price - config.min_price) / config.tick_size) + 1),
      bids_(num_levels_),
      asks_(num_levels_),
      pool_(config.max_orders),
      index_(config.max_orders) {
  // Chain every slot into the free list: 0 -> 1 -> 2 -> ... -> kNil.
  for (std::size_t i = 0; i < pool_.size(); ++i) {
    pool_[i].next = (i + 1 < pool_.size()) ? static_cast<Slot>(i + 1) : kNil;
  }
  free_head_ = pool_.empty() ? kNil : 0;
}

bool OrderBook::valid_price(Price p) const {
  return p >= cfg_.min_price && p <= cfg_.max_price && (p - cfg_.min_price) % cfg_.tick_size == 0;
}

// ===========================================================================
// Free list and intrusive list primitives (all O(1), no allocation)
// ===========================================================================

OrderBook::Slot OrderBook::allocate_slot() {
  const Slot s = free_head_;  // caller checked free_head_ != kNil
  free_head_ = pool_[s].next;
  return s;
}

void OrderBook::free_slot(Slot s) {
  pool_[s].next = free_head_;
  free_head_ = s;
}

void OrderBook::push_back(Level& level, Slot s) {
  Order& o = pool_[s];
  o.prev = level.tail;
  o.next = kNil;
  if (level.tail != kNil) {
    pool_[level.tail].next = s;
  } else {
    level.head = s;  // level was empty
  }
  level.tail = s;
  ++level.count;
  level.total_qty += o.qty;
}

void OrderBook::unlink(Level& level, Slot s) {
  Order& o = pool_[s];
  // Point the neighbours at each other, skipping `s`.
  if (o.prev != kNil) pool_[o.prev].next = o.next; else level.head = o.next;
  if (o.next != kNil) pool_[o.next].prev = o.prev; else level.tail = o.prev;
  --level.count;
  level.total_qty -= o.qty;
}

// ===========================================================================
// Requests
// ===========================================================================

bool OrderBook::add_limit(OrderId id, Side side, Price price, Qty qty) {
  if (qty <= 0) {
    listener_.on_rejected(id, RejectReason::InvalidQuantity);
    return false;
  }
  if (price <= 0) {
    listener_.on_rejected(id, RejectReason::InvalidPrice);
    return false;
  }
  if (!valid_price(price)) {
    listener_.on_rejected(id, RejectReason::PriceOutOfRange);
    return false;
  }
  if (index_.contains(id)) {
    listener_.on_rejected(id, RejectReason::DuplicateOrderId);
    return false;
  }
  // Checked before matching so a rejected order never trades halfway.
  if (free_head_ == kNil) {
    listener_.on_rejected(id, RejectReason::BookFull);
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
  const Slot s = index_.find(id);
  if (s == detail::OrderIndex::kNotFound) {
    listener_.on_rejected(id, RejectReason::UnknownOrderId);
    return false;
  }
  const Qty remaining = pool_[s].qty;
  remove(s);
  listener_.on_cancelled(id, remaining);
  publish_top_of_book_if_changed();
  return true;
}

bool OrderBook::modify(OrderId id, Price new_price, Qty new_qty) {
  const Slot s = index_.find(id);
  if (s == detail::OrderIndex::kNotFound) {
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

  Order& order = pool_[s];
  listener_.on_modified(id, new_price, new_qty);

  if (new_price == order.price && new_qty <= order.qty) {
    auto& levels = (order.side == Side::Buy) ? bids_ : asks_;
    levels[order.level].total_qty -= order.qty - new_qty;
    order.qty = new_qty;
    publish_top_of_book_if_changed();
    return true;
  }

  // Lose priority. remove() frees this slot, so rest() always finds one.
  const Side side = order.side;
  remove(s);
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
  const Side maker_side = opposite(taker_side);
  auto& levels = (maker_side == Side::Sell) ? asks_ : bids_;
  std::ptrdiff_t& best = (maker_side == Side::Sell) ? best_ask_ : best_bid_;
  std::size_t& live_levels = (maker_side == Side::Sell) ? live_ask_levels_ : live_bid_levels_;

  while (remaining > 0 && best != kNone) {
    const auto idx = static_cast<std::size_t>(best);
    if (limit_index.has_value()) {
      const bool crosses = (taker_side == Side::Buy) ? (idx <= *limit_index) : (idx >= *limit_index);
      if (!crosses) break;
    }

    Level& level = levels[idx];
    const Price level_price = to_price(idx);
    while (remaining > 0 && level.head != kNil) {
      const Slot s = level.head;
      Order& maker = pool_[s];
      const Qty fill = std::min(remaining, maker.qty);

      remaining -= fill;
      maker.qty -= fill;
      level.total_qty -= fill;

      listener_.on_trade(Trade{taker_id, maker.id, taker_side, level_price, fill});

      if (maker.qty == 0) {
        index_.erase(maker.id);
        unlink(level, s);  // qty is 0, so total_qty is unaffected
        free_slot(s);
      }
    }

    if (level.head == kNil) {
      --live_levels;
      refresh_best_after_empty(maker_side);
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

  if (level.head == kNil) {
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

  const Slot s = allocate_slot();
  Order& o = pool_[s];
  o.id = id;
  o.price = price;
  o.qty = qty;
  o.level = static_cast<std::uint32_t>(idx);
  o.side = side;
  push_back(level, s);
  index_.insert(id, s);
  listener_.on_order_rested(id, side, price, qty);
}

void OrderBook::remove(Slot s) {
  Order& o = pool_[s];
  auto& levels = (o.side == Side::Buy) ? bids_ : asks_;
  Level& level = levels[o.level];
  unlink(level, s);
  index_.erase(o.id);
  const auto idx = static_cast<std::ptrdiff_t>(o.level);
  const Side side = o.side;
  free_slot(s);

  if (level.head == kNil) {
    if (side == Side::Buy) {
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
    if (live_bid_levels_ == 0) {
      best_bid_ = kNone;
      return;
    }
    std::ptrdiff_t i = best_bid_ - 1;
    while (bids_[static_cast<std::size_t>(i)].head == kNil) --i;
    best_bid_ = i;
  } else {
    if (live_ask_levels_ == 0) {
      best_ask_ = kNone;
      return;
    }
    std::ptrdiff_t i = best_ask_ + 1;
    while (asks_[static_cast<std::size_t>(i)].head == kNil) ++i;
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
    for (std::ptrdiff_t i = best_bid_; i >= 0 && out.size() < max_levels && out.size() < live_bid_levels_; --i) {
      const Level& l = bids_[static_cast<std::size_t>(i)];
      if (l.head != kNil) out.push_back({to_price(static_cast<std::size_t>(i)), l.total_qty, l.count});
    }
  } else if (best_ask_ != kNone) {
    for (auto i = static_cast<std::size_t>(best_ask_);
         i < num_levels_ && out.size() < max_levels && out.size() < live_ask_levels_; ++i) {
      const Level& l = asks_[i];
      if (l.head != kNil) out.push_back({to_price(i), l.total_qty, l.count});
    }
  }
  return out;
}

}  // namespace obe::v3
