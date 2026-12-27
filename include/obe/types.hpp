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
#include <optional>
#include <string_view>

namespace obe {

using OrderId = std::uint64_t;  // unique id chosen by the client / gateway
using Price   = std::int64_t;   // price in ticks (e.g. paise). Always > 0.
using Qty     = std::int64_t;   // quantity in shares/lots. Always > 0 for live orders.
using OwnerId = std::uint16_t;  // who an order belongs to (a trading member), for self-trade prevention

// An order without an owner. It can trade with anyone.
inline constexpr OwnerId kNoOwner = 0;

enum class Side : std::uint8_t { Buy, Sell };

// The side that rests on the other side of the book from `s`.
constexpr Side opposite(Side s) noexcept {
  return s == Side::Buy ? Side::Sell : Side::Buy;
}

constexpr std::string_view to_string(Side s) noexcept {
  return s == Side::Buy ? "BUY" : "SELL";
}

// What to do when an incoming order meets a resting order of the SAME owner.
// Trading with yourself changes nothing you own but prints fake volume, so
// exchanges and regulators do not allow it ("wash trading").
enum class StpPolicy : std::uint8_t {
  Off,           // let them trade
  CancelNewest,  // cancel what is left of the incoming order; the resting one stays
  CancelOldest,  // cancel the resting order; the incoming one carries on matching
  CancelBoth,    // cancel both
};

constexpr std::string_view to_string(StpPolicy p) noexcept {
  switch (p) {
    case StpPolicy::Off:          return "off";
    case StpPolicy::CancelNewest: return "newest";
    case StpPolicy::CancelOldest: return "oldest";
    case StpPolicy::CancelBoth:   return "both";
  }
  return "?";
}

// The policy with that name, or nullopt.
constexpr std::optional<StpPolicy> parse_stp_policy(std::string_view name) noexcept {
  for (const StpPolicy p : {StpPolicy::Off, StpPolicy::CancelNewest, StpPolicy::CancelOldest, StpPolicy::CancelBoth}) {
    if (to_string(p) == name) return p;
  }
  return std::nullopt;
}

// Why an order was refused. Returned through the event listener.
enum class RejectReason : std::uint8_t {
  DuplicateOrderId,  // an order with this id is already live in the book
  InvalidQuantity,   // quantity <= 0
  InvalidPrice,      // price <= 0 for a limit order
  UnknownOrderId,    // cancel/modify for an id that is not live (never existed, filled, or cancelled)
  PriceOutOfRange,   // price outside the range a fixed-size book can hold, or off the tick grid (v2+)
  BookFull,          // every preallocated order slot is in use (v3+)
  StopNotModifiable, // a stop order that has not triggered yet can only be cancelled
};

constexpr std::string_view to_string(RejectReason r) noexcept {
  switch (r) {
    case RejectReason::DuplicateOrderId: return "DuplicateOrderId";
    case RejectReason::InvalidQuantity:  return "InvalidQuantity";
    case RejectReason::InvalidPrice:     return "InvalidPrice";
    case RejectReason::UnknownOrderId:   return "UnknownOrderId";
    case RejectReason::PriceOutOfRange:  return "PriceOutOfRange";
    case RejectReason::BookFull:         return "BookFull";
    case RejectReason::StopNotModifiable: return "StopNotModifiable";
  }
  return "?";
}

}  // namespace obe
