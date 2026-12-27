// v4/order_book.hpp - v3 plus the details that matter at the nanosecond level.
//
// v4 keeps v3's design (price array, preallocated pool, intrusive lists, fixed
// hash index, no allocation) and changes five things:
//
// 1. The listener is a TEMPLATE PARAMETER, not a virtual interface.
//      BasicOrderBook<MyListener> calls MyListener's methods directly, so the
//      compiler can inline them. With NullListener (whose methods are empty)
//      the event code disappears completely. v1-v3 paid for a virtual call
//      on every event.
//
// 2. A BITMAP of non-empty price levels, one bit per price.
//      When the best level empties, v2/v3 walk level by level to find the
//      next one. v4 looks at 64 prices at a time: load one 64-bit word, and
//      the CPU instruction behind std::countr_zero / std::countl_zero finds
//      the first set bit in a single step. A gap of 1,000 empty ticks costs
//      ~16 word reads instead of 1,000 level reads.
//
// 3. SMALLER, TIGHTER structs.
//      Order is exactly 32 bytes (two per 64-byte cache line): the price is
//      not stored because the level index already says it. Level is 24
//      bytes. Fewer bytes touched = fewer cache misses.
//
// 4. COMPILE-TIME SIDES.
//      The matching loop is a template on the taker's side, so "is this a
//      buy?" is decided by the compiler, not checked at run time on every
//      fill. [[likely]] / [[unlikely]] hint the common paths.
//
// 5. A COMPACT HASH INDEX (detail/compact_index.hpp).
//      4 bytes per entry instead of 16, so the table for 65,536 orders is
//      512 KB instead of 2 MB and fits the L2 cache of a laptop CPU.
//
// Behaviour is identical to v1: the full unit suite and the differential test
// run against v4 too.
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "obe/detail/compact_index.hpp"
#include "obe/events.hpp"
#include "obe/types.hpp"

namespace obe::v4 {

struct LevelInfo {
  Price       price;
  Qty         total_qty;
  std::size_t order_count;
};

struct Config {
  Price       min_price  = 1;
  Price       max_price  = 262'144;
  Price       tick_size  = 1;
  std::size_t max_orders = 1u << 16;  // see v3 for why bigger is not better
};

// One bit per price level: 1 = the level has orders.
class LevelBitmap {
 public:
  static constexpr std::ptrdiff_t kNone = -1;

  explicit LevelBitmap(std::size_t bits) : words_((bits + 63) / 64, 0) {}

  void set(std::size_t i) { words_[i >> 6] |= (std::uint64_t{1} << (i & 63)); }
  void clear(std::size_t i) { words_[i >> 6] &= ~(std::uint64_t{1} << (i & 63)); }

  // Lowest set bit at index >= from, or kNone.
  std::ptrdiff_t next_at_or_above(std::size_t from) const {
    std::size_t w = from >> 6;
    if (w >= words_.size()) return kNone;
    // Mask off the bits below `from` in the first word.
    std::uint64_t word = words_[w] & (~std::uint64_t{0} << (from & 63));
    while (true) {
      if (word != 0) return static_cast<std::ptrdiff_t>((w << 6) + std::countr_zero(word));
      if (++w == words_.size()) return kNone;
      word = words_[w];
    }
  }

  // Highest set bit at index <= from, or kNone.
  std::ptrdiff_t prev_at_or_below(std::size_t from) const {
    std::size_t w = from >> 6;
    // Mask off the bits above `from` in the first word.
    std::uint64_t word = words_[w] & (~std::uint64_t{0} >> (63 - (from & 63)));
    while (true) {
      if (word != 0) return static_cast<std::ptrdiff_t>((w << 6) + 63 - std::countl_zero(word));
      if (w-- == 0) return kNone;
      word = words_[w];
    }
  }

 private:
  std::vector<std::uint64_t> words_;
};

template <class Listener = EventListener>
class BasicOrderBook {
 public:
  explicit BasicOrderBook(Listener& listener, Config config = {})
      : listener_(listener),
        cfg_(config),
        num_levels_(static_cast<std::size_t>((config.max_price - config.min_price) / config.tick_size) + 1),
        bids_(num_levels_),
        asks_(num_levels_),
        bid_bits_(num_levels_),
        ask_bits_(num_levels_),
        pool_(config.max_orders),
        index_(config.max_orders) {
    for (std::size_t i = 0; i < pool_.size(); ++i) {
      pool_[i].next = (i + 1 < pool_.size()) ? static_cast<Slot>(i + 1) : kNil;
    }
    free_head_ = pool_.empty() ? kNil : 0;
  }

  BasicOrderBook(const BasicOrderBook&) = delete;
  BasicOrderBook& operator=(const BasicOrderBook&) = delete;

  // ---- Requests -----------------------------------------------------------

  bool add_limit(OrderId id, Side side, Price price, Qty qty) {
    if (qty <= 0) [[unlikely]] return reject(id, RejectReason::InvalidQuantity);
    if (price <= 0) [[unlikely]] return reject(id, RejectReason::InvalidPrice);
    if (!valid_price(price)) [[unlikely]] return reject(id, RejectReason::PriceOutOfRange);
    if (find(id) != kNil) [[unlikely]] return reject(id, RejectReason::DuplicateOrderId);
    if (free_head_ == kNil) [[unlikely]] return reject(id, RejectReason::BookFull);

    enter_limit(id, side, to_index(price), qty);
    publish_top_of_book_if_changed();
    return true;
  }

  bool add_market(OrderId id, Side side, Qty qty) {
    if (qty <= 0) [[unlikely]] return reject(id, RejectReason::InvalidQuantity);
    if (find(id) != kNil) [[unlikely]] return reject(id, RejectReason::DuplicateOrderId);

    Qty remaining = qty;
    if (side == Side::Buy) {
      match<Side::Buy, false>(id, 0, remaining);
    } else {
      match<Side::Sell, false>(id, 0, remaining);
    }
    if (remaining > 0) listener_.on_cancelled(id, remaining);
    publish_top_of_book_if_changed();
    return true;
  }

  bool cancel(OrderId id) {
    const Slot s = find(id);
    if (s == kNil) [[unlikely]] return reject(id, RejectReason::UnknownOrderId);
    const Qty remaining = pool_[s].qty;
    remove(s);
    listener_.on_cancelled(id, remaining);
    publish_top_of_book_if_changed();
    return true;
  }

  bool modify(OrderId id, Price new_price, Qty new_qty) {
    const Slot s = find(id);
    if (s == kNil) [[unlikely]] return reject(id, RejectReason::UnknownOrderId);
    if (new_qty <= 0) [[unlikely]] return reject(id, RejectReason::InvalidQuantity);
    if (new_price <= 0) [[unlikely]] return reject(id, RejectReason::InvalidPrice);
    if (!valid_price(new_price)) [[unlikely]] return reject(id, RejectReason::PriceOutOfRange);

    Order& order = pool_[s];
    listener_.on_modified(id, new_price, new_qty);
    const std::size_t new_idx = to_index(new_price);

    if (new_idx == order.level && new_qty <= order.qty) {
      levels(order.side)[order.level].total_qty -= order.qty - new_qty;
      order.qty = new_qty;
    } else {
      const Side side = order.side;
      remove(s);
      enter_limit(id, side, new_idx, new_qty);
    }
    publish_top_of_book_if_changed();
    return true;
  }

  // ---- Queries ------------------------------------------------------------

  std::optional<Price> best_bid() const {
    if (best_bid_ == kNone) return std::nullopt;
    return to_price(static_cast<std::size_t>(best_bid_));
  }
  std::optional<Price> best_ask() const {
    if (best_ask_ == kNone) return std::nullopt;
    return to_price(static_cast<std::size_t>(best_ask_));
  }

  TopOfBook top_of_book() const {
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

  Qty volume_at(Side side, Price price) const {
    if (!valid_price(price)) return 0;
    return levels(side)[to_index(price)].total_qty;
  }

  std::size_t order_count() const { return index_.size(); }
  std::size_t level_count(Side side) const { return side == Side::Buy ? live_bid_levels_ : live_ask_levels_; }

  std::vector<LevelInfo> depth(Side side, std::size_t max_levels) const {
    std::vector<LevelInfo> out;
    if (side == Side::Buy) {
      for (std::ptrdiff_t i = best_bid_; i != kNone && out.size() < max_levels;
           i = (i == 0) ? kNone : bid_bits_.prev_at_or_below(static_cast<std::size_t>(i - 1))) {
        const Level& l = bids_[static_cast<std::size_t>(i)];
        out.push_back({to_price(static_cast<std::size_t>(i)), l.total_qty, l.count});
      }
    } else {
      for (std::ptrdiff_t i = best_ask_; i != kNone && out.size() < max_levels;
           i = ask_bits_.next_at_or_above(static_cast<std::size_t>(i + 1))) {
        const Level& l = asks_[static_cast<std::size_t>(i)];
        out.push_back({to_price(static_cast<std::size_t>(i)), l.total_qty, l.count});
      }
    }
    return out;
  }

 private:
  using Slot = std::uint32_t;
  static constexpr Slot kNil = UINT32_MAX;
  static constexpr std::ptrdiff_t kNone = LevelBitmap::kNone;

  // 32 bytes: id 8 + qty 8 + prev 4 + next 4 + level 4 + side 1 (+3 padding).
  struct Order {
    OrderId       id;
    Qty           qty;
    Slot          prev;
    Slot          next;
    std::uint32_t level;
    Side          side;
  };
  static_assert(sizeof(Order) == 32, "two orders per 64-byte cache line");

  // 24 bytes.
  struct Level {
    Slot          head = kNil;
    Slot          tail = kNil;
    std::uint32_t count = 0;
    Qty           total_qty = 0;
  };

  // The index stores only slot numbers and reads ids back from the pool.
  auto key_of() const {
    return [pool = pool_.data()](Slot s) { return pool[s].id; };
  }
  Slot find(OrderId id) const { return index_.find(id, key_of()); }
  static_assert(detail::CompactIndex::kNotFound == kNil);

  bool reject(OrderId id, RejectReason r) {
    listener_.on_rejected(id, r);
    return false;
  }

  bool valid_price(Price p) const {
    return p >= cfg_.min_price && p <= cfg_.max_price && (p - cfg_.min_price) % cfg_.tick_size == 0;
  }
  std::size_t to_index(Price p) const { return static_cast<std::size_t>((p - cfg_.min_price) / cfg_.tick_size); }
  Price to_price(std::size_t i) const { return cfg_.min_price + static_cast<Price>(i) * cfg_.tick_size; }

  std::vector<Level>&       levels(Side s) { return s == Side::Buy ? bids_ : asks_; }
  const std::vector<Level>& levels(Side s) const { return s == Side::Buy ? bids_ : asks_; }

  // Match, then rest the remainder. Shared by add_limit and modify.
  void enter_limit(OrderId id, Side side, std::size_t idx, Qty qty) {
    Qty remaining = qty;
    if (side == Side::Buy) {
      match<Side::Buy, true>(id, idx, remaining);
    } else {
      match<Side::Sell, true>(id, idx, remaining);
    }
    if (remaining > 0) rest(id, side, idx, remaining);
  }

  // TakerSide and HasLimit are known at compile time, so the compiler builds
  // four specialised copies of this loop with no side/limit branches left.
  template <Side TakerSide, bool HasLimit>
  void match(OrderId taker_id, std::size_t limit_idx, Qty& remaining) {
    constexpr bool kBuy = (TakerSide == Side::Buy);
    auto& book_side = kBuy ? asks_ : bids_;
    std::ptrdiff_t& best = kBuy ? best_ask_ : best_bid_;

    while (remaining > 0 && best != kNone) {
      const auto idx = static_cast<std::size_t>(best);
      if constexpr (HasLimit) {
        if (kBuy ? (idx > limit_idx) : (idx < limit_idx)) break;
      }

      Level& level = book_side[idx];
      const Price level_price = to_price(idx);
      while (remaining > 0 && level.head != kNil) {
        const Slot s = level.head;
        Order& maker = pool_[s];
        const Qty fill = std::min(remaining, maker.qty);
        remaining -= fill;
        maker.qty -= fill;
        level.total_qty -= fill;

        listener_.on_trade(Trade{taker_id, maker.id, TakerSide, level_price, fill});

        if (maker.qty == 0) {
          index_.erase(maker.id, s, key_of());
          // Maker is the head: pop it without the general unlink.
          level.head = maker.next;
          if (level.head != kNil) pool_[level.head].prev = kNil; else level.tail = kNil;
          --level.count;
          free_slot(s);
        }
      }

      if (level.head == kNil) level_emptied(opposite(TakerSide), idx);
    }
  }

  void rest(OrderId id, Side side, std::size_t idx, Qty qty) {
    Level& level = levels(side)[idx];
    if (level.head == kNil) level_created(side, idx);

    const Slot s = free_head_;
    free_head_ = pool_[s].next;
    Order& o = pool_[s];
    o.id = id;
    o.qty = qty;
    o.level = static_cast<std::uint32_t>(idx);
    o.side = side;
    o.prev = level.tail;
    o.next = kNil;
    if (level.tail != kNil) pool_[level.tail].next = s; else level.head = s;
    level.tail = s;
    ++level.count;
    level.total_qty += qty;

    index_.insert(id, s);
    listener_.on_order_rested(id, side, to_price(idx), qty);
  }

  void remove(Slot s) {
    Order& o = pool_[s];
    Level& level = levels(o.side)[o.level];
    if (o.prev != kNil) pool_[o.prev].next = o.next; else level.head = o.next;
    if (o.next != kNil) pool_[o.next].prev = o.prev; else level.tail = o.prev;
    --level.count;
    level.total_qty -= o.qty;
    index_.erase(o.id, s, key_of());
    const Side side = o.side;
    const std::size_t idx = o.level;
    free_slot(s);
    if (level.head == kNil) level_emptied(side, idx);
  }

  void free_slot(Slot s) {
    pool_[s].next = free_head_;
    free_head_ = s;
  }

  void level_created(Side side, std::size_t idx) {
    const auto i = static_cast<std::ptrdiff_t>(idx);
    if (side == Side::Buy) {
      ++live_bid_levels_;
      bid_bits_.set(idx);
      if (best_bid_ == kNone || i > best_bid_) best_bid_ = i;
    } else {
      ++live_ask_levels_;
      ask_bits_.set(idx);
      if (best_ask_ == kNone || i < best_ask_) best_ask_ = i;
    }
  }

  void level_emptied(Side side, std::size_t idx) {
    const auto i = static_cast<std::ptrdiff_t>(idx);
    if (side == Side::Buy) {
      --live_bid_levels_;
      bid_bits_.clear(idx);
      if (i == best_bid_) best_bid_ = (idx == 0) ? kNone : bid_bits_.prev_at_or_below(idx - 1);
    } else {
      --live_ask_levels_;
      ask_bits_.clear(idx);
      if (i == best_ask_) best_ask_ = ask_bits_.next_at_or_above(idx + 1);
    }
  }

  void publish_top_of_book_if_changed() {
    const TopOfBook now = top_of_book();
    if (now != last_tob_) {
      last_tob_ = now;
      listener_.on_top_of_book(now);
    }
  }

  Listener&          listener_;
  Config             cfg_;
  std::size_t        num_levels_;
  std::vector<Level> bids_;
  std::vector<Level> asks_;
  LevelBitmap        bid_bits_;
  LevelBitmap        ask_bits_;
  std::ptrdiff_t     best_bid_ = kNone;
  std::ptrdiff_t     best_ask_ = kNone;
  std::size_t        live_bid_levels_ = 0;
  std::size_t        live_ask_levels_ = 0;
  std::vector<Order> pool_;
  Slot               free_head_ = kNil;
  detail::CompactIndex index_;
  TopOfBook          last_tob_{};
};

// The version used by tests and the demo: works with any EventListener.
using OrderBook = BasicOrderBook<EventListener>;

}  // namespace obe::v4
