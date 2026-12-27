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
// The server itself is in net/server.hpp.
#include <cstdio>
#include <cstdlib>
#include <cstring>

#include "obe/net/server.hpp"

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

  Server server(listener, {.stp = stp, .log = true});
  while (server.run_once()) {}
  return 0;
}
