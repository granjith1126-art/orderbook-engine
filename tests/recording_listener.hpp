// recording_listener.hpp - test helper that stores every event it receives,
// so a test can check exactly what the book reported.
#pragma once

#include <utility>
#include <vector>

#include "obe/events.hpp"

namespace obe::test {

struct Rested    { OrderId id; Side side; Price price; Qty qty; };
struct Modified  { OrderId id; Price price; Qty qty; };
struct Cancelled { OrderId id; Qty remaining; };
struct Rejected  { OrderId id; RejectReason reason; };
struct Prevented { OrderId taker; OrderId maker; Price price; };
struct Refreshed { OrderId id; Qty visible; Qty hidden; };

class RecordingListener final : public EventListener {
 public:
  void on_order_rested(OrderId id, Side side, Price price, Qty qty) override {
    rested.push_back({id, side, price, qty});
  }
  void on_modified(OrderId id, Price price, Qty qty) override { modified.push_back({id, price, qty}); }
  void on_trade(const Trade& t) override { trades.push_back(t); }
  void on_cancelled(OrderId id, Qty remaining) override { cancelled.push_back({id, remaining}); }
  void on_rejected(OrderId id, RejectReason reason) override { rejected.push_back({id, reason}); }
  void on_top_of_book(const TopOfBook& tob) override { tobs.push_back(tob); }
  void on_self_trade_prevented(OrderId taker, OrderId maker, Price price) override {
    prevented.push_back({taker, maker, price});
  }
  void on_iceberg_refreshed(OrderId id, Side, Price, Qty visible, Qty hidden) override {
    refreshed.push_back({id, visible, hidden});
  }
  void on_stop_triggered(OrderId id) override { triggered.push_back(id); }

  void clear() { *this = RecordingListener{}; }

  std::vector<Rested>    rested;
  std::vector<Modified>  modified;
  std::vector<Trade>     trades;
  std::vector<Cancelled> cancelled;
  std::vector<Rejected>  rejected;
  std::vector<TopOfBook> tobs;
  std::vector<Prevented> prevented;
  std::vector<Refreshed> refreshed;
  std::vector<OrderId>   triggered;
};

}  // namespace obe::test
