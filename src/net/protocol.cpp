// net/protocol.cpp - encode/decode for the binary protocol.
#include "obe/net/protocol.hpp"

#include <bit>
#include <type_traits>

namespace obe::net {
namespace {

static_assert(std::endian::native == std::endian::little,
              "the wire format is little-endian; add byte swaps for big-endian hosts");

// Writer/reader helpers. memcpy is the portable way to read/write an integer
// at an arbitrary (possibly unaligned) position; compilers turn it into a
// single load/store.
struct Writer {
  std::vector<std::uint8_t>& out;
  template <class T>
  void put(T v) {
    static_assert(std::is_trivially_copyable_v<T>);
    const auto at = out.size();
    out.resize(at + sizeof(T));
    std::memcpy(out.data() + at, &v, sizeof(T));
  }
  void type(MsgType t) { put(static_cast<std::uint8_t>(t)); }
  void side(Side s) { put(static_cast<std::uint8_t>(s)); }
};

struct Reader {
  const std::uint8_t* p;
  template <class T>
  T get() {
    T v;
    std::memcpy(&v, p, sizeof(T));
    p += sizeof(T);
    return v;
  }
  // Returns nullopt for a byte that is not 0 (Buy) or 1 (Sell).
  std::optional<Side> side() {
    const auto b = get<std::uint8_t>();
    if (b > 1) return std::nullopt;
    return static_cast<Side>(b);
  }
};

}  // namespace

void encode(const Message& m, std::vector<std::uint8_t>& out) {
  Writer w{out};
  std::visit(
      [&](const auto& msg) {
        using T = std::decay_t<decltype(msg)>;
        if constexpr (std::is_same_v<T, NewLimit>) {
          w.type(MsgType::NewLimit); w.side(msg.side); w.put(msg.id); w.put(msg.price); w.put(msg.qty);
        } else if constexpr (std::is_same_v<T, NewMarket>) {
          w.type(MsgType::NewMarket); w.side(msg.side); w.put(msg.id); w.put(msg.qty);
        } else if constexpr (std::is_same_v<T, CancelReq>) {
          w.type(MsgType::Cancel); w.put(msg.id);
        } else if constexpr (std::is_same_v<T, ModifyReq>) {
          w.type(MsgType::Modify); w.put(msg.id); w.put(msg.price); w.put(msg.qty);
        } else if constexpr (std::is_same_v<T, Accepted>) {
          w.type(MsgType::Accepted); w.put(msg.id);
        } else if constexpr (std::is_same_v<T, Rejected>) {
          w.type(MsgType::Rejected); w.put(static_cast<std::uint8_t>(msg.reason)); w.put(msg.id);
        } else if constexpr (std::is_same_v<T, Rested>) {
          w.type(MsgType::Rested); w.put(msg.id); w.put(msg.price); w.put(msg.qty);
        } else if constexpr (std::is_same_v<T, Fill>) {
          w.type(MsgType::Fill); w.side(msg.side); w.put(static_cast<std::uint8_t>(msg.is_maker));
          w.put(msg.id); w.put(msg.price); w.put(msg.qty);
        } else if constexpr (std::is_same_v<T, Cancelled>) {
          w.type(MsgType::Cancelled); w.put(msg.id); w.put(msg.qty);
        } else if constexpr (std::is_same_v<T, TopOfBookMsg>) {
          w.type(MsgType::TopOfBook); w.put(msg.bid_price); w.put(msg.bid_qty); w.put(msg.ask_price);
          w.put(msg.ask_qty);
        } else if constexpr (std::is_same_v<T, TradePrint>) {
          w.type(MsgType::TradePrint); w.side(msg.aggressor); w.put(msg.price); w.put(msg.qty);
        } else if constexpr (std::is_same_v<T, NewIceberg>) {
          w.type(MsgType::NewIceberg); w.side(msg.side); w.put(msg.id); w.put(msg.price); w.put(msg.qty);
          w.put(msg.visible);
        } else if constexpr (std::is_same_v<T, NewStop>) {
          w.type(MsgType::NewStop); w.side(msg.side); w.put(msg.id); w.put(msg.stop_price);
          w.put(msg.limit_price); w.put(msg.qty);
        } else if constexpr (std::is_same_v<T, StopTriggered>) {
          w.type(MsgType::StopTriggered); w.put(msg.id);
        }
      },
      m);
}

DecodeResult decode(std::span<const std::uint8_t> bytes) {
  using S = DecodeResult::Status;
  if (bytes.empty()) return {S::NeedMore};
  const std::size_t size = wire_size(bytes[0]);
  if (size == 0) return {S::Invalid};
  if (bytes.size() < size) return {S::NeedMore};

  Reader r{bytes.data() + 1};
  auto ok = [&](Message m) { return DecodeResult{S::Ok, m, size}; };
  const DecodeResult invalid{S::Invalid};

  switch (static_cast<MsgType>(bytes[0])) {
    case MsgType::NewLimit: {
      const auto side = r.side();
      if (!side) return invalid;
      const auto id = r.get<OrderId>();
      const auto price = r.get<Price>();
      return ok(NewLimit{*side, id, price, r.get<Qty>()});
    }
    case MsgType::NewMarket: {
      const auto side = r.side();
      if (!side) return invalid;
      const auto id = r.get<OrderId>();
      return ok(NewMarket{*side, id, r.get<Qty>()});
    }
    case MsgType::Cancel: return ok(CancelReq{r.get<OrderId>()});
    case MsgType::Modify: {
      const auto id = r.get<OrderId>();
      const auto price = r.get<Price>();
      return ok(ModifyReq{id, price, r.get<Qty>()});
    }
    case MsgType::NewIceberg: {
      const auto side = r.side();
      if (!side) return invalid;
      const auto id = r.get<OrderId>();
      const auto price = r.get<Price>();
      const auto qty = r.get<Qty>();
      return ok(NewIceberg{*side, id, price, qty, r.get<Qty>()});
    }
    case MsgType::NewStop: {
      const auto side = r.side();
      if (!side) return invalid;
      const auto id = r.get<OrderId>();
      const auto stop = r.get<Price>();
      const auto limit = r.get<Price>();
      return ok(NewStop{*side, id, stop, limit, r.get<Qty>()});
    }
    case MsgType::StopTriggered: return ok(StopTriggered{r.get<OrderId>()});
    case MsgType::Accepted: return ok(Accepted{r.get<OrderId>()});
    case MsgType::Rejected: {
      const auto reason = static_cast<RejectReason>(r.get<std::uint8_t>());
      return ok(Rejected{reason, r.get<OrderId>()});
    }
    case MsgType::Rested: {
      const auto id = r.get<OrderId>();
      const auto price = r.get<Price>();
      return ok(Rested{id, price, r.get<Qty>()});
    }
    case MsgType::Fill: {
      const auto side = r.side();
      if (!side) return invalid;
      const bool maker = r.get<std::uint8_t>() != 0;
      const auto id = r.get<OrderId>();
      const auto price = r.get<Price>();
      return ok(Fill{*side, maker, id, price, r.get<Qty>()});
    }
    case MsgType::Cancelled: {
      const auto id = r.get<OrderId>();
      return ok(Cancelled{id, r.get<Qty>()});
    }
    case MsgType::TopOfBook: {
      const auto bp = r.get<Price>();
      const auto bq = r.get<Qty>();
      const auto ap = r.get<Price>();
      return ok(TopOfBookMsg{bp, bq, ap, r.get<Qty>()});
    }
    case MsgType::TradePrint: {
      const auto side = r.side();
      if (!side) return invalid;
      const auto price = r.get<Price>();
      return ok(TradePrint{*side, price, r.get<Qty>()});
    }
  }
  return invalid;
}

}  // namespace obe::net
