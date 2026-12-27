// demo.cpp - a short, readable walk-through of the matching engine.
//
// It sends a handful of orders for one stock, prints every event the book
// reports, and draws the book (the "ladder") after each step. Prices are in
// paise and printed in rupees, so 245035 is shown as 2450.35.
#include <cstdio>
#include <string>

#include "obe/events.hpp"
#include "obe/v1/order_book.hpp"

namespace {

using obe::Price;
using obe::Qty;
using obe::Side;

std::string rupees(Price paise) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%lld.%02lld", static_cast<long long>(paise / 100),
                static_cast<long long>(paise % 100));
  return buf;
}

// Prints each event in a human-friendly way.
class PrintingListener final : public obe::EventListener {
 public:
  void on_order_rested(obe::OrderId id, Side side, Price price, Qty qty) override {
    std::printf("   RESTED    #%llu %s %lld @ %s\n", static_cast<unsigned long long>(id),
                std::string(obe::to_string(side)).c_str(), static_cast<long long>(qty), rupees(price).c_str());
  }
  void on_modified(obe::OrderId id, Price price, Qty qty) override {
    std::printf("   MODIFIED  #%llu -> %lld @ %s\n", static_cast<unsigned long long>(id),
                static_cast<long long>(qty), rupees(price).c_str());
  }
  void on_trade(const obe::Trade& t) override {
    std::printf("   TRADE     %lld @ %s  (taker #%llu %s, maker #%llu)\n", static_cast<long long>(t.qty),
                rupees(t.price).c_str(), static_cast<unsigned long long>(t.taker_id),
                std::string(obe::to_string(t.taker_side)).c_str(),
                static_cast<unsigned long long>(t.maker_id));
  }
  void on_cancelled(obe::OrderId id, Qty remaining) override {
    std::printf("   CANCELLED #%llu (%lld unfilled)\n", static_cast<unsigned long long>(id),
                static_cast<long long>(remaining));
  }
  void on_rejected(obe::OrderId id, obe::RejectReason reason) override {
    std::printf("   REJECTED  #%llu: %s\n", static_cast<unsigned long long>(id),
                std::string(obe::to_string(reason)).c_str());
  }
  void on_self_trade_prevented(obe::OrderId taker, obe::OrderId maker, Price price) override {
    std::printf("   PREVENTED #%llu and #%llu have the same owner (at %s)\n", static_cast<unsigned long long>(taker),
                static_cast<unsigned long long>(maker), rupees(price).c_str());
  }
  void on_iceberg_refreshed(obe::OrderId id, Side, Price price, Qty visible, Qty hidden) override {
    std::printf("   REFRESHED #%llu shows %lld @ %s (%lld still hidden)\n", static_cast<unsigned long long>(id),
                static_cast<long long>(visible), rupees(price).c_str(), static_cast<long long>(hidden));
  }
  void on_stop_accepted(obe::OrderId id, Side side, Price stop, Qty qty) override {
    std::printf("   WAITING   #%llu %s %lld when %s trades\n", static_cast<unsigned long long>(id),
                std::string(obe::to_string(side)).c_str(), static_cast<long long>(qty), rupees(stop).c_str());
  }
  void on_stop_triggered(obe::OrderId id) override {
    std::printf("   TRIGGERED #%llu\n", static_cast<unsigned long long>(id));
  }
  void on_top_of_book(const obe::TopOfBook& tob) override {
    std::printf("   TOP       bid %lld @ %s | ask %lld @ %s\n", static_cast<long long>(tob.bid_qty),
                tob.bid_qty ? rupees(tob.bid_price).c_str() : "-", static_cast<long long>(tob.ask_qty),
                tob.ask_qty ? rupees(tob.ask_price).c_str() : "-");
  }
};

// Draw the best 5 levels: asks on top (highest first), bids below.
void print_ladder(const obe::v1::OrderBook& book) {
  auto asks = book.depth(Side::Sell, 5);
  auto bids = book.depth(Side::Buy, 5);
  std::printf("      +-----------+-----------+-----------+\n");
  std::printf("      |   bid qty |   price   |   ask qty |\n");
  std::printf("      +-----------+-----------+-----------+\n");
  for (auto it = asks.rbegin(); it != asks.rend(); ++it) {
    std::printf("      |           | %9s | %9lld |\n", rupees(it->price).c_str(),
                static_cast<long long>(it->total_qty));
  }
  for (const auto& level : bids) {
    std::printf("      | %9lld | %9s |           |\n", static_cast<long long>(level.total_qty),
                rupees(level.price).c_str());
  }
  std::printf("      +-----------+-----------+-----------+\n\n");
}

}  // namespace

int main() {
  PrintingListener printer;
  obe::v1::OrderBook book{printer, obe::StpPolicy::CancelOldest};

  auto step = [&](const char* what) { std::printf(">> %s\n", what); };

  step("Sellers post offers at 2450.50, 2450.55 and 2450.60");
  book.add_limit(1, Side::Sell, 245050, 100);
  book.add_limit(2, Side::Sell, 245055, 200);
  book.add_limit(3, Side::Sell, 245060, 150);
  step("Buyers post bids at 2450.40 and 2450.35");
  book.add_limit(4, Side::Buy, 245040, 120);
  book.add_limit(5, Side::Buy, 245035, 80);
  print_ladder(book);

  step("A second seller joins at 2450.50 (queues BEHIND #1: time priority)");
  book.add_limit(6, Side::Sell, 245050, 50);
  print_ladder(book);

  step("Buy limit 130 @ 2450.55 crosses the spread: fills #1, then #6, at THEIR prices");
  book.add_limit(7, Side::Buy, 245055, 130);
  print_ladder(book);

  step("Market sell 150: hits the best bids until filled");
  book.add_market(8, Side::Sell, 150);
  print_ladder(book);

  step("Order #5 reduces to 30 (same price, keeps its place in the queue)");
  book.modify(5, 245035, 30);
  step("Order #3 cancels");
  book.cancel(3);
  step("Cancel #3 again: already gone, so it is rejected");
  book.cancel(3);
  print_ladder(book);

  step("Market buy 1000 with only 220 offered: fills 220, remainder cancelled");
  book.add_market(9, Side::Buy, 1000);
  print_ladder(book);

  step("Iceberg: sell 300 @ 2450.70, showing 100 at a time; #11 queues behind it");
  book.add_iceberg(10, Side::Sell, 245070, 300, 100);
  book.add_limit(11, Side::Sell, 245070, 50);
  print_ladder(book);

  step("Buy 120: takes the visible 100, then #11, because the refreshed part goes to the back");
  book.add_market(12, Side::Buy, 120);
  print_ladder(book);

  step("Stop: buy 80 at market once 2450.80 trades");
  book.add_limit(13, Side::Sell, 245080, 10);
  book.add_limit(14, Side::Sell, 245090, 100);
  book.add_stop(15, Side::Buy, 245080, 80);
  step("Buy 240 sweeps up to 2450.80, which triggers the stop");
  book.add_market(16, Side::Buy, 240);
  print_ladder(book);

  step("Self-trade prevention: owner 7 offers 40 @ 2450.85, then buys 60 @ 2450.90");
  book.add_limit(17, Side::Sell, 245085, 40, 7);
  book.add_limit(18, Side::Buy, 245090, 60, 7);
  print_ladder(book);

  std::printf("resting orders: %zu\n", book.order_count());
  return 0;
}
