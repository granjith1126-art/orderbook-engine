// types.hpp - the basic vocabulary types shared by every part of the engine.
//
// Why integers for prices?
//   Floating point cannot represent most decimal prices exactly
//   (0.1 + 0.2 != 0.3). Exchanges therefore quote prices as an integer
//   number of "ticks". For an Indian stock with a 5 paise tick, a price of
//   Rs 2,450.35 is stored as 245035 paise. All comparisons are then exact
//   and fast.
#pragma once

#include <cstdint>
#include <string_view>

namespace obe {

using OrderId = std::uint64_t;  // unique id chosen by the client / gateway
using Price   = std::int64_t;   // price in ticks (e.g. paise). Always > 0.
using Qty     = std::int64_t;   // quantity in shares/lots. Always > 0 for live orders.

enum class Side : std::uint8_t { Buy, Sell };

// The side that rests on the other side of the book from `s`.
constexpr Side opposite(Side s) noexcept {
  return s == Side::Buy ? Side::Sell : Side::Buy;
}

constexpr std::string_view to_string(Side s) noexcept {
  return s == Side::Buy ? "BUY" : "SELL";
}

// Why an order was refused. Returned through the event listener.
enum class RejectReason : std::uint8_t {
  DuplicateOrderId,  // an order with this id is already live in the book
  InvalidQuantity,   // quantity <= 0
  InvalidPrice,      // price <= 0 for a limit order
  UnknownOrderId,    // cancel/modify for an id that is not live (never existed, filled, or cancelled)
  PriceOutOfRange,   // price outside the range a fixed-size book can hold, or off the tick grid (v2+)
  BookFull,          // every preallocated order slot is in use (v3+)
};

constexpr std::string_view to_string(RejectReason r) noexcept {
  switch (r) {
    case RejectReason::DuplicateOrderId: return "DuplicateOrderId";
    case RejectReason::InvalidQuantity:  return "InvalidQuantity";
    case RejectReason::InvalidPrice:     return "InvalidPrice";
    case RejectReason::UnknownOrderId:   return "UnknownOrderId";
    case RejectReason::PriceOutOfRange:  return "PriceOutOfRange";
    case RejectReason::BookFull:         return "BookFull";
  }
  return "?";
}

}  // namespace obe
