// v2/order_book.hpp - price levels stored in a flat array instead of a std::map.
//
// The idea:
//   Prices live on a grid of ticks. If we know the lowest and highest price
//   the book can ever hold, then price -> array index is plain arithmetic:
//
//       index = (price - min_price) / tick_size
//
//   so finding a price level is one subtraction and one division, instead of
//   walking a red-black tree (std::map) of pointers scattered in memory.
//
// What changes compared with v1:
//   * bids_ and asks_ are std::vector<Level>, one slot per possible price.
//   * We remember the index of the best bid and best ask ourselves.
//     When the best level empties, we scan towards worse prices to find the
//     next non-empty level. In a real book the next level is usually only a
//     few ticks away, so this scan is short. (If the side becomes completely
//     empty we know it from a counter and skip the scan.)
//   * A price outside [min_price, max_price], or not on the tick grid, is
//     rejected with PriceOutOfRange. Real exchanges do the same with their
//     daily price bands (circuit limits), so this is a realistic rule, not
//     just a limitation.
//
// What stays the same as v1 (on purpose, so we change one thing at a time):
//   * Each level is still a std::list FIFO queue, and the id -> order index
//     is still an unordered_map. Those allocate memory; v3 removes that.
//   * The matching rules and the events are identical. A test replays the
//     same random stream through v1 and v2 and checks every event matches.
//
// Trade-off to mention in an interview:
//   Memory is proportional to the price RANGE, not the number of orders.
//   With the default 262,144 ticks per side, the two arrays take ~16 MB.
//   That is fine for one instrument; for thousands of instruments you would
//   size the range from each instrument's price band.
#pragma once

#include <cstddef>
#include <list>
#include <optional>
#include <unordered_map>
#include <vector>

#include "obe/events.hpp"
#include "obe/types.hpp"

namespace obe::v2 {

struct LevelInfo {
  Price       price;
  Qty         total_qty;
  std::size_t order_count;
};

struct Config {
  Price min_price = 1;        // lowest price the book accepts (in ticks/paise)
  Price max_price = 262'144;  // highest price the book accepts
  Price tick_size = 1;        // prices must be min_price + k * tick_size
};

class OrderBook {
 public:
  explicit OrderBook(EventListener& listener, Config config = {});

  OrderBook(const OrderBook&) = delete;
  OrderBook& operator=(const OrderBook&) = delete;

  // ---- Requests: same meaning as v1 --------------------------------------
  bool add_limit(OrderId id, Side side, Price price, Qty qty);
  bool add_market(OrderId id, Side side, Qty qty);
  bool cancel(OrderId id);
  bool modify(OrderId id, Price new_price, Qty new_qty);

  // ---- Queries ------------------------------------------------------------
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
  struct Order {
    OrderId id;
    Side    side;
    Price   price;
    Qty     qty;
  };

  struct Level {
    std::list<Order> orders;
    Qty              total_qty = 0;
  };

  struct Locator {
    Side                       side;
    std::size_t                level;  // array index of the order's price
    std::list<Order>::iterator it;
  };

  // "No best price" marker: best_bid_ == kNone means there are no bids.
  static constexpr std::ptrdiff_t kNone = -1;

  // Price <-> index conversion. valid_price() checks range and tick grid.
  bool        valid_price(Price p) const;
  std::size_t to_index(Price p) const {
    return static_cast<std::size_t>((p - cfg_.min_price) / cfg_.tick_size);
  }
  Price to_price(std::size_t i) const { return cfg_.min_price + static_cast<Price>(i) * cfg_.tick_size; }

  // Shared by add_limit, add_market and modify. `limit_index` is empty for
  // market orders.
  void match(OrderId taker_id, Side taker_side, std::optional<std::size_t> limit_index, Qty& remaining);
  void rest(OrderId id, Side side, Price price, Qty qty);
  void remove(OrderId id, Locator loc);

  // After the best level on `side` became empty, move the best index to the
  // next non-empty level (or kNone if the side is empty).
  void refresh_best_after_empty(Side side);

  void publish_top_of_book_if_changed();

  EventListener&     listener_;
  Config             cfg_;
  std::size_t        num_levels_;
  std::vector<Level> bids_;              // bids_[i] holds price to_price(i)
  std::vector<Level> asks_;              // asks_[i] holds price to_price(i)
  std::ptrdiff_t     best_bid_ = kNone;  // index of highest non-empty bid level
  std::ptrdiff_t     best_ask_ = kNone;  // index of lowest non-empty ask level
  std::size_t        live_bid_levels_ = 0;
  std::size_t        live_ask_levels_ = 0;
  std::unordered_map<OrderId, Locator> index_;
  TopOfBook          last_tob_{};
};

}  // namespace obe::v2
