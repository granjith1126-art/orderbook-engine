// test_server.cpp - the TCP server with real sockets on this computer.
#include <gtest/gtest.h>

#include <map>
#include <span>
#include <variant>
#include <vector>

#include "obe/net/server.hpp"

namespace obe::net {
namespace {

// Lets the operating system pick a free port, and says which one it was.
socket_t listen_on_any_port(std::uint16_t& port) {
  const socket_t s = listen_on(0);
  sockaddr_in addr{};
  socklen_t len = sizeof addr;
  EXPECT_EQ(getsockname(s, reinterpret_cast<sockaddr*>(&addr), &len), 0);
  port = ntohs(addr.sin_port);
  return s;
}

class ServerTest : public testing::Test {
 protected:
  socket_t connect_client(Server& server) {
    const std::size_t before = server.client_count();
    const socket_t s = connect_to("127.0.0.1", port_);
    EXPECT_NE(s, kInvalidSocket);
    for (int i = 0; i < 100 && server.client_count() == before; ++i) server.run_once(100);
    EXPECT_EQ(server.client_count(), before + 1);
    return s;
  }

  static void send_message(socket_t s, const Message& m) {
    std::vector<std::uint8_t> bytes;
    encode(m, bytes);
    ASSERT_TRUE(send_all(s, bytes.data(), bytes.size()));
  }

  // Runs the server until `s` has received `count` more Accepted messages. False
  // if they never come.
  bool wait_for_accepted(Server& server, socket_t s, int count = 1) {
    std::vector<std::uint8_t>& in = received_[s];
    std::vector<std::uint8_t> buf(64 * 1024);
    for (int turn = 0; turn < 1000; ++turn) {
      server.run_once(10);
      while (true) {
        fd_set readable;
        FD_ZERO(&readable);
        FD_SET(s, &readable);
        timeval now{};
        if (select(static_cast<int>(s + 1), &readable, nullptr, nullptr, &now) != 1) break;
        const long n = recv_some(s, buf.data(), buf.size());
        if (n <= 0) return false;
        in.insert(in.end(), buf.begin(), buf.begin() + n);
      }
      std::size_t pos = 0;
      while (true) {
        const auto r = decode(std::span<const std::uint8_t>(in).subspan(pos));
        if (r.status != DecodeResult::Status::Ok) break;
        pos += r.consumed;
        count -= std::holds_alternative<Accepted>(r.message);
      }
      in.erase(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(pos));
      if (count <= 0) return true;
    }
    return false;
  }

  NetInit       net_;
  std::uint16_t port_ = 0;
  std::map<socket_t, std::vector<std::uint8_t>> received_;  // not decoded yet
};

TEST_F(ServerTest, AnswersAndCancelsOnDisconnect) {
  Server server(listen_on_any_port(port_));
  const socket_t s = connect_client(server);
  send_message(s, NewLimit{Side::Buy, 1, 100, 5});
  EXPECT_TRUE(wait_for_accepted(server, s));
  EXPECT_EQ(server.gateway().book().order_count(), 1u);

  close_socket(s);
  for (int i = 0; i < 100 && server.client_count() != 0; ++i) server.run_once(100);
  EXPECT_EQ(server.client_count(), 0u);
  EXPECT_EQ(server.gateway().book().order_count(), 0u);
}

// The market data that one client does not read must not stop the server from
// answering the other, and must not be kept without limit either.
TEST_F(ServerTest, AClientThatStopsReadingIsDroppedAndHoldsUpNobody) {
  Server server(listen_on_any_port(port_), ServerConfig{.max_queued = 64 * 1024});
  const socket_t stuck = connect_client(server);
  const socket_t active = connect_client(server);

  send_message(stuck, NewLimit{Side::Buy, 1, 100, 5});
  for (int i = 0; i < 100 && server.gateway().book().order_count() == 0; ++i) server.run_once(100);
  ASSERT_EQ(server.gateway().book().order_count(), 1u);

  // Every pair of requests changes the best ask twice. Sent in batches, because
  // the operating system may buffer several megabytes before anything is stuck.
  std::vector<std::uint8_t> batch;
  for (int i = 0; i < 1000; ++i) {
    encode(NewLimit{Side::Sell, 7, 200, 1}, batch);
    encode(CancelReq{7}, batch);
  }
  int batches = 0;
  for (; batches < 2000 && server.client_count() == 2; ++batches) {
    ASSERT_TRUE(send_all(active, batch.data(), batch.size()));
    ASSERT_TRUE(wait_for_accepted(server, active, 2000)) << "batch " << batches;
  }
  EXPECT_EQ(server.client_count(), 1u) << "still connected after " << batches << " batches";
  EXPECT_EQ(server.gateway().book().order_count(), 0u);  // its order was cancelled

  send_message(active, NewLimit{Side::Buy, 8, 100, 5});
  EXPECT_TRUE(wait_for_accepted(server, active));
  close_socket(stuck);
  close_socket(active);
}

}  // namespace
}  // namespace obe::net
