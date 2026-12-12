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
  std::uniform_real_distribution<double> unit(0.0, 1.0);
  if (unit(rng_) < cfg_.p_mid_move) {
    mid_ += (unit(rng_) < 0.5 ? -cfg_.tick_size : cfg_.tick_size);
    // Keep the price sensible even in very long runs.
    mid_ = std::max(mid_, cfg_.tick_size * (cfg_.max_depth_ticks + 10));
  }

  // Choose the request type using the configured probabilities.
  const double r = unit(rng_);
  const bool book_full = live_.size() >= cfg_.max_live_orders;

  if (r < cfg_.p_limit) {
    return book_full ? make_cancel() : make_limit();
  }
  if (r < cfg_.p_limit + cfg_.p_market) {
    return make_market();
  }
  if (r < cfg_.p_limit + cfg_.p_market + cfg_.p_cancel) {
    return live_.empty() ? make_limit() : make_cancel();
  }
  return live_.empty() ? make_limit() : make_modify();
}

Command OrderGenerator::make_limit() {
  const Side side = random_side();
  std::uniform_real_distribution<double> unit(0.0, 1.0);
  const Price price = (unit(rng_) < cfg_.p_aggressive) ? aggressive_price(side)
                                                       : passive_price(side);
  const Qty qty = random_qty();
  const OrderId id = next_id_++;
  live_.push_back(Sent{id, side, price, qty});
  return Command{CommandType::AddLimit, id, side, price, qty};
}

Command OrderGenerator::make_market() {
  // Market orders are small: a big one would empty half the book.
  const Side side = random_side();
  std::uniform_int_distribution<Qty> lots(1, std::max<Qty>(1, cfg_.max_lots / 4));
  return Command{CommandType::AddMarket, next_id_++, side, 0, lots(rng_) * cfg_.lot_size};
}

Command OrderGenerator::make_cancel() {
  // Pick a random earlier order and forget it (swap with last, then pop: O(1)).
  const std::size_t i = random_live_index();
  const Sent victim = live_[i];
  live_[i] = live_.back();
  live_.pop_back();
  return Command{CommandType::Cancel, victim.id, victim.side, 0, 0};
}

Command OrderGenerator::make_modify() {
  Sent& target = live_[random_live_index()];
  std::uniform_real_distribution<double> unit(0.0, 1.0);

  if (unit(rng_) < 0.5 && target.qty > cfg_.lot_size) {
    // Reduce quantity at the same price (keeps priority in the book).
    std::uniform_int_distribution<Qty> new_lots(1, target.qty / cfg_.lot_size - 1);
    target.qty = new_lots(rng_) * cfg_.lot_size;
  } else {
    // Re-price near the current mid (loses priority, may trade).
    target.price = passive_price(target.side);
    target.qty   = random_qty();
  }
  return Command{CommandType::Modify, target.id, target.side, target.price, target.qty};
}

Side OrderGenerator::random_side() {
  std::bernoulli_distribution coin(0.5);
  return coin(rng_) ? Side::Buy : Side::Sell;
}

Qty OrderGenerator::random_qty() {
  std::uniform_int_distribution<Qty> lots(1, cfg_.max_lots);
  return lots(rng_) * cfg_.lot_size;
}

Price OrderGenerator::passive_price(Side side) {
  // 1 + geometric => most orders 1-4 ticks away, a few much further out.
  std::geometric_distribution<int> dist(cfg_.depth_decay);
  const int ticks = std::min(1 + dist(rng_), cfg_.max_depth_ticks);
  const Price offset = ticks * cfg_.tick_size;
  return side == Side::Buy ? mid_ - offset : mid_ + offset;
}

Price OrderGenerator::aggressive_price(Side side) {
  // Priced 0-2 ticks through the mid, so it usually crosses the spread.
  std::uniform_int_distribution<int> dist(0, 2);
  const Price offset = dist(rng_) * cfg_.tick_size;
  return side == Side::Buy ? mid_ + offset : mid_ - offset;
}

std::size_t OrderGenerator::random_live_index() {
  std::uniform_int_distribution<std::size_t> dist(0, live_.size() - 1);
  return dist(rng_);
}

}  // namespace obe::sim
