// sim/order_generator.cpp - see the header for the traffic model.
#include "obe/sim/order_generator.hpp"

#include <algorithm>
#include <utility>

namespace obe::sim {

OrderGenerator::OrderGenerator(GeneratorConfig config)
    : cfg_(config), rng_(config.seed), mid_(config.start_mid) {
  live_.reserve(cfg_.max_live_orders + 1);
}

std::vector<Command> OrderGenerator::generate(std::size_t count) {
  std::vector<Command> out;
  out.reserve(count);
  for (std::size_t i = 0; i < count; ++i) {
    out.push_back(next());
  }
  return out;
}

Command OrderGenerator::next() {
  // Random walk of the mid price.
  if (unit() < cfg_.p_mid_move) {
    mid_ += (unit() < 0.5 ? -cfg_.tick_size : cfg_.tick_size);
    // Keep the price sensible even in very long runs.
    mid_ = std::max(mid_, cfg_.tick_size * (cfg_.max_depth_ticks + 10));
  }

  // Choose the request type using the configured probabilities.
  const double r = unit();
  const bool book_full = live_.size() >= cfg_.max_live_orders;

  if (r < cfg_.p_limit) {
    return book_full ? make_cancel() : make_add();
  }
  if (r < cfg_.p_limit + cfg_.p_market) {
    return make_market();
  }
  if (r < cfg_.p_limit + cfg_.p_market + cfg_.p_cancel) {
    return live_.empty() ? make_add() : make_cancel();
  }
  return live_.empty() ? make_add() : make_modify();
}

Command OrderGenerator::make_add() {
  // Draw a random number only if the feature is on: otherwise the numbers after
  // it, and with them the whole stream, would change.
  if (cfg_.p_stop > 0 && unit() < cfg_.p_stop) return make_stop();
  Command c = make_limit();
  if (cfg_.p_iceberg > 0 && unit() < cfg_.p_iceberg) {
    c.type = CommandType::AddIceberg;
    c.extra = uniform(1, std::max<Qty>(1, c.qty / cfg_.lot_size / 4)) * cfg_.lot_size;
  }
  return c;
}

Command OrderGenerator::make_stop() {
  // A stop sits on the far side of the mid: buy above it, sell below. Half of
  // them become limit orders, willing to go a few ticks past the stop price.
  const Side side = random_side();
  const Price stop = passive_price(opposite(side));
  const Qty qty = random_qty();
  const OrderId id = next_id_++;
  live_.push_back(Sent{id, side, stop, qty});
  if (unit() < 0.5) return Command{CommandType::AddStop, side, random_owner(), id, 0, qty, stop};
  const Price slack = uniform(0, 5) * cfg_.tick_size;
  return Command{CommandType::AddStopLimit, side, random_owner(), id,
                 side == Side::Buy ? stop + slack : stop - slack, qty, stop};
}

Command OrderGenerator::make_limit() {
  const Side side = random_side();
  const Price price = (unit() < cfg_.p_aggressive) ? aggressive_price(side)
                                                       : passive_price(side);
  const Qty qty = random_qty();
  const OrderId id = next_id_++;
  live_.push_back(Sent{id, side, price, qty});
  return Command{CommandType::AddLimit, side, random_owner(), id, price, qty};
}

Command OrderGenerator::make_market() {
  // Market orders are small: a big one would empty half the book.
  const Side side = random_side();
  return Command{CommandType::AddMarket, side, random_owner(), next_id_++, 0,
                 uniform(1, std::max<Qty>(1, cfg_.max_lots / 4)) * cfg_.lot_size};
}

Command OrderGenerator::make_cancel() {
  // Pick a random earlier order and forget it (swap with last, then pop: O(1)).
  const std::size_t i = random_live_index();
  const Sent victim = live_[i];
  live_[i] = live_.back();
  live_.pop_back();
  return Command{CommandType::Cancel, victim.side, kNoOwner, victim.id, 0, 0};
}

Command OrderGenerator::make_modify() {
  Sent& target = live_[random_live_index()];

  if (unit() < 0.5 && target.qty > cfg_.lot_size) {
    // Reduce quantity at the same price (keeps priority in the book).
    target.qty = uniform(1, target.qty / cfg_.lot_size - 1) * cfg_.lot_size;
  } else {
    // Re-price near the current mid (loses priority, may trade).
    target.price = passive_price(target.side);
    target.qty   = random_qty();
  }
  return Command{CommandType::Modify, target.side, kNoOwner, target.id, target.price, target.qty};
}

// The top 53 bits of a 64-bit random number, scaled into [0, 1).
double OrderGenerator::unit() { return static_cast<double>(rng_() >> 11) * 0x1.0p-53; }

std::int64_t OrderGenerator::uniform(std::int64_t lo, std::int64_t hi) {
  return lo + static_cast<std::int64_t>(unit() * static_cast<double>(hi - lo + 1));
}

Side OrderGenerator::random_side() {
  return unit() < 0.5 ? Side::Buy : Side::Sell;
}

Qty OrderGenerator::random_qty() {
  return uniform(1, cfg_.max_lots) * cfg_.lot_size;
}

OwnerId OrderGenerator::random_owner() {
  return cfg_.owners == 0 ? kNoOwner : static_cast<OwnerId>(uniform(1, cfg_.owners));
}

Price OrderGenerator::passive_price(Side side) {
  // 1 + geometric => most orders 1-4 ticks away, a few much further out.
  int ticks = 1;
  while (ticks < cfg_.max_depth_ticks && unit() >= cfg_.depth_decay) ++ticks;
  const Price offset = ticks * cfg_.tick_size;
  return side == Side::Buy ? mid_ - offset : mid_ + offset;
}

Price OrderGenerator::aggressive_price(Side side) {
  // Priced 0-2 ticks through the mid, so it usually crosses the spread.
  const Price offset = uniform(0, 2) * cfg_.tick_size;
  return side == Side::Buy ? mid_ + offset : mid_ - offset;
}

std::size_t OrderGenerator::random_live_index() {
  return static_cast<std::size_t>(uniform(0, static_cast<std::int64_t>(live_.size()) - 1));
}

}  // namespace obe::sim
