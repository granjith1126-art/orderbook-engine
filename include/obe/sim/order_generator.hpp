// sim/order_generator.hpp - a random but realistic stream of order requests.
//
// Used by the benchmark (to measure latency on market-like traffic) and by
// the tests (to hammer the book with millions of mixed requests and check it
// never breaks). Same seed => exactly the same stream on every compiler and
// operating system. (std::uniform_int_distribution and friends do not promise
// that: each standard library may implement them differently. So only the raw
// std::mt19937_64 numbers, which ARE standardised, are used.)
//
// The model, in plain words:
//   * There is a "mid price" that drifts randomly, one tick at a time.
//   * Most limit orders are passive: buys a few ticks below mid, sells a few
//     ticks above. Distance from mid is geometric, so levels near the top of
//     the book are busiest, like in a real book.
//   * A small share of limit orders are aggressive: priced through the mid,
//     so they trade immediately.
//   * Cancels and modifies target orders the generator sent earlier. Some of
//     those orders have already been filled, so the book will reject the
//     request, which also happens in real trading ("too late to cancel").
//   * The number of orders the generator considers live is capped, which
//     keeps the book at a steady realistic size instead of growing forever.
#pragma once

#include <cstddef>
#include <cstdint>
#include <random>
#include <vector>

#include "obe/order_book_concept.hpp"
#include "obe/types.hpp"

namespace obe::sim {

enum class CommandType : std::uint8_t { AddLimit, AddMarket, Cancel, Modify, AddIceberg, AddStop, AddStopLimit };

// One request to the book. Unused fields are 0 (e.g. price for a market order).
// The small fields come first so they share 8 bytes: 40 bytes in total.
struct Command {
  CommandType  type;
  Side         side;
  OwnerId      owner;
  OrderId      id;
  Price        price;
  Qty          qty;
  std::int64_t extra = 0;  // iceberg: visible quantity. Stop orders: stop price.
};
static_assert(sizeof(Command) == 40);

struct GeneratorConfig {
  std::uint64_t seed       = 42;
  Price  start_mid         = 100'000;  // e.g. Rs 1,000.00 expressed in paise
  Price  tick_size         = 5;        // 5 paise, as on NSE
  Qty    lot_size          = 1;
  Qty    max_lots          = 100;      // order size is 1..max_lots lots
  int    max_depth_ticks   = 50;       // passive orders sit 1..this many ticks from mid
  double depth_decay       = 0.25;     // geometric parameter: higher = tighter to mid

  // Mix of request types. Must add up to 1.0.
  double p_limit           = 0.45;
  double p_market          = 0.05;
  double p_cancel          = 0.40;
  double p_modify          = 0.10;

  double p_aggressive      = 0.10;     // fraction of limit orders that cross
  double p_mid_move        = 0.05;     // chance per request that mid moves 1 tick
  std::size_t max_live_orders = 10'000; // above this, new adds become cancels

  // Off by default, which leaves the stream exactly as it is without them.
  OwnerId owners           = 0;        // orders belong to owners 1..this many
  double  p_iceberg        = 0;        // fraction of limit orders sent as iceberg orders
  double  p_stop           = 0;        // fraction of limit orders sent as stop orders
};

class OrderGenerator {
 public:
  explicit OrderGenerator(GeneratorConfig config = {});

  Command next();
  std::vector<Command> generate(std::size_t count);

  Price mid() const { return mid_; }

 private:
  // What the generator remembers about an order it sent.
  struct Sent {
    OrderId id;
    Side    side;
    Price   price;
    Qty     qty;
  };

  Command make_add();  // a limit, iceberg or stop order
  Command make_limit();
  Command make_stop();
  Command make_market();
  Command make_cancel();
  Command make_modify();

  double       unit();                                   // uniform in [0, 1)
  std::int64_t uniform(std::int64_t lo, std::int64_t hi); // uniform in [lo, hi]

  Side  random_side();
  Qty   random_qty();
  OwnerId random_owner();
  Price passive_price(Side side);
  Price aggressive_price(Side side);
  std::size_t random_live_index();

  GeneratorConfig    cfg_;
  std::mt19937_64    rng_;
  Price              mid_;
  OrderId            next_id_ = 1;
  std::vector<Sent>  live_;  // orders that may still be resting in the book
};

// Send one command to any book that satisfies the OrderBook concept. A book
// without the advanced features ignores owners and refuses the new order types.
template <OrderBook Book>
inline bool apply(Book& book, const Command& c) {
  constexpr bool kAdvanced = AdvancedOrderBook<Book>;
  switch (c.type) {
    case CommandType::AddLimit:
      if constexpr (kAdvanced) return book.add_limit(c.id, c.side, c.price, c.qty, c.owner);
      else return book.add_limit(c.id, c.side, c.price, c.qty);
    case CommandType::AddMarket:
      if constexpr (kAdvanced) return book.add_market(c.id, c.side, c.qty, c.owner);
      else return book.add_market(c.id, c.side, c.qty);
    case CommandType::Cancel: return book.cancel(c.id);
    case CommandType::Modify: return book.modify(c.id, c.price, c.qty);
    default: break;
  }
  if constexpr (kAdvanced) {
    switch (c.type) {
      case CommandType::AddIceberg:   return book.add_iceberg(c.id, c.side, c.price, c.qty, c.extra, c.owner);
      case CommandType::AddStop:      return book.add_stop(c.id, c.side, c.extra, c.qty, c.owner);
      case CommandType::AddStopLimit: return book.add_stop_limit(c.id, c.side, c.extra, c.price, c.qty, c.owner);
      default: break;
    }
  }
  return false;
}

}  // namespace obe::sim
