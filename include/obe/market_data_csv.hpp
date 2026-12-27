// market_data_csv.hpp - writes the public market data of a book as CSV.
//
//   seq,event,side,price,qty,bid_price,bid_qty,ask_price,ask_qty
//   1,TOP,,,,99985,40,0,0
//   2,TRADE,SELL,99985,10,,,,
//
// TRADE is an anonymous trade print (side = the aggressor's). TOP is the new
// best bid and ask; a price and quantity of 0 mean that side is empty. `seq`
// goes up by one per line, so a consumer can detect a lost message, as in
// real exchange feeds. Order ids never appear: they are private.
#pragma once

#include <cstdint>
#include <ostream>

#include "obe/events.hpp"

namespace obe {

class MarketDataCsv final : public EventListener {
 public:
  explicit MarketDataCsv(std::ostream& out) : out_(out) {
    out_ << "seq,event,side,price,qty,bid_price,bid_qty,ask_price,ask_qty\n";
  }

  void on_trade(const Trade& t) override {
    ++trades_;
    volume_ += t.qty;
    out_ << ++seq_ << ",TRADE," << to_string(t.taker_side) << ',' << t.price << ',' << t.qty << ",,,,\n";
  }
  void on_top_of_book(const TopOfBook& b) override {
    out_ << ++seq_ << ",TOP,,,," << b.bid_price << ',' << b.bid_qty << ',' << b.ask_price << ',' << b.ask_qty
         << '\n';
  }

  std::uint64_t messages() const { return seq_; }
  std::uint64_t trades() const { return trades_; }
  Qty           volume() const { return volume_; }

 private:
  std::ostream& out_;
  std::uint64_t seq_ = 0;
  std::uint64_t trades_ = 0;
  Qty           volume_ = 0;
};

}  // namespace obe
