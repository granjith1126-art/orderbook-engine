// sim/order_csv.cpp - see the header for the format.
#include "obe/sim/order_csv.hpp"

#include <array>
#include <charconv>
#include <istream>
#include <ostream>

namespace obe::sim {
namespace {

// In the order of enum CommandType.
constexpr std::array<std::string_view, 7> kTypeNames = {"LIMIT",   "MARKET", "CANCEL",    "MODIFY",
                                                        "ICEBERG", "STOP",   "STOP_LIMIT"};

// The whole field must be a number: "12x" and "" are errors.
template <class T>
bool parse_number(std::string_view s, T& out) {
  const auto [end, error] = std::from_chars(s.data(), s.data() + s.size(), out);
  return error == std::errc{} && end == s.data() + s.size();
}

}  // namespace

std::string to_csv(const Command& c) {
  std::string line(kTypeNames[static_cast<std::size_t>(c.type)]);
  line += ',' + std::to_string(c.id) + ',';
  line += to_string(c.side);
  line += ',' + std::to_string(c.price) + ',' + std::to_string(c.qty);
  if (c.extra != 0 || c.owner != kNoOwner) line += ',' + std::to_string(c.extra) + ',' + std::to_string(c.owner);
  return line;
}

std::optional<Command> parse_csv(std::string_view line) {
  if (!line.empty() && line.back() == '\r') line.remove_suffix(1);  // Windows line ending

  // 5 fields, or 7 with the optional ones.
  std::array<std::string_view, 7> field;
  std::size_t count = 0;
  while (true) {
    if (count == field.size()) return std::nullopt;  // too many
    const std::size_t comma = line.find(',');
    field[count++] = line.substr(0, comma);
    if (comma == std::string_view::npos) break;
    line.remove_prefix(comma + 1);
  }
  if (count != 5 && count != 7) return std::nullopt;

  Command c{};
  std::size_t type = 0;
  while (type < kTypeNames.size() && kTypeNames[type] != field[0]) ++type;
  if (type == kTypeNames.size()) return std::nullopt;
  c.type = static_cast<CommandType>(type);

  if (field[2] == to_string(Side::Buy)) c.side = Side::Buy;
  else if (field[2] == to_string(Side::Sell)) c.side = Side::Sell;
  else return std::nullopt;

  if (!parse_number(field[1], c.id) || !parse_number(field[3], c.price) || !parse_number(field[4], c.qty)) {
    return std::nullopt;
  }
  if (count == 7 && (!parse_number(field[5], c.extra) || !parse_number(field[6], c.owner))) return std::nullopt;
  return c;
}

void write_orders(std::ostream& out, const std::vector<Command>& cmds) {
  out << kOrderCsvHeader << '\n';
  for (const Command& c : cmds) out << to_csv(c) << '\n';
}

std::optional<std::vector<Command>> read_orders(std::istream& in, std::size_t& bad_line) {
  std::vector<Command> cmds;
  std::string line;
  for (std::size_t number = 1; std::getline(in, line); ++number) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.empty() || (number == 1 && line.starts_with(kOrderCsvHeader))) continue;
    const auto c = parse_csv(line);
    if (!c) {
      bad_line = number;
      return std::nullopt;
    }
    cmds.push_back(*c);
  }
  return cmds;
}

}  // namespace obe::sim
