// net/server.hpp - the TCP server around the Gateway.
//
// One thread, one loop: select() waits until a socket has data, the bytes go
// to the Gateway (which talks to the order book), and whatever the Gateway
// wants to send is written back. A single-threaded loop is how many real
// matching engines work: no locks, and every request is handled in arrival
// order, which is exactly what price-time priority needs.
//
// The danger of one thread is that one client can hold up all the others. When a
// client stops reading, the operating system's send buffer for it fills up, and
// an ordinary send() would then wait for that client. So client sockets are
// non-blocking: what does not fit now stays in that client's own queue and is sent
// when select() reports room. The queue is bounded. A client that falls too far
// behind is disconnected, as exchanges do: it can reconnect, but it can't slow
// down the market or use up the memory.
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <vector>

#include "obe/net/gateway.hpp"
#include "obe/net/socket.hpp"

namespace obe::net {

struct ServerConfig {
  StpPolicy   stp = StpPolicy::Off;
  std::size_t max_queued = 4 * 1024 * 1024;  // bytes waiting for one client before it is dropped
  bool        log = false;                   // print connects and disconnects
};

class Server {
 public:
  // Takes over `listener`, a socket from listen_on().
  explicit Server(socket_t listener, ServerConfig config = {});
  ~Server();
  Server(const Server&) = delete;
  Server& operator=(const Server&) = delete;

  // One turn of the loop: wait up to `timeout_ms` (-1 = as long as it takes) for
  // something to happen and handle it. False if waiting itself failed.
  bool run_once(int timeout_ms = -1);

  std::size_t client_count() const { return clients_.size(); }
  const Gateway& gateway() const { return gateway_; }

 private:
  struct Client {
    socket_t                  socket;
    std::vector<std::uint8_t> queue;     // bytes to send; the first `sent` are gone already
    std::size_t               sent = 0;
  };

  void accept_client();
  bool read_from(ClientId id, Client& c);  // false: drop this client
  bool write_to(ClientId id, Client& c);   // false: drop this client
  void write_to_all();
  void drop(ClientId id);

  socket_t                   listener_;
  ServerConfig               cfg_;
  Gateway                    gateway_;
  std::map<ClientId, Client> clients_;
  ClientId                   next_client_ = 1;
  std::vector<std::uint8_t>  buf_;
};

}  // namespace obe::net
