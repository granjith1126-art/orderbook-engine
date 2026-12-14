// live_view.cpp - a live, auto-refreshing view of the order book in the
// terminal, for demos.
//
// It feeds the realistic random order stream into the v4 book at a chosen
// rate and redraws the screen a few times per second: the top 10 price levels
// on each side, the most recent trades, and running statistics.
//
// Usage: obe_live [--rate ORDERS_PER_SEC] [--seconds N] [--seed S]
//   --rate 0 means "as fast as possible" (the screen still refreshes 10x/sec).
//
// The screen is drawn with ANSI escape codes (move cursor, colours), which
// work in Linux/macOS terminals and in Windows Terminal / modern consoles.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <string>
#include <thread>

#include "obe/events.hpp"
#include "obe/sim/order_generator.hpp"
#include "obe/v4/order_book.hpp"

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace {

constexpr std::size_t kPrefill = 5'000;  // orders sent before the clock starts

using Clock = std::chrono::steady_clock;
using obe::Price;
using obe::Qty;
using obe::Side;

// ANSI escape sequences.
constexpr const char* kClearScreen = "\x1b[2J";
constexpr const char* kHome        = "\x1b[H";
constexpr const char* kHideCursor  = "\x1b[?25l";
constexpr const char* kShowCursor  = "\x1b[?25h";
constexpr const char* kGreen       = "\x1b[32m";
constexpr const char* kRed         = "\x1b[31m";
constexpr const char* kBold        = "\x1b[1m";
constexpr const char* kDim         = "\x1b[2m";
constexpr const char* kReset       = "\x1b[0m";
constexpr const char* kClearLine   = "\x1b[K";

void enable_ansi() {
#ifdef _WIN32
  // Windows consoles need "virtual terminal processing" switched on.
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD mode = 0;
  if (GetConsoleMode(out, &mode)) SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
#endif
}

std::string rupees(Price paise) {
  char buf[32];
  std::snprintf(buf, sizeof buf, "%lld.%02lld", static_cast<long long>(paise / 100),
                static_cast<long long>(paise % 100));
  return buf;
}

// Collects what the screen needs. `final` lets the compiler inline the calls.
class LiveListener final : public obe::EventListener {
 public:
  void on_trade(const obe::Trade& t) override {
    ++trades;
    volume += t.qty;
    recent.push_front(t);
    if (recent.size() > 8) recent.pop_back();
  }
  void on_rejected(obe::OrderId, obe::RejectReason) override { ++rejects; }

  std::size_t           trades = 0;
  Qty                   volume = 0;
  std::size_t           rejects = 0;
  std::deque<obe::Trade> recent;  // newest first
};

struct Options {
  double        rate = 2000;  // orders per second
  double        seconds = 0;  // 0 = run until Ctrl+C
  std::uint64_t seed = 42;
};

Options parse(int argc, char** argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    auto next = [&] { return i + 1 < argc ? argv[++i] : "0"; };
    if (!std::strcmp(argv[i], "--rate")) o.rate = std::atof(next());
    else if (!std::strcmp(argv[i], "--seconds")) o.seconds = std::atof(next());
    else if (!std::strcmp(argv[i], "--seed")) o.seed = std::strtoull(next(), nullptr, 10);
    else {
      std::printf("usage: %s [--rate ORDERS_PER_SEC] [--seconds N] [--seed S]\n", argv[0]);
      std::exit(0);
    }
  }
  return o;
}

template <class Book>
void draw(const Book& book, const LiveListener& ev, std::size_t requests, double elapsed) {
  constexpr std::size_t kLevels = 10;
  const auto asks = book.depth(Side::Sell, kLevels);
  const auto bids = book.depth(Side::Buy, kLevels);

  std::string s = kHome;
  char line[160];
  auto add = [&](const char* text) { s += text; s += kClearLine; s += '\n'; };

  std::snprintf(line, sizeof line, "%sORDER BOOK  (v4 engine, simulated stock)%s", kBold, kReset);
  add(line);
  std::snprintf(line, sizeof line, "%srequests %zu | trades %zu | volume %lld | resting orders %zu | %.0f req/s%s",
                kDim, requests, ev.trades, static_cast<long long>(ev.volume), book.order_count(),
                elapsed > 0.05 ? static_cast<double>(requests - kPrefill) / elapsed : 0.0, kReset);
  add(line);
  add("");
  add("        BID QTY      PRICE      ASK QTY");
  add("     -----------------------------------");

  // Asks: worst (highest) at the top, best just above the spread.
  for (std::size_t row = 0; row < kLevels; ++row) {
    const std::size_t i = kLevels - 1 - row;
    if (i < asks.size()) {
      std::snprintf(line, sizeof line, "                 %s%9s   %9lld%s", kRed, rupees(asks[i].price).c_str(),
                    static_cast<long long>(asks[i].total_qty), kReset);
      add(line);
    } else {
      add("");
    }
  }

  const auto tob = book.top_of_book();
  if (tob.bid_qty && tob.ask_qty) {
    std::snprintf(line, sizeof line, "     %s----- spread %s -----%s", kDim, rupees(tob.ask_price - tob.bid_price).c_str(),
                  kReset);
  } else {
    std::snprintf(line, sizeof line, "     %s----- one side empty -----%s", kDim, kReset);
  }
  add(line);

  for (std::size_t i = 0; i < kLevels; ++i) {
    if (i < bids.size()) {
      std::snprintf(line, sizeof line, "     %s%9lld   %9s%s", kGreen, static_cast<long long>(bids[i].total_qty),
                    rupees(bids[i].price).c_str(), kReset);
      add(line);
    } else {
      add("");
    }
  }

  add("");
  add("RECENT TRADES (newest first)");
  for (std::size_t i = 0; i < 8; ++i) {
    if (i < ev.recent.size()) {
      const auto& t = ev.recent[i];
      std::snprintf(line, sizeof line, "  %s%-4s%s %6lld @ %s", t.taker_side == Side::Buy ? kGreen : kRed,
                    t.taker_side == Side::Buy ? "BUY" : "SELL", kReset, static_cast<long long>(t.qty),
                    rupees(t.price).c_str());
      add(line);
    } else {
      add("");
    }
  }
  add("");
  add("Ctrl+C to quit");
  std::fwrite(s.data(), 1, s.size(), stdout);
  std::fflush(stdout);
}

}  // namespace

int main(int argc, char** argv) {
  const Options opt = parse(argc, argv);
  enable_ansi();
  std::printf("%s%s", kClearScreen, kHideCursor);

  LiveListener events;
  obe::v4::BasicOrderBook<LiveListener> book{events};
  obe::sim::OrderGenerator gen({.seed = opt.seed});

  // Pre-fill the book so the first frame is not empty.
  for (std::size_t i = 0; i < kPrefill; ++i) obe::sim::apply(book, gen.next());
  std::size_t requests = kPrefill;

  const auto start = Clock::now();
  auto next_frame = start;
  const auto frame_every = std::chrono::milliseconds(100);

  while (true) {
    const auto now = Clock::now();
    const double elapsed = std::chrono::duration<double>(now - start).count();
    if (opt.seconds > 0 && elapsed >= opt.seconds) break;

    // How many requests should have been sent by now at the chosen rate?
    const auto target = opt.rate > 0 ? static_cast<std::size_t>(elapsed * opt.rate) + kPrefill : requests + 10'000;
    while (requests < target) {
      obe::sim::apply(book, gen.next());
      ++requests;
    }

    if (now >= next_frame) {
      draw(book, events, requests, elapsed);
      next_frame = now + frame_every;
    }
    if (opt.rate > 0) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }

  draw(book, events, requests, opt.seconds);
  std::printf("%s\n", kShowCursor);
  return 0;
}
