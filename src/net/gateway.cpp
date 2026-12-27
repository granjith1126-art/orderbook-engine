// net/gateway.cpp - see the header for what the gateway does.
//
// Keeping track of which orders are still live:
//   The book reports when an order rests (on_order_rested), trades
//   (on_trade), is modified (on_modified) or is cancelled (on_cancelled). A
//   stop order is live from on_stop_accepted on.
//   It does not send a separate "order finished" event when an order is
//   completely filled, so the gateway keeps each order's open quantity itself
//   and forgets the order when that reaches zero.
#include "obe/net/gateway.hpp"

#include <limits>
#include <type_traits>
#include <variant>

namespace obe::net {

Gateway::Gateway(StpPolicy stp) : book_(*this, stp) {}

void Gateway::on_connect(ClientId client) { session(client); }

Gateway::Session& Gateway::session(ClientId client) {
  const auto [it, is_new] = sessions_.try_emplace(client);
  if (is_new) {
    if (!free_owners_.empty()) {
      it->second.owner = free_owners_.back();
      free_owners_.pop_back();
    } else if (last_owner_ < std::numeric_limits<OwnerId>::max()) {
      it->second.owner = ++last_owner_;
    }
    // else: 65,535 clients at once. select() gives up long before that.
  }
  return it->second;
}

void Gateway::on_disconnect(ClientId client) {
  auto it = sessions_.find(client);
  if (it == sessions_.end()) return;
  // Copy the ids first: each cancel removes an entry from `live`.
  std::vector<OrderId> to_cancel;
  for (const auto& [client_order_id, internal] : it->second.live) to_cancel.push_back(internal);
  current_client_ = client;
  for (OrderId internal : to_cancel) book_.cancel(internal);
  if (it->second.owner != kNoOwner) free_owners_.push_back(it->second.owner);
  sessions_.erase(client);  // also drops any unsent output for it
}

bool Gateway::on_bytes(ClientId client, std::span<const std::uint8_t> data) {
  Session& s = session(client);
  s.in.insert(s.in.end(), data.begin(), data.end());

  std::size_t pos = 0;
  while (true) {
    const DecodeResult r = decode(std::span<const std::uint8_t>(s.in).subspan(pos));
    if (r.status == DecodeResult::Status::NeedMore) break;
    if (r.status == DecodeResult::Status::Invalid) return false;
    pos += r.consumed;
    handle(client, r.message);
  }
  // Keep only the incomplete tail (if any) for next time.
  s.in.erase(s.in.begin(), s.in.begin() + static_cast<std::ptrdiff_t>(pos));
  return true;
}

std::vector<std::uint8_t> Gateway::take_output(ClientId client) {
  auto it = sessions_.find(client);
  if (it == sessions_.end()) return {};
  std::vector<std::uint8_t> out;
  out.swap(it->second.out);
  return out;
}

void Gateway::handle(ClientId client, const Message& m) {
  Session& s = session(client);
  current_client_ = client;

  std::visit(
      [&](const auto& msg) {
        using T = std::decay_t<decltype(msg)>;

        constexpr bool kIsNewOrder = std::is_same_v<T, NewLimit> || std::is_same_v<T, NewMarket> ||
                                     std::is_same_v<T, NewIceberg> || std::is_same_v<T, NewStop>;

        if constexpr (kIsNewOrder || std::is_same_v<T, ModifyReq>) {
          if (msg.qty > kMaxOrderQty) {
            send(client, Rejected{RejectReason::InvalidQuantity, msg.id});
            return;
          }
        }

        if constexpr (kIsNewOrder) {
          current_client_order_id_ = msg.id;
          if (s.live.contains(msg.id)) {  // this client already has a live order with this id
            send(client, Rejected{RejectReason::DuplicateOrderId, msg.id});
            return;
          }
          const OrderId internal = next_internal_id_++;
          owners_[internal] = Owner{client, msg.id, msg.qty};
          bool accepted;
          if constexpr (std::is_same_v<T, NewLimit>) {
            accepted = book_.add_limit(internal, msg.side, msg.price, msg.qty, s.owner);
          } else if constexpr (std::is_same_v<T, NewMarket>) {
            accepted = book_.add_market(internal, msg.side, msg.qty, s.owner);
          } else if constexpr (std::is_same_v<T, NewIceberg>) {
            accepted = book_.add_iceberg(internal, msg.side, msg.price, msg.qty, msg.visible, s.owner);
          } else if (msg.limit_price == 0) {
            accepted = book_.add_stop(internal, msg.side, msg.stop_price, msg.qty, s.owner);
          } else {
            accepted = book_.add_stop_limit(internal, msg.side, msg.stop_price, msg.limit_price, msg.qty, s.owner);
          }
          if (accepted) send(client, Accepted{msg.id});
          // Rejected, fully filled, or a market order: it is not resting.
          if (auto o = owners_.find(internal); o != owners_.end() && !o->second.live) owners_.erase(o);

        } else if constexpr (std::is_same_v<T, CancelReq> || std::is_same_v<T, ModifyReq>) {
          current_client_order_id_ = msg.id;
          auto it = s.live.find(msg.id);
          if (it == s.live.end()) {
            send(client, Rejected{RejectReason::UnknownOrderId, msg.id});
            return;
          }
          const OrderId internal = it->second;
          bool accepted;
          if constexpr (std::is_same_v<T, CancelReq>) {
            accepted = book_.cancel(internal);
          } else {
            accepted = book_.modify(internal, msg.price, msg.qty);
          }
          if (accepted) send(client, Accepted{msg.id});
          // A re-priced order that traded completely did not rest again.
          if (auto o = owners_.find(internal); o != owners_.end() && !o->second.live) forget(internal);

        } else {
          // Gateway-to-client message types are not valid requests: ignore them.
        }
      },
      m);
}

// ---- Book events -----------------------------------------------------------

void Gateway::on_order_rested(OrderId id, Side, Price price, Qty qty) {
  Owner& o = owners_.at(id);
  o.price = price;
  mark_live(id, o);
  send(o.client, Rested{o.client_order_id, price, qty});
}

void Gateway::on_iceberg_refreshed(OrderId id, Side, Price price, Qty visible, Qty) {
  // For the client: its order rests again, showing `visible`.
  const Owner& o = owners_.at(id);
  send(o.client, Rested{o.client_order_id, price, visible});
}

void Gateway::on_stop_accepted(OrderId id, Side, Price, Qty) { mark_live(id, owners_.at(id)); }

void Gateway::on_stop_triggered(OrderId id) {
  const Owner& o = owners_.at(id);
  send(o.client, StopTriggered{o.client_order_id});
}

void Gateway::on_modified(OrderId id, Price new_price, Qty new_qty) {
  Owner& o = owners_.at(id);
  const bool keeps_priority = (new_price == o.price && new_qty <= o.remaining);
  o.remaining = new_qty;
  if (!keeps_priority) {
    // The book removes it and re-enters it; on_order_rested will mark it
    // live again if any quantity rests.
    o.live = false;
  }
}

void Gateway::on_trade(const Trade& t) {
  // Private fill reports to both sides...
  if (auto it = owners_.find(t.taker_id); it != owners_.end()) {
    Owner& taker = it->second;
    send(taker.client, Fill{t.taker_side, false, taker.client_order_id, t.price, t.qty});
    taker.remaining -= t.qty;
    if (taker.remaining == 0) forget(t.taker_id);
  }
  if (auto it = owners_.find(t.maker_id); it != owners_.end()) {
    Owner& maker = it->second;
    send(maker.client, Fill{opposite(t.taker_side), true, maker.client_order_id, t.price, t.qty});
    maker.remaining -= t.qty;
    if (maker.remaining == 0) forget(t.maker_id);  // completely filled: left the book
  }
  // ...and an anonymous trade print to everyone (public market data).
  broadcast(TradePrint{t.taker_side, t.price, t.qty});
}

void Gateway::on_cancelled(OrderId id, Qty remaining) {
  auto it = owners_.find(id);
  if (it == owners_.end()) return;
  send(it->second.client, Cancelled{it->second.client_order_id, remaining});
  forget(id);
}

void Gateway::on_rejected(OrderId, RejectReason reason) {
  send(current_client_, Rejected{reason, current_client_order_id_});
}

void Gateway::on_top_of_book(const TopOfBook& tob) {
  broadcast(TopOfBookMsg{tob.bid_price, tob.bid_qty, tob.ask_price, tob.ask_qty});
}

// ---- Helpers ---------------------------------------------------------------

void Gateway::mark_live(OrderId internal_id, Owner& o) {
  o.live = true;
  session(o.client).live[o.client_order_id] = internal_id;
}

void Gateway::forget(OrderId internal_id) {
  auto it = owners_.find(internal_id);
  if (it == owners_.end()) return;
  if (auto s = sessions_.find(it->second.client); s != sessions_.end()) {
    auto live = s->second.live.find(it->second.client_order_id);
    if (live != s->second.live.end() && live->second == internal_id) s->second.live.erase(live);
  }
  owners_.erase(it);
}

void Gateway::send(ClientId client, const Message& m) {
  auto it = sessions_.find(client);
  if (it != sessions_.end()) encode(m, it->second.out);
}

void Gateway::broadcast(const Message& m) {
  for (auto& [id, session] : sessions_) encode(m, session.out);
}

}  // namespace obe::net
