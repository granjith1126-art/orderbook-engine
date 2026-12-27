// gateway_client.cpp - test client for obe_server.
//
// Usage: obe_client [--host 127.0.0.1] [--port 9000] [--orders N] [--seed S] [--print]
//
// Sends N requests from the random order generator, one at a time, waiting
// for each to be answered (Accepted or Rejected) before sending the next.
// Measures the ROUND-TRIP time of every request: client -> network -> gateway
// -> book -> gateway -> network -> client. It then prints a summary, or every
// message with --print (use a small N for that).
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <type_traits>
#include <variant>
#include <vector>

#include "obe/net/protocol.hpp"
#include "obe/net/socket.hpp"
#include "obe/sim/order_generator.hpp"

using namespace obe;
using namespace obe::net;
using Clock = std::chrono::steady_clock;

namespace {

void print(const Message& m) {
  std::visit(
      [](const auto& x) {
        using T = std::decay_t<decltype(x)>;
        if constexpr (std::is_same_v<T, Accepted>) std::printf("  ACCEPTED  #%llu\n", (unsigned long long)x.id);
        else if constexpr (std::is_same_v<T, Rejected>)
          std::printf("  REJECTED  #%llu %s\n", (unsigned long long)x.id, std::string(to_string(x.reason)).c_str());
        else if constexpr (std::is_same_v<T, Rested>)
          std::printf("  RESTED    #%llu %lld @ %lld\n", (unsigned long long)x.id, (long long)x.qty, (long long)x.price);
        else if constexpr (std::is_same_v<T, Fill>)
          std::printf("  FILL      #%llu %s %lld @ %lld (%s)\n", (unsigned long long)x.id,
                      std::string(to_string(x.side)).c_str(), (long long)x.qty, (long long)x.price,
                      x.is_maker ? "maker" : "taker");
        else if constexpr (std::is_same_v<T, Cancelled>)
          std::printf("  CANCELLED #%llu %lld left\n", (unsigned long long)x.id, (long long)x.qty);
        else if constexpr (std::is_same_v<T, StopTriggered>)
          std::printf("  TRIGGERED #%llu\n", (unsigned long long)x.id);
        else if constexpr (std::is_same_v<T, TopOfBookMsg>)
          std::printf("  MD TOP    bid %lld @ %lld | ask %lld @ %lld\n", (long long)x.bid_qty, (long long)x.bid_price,
                      (long long)x.ask_qty, (long long)x.ask_price);
        else if constexpr (std::is_same_v<T, TradePrint>)
          std::printf("  MD TRADE  %lld @ %lld\n", (long long)x.qty, (long long)x.price);
      },
      m);
}

Message to_message(const sim::Command& c) {
  switch (c.type) {
    case sim::CommandType::AddLimit:     return NewLimit{c.side, c.id, c.price, c.qty};
    case sim::CommandType::AddMarket:    return NewMarket{c.side, c.id, c.qty};
    case sim::CommandType::Cancel:       return CancelReq{c.id};
    case sim::CommandType::Modify:       return ModifyReq{c.id, c.price, c.qty};
    case sim::CommandType::AddIceberg:   return NewIceberg{c.side, c.id, c.price, c.qty, c.extra};
    case sim::CommandType::AddStop:
    case sim::CommandType::AddStopLimit: return NewStop{c.side, c.id, c.extra, c.price, c.qty};
  }
  return CancelReq{c.id};
}

}  // namespace

int main(int argc, char** argv) {
  std::string host = "127.0.0.1";
  std::uint16_t port = 9000;
  std::size_t orders = 10'000;
  std::uint64_t seed = 1;
  bool verbose = false;
  for (int i = 1; i < argc; ++i) {
    auto next = [&] { return i + 1 < argc ? argv[++i] : ""; };
    if (!std::strcmp(argv[i], "--host")) host = next();
    else if (!std::strcmp(argv[i], "--port")) port = static_cast<std::uint16_t>(std::atoi(next()));
    else if (!std::strcmp(argv[i], "--orders")) orders = std::strtoull(next(), nullptr, 10);
    else if (!std::strcmp(argv[i], "--seed")) seed = std::strtoull(next(), nullptr, 10);
    else if (!std::strcmp(argv[i], "--print")) verbose = true;
  }

  [[maybe_unused]] NetInit net;  // starts Winsock on Windows; does nothing elsewhere
  socket_t s = connect_to(host, port);
  if (s == kInvalidSocket) {
    std::fprintf(stderr, "could not connect to %s:%u (is obe_server running?)\n", host.c_str(), port);
    return 1;
  }

  sim::OrderGenerator gen({.seed = seed});
  std::vector<std::uint8_t> in;
  std::vector<std::uint8_t> buf(64 * 1024);
  std::vector<std::int64_t> rtt_ns;
  rtt_ns.reserve(orders);
  std::size_t counts[32] = {};

  for (std::size_t n = 0; n < orders; ++n) {
    const sim::Command cmd = gen.next();
    std::vector<std::uint8_t> out;
    encode(to_message(cmd), out);
    if (verbose) std::printf("SEND request for #%llu\n", (unsigned long long)cmd.id);

    const auto t0 = Clock::now();
    if (!send_all(s, out.data(), out.size())) return 1;

    // Read until this request's Accepted/Rejected arrives. Other messages
    // (fills, market data) are counted on the way.
    bool answered = false;
    while (!answered) {
      std::size_t pos = 0;
      while (true) {
        const auto r = decode(std::span<const std::uint8_t>(in).subspan(pos));
        if (r.status != DecodeResult::Status::Ok) break;
        pos += r.consumed;
        ++counts[r.message.index()];
        if (verbose) print(r.message);
        if (std::holds_alternative<Accepted>(r.message) || std::holds_alternative<Rejected>(r.message)) {
          answered = true;
        }
      }
      in.erase(in.begin(), in.begin() + static_cast<std::ptrdiff_t>(pos));
      if (answered) break;
      const long got = recv_some(s, buf.data(), buf.size());
      if (got <= 0) {
        std::fprintf(stderr, "server closed the connection\n");
        return 1;
      }
      in.insert(in.end(), buf.begin(), buf.begin() + got);
    }
    rtt_ns.push_back(std::chrono::duration_cast<std::chrono::nanoseconds>(Clock::now() - t0).count());
  }
  close_socket(s);

  std::sort(rtt_ns.begin(), rtt_ns.end());
  auto us = [&](double p) {  // percentile p, in microseconds
    const auto i = static_cast<std::size_t>(p / 100 * static_cast<double>(rtt_ns.size()));
    return static_cast<double>(rtt_ns[std::min(rtt_ns.size() - 1, i)]) / 1e3;
  };
  std::printf("\nsent %zu requests\n", orders);
  std::printf("received: %zu accepted, %zu rejected, %zu rested, %zu fills, %zu cancelled, "
              "%zu top-of-book updates, %zu trade prints\n",
              counts[4], counts[5], counts[6], counts[7], counts[8], counts[9], counts[10]);
  std::printf("round-trip latency (us): p50 %.1f  p90 %.1f  p99 %.1f  max %.1f\n", us(50), us(90), us(99), us(100));
  return 0;
}
