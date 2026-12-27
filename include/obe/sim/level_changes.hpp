// sim/level_changes.hpp - turns the book's events into changes of price levels.
//
// The FPGA module (fpga/rtl/top_of_book.v) knows nothing about orders. It is fed
// "add 40 to the bids at 99985" and "take 10 from the asks at 100010", the way a
// market-data feed handler would do it after looking up the order ids. This
// listener produces that stream from any version of the book:
//
//   LevelChanges changes;
//   v4::BasicOrderBook<LevelChanges> book{changes};
//   for (const auto& c : commands) {
//     sim::apply(book, c);
//     changes.end_request(book);
//   }
//   // now use changes.all()
#pragma once

#include <map>
#include <optional>
#include <unordered_map>
#include <utility>
#include <vector>

#include "obe/events.hpp"

namespace obe::sim {

struct LevelChange {
  Side  side;
  bool  add;   // true: qty is added to the level, false: taken away
  bool  last;  // last change of a request
  Price price;
  Qty   qty;
};

class LevelChanges final : public EventListener {
 public:
  void on_order_rested(OrderId id, Side side, Price price, Qty qty) override {
    finish_modify();
    change(side, price, qty);
    orders_[id] = {side, price, qty};
  }
  void on_trade(const Trade& t) override {
    finish_modify();
    take(t.maker_id, t.qty);
  }
  void on_cancelled(OrderId id, Qty) override {
    finish_modify();
    remove(id);  // does nothing for an order that was not resting
  }
  void on_iceberg_refreshed(OrderId id, Side side, Price price, Qty visible, Qty) override {
    on_order_rested(id, side, price, visible);
  }
  void on_self_trade_prevented(OrderId, OrderId, Price) override { finish_modify(); }

  // A modified order either stays in place, smaller, and nothing else happens in
  // this request; or it loses its priority, leaves the book and enters again, and
  // more events follow. So wait for the next event, or for end_request().
  void on_modified(OrderId id, Price, Qty) override { modified_ = id; }

  // Call after every request.
  template <class Book>
  void end_request(const Book& book) {
    if (modified_) {
      // Stayed in place. How much of the reduction was visible is known only to
      // the book: an iceberg order shrinks its hidden part first.
      const Resting& o = orders_.at(*modified_);
      take(*modified_, volume_[{o.side, o.price}] - book.volume_at(o.side, o.price));
      modified_.reset();
    }
    if (changes_.size() > request_start_) changes_.back().last = true;
    request_start_ = changes_.size();
  }

  const std::vector<LevelChange>& all() const { return changes_; }

 private:
  struct Resting {
    Side  side;
    Price price;
    Qty   qty;  // visible quantity
  };

  void finish_modify() {
    if (modified_) remove(*modified_);
    modified_.reset();
  }
  void remove(OrderId id) {
    if (const auto it = orders_.find(id); it != orders_.end()) take(id, it->second.qty);
  }
  void take(OrderId id, Qty qty) {
    const auto it = orders_.find(id);
    change(it->second.side, it->second.price, -qty);
    it->second.qty -= qty;
    if (it->second.qty == 0) orders_.erase(it);
  }
  void change(Side side, Price price, Qty delta) {
    if (delta == 0) return;
    volume_[{side, price}] += delta;
    changes_.push_back({side, delta > 0, false, price, delta > 0 ? delta : -delta});
  }

  std::unordered_map<OrderId, Resting>  orders_;
  std::map<std::pair<Side, Price>, Qty> volume_;
  std::optional<OrderId>                modified_;
  std::vector<LevelChange>              changes_;
  std::size_t                           request_start_ = 0;
};

}  // namespace obe::sim
