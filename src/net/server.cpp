#include "obe/net/server.hpp"

#include <cstdio>
#include <span>

namespace obe::net {

Server::Server(socket_t listener, ServerConfig config)
    : listener_(listener), cfg_(config), gateway_(config.stp), buf_(64 * 1024) {
  // A client can disappear between select() and accept(), which would then wait
  // for the next one.
  set_non_blocking(listener_);
}

Server::~Server() {
  for (const auto& [id, c] : clients_) close_socket(c.socket);
  close_socket(listener_);
}

bool Server::run_once(int timeout_ms) {
  // 1. Wait until there is something to read, or room for a client that has
  //    bytes waiting.
  fd_set readable, writable;
  FD_ZERO(&readable);
  FD_ZERO(&writable);
  FD_SET(listener_, &readable);
  socket_t max_fd = listener_;
  for (const auto& [id, c] : clients_) {
    FD_SET(c.socket, &readable);
    if (!c.queue.empty()) FD_SET(c.socket, &writable);
    if (c.socket > max_fd) max_fd = c.socket;
  }
  timeval timeout{};
  timeout.tv_sec = timeout_ms / 1000;
  timeout.tv_usec = (timeout_ms % 1000) * 1000;
  if (select(static_cast<int>(max_fd + 1), &readable, &writable, nullptr, timeout_ms < 0 ? nullptr : &timeout) < 0) {
    return false;
  }

  // 2. Data from clients, then new connections (which are not in `readable`).
  std::vector<ClientId> to_drop;
  for (auto& [id, c] : clients_) {
    if (FD_ISSET(c.socket, &readable) && !read_from(id, c)) to_drop.push_back(id);
  }
  for (const ClientId id : to_drop) drop(id);
  if (FD_ISSET(listener_, &readable)) accept_client();

  // 3. Replies and market data.
  write_to_all();
  return true;
}

void Server::accept_client() {
  const socket_t s = accept(listener_, nullptr, nullptr);
  if (s == kInvalidSocket) return;
  if (!fits_in_select(s, clients_.size() + 1) || !set_non_blocking(s)) {
    close_socket(s);  // full: refuse the connection
    return;
  }
  set_no_delay(s);
  set_no_sigpipe(s);
  const ClientId id = next_client_++;
  clients_[id].socket = s;
  gateway_.on_connect(id);
  if (cfg_.log) std::printf("client %u connected (%zu connected)\n", id, clients_.size());
}

bool Server::read_from(ClientId id, Client& c) {
  const long n = recv_some(c.socket, buf_.data(), buf_.size());
  if (n < 0 && would_block()) return true;
  return n > 0 && gateway_.on_bytes(id, std::span<const std::uint8_t>(buf_.data(), static_cast<std::size_t>(n)));
}

bool Server::write_to(ClientId id, Client& c) {
  const auto fresh = gateway_.take_output(id);
  c.queue.insert(c.queue.end(), fresh.begin(), fresh.end());
  while (c.sent < c.queue.size()) {
    const long n = send_some(c.socket, c.queue.data() + c.sent, c.queue.size() - c.sent);
    if (n < 0 && would_block()) break;
    if (n <= 0) return false;
    c.sent += static_cast<std::size_t>(n);
  }

  // Free the part that is sent, but not on every call: moving the rest to the
  // front costs time.
  if (c.sent == c.queue.size() || c.sent > c.queue.size() / 2) {
    c.queue.erase(c.queue.begin(), c.queue.begin() + static_cast<std::ptrdiff_t>(c.sent));
    c.sent = 0;
  }
  if (c.queue.size() - c.sent <= cfg_.max_queued) return true;
  if (cfg_.log) std::printf("client %u reads too slowly\n", id);
  return false;
}

// Dropping a client cancels its orders, which creates new market data for the
// others, so repeat until a pass drops nobody.
void Server::write_to_all() {
  std::vector<ClientId> to_drop;
  do {
    to_drop.clear();
    for (auto& [id, c] : clients_) {
      if (!write_to(id, c)) to_drop.push_back(id);
    }
    for (const ClientId id : to_drop) drop(id);
  } while (!to_drop.empty());
}

void Server::drop(ClientId id) {
  close_socket(clients_[id].socket);
  clients_.erase(id);
  gateway_.on_disconnect(id);  // cancels its resting orders
  if (cfg_.log) std::printf("client %u disconnected (%zu connected)\n", id, clients_.size());
}

}  // namespace obe::net
