// net/gateway.hpp - the order gateway: turns bytes from clients into book
// requests, and book events into bytes for clients.
//
// This class has NO sockets in it on purpose. It is fed bytes with
// on_bytes(client, data) and you collect what to send with take_output(client).
// That makes it fully unit-testable without a network; the server program
// (apps/gateway_server.cpp) only moves bytes between sockets and this class.
//
// Responsibilities:
//   * Framing: TCP is a byte stream, so one recv() may hold half a message or
//     three messages. Each client has an input buffer; complete messages are
//     decoded and the rest waits for more bytes.
//   * Id mapping: each client chooses its own order ids. The gateway gives
//     every order a unique internal id and remembers who owns it.
//   * Routing: private reports (fills, rests, cancels, rejects) go only to the
//     owner; market data (top of book, trade prints) goes to everyone.
//   * Self-trade prevention: every client is one owner, so with a policy set, a
//     client's orders never trade with each other.
//   * Cancel-on-disconnect: when a client disconnects, its resting orders are
//     cancelled (waiting stop orders too), as exchanges do, so nobody trades against a dead session.
#pragma once

#include <cstddef>
#include <cstdint>
#include <span>
#include <unordered_map>
#include <vector>

#include "obe/events.hpp"
#include "obe/net/protocol.hpp"
#include "obe/v4/order_book.hpp"

namespace obe::net {

using ClientId = std::uint32_t;

// Largest order the gateway lets through. A level's total quantity is a 64-bit
// sum; without a cap a hostile client could overflow it with a few huge orders.
inline constexpr Qty kMaxOrderQty = 1'000'000'000'000;

class Gateway final : public EventListener {
 public:
  explicit Gateway(StpPolicy stp = StpPolicy::Off);

  void on_connect(ClientId client);
  void on_disconnect(ClientId client);

  // Returns false if the client sent malformed data and must be disconnected.
  bool on_bytes(ClientId client, std::span<const std::uint8_t> data);

  // Bytes waiting to be sent to `client`; the internal buffer is emptied.
  std::vector<std::uint8_t> take_output(ClientId client);

  const v4::OrderBook& book() const { return book_; }

  // Orders the gateway believes are resting or waiting (for tests: must equal
  // book().order_count() + book().stop_count() at all times).
  std::size_t tracked_live_orders() const {
    std::size_t n = 0;
    for (const auto& [client, s] : sessions_) n += s.live.size();
    return n;
  }

  // ---- EventListener: book events arrive here ----------------------------
  void on_order_rested(OrderId id, Side side, Price price, Qty qty) override;
  void on_modified(OrderId id, Price new_price, Qty new_qty) override;
  void on_trade(const Trade& trade) override;
  void on_cancelled(OrderId id, Qty remaining) override;
  void on_rejected(OrderId id, RejectReason reason) override;
  void on_top_of_book(const TopOfBook& tob) override;
  void on_iceberg_refreshed(OrderId id, Side side, Price price, Qty visible, Qty hidden) override;
  void on_stop_accepted(OrderId id, Side side, Price stop_price, Qty qty) override;
  void on_stop_triggered(OrderId id) override;

 private:
  // What the gateway knows about one order it sent to the book.
  struct Owner {
    ClientId client;
    OrderId  client_order_id;
    Qty      remaining;      // open quantity, including an iceberg's hidden part
    Price    price = 0;      // resting price (when resting)
    bool     live = false;   // in the book, or a waiting stop
  };
  struct Session {
    std::vector<std::uint8_t>            in;   // received, not yet decoded
    std::vector<std::uint8_t>            out;  // encoded, not yet sent
    std::unordered_map<OrderId, OrderId> live; // client order id -> internal id
    OwnerId                              owner = kNoOwner;  // for self-trade prevention
  };

  Session& session(ClientId client);  // finds it, or starts a new one
  void mark_live(OrderId internal_id, Owner& o);
  void handle(ClientId client, const Message& m);
  void send(ClientId client, const Message& m);
  void broadcast(const Message& m);
  void forget(OrderId internal_id);  // order left the book

  v4::OrderBook                          book_;
  std::unordered_map<ClientId, Session>  sessions_;
  std::unordered_map<OrderId, Owner>     owners_;  // internal id -> owner
  OrderId                                next_internal_id_ = 1;

  // Owner numbers are 16 bits, so those of disconnected clients are reused. That
  // is safe because disconnecting cancels everything the client had.
  std::vector<OwnerId> free_owners_;
  OwnerId              last_owner_ = kNoOwner;

  // While a request is being processed: who sent it and under which id, so a
  // reject can be reported even though the order never got an internal id.
  ClientId current_client_ = 0;
  OrderId  current_client_order_id_ = 0;
};

}  // namespace obe::net
