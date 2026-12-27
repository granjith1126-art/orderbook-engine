// sim/order_csv.hpp - save a request stream to a text file and read it back.
//
// One request per line, after a header line:
//
//   type,id,side,price,qty
//   LIMIT,1,BUY,99985,40
//   MARKET,2,SELL,0,10
//   CANCEL,1,BUY,0,0
//   MODIFY,3,SELL,100010,25
//
// Two more columns are written when an order needs them, and may be left out:
//
//   type,id,side,price,qty,extra,owner
//   LIMIT,4,BUY,99985,40,0,7               owner 7, for self-trade prevention
//   ICEBERG,5,BUY,99985,500,50,7           extra = visible quantity
//   STOP,6,SELL,0,40,99900,7               extra = stop price
//   STOP_LIMIT,7,SELL,99890,40,99900,7     extra = stop price, price = limit
//
// A saved stream can be replayed later through any version of the book, or
// written by hand to try a scenario. The server uses the binary protocol
// instead: text is for people, not for speed.
#pragma once

#include <iosfwd>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "obe/sim/order_generator.hpp"

namespace obe::sim {

inline constexpr std::string_view kOrderCsvHeader = "type,id,side,price,qty";

std::string to_csv(const Command& c);

// nullopt if the line is not exactly one valid request. Whether the BOOK
// accepts it (quantity > 0, known id, ...) is a separate question.
std::optional<Command> parse_csv(std::string_view line);

void write_orders(std::ostream& out, const std::vector<Command>& cmds);

// Reads a whole file, header optional, blank lines ignored. On a bad line,
// returns nullopt and puts its number (from 1) in `bad_line`.
std::optional<std::vector<Command>> read_orders(std::istream& in, std::size_t& bad_line);

}  // namespace obe::sim
