// v3/order_book.hpp - no memory allocation while processing orders.
//
// v2 still allocates on almost every request:
//   * std::list allocates a node for each resting order and frees it later.
//   * std::unordered_map allocates a node for each id in the index.
// The allocator is fast on average but occasionally very slow, which is what
// makes the far tail (p99.99, max) of the latency bad.
//
// v3 allocates everything once, in the constructor, and then never again:
//
//   pool_   : std::vector<Order> with room for `max_orders` orders.
//             Unused slots are chained in a "free list" (a stack of slot
//             numbers). Adding an order pops a slot; removing pushes it back.
//
//   Level   : instead of std::list, each price level stores the slot numbers
//             of its first and last order (head/tail). Each Order stores the
//             slot numbers of its neighbours (prev/next). This is an
//             "intrusive" doubly linked list: the links live inside the
//             orders themselves, so linking/unlinking never allocates.
//
//   index_  : detail::OrderIndex, a fixed-size open-addressing hash map
//             (id -> slot), instead of std::unordered_map.
//
// Slot numbers are 32-bit, not pointers: half the size of a pointer, and they
// stay valid even if we later decide to move the pool.
//
// Everything else (price array, best index tracking, matching rules, events)
// is the same as v2, and the differential test checks v3 against v1.
//
// New limit: when all `max_orders` slots are in use, a new order that would
// rest is rejected with BookFull. A real engine sizes this from the
// exchange's limits so it never happens in practice.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "obe/detail/order_index.hpp"
#include "obe/events.hpp"
#include "obe/types.hpp"

namespace obe::v3 {

struct LevelInfo {
  Price       price;
  Qty         total_qty;
  std::size_t order_count;
};

struct Config {
  Price       min_price  = 1;
  Price       max_price  = 262'144;
  Price       tick_size  = 1;
  // Resting orders the book can hold at once. Bigger is not free: the hash
  // index is sized from this, and a table much larger than the CPU cache
  // turns every id lookup into a cache miss. Measured on the benchmark:
  // 262,144 slots gave a ~40% slower median than 65,536 with the same book.
  std::size_t max_orders = 1u << 16;
};

class OrderBook {
 public:
  explicit OrderBook(EventListener& listener, Config config = {});

  OrderBook(const OrderBook&) = delete;
  OrderBook& operator=(const OrderBook&) = delete;

  bool add_limit(OrderId id, Side side, Price price, Qty qty);
  bool add_market(OrderId id, Side side, Qty qty);
  bool cancel(OrderId id);
  bool modify(OrderId id, Price new_price, Qty new_qty);

  std::optional<Price> best_bid() const;
  std::optional<Price> best_ask() const;
  TopOfBook            top_of_book() const;
  Qty                  volume_at(Side side, Price price) const;
  std::size_t          order_count() const { return index_.size(); }
  std::size_t          level_count(Side side) const {
    return side == Side::Buy ? live_bid_levels_ : live_ask_levels_;
  }
  std::vector<LevelInfo> depth(Side side, std::size_t max_levels) const;

 private:
  using Slot = std::uint32_t;
  static constexpr Slot kNil = UINT32_MAX;  // "no order" (end of a list)
  static constexpr std::ptrdiff_t kNone = -1;

  struct Order {
    OrderId     id;
    Price       price;
    Qty         qty;
    Slot        prev;   // previous order at the same price (older), or kNil
    Slot        next;   // next order at the same price (newer), or kNil.
                        // For a free slot, `next` links the free list.
    std::uint32_t level;  // array index of the price level
    Side        side;
  };

  struct Level {
    Slot          head = kNil;  // oldest order: fills first
    Slot          tail = kNil;  // newest order: new arrivals go after it
    std::uint32_t count = 0;    // number of orders at this price
    Qty           total_qty = 0;
  };

  bool        valid_price(Price p) const;
  std::size_t to_index(Price p) const {
    return static_cast<std::size_t>((p - cfg_.min_price) / cfg_.tick_size);
  }
  Price to_price(std::size_t i) const { return cfg_.min_price + static_cast<Price>(i) * cfg_.tick_size; }

  // Free list.
  Slot allocate_slot();
  void free_slot(Slot s);

  // Intrusive list operations on one level.
  void push_back(Level& level, Slot s);
  void unlink(Level& level, Slot s);

  void match(OrderId taker_id, Side taker_side, std::optional<std::size_t> limit_index, Qty& remaining);
  void rest(OrderId id, Side side, Price price, Qty qty);
  void remove(Slot s);
  void refresh_best_after_empty(Side side);
  void publish_top_of_book_if_changed();

  EventListener&     listener_;
  Config             cfg_;
  std::size_t        num_levels_;
  std::vector<Level> bids_;
  std::vector<Level> asks_;
  std::ptrdiff_t     best_bid_ = kNone;
  std::ptrdiff_t     best_ask_ = kNone;
  std::size_t        live_bid_levels_ = 0;
  std::size_t        live_ask_levels_ = 0;
  std::vector<Order> pool_;
  Slot               free_head_ = kNil;  // top of the free-slot stack
  detail::OrderIndex index_;
  TopOfBook          last_tob_{};
};

}  // namespace obe::v3
