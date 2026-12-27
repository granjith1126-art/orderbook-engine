// net/socket.hpp - the smallest possible portable TCP socket wrapper.
//
// Windows (Winsock) and Linux/macOS (BSD sockets) have almost the same API
// with different names. This header hides the differences so the server and
// client programs read the same on both.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>
#include <cerrno>
#endif

namespace obe::net {

#ifdef _WIN32
using socket_t = SOCKET;
inline constexpr socket_t kInvalidSocket = INVALID_SOCKET;
inline void close_socket(socket_t s) { closesocket(s); }
// Winsock must be started once per program.
struct NetInit {
  NetInit() { WSADATA d; WSAStartup(MAKEWORD(2, 2), &d); }
  ~NetInit() { WSACleanup(); }
};
#else
using socket_t = int;
inline constexpr socket_t kInvalidSocket = -1;
inline void close_socket(socket_t s) { ::close(s); }
struct NetInit {};
#endif

// Turn off Nagle's algorithm: send small messages immediately instead of
// waiting to batch them. Essential for low latency.
inline void set_no_delay(socket_t s) {
  int one = 1;
  setsockopt(s, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof one);
}

// On Linux/macOS, writing to a connection the peer has closed kills the whole
// process with SIGPIPE by default. One rude client must not stop the exchange,
// so ask for an ordinary error instead. Linux: a flag on every send().
// macOS: a socket option. Windows never sends the signal.
#ifdef MSG_NOSIGNAL
inline constexpr int kSendFlags = MSG_NOSIGNAL;
#else
inline constexpr int kSendFlags = 0;
#endif
inline void set_no_sigpipe([[maybe_unused]] socket_t s) {
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof one);
#endif
}

// select() can only watch FD_SETSIZE sockets; going past that corrupts memory.
inline bool fits_in_select([[maybe_unused]] socket_t s, [[maybe_unused]] std::size_t already_watched) {
#ifdef _WIN32
  return already_watched < FD_SETSIZE;  // Windows limits how many
#else
  return s < FD_SETSIZE;  // elsewhere the limit is on the descriptor's value
#endif
}

// send() and recv() on this socket return at once instead of waiting. When they
// could not do anything, they fail and would_block() is true.
inline bool set_non_blocking(socket_t s) {
#ifdef _WIN32
  u_long on = 1;
  return ioctlsocket(s, FIONBIO, &on) == 0;
#else
  const int flags = fcntl(s, F_GETFL, 0);
  return flags != -1 && fcntl(s, F_SETFL, flags | O_NONBLOCK) != -1;
#endif
}
inline bool would_block() {
#ifdef _WIN32
  return WSAGetLastError() == WSAEWOULDBLOCK;
#else
  return errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR;
#endif
}

// Listening socket on `port`, or kInvalidSocket on failure. By default only
// programs on this computer can connect; `any_address` opens it to the network.
inline socket_t listen_on(std::uint16_t port, bool any_address = false) {
  socket_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kInvalidSocket) return s;
  int one = 1;
  setsockopt(s, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&one), sizeof one);
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(any_address ? INADDR_ANY : INADDR_LOOPBACK);
  addr.sin_port = htons(port);
  if (bind(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0 || listen(s, 16) != 0) {
    close_socket(s);
    return kInvalidSocket;
  }
  return s;
}

// Connected socket to host:port (host is a dotted IPv4 address), or kInvalidSocket.
inline socket_t connect_to(const std::string& host, std::uint16_t port) {
  socket_t s = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (s == kInvalidSocket) return s;
  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_port = htons(port);
  if (inet_pton(AF_INET, host.c_str(), &addr.sin_addr) != 1 ||
      connect(s, reinterpret_cast<sockaddr*>(&addr), sizeof addr) != 0) {
    close_socket(s);
    return kInvalidSocket;
  }
  set_no_delay(s);
  set_no_sigpipe(s);
  return s;
}

// Send up to `len` bytes. Returns how many were sent, or <0 on error.
inline long send_some(socket_t s, const std::uint8_t* data, std::size_t len) {
  constexpr std::size_t kMax = 1 << 20;  // Windows takes the length as an int
  if (len > kMax) len = kMax;
#ifdef _WIN32
  return send(s, reinterpret_cast<const char*>(data), static_cast<int>(len), kSendFlags);
#else
  return static_cast<long>(send(s, data, len, kSendFlags));
#endif
}

// Send all bytes, waiting as long as needed (blocking sockets only). False on error.
inline bool send_all(socket_t s, const std::uint8_t* data, std::size_t len) {
  while (len > 0) {
    const long n = send_some(s, data, len);
    if (n <= 0) return false;
    data += n;
    len -= static_cast<std::size_t>(n);
  }
  return true;
}

// Receive up to `cap` bytes. Returns bytes read, 0 if the peer closed, <0 on error.
inline long recv_some(socket_t s, std::uint8_t* buf, std::size_t cap) {
  return static_cast<long>(recv(s, reinterpret_cast<char*>(buf), static_cast<int>(cap), 0));
}

}  // namespace obe::net
