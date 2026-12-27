// gateway_server.cpp - TCP server that runs the matching engine.
//
// Usage: obe_server [--port 9000] [--public] [--stp off|newest|oldest|both]
//
// --stp sets self-trade prevention between orders of the same client. It is off
// by default because obe_client plays the whole market over one connection.
//
// Only programs on this computer can connect, unless --public is given: there
// is no login, so do not open it on a network you do not trust.
//
// One thread, one loop: select() waits until a socket has data, the bytes go
// to the Gateway (which talks to the order book), and whatever the Gateway
// wants to send is written back. A single-threaded loop is how many real
// matching engines work: no locks, and every request is handled in arrival
// order, which is exactly what price-time priority needs.
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <vector>

#include "obe/net/gateway.hpp"
#include "obe/net/socket.hpp"

using namespace obe::net;

int main(int argc, char** argv) {
  std::uint16_t port = 9000;
  bool any_address = false;
  auto stp = obe::StpPolicy::Off;
  for (int i = 1; i < argc; ++i) {
    if (!std::strcmp(argv[i], "--public")) any_address = true;
    else if (!std::strcmp(argv[i], "--port") && i + 1 < argc) port = static_cast<std::uint16_t>(std::atoi(argv[++i]));
    else if (!std::strcmp(argv[i], "--stp") && i + 1 < argc) {
      const auto policy = obe::parse_stp_policy(argv[++i]);
      if (!policy) {
        std::fprintf(stderr, "--stp must be off, newest, oldest or both\n");
        return 2;
      }
      stp = *policy;
    }
  }

  [[maybe_unused]] NetInit net;  // starts Winsock on Windows; does nothing elsewhere
  socket_t listener = listen_on(port, any_address);
  if (listener == kInvalidSocket) {
    std::fprintf(stderr, "could not listen on port %u\n", port);
    return 1;
  }
  std::printf("matching engine gateway listening on port %u (Ctrl+C to stop)\n", port);

  Gateway gateway{stp};
  std::map<ClientId, socket_t> clients;
  ClientId next_client = 1;
  std::vector<std::uint8_t> buf(64 * 1024);

  auto drop = [&](ClientId id) {
    close_socket(clients[id]);
    clients.erase(id);
    gateway.on_disconnect(id);  // cancels its resting orders
    std::printf("client %u disconnected (%zu connected)\n", id, clients.size());
  };

  while (true) {
    // 1. Wait until the listener or a client socket is readable.
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(listener, &readable);
    socket_t max_fd = listener;
    for (const auto& [id, s] : clients) {
      FD_SET(s, &readable);
      if (s > max_fd) max_fd = s;
    }
    if (select(static_cast<int>(max_fd + 1), &readable, nullptr, nullptr, nullptr) < 0) break;

    // 2. New connection?
    if (FD_ISSET(listener, &readable)) {
      socket_t s = accept(listener, nullptr, nullptr);
      if (s != kInvalidSocket && !fits_in_select(s, clients.size() + 1)) {
        close_socket(s);  // full: refuse the connection
      } else if (s != kInvalidSocket) {
        set_no_delay(s);
        set_no_sigpipe(s);
        const ClientId id = next_client++;
        clients[id] = s;
        gateway.on_connect(id);
        std::printf("client %u connected (%zu connected)\n", id, clients.size());
      }
    }

    // 3. Data from clients.
    std::vector<ClientId> to_drop;
    for (const auto& [id, s] : clients) {
      if (!FD_ISSET(s, &readable)) continue;
      const long n = recv_some(s, buf.data(), buf.size());
      if (n <= 0 || !gateway.on_bytes(id, std::span<const std::uint8_t>(buf.data(), static_cast<std::size_t>(n)))) {
        to_drop.push_back(id);
      }
    }
    for (ClientId id : to_drop) drop(id);

    // 4. Flush replies and market data to every client. Dropping a client
    //    cancels its orders, which creates new market data for the others, so
    //    repeat until a pass drops nobody.
    do {
      to_drop.clear();
      for (const auto& [id, s] : clients) {
        const auto out = gateway.take_output(id);
        if (!out.empty() && !send_all(s, out.data(), out.size())) to_drop.push_back(id);
      }
      for (ClientId id : to_drop) drop(id);
    } while (!to_drop.empty());
  }
  close_socket(listener);
  return 0;
}
