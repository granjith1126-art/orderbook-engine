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
// Self-trade prevention, iceberg orders and stop orders are built so that plain
// orders hardly pay for them:
//   * The owner (2 bytes) and the kind of order (1 byte) use what was padding in
//     the 32-byte Order, so checking them reads no extra memory.
//   * What only an iceberg or a stop needs (hidden quantity, limit price) is in a
//     separate "cold" array, never touched for a plain order.
//   * Waiting stops use slots of the same pool, linked into their own price
//     arrays. While there are none, the cost is one check per request.
//
// Behaviour is identical to v1: the full unit suite and the differential test
// run against v4 too.
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <vector>

#include "obe/detail/compact_index.hpp"
#include "obe/events.hpp"
#include "obe/types.hpp"

// For functions the common path rarely calls. Kept out of line, they do not make
// the matching loop bigger or take registers from it.
#if defined(_MSC_VER)
#define OBE_COLD __declspec(noinline)
#else
#define OBE_COLD __attribute__((noinline, cold))
#endif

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
  StpPolicy   stp        = StpPolicy::Off;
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
        index_(config.max_orders),
        cold_(config.max_orders),
        buy_stops_(num_levels_),
        sell_stops_(num_levels_) {
    for (std::size_t i = 0; i < pool_.size(); ++i) {
      pool_[i].next = (i + 1 < pool_.size()) ? static_cast<Slot>(i + 1) : kNil;
    }
    free_head_ = pool_.empty() ? kNil : 0;
  }

  // Default price range and size, with self-trade prevention.
  BasicOrderBook(Listener& listener, StpPolicy stp) : BasicOrderBook(listener, Config{.stp = stp}) {}

  BasicOrderBook(const BasicOrderBook&) = delete;
  BasicOrderBook& operator=(const BasicOrderBook&) = delete;

  // ---- Requests -----------------------------------------------------------

  bool add_limit(OrderId id, Side side, Price price, Qty qty, OwnerId owner = kNoOwner) {
    if (!check_limit(id, price, qty)) [[unlikely]] return false;
    enter_limit(id, side, to_index(price), qty, stp_owner(owner));
    finish_request();
    return true;
  }

  bool add_market(OrderId id, Side side, Qty qty, OwnerId owner = kNoOwner) {
    if (qty <= 0) [[unlikely]] return reject(id, RejectReason::InvalidQuantity);
    if (find(id) != kNil) [[unlikely]] return reject(id, RejectReason::DuplicateOrderId);
    enter_market(id, side, qty, stp_owner(owner));
    finish_request();
    return true;
  }

  // The rules for iceberg and stop orders are in v1/order_book.hpp.
  bool add_iceberg(OrderId id, Side side, Price price, Qty qty, Qty visible, OwnerId owner = kNoOwner) {
    if (visible <= 0) return reject(id, RejectReason::InvalidQuantity);
    if (!check_limit(id, price, qty)) return false;
    enter_limit<true>(id, side, to_index(price), qty, stp_owner(owner), visible);
    finish_request();
    return true;
  }

  bool add_stop(OrderId id, Side side, Price stop_price, Qty qty, OwnerId owner = kNoOwner) {
    if (!check_limit(id, stop_price, qty)) return false;
    accept_stop(id, side, to_index(stop_price), kMarket, qty, stp_owner(owner));
    return true;
  }

  bool add_stop_limit(OrderId id, Side side, Price stop_price, Price limit_price, Qty qty,
                      OwnerId owner = kNoOwner) {
    if (qty > 0 && limit_price <= 0) return reject(id, RejectReason::InvalidPrice);
    if (qty > 0 && stop_price > 0 && !valid_price(limit_price)) return reject(id, RejectReason::PriceOutOfRange);
    if (!check_limit(id, stop_price, qty)) return false;
    accept_stop(id, side, to_index(stop_price), static_cast<std::uint32_t>(to_index(limit_price)), qty,
                stp_owner(owner));
    return true;
  }

  bool cancel(OrderId id) {
    const Slot s = find(id);
    if (s == kNil) [[unlikely]] return reject(id, RejectReason::UnknownOrderId);
    if (pool_[s].kind != Kind::Plain) [[unlikely]] return cancel_special(s);
    const Qty remaining = pool_[s].qty;
    remove(s);
    listener_.on_cancelled(id, remaining);
    publish_top_of_book_if_changed();
    return true;
  }

  bool modify(OrderId id, Price new_price, Qty new_qty) {
    const Slot s = find(id);
    if (s == kNil) [[unlikely]] return reject(id, RejectReason::UnknownOrderId);
    if (pool_[s].kind != Kind::Plain) [[unlikely]] return modify_special(s, new_price, new_qty);
    if (new_qty <= 0) [[unlikely]] return reject(id, RejectReason::InvalidQuantity);
    if (new_price <= 0) [[unlikely]] return reject(id, RejectReason::InvalidPrice);
    if (!valid_price(new_price)) [[unlikely]] return reject(id, RejectReason::PriceOutOfRange);

    Order& order = pool_[s];
    listener_.on_modified(id, new_price, new_qty);
    const std::size_t new_idx = to_index(new_price);

    if (new_idx == order.level && new_qty <= order.qty) {
      levels(order.side)[order.level].total_qty -= order.qty - new_qty;
      order.qty = new_qty;
      publish_top_of_book_if_changed();
      return true;
    }

    const Side side = order.side;
    const OwnerId owner = order.owner;
    remove(s);
    enter_limit(id, side, new_idx, new_qty, owner);
    finish_request();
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

  std::size_t order_count() const { return index_.size() - stop_count_; }  // resting orders
  std::size_t stop_count() const { return stop_count_; }                   // waiting stop orders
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

  enum class Kind : std::uint8_t {
    Plain,
    Iceberg,  // resting, with a hidden part in cold_
    Stop,     // waiting for its trigger price, not in the book
  };

  // 32 bytes: id 8 + qty 8 + prev 4 + next 4 + level 4 + owner 2 + side 1 + kind 1.
  struct Order {
    OrderId       id;
    Qty           qty;    // open quantity; for an iceberg, the visible part of it
    Slot          prev;
    Slot          next;
    std::uint32_t level;  // for a waiting stop, the level of its stop price
    OwnerId       owner;
    Side          side;
    Kind          kind;
  };
  static_assert(sizeof(Order) == 32, "two orders per 64-byte cache line");

  // The rest of an iceberg or stop order; cold_[s] belongs to pool_[s].
  struct Cold {
    Qty           hidden;       // iceberg: open quantity not shown yet
    Qty           visible;      // iceberg: how much to show at a time
    std::uint32_t limit_level;  // stop: the limit price's level, or kMarket
  };
  static constexpr std::uint32_t kMarket = UINT32_MAX;

  // 24 bytes.
  struct Level {
    Slot          head = kNil;
    Slot          tail = kNil;
    std::uint32_t count = 0;
    Qty           total_qty = 0;
  };

  // All waiting stops of one side.
  struct StopLevel {
    Slot head = kNil;
    Slot tail = kNil;
  };
  struct StopSide {
    explicit StopSide(std::size_t n) : levels(n), bits(n) {}
    std::vector<StopLevel> levels;
    LevelBitmap            bits;
    std::ptrdiff_t         next = kNone;  // level that triggers next: lowest buy stop, highest sell stop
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

  // The checks shared by every request that may need an order slot.
  bool check_limit(OrderId id, Price price, Qty qty) {
    if (qty <= 0) [[unlikely]] return reject(id, RejectReason::InvalidQuantity);
    if (price <= 0) [[unlikely]] return reject(id, RejectReason::InvalidPrice);
    if (!valid_price(price)) [[unlikely]] return reject(id, RejectReason::PriceOutOfRange);
    if (find(id) != kNil) [[unlikely]] return reject(id, RejectReason::DuplicateOrderId);
    if (free_head_ == kNil) [[unlikely]] return reject(id, RejectReason::BookFull);
    return true;
  }

  // With prevention off, orders are stored without an owner. The matching loop
  // then has one question to ask ("same owner?") instead of two.
  OwnerId stp_owner(OwnerId owner) const { return cfg_.stp == StpPolicy::Off ? kNoOwner : owner; }

  // Visible plus hidden quantity.
  Qty open_qty(Slot s) const {
    return pool_[s].qty + (pool_[s].kind == Kind::Iceberg ? cold_[s].hidden : 0);
  }

  // cancel() and modify() for iceberg and stop orders. Plain orders pay for one
  // check of `kind` and nothing else.
  OBE_COLD bool cancel_special(Slot s) {
    const OrderId id = pool_[s].id;
    const Qty open = open_qty(s);
    if (pool_[s].kind == Kind::Stop) {
      remove_stop(s);
    } else {
      remove(s);
    }
    listener_.on_cancelled(id, open);
    publish_top_of_book_if_changed();
    return true;
  }

  OBE_COLD bool modify_special(Slot s, Price new_price, Qty new_qty) {
    const Order o = pool_[s];
    if (o.kind == Kind::Stop) return reject(o.id, RejectReason::StopNotModifiable);
    if (new_qty <= 0) return reject(o.id, RejectReason::InvalidQuantity);
    if (new_price <= 0) return reject(o.id, RejectReason::InvalidPrice);
    if (!valid_price(new_price)) return reject(o.id, RejectReason::PriceOutOfRange);

    listener_.on_modified(o.id, new_price, new_qty);
    const std::size_t new_idx = to_index(new_price);
    const Qty open = open_qty(s);
    if (new_idx == o.level && new_qty <= open) {  // the hidden part shrinks first
      const Qty from_hidden = std::min(open - new_qty, cold_[s].hidden);
      const Qty from_visible = open - new_qty - from_hidden;
      cold_[s].hidden -= from_hidden;
      pool_[s].qty -= from_visible;
      levels(o.side)[o.level].total_qty -= from_visible;
    } else {
      const Qty visible = cold_[s].visible;
      remove(s);
      enter_limit<true>(o.id, o.side, new_idx, new_qty, o.owner, visible);
    }
    finish_request();
    return true;
  }

  bool valid_price(Price p) const {
    return p >= cfg_.min_price && p <= cfg_.max_price && (p - cfg_.min_price) % cfg_.tick_size == 0;
  }
  std::size_t to_index(Price p) const { return static_cast<std::size_t>((p - cfg_.min_price) / cfg_.tick_size); }
  Price to_price(std::size_t i) const { return cfg_.min_price + static_cast<Price>(i) * cfg_.tick_size; }

  std::vector<Level>&       levels(Side s) { return s == Side::Buy ? bids_ : asks_; }
  const std::vector<Level>& levels(Side s) const { return s == Side::Buy ? bids_ : asks_; }

  // Match, then rest the remainder. Shared by all limit-type orders and modify.
  // `visible` is only used for an iceberg order.
  template <bool IsIceberg = false>
  void enter_limit(OrderId id, Side side, std::size_t idx, Qty qty, OwnerId owner, Qty visible = 0) {
    Qty remaining = qty;
    if (side == Side::Buy) {
      match<Side::Buy, true>(id, owner, idx, remaining);
    } else {
      match<Side::Sell, true>(id, owner, idx, remaining);
    }
    if (remaining > 0) rest<IsIceberg>(id, side, idx, remaining, owner, visible);
  }

  // Match, then cancel the remainder.
  void enter_market(OrderId id, Side side, Qty qty, OwnerId owner) {
    Qty remaining = qty;
    if (side == Side::Buy) {
      match<Side::Buy, false>(id, owner, 0, remaining);
    } else {
      match<Side::Sell, false>(id, owner, 0, remaining);
    }
    if (remaining > 0) listener_.on_cancelled(id, remaining);
  }

  // TakerSide and HasLimit are known at compile time, so the compiler builds
  // four specialised copies of this loop with no side/limit branches left.
  template <Side TakerSide, bool HasLimit>
  void match(OrderId taker_id, OwnerId owner, std::size_t limit_idx, Qty& remaining) {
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
        if (owner != kNoOwner && maker.owner == owner) [[unlikely]] {
          prevent_self_trade(level, s, taker_id, level_price, remaining);
          continue;
        }

        const Qty fill = std::min(remaining, maker.qty);
        remaining -= fill;
        maker.qty -= fill;
        level.total_qty -= fill;

        listener_.on_trade(Trade{taker_id, maker.id, TakerSide, level_price, fill});
        last_trade_ = best;
        if (stop_count_ != 0) [[unlikely]] {
          trade_low_  = std::min(trade_low_, best);
          trade_high_ = std::max(trade_high_, best);
        }

        if (maker.qty == 0) {
          if (maker.kind == Kind::Iceberg && refresh_iceberg(level, s, level_price)) [[unlikely]] continue;
          pop_head(level, s);
        }
      }

      if (level.head == kNil) level_emptied(opposite(TakerSide), idx);
    }
  }

  // Remove the first order of a level, without the general unlink.
  void pop_head(Level& level, Slot s) {
    const Order& o = pool_[s];
    index_.erase(o.id, s, key_of());
    level.head = o.next;
    if (level.head != kNil) pool_[level.head].prev = kNil; else level.tail = kNil;
    --level.count;
    free_slot(s);
  }

  // The first order of `level` (slot s) belongs to the taker's owner. Emptying
  // the level is left to the matching loop.
  OBE_COLD void prevent_self_trade(Level& level, Slot s, OrderId taker_id, Price price, Qty& remaining) {
    const OrderId maker_id = pool_[s].id;
    listener_.on_self_trade_prevented(taker_id, maker_id, price);
    if (cfg_.stp != StpPolicy::CancelNewest) {
      const Qty open = open_qty(s);
      level.total_qty -= pool_[s].qty;
      pop_head(level, s);
      listener_.on_cancelled(maker_id, open);
    }
    if (cfg_.stp != StpPolicy::CancelOldest) {
      listener_.on_cancelled(taker_id, remaining);
      remaining = 0;  // ends the matching loop, and nothing rests
    }
  }

  // The visible part of the level's first order is used up. Shows the next part
  // at the back of the queue, or returns false if nothing is hidden any more.
  OBE_COLD bool refresh_iceberg(Level& level, Slot s, Price price) {
    Order& o = pool_[s];
    Cold& cold = cold_[s];
    if (cold.hidden == 0) return false;
    o.qty = std::min(cold.visible, cold.hidden);
    cold.hidden -= o.qty;
    level.total_qty += o.qty;
    listener_.on_iceberg_refreshed(o.id, o.side, price, o.qty, cold.hidden);
    if (level.tail != s) {
      level.head = o.next;
      pool_[level.head].prev = kNil;
      append(level, s);
    }
    return true;
  }

  // Link slot s behind the last order of a level (also used for stop levels).
  template <class AnyLevel>
  void append(AnyLevel& level, Slot s) {
    Order& o = pool_[s];
    o.prev = level.tail;
    o.next = kNil;
    if (level.tail != kNil) pool_[level.tail].next = s; else level.head = s;
    level.tail = s;
  }

  template <class AnyLevel>
  void unlink(AnyLevel& level, const Order& o) {
    if (o.prev != kNil) pool_[o.prev].next = o.next; else level.head = o.next;
    if (o.next != kNil) pool_[o.next].prev = o.prev; else level.tail = o.prev;
  }

  // The caller has checked that a slot is free.
  Slot take_slot() {
    const Slot s = free_head_;
    free_head_ = pool_[s].next;
    return s;
  }

  template <bool IsIceberg>
  void rest(OrderId id, Side side, std::size_t idx, Qty qty, OwnerId owner, [[maybe_unused]] Qty visible) {
    Level& level = levels(side)[idx];
    if (level.head == kNil) level_created(side, idx);

    const Slot s = take_slot();
    Order& o = pool_[s];
    o.kind = IsIceberg ? Kind::Iceberg : Kind::Plain;
    if constexpr (IsIceberg) {
      const Qty shown = std::min(visible, qty);
      cold_[s].hidden = qty - shown;
      cold_[s].visible = visible;
      qty = shown;
    }
    o.id = id;
    o.qty = qty;
    o.level = static_cast<std::uint32_t>(idx);
    o.owner = owner;
    o.side = side;
    append(level, s);
    ++level.count;
    level.total_qty += qty;

    index_.insert(id, s);
    listener_.on_order_rested(id, side, to_price(idx), qty);
  }

  void remove(Slot s) {
    Order& o = pool_[s];
    Level& level = levels(o.side)[o.level];
    unlink(level, o);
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

  // ---- Stop orders --------------------------------------------------------

  OBE_COLD void accept_stop(OrderId id, Side side, std::size_t stop_idx, std::uint32_t limit_level, Qty qty,
                   OwnerId owner) {
    listener_.on_stop_accepted(id, side, to_price(stop_idx), qty);
    const auto i = static_cast<std::ptrdiff_t>(stop_idx);
    if (last_trade_ != kNone && (side == Side::Buy ? last_trade_ >= i : last_trade_ <= i)) {
      activate_stop(id, side, limit_level, qty, owner);
      finish_request();
      return;
    }

    const Slot s = take_slot();
    pool_[s] = Order{id, qty, kNil, kNil, static_cast<std::uint32_t>(stop_idx), owner, side, Kind::Stop};
    cold_[s].limit_level = limit_level;
    StopSide& stops = stop_side(side);
    append(stops.levels[stop_idx], s);
    stops.bits.set(stop_idx);
    if (stops.next == kNone || (side == Side::Buy ? i < stops.next : i > stops.next)) stops.next = i;
    index_.insert(id, s);
    ++stop_count_;
  }

  OBE_COLD void activate_stop(OrderId id, Side side, std::uint32_t limit_level, Qty qty, OwnerId owner) {
    listener_.on_stop_triggered(id);
    if (limit_level == kMarket) {
      enter_market(id, side, qty, owner);
    } else {
      enter_limit(id, side, limit_level, qty, owner);
    }
  }

  OBE_COLD void remove_stop(Slot s) {
    const Order& o = pool_[s];
    const std::size_t idx = o.level;
    StopSide& stops = stop_side(o.side);
    unlink(stops.levels[idx], o);
    if (stops.levels[idx].head == kNil) {
      stops.bits.clear(idx);
      if (stops.next == static_cast<std::ptrdiff_t>(idx)) {
        if (o.side == Side::Buy) stops.next = stops.bits.next_at_or_above(idx + 1);
        else stops.next = (idx == 0) ? kNone : stops.bits.prev_at_or_below(idx - 1);
      }
    }
    index_.erase(o.id, s, key_of());
    free_slot(s);
    --stop_count_;
  }

  // Turn every stop reached by this request's trades into a live order, one at a
  // time, because each can trade and so reach further stops. Same order as v1:
  // buy stops first, then the price reached first, then the oldest.
  OBE_COLD void trigger_stops() {
    while (true) {
      Slot s;
      if (buy_stops_.next != kNone && buy_stops_.next <= trade_high_) {
        s = buy_stops_.levels[static_cast<std::size_t>(buy_stops_.next)].head;
      } else if (sell_stops_.next != kNone && sell_stops_.next >= trade_low_) {
        s = sell_stops_.levels[static_cast<std::size_t>(sell_stops_.next)].head;
      } else {
        break;
      }
      const Order o = pool_[s];
      const std::uint32_t limit_level = cold_[s].limit_level;
      remove_stop(s);  // frees a slot, so the order can always rest
      activate_stop(o.id, o.side, limit_level, o.qty, o.owner);
    }
    trade_low_ = kNoLow;
    trade_high_ = kNone;
  }

  StopSide& stop_side(Side s) { return s == Side::Buy ? buy_stops_ : sell_stops_; }

  // The end of every request that can trade.
  void finish_request() {
    if (stop_count_ != 0) [[unlikely]] trigger_stops();
    publish_top_of_book_if_changed();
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

  // The price range traded by the current request, as level indexes. Only kept
  // up to date while stops are waiting.
  static constexpr std::ptrdiff_t kNoLow = std::numeric_limits<std::ptrdiff_t>::max();
  std::size_t        stop_count_ = 0;
  std::ptrdiff_t     last_trade_ = kNone;  // level of the latest trade ever
  std::ptrdiff_t     trade_low_  = kNoLow;
  std::ptrdiff_t     trade_high_ = kNone;
  std::vector<Cold>  cold_;
  StopSide           buy_stops_;
  StopSide           sell_stops_;
};

// The version used by tests and the demo: works with any EventListener.
using OrderBook = BasicOrderBook<EventListener>;

}  // namespace obe::v4
