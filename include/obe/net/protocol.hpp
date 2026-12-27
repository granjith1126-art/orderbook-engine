// net/protocol.hpp - the binary wire protocol between clients and the gateway.
//
// Why binary and not text/JSON?
//   Parsing "price":245035 means scanning characters and converting digits.
//   A binary message is read with a few fixed-offset loads. Exchanges use
//   binary protocols (e.g. NSE's NNF, Nasdaq's OUCH/ITCH) for this reason.
//
// Format: every message starts with a 1-byte type, followed by a fixed-size
// body for that type. All integers are little-endian. Because the size is
// fixed per type, the receiver knows exactly how many bytes to wait for.
//
//   Client -> gateway                     Gateway -> client (private)
//   1 NewLimit   side id price qty        10 Accepted   id
//   2 NewMarket  side id qty              11 Rejected   reason id
//   3 Cancel     id                       12 Rested     id price qty
//   4 Modify     id price qty             13 Fill       side maker? id price qty
//   5 NewIceberg side id price qty vis    14 Cancelled  id qty
//   6 NewStop    side id stop limit qty   15 StopTriggered id
//                (limit 0: market order)
//   Gateway -> every client (public market data)
//   20 TopOfBook  bid_px bid_qty ask_px ask_qty
//   21 TradePrint aggressor_side price qty
//
// `id` is the CLIENT's own order id. The gateway maps it to an internal id,
// so two clients may use the same numbers without clashing.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <optional>
#include <span>
#include <variant>
#include <vector>

#include "obe/types.hpp"

namespace obe::net {

enum class MsgType : std::uint8_t {
  NewLimit = 1, NewMarket = 2, Cancel = 3, Modify = 4, NewIceberg = 5, NewStop = 6,
  Accepted = 10, Rejected = 11, Rested = 12, Fill = 13, Cancelled = 14,
  StopTriggered = 15,
  TopOfBook = 20, TradePrint = 21,
};

// ---- Message structs (what the program works with) -----------------------
struct NewLimit   { Side side; OrderId id; Price price; Qty qty; };
struct NewMarket  { Side side; OrderId id; Qty qty; };
struct CancelReq  { OrderId id; };
struct ModifyReq  { OrderId id; Price price; Qty qty; };
// `visible`: how much of `qty` the market sees at a time.
struct NewIceberg { Side side; OrderId id; Price price; Qty qty; Qty visible; };
// `limit_price` 0 means: become a market order.
struct NewStop    { Side side; OrderId id; Price stop_price; Price limit_price; Qty qty; };
struct Accepted   { OrderId id; };
struct Rejected   { RejectReason reason; OrderId id; };
struct Rested     { OrderId id; Price price; Qty qty; };
struct Fill       { Side side; bool is_maker; OrderId id; Price price; Qty qty; };
struct Cancelled  { OrderId id; Qty qty; };
struct StopTriggered { OrderId id; };
struct TopOfBookMsg { Price bid_price; Qty bid_qty; Price ask_price; Qty ask_qty; };
struct TradePrint { Side aggressor; Price price; Qty qty; };

using Message = std::variant<NewLimit, NewMarket, CancelReq, ModifyReq, Accepted, Rejected, Rested, Fill,
                             Cancelled, TopOfBookMsg, TradePrint, NewIceberg, NewStop, StopTriggered>;

// Total size on the wire (type byte included), or 0 for an unknown type.
constexpr std::size_t wire_size(std::uint8_t type) {
  switch (static_cast<MsgType>(type)) {
    case MsgType::NewLimit:   return 1 + 1 + 8 + 8 + 8;
    case MsgType::NewMarket:  return 1 + 1 + 8 + 8;
    case MsgType::Cancel:     return 1 + 8;
    case MsgType::Modify:     return 1 + 8 + 8 + 8;
    case MsgType::NewIceberg: return 1 + 1 + 8 + 8 + 8 + 8;
    case MsgType::NewStop:    return 1 + 1 + 8 + 8 + 8 + 8;
    case MsgType::Accepted:   return 1 + 8;
    case MsgType::Rejected:   return 1 + 1 + 8;
    case MsgType::Rested:     return 1 + 8 + 8 + 8;
    case MsgType::Fill:       return 1 + 1 + 1 + 8 + 8 + 8;
    case MsgType::Cancelled:  return 1 + 8 + 8;
    case MsgType::StopTriggered: return 1 + 8;
    case MsgType::TopOfBook:  return 1 + 8 + 8 + 8 + 8;
    case MsgType::TradePrint: return 1 + 1 + 8 + 8;
  }
  return 0;
}

// Append the wire form of `m` to `out`.
void encode(const Message& m, std::vector<std::uint8_t>& out);

// Result of trying to read one message from the front of a byte buffer.
struct DecodeResult {
  enum class Status { Ok, NeedMore, Invalid } status;
  Message     message{};   // valid when status == Ok
  std::size_t consumed = 0;  // bytes used when status == Ok
};

// Read one message from the start of `bytes`. NeedMore means a partial
// message (wait for more data); Invalid means garbage (drop the client).
DecodeResult decode(std::span<const std::uint8_t> bytes);

}  // namespace obe::net
