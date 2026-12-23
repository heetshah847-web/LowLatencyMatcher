#pragma once
#include <array>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ome/contracts/types.hpp"
#include "ome/persist/io.hpp"

// State checkpoint log (P45). A text file: a header naming the format and the
// per-symbol allocation policies, then one "SEQ CHECKSUM" line per checkpoint,
// where SEQ counts journal records applied and CHECKSUM is the 16-digit hex
// state checksum (ome/core/state_digest.hpp) after them.
//
//   ome-state 1 allocation=2:prorata,3:split40
//   1000 9b1c0f3a5e2d4c71
//
// Allocation is in the header because it changes matching but is not in the
// journal: a verifier needs it to replay, and a restart with different
// policies is refused instead of silently diverging.
namespace ome {
using Allocations = std::array<Allocation, kMaxSymbol>;

// "-" when every symbol is FIFO, else e.g. "2:prorata,3:split40".
inline std::string allocation_spec(const Allocations& policies) {
  std::string out;
  for (Symbol s = 1; s <= kMaxSymbol; ++s) {
    const auto& p = policies[s - 1];
    if (p.kind == Allocation::Kind::Fifo) continue;
    if (!out.empty()) out += ',';
    out += std::to_string(s) + ':' +
           (p.kind == Allocation::Kind::ProRata ? std::string("prorata")
                                                 : "split" + std::to_string(p.fifo_percent));
  }
  return out.empty() ? "-" : out;
}

// Inverse of allocation_spec(). Also accepts "" and explicit "N:fifo" items.
// Throws std::invalid_argument on anything else.
inline Allocations parse_allocation_spec(std::string_view spec) {
  Allocations out{};
  if (spec.empty() || spec == "-") return out;
  auto number = [](std::string_view text, const char* what) {
    unsigned value{};
    const auto* end = text.data() + text.size();
    const auto r = std::from_chars(text.data(), end, value);
    if (text.empty() || r.ec != std::errc{} || r.ptr != end)
      throw std::invalid_argument(std::string("allocation: bad ") + what);
    return value;
  };
  for (bool more = true; more;) {
    const auto comma = spec.find(',');
    const auto item = spec.substr(0, comma);
    more = comma != std::string_view::npos;
    spec = more ? spec.substr(comma + 1) : std::string_view{};
    const auto colon = item.find(':');
    if (colon == std::string_view::npos)
      throw std::invalid_argument("allocation: expected SYMBOL:POLICY");
    const auto symbol = number(item.substr(0, colon), "symbol");
    const auto name = item.substr(colon + 1);
    if (symbol < 1 || symbol > kMaxSymbol) throw std::invalid_argument("allocation: bad symbol");
    Allocation policy;
    if (name == "prorata") {
      policy.kind = Allocation::Kind::ProRata;
    } else if (name.starts_with("split")) {
      const auto percent = number(name.substr(5), "split percent");
      if (percent > 100) throw std::invalid_argument("allocation: split percent above 100");
      policy = {Allocation::Kind::Split, static_cast<std::uint8_t>(percent)};
    } else if (name != "fifo") {
      throw std::invalid_argument("allocation: use fifo, prorata or splitNN");
    }
    out[symbol - 1] = policy;
  }
  return out;
}

struct StateRecord {
  std::uint64_t seq{};
  std::uint64_t checksum{};
  bool operator==(const StateRecord&) const = default;
};

inline std::string state_header(const Allocations& policies) {
  return "ome-state 1 allocation=" + allocation_spec(policies);
}
inline std::string state_line(const StateRecord& r) {
  std::array<char, 16> hex{};
  for (int i = 15; i >= 0; --i) hex[15 - i] = "0123456789abcdef"[(r.checksum >> (4 * i)) & 15];
  return std::to_string(r.seq) + ' ' + std::string(hex.data(), hex.size());
}

struct StateLog {
  Allocations allocation{};
  std::vector<StateRecord> records;  // Strictly increasing seq.
};

// Throws std::runtime_error on a malformed header, line or sequence order. A
// missing trailing newline is accepted: the writer may have been killed.
inline StateLog parse_state_log(std::string_view text) {
  StateLog log;
  auto next_line = [&text] {
    const auto nl = text.find('\n');
    auto line = text.substr(0, nl);
    text = nl == std::string_view::npos ? std::string_view{} : text.substr(nl + 1);
    return line;
  };
  constexpr std::string_view prefix = "ome-state 1 allocation=";
  const auto header = next_line();
  if (!header.starts_with(prefix)) throw std::runtime_error("state log: bad header");
  try {
    log.allocation = parse_allocation_spec(header.substr(prefix.size()));
  } catch (const std::invalid_argument& e) {
    throw std::runtime_error(std::string("state log: ") + e.what());
  }
  while (!text.empty()) {
    const auto line = next_line();
    StateRecord r;
    const auto space = line.find(' ');
    const auto seq = line.substr(0, space);
    const auto sum = space == std::string_view::npos ? std::string_view{} : line.substr(space + 1);
    const auto a = std::from_chars(seq.data(), seq.data() + seq.size(), r.seq);
    const auto b = std::from_chars(sum.data(), sum.data() + sum.size(), r.checksum, 16);
    if (seq.empty() || sum.size() != 16 || a.ec != std::errc{} ||
        a.ptr != seq.data() + seq.size() || b.ec != std::errc{} ||
        b.ptr != sum.data() + sum.size())
      throw std::runtime_error("state log: bad record line");
    if (!log.records.empty() && r.seq <= log.records.back().seq)
      throw std::runtime_error("state log: sequence not increasing");
    log.records.push_back(r);
  }
  return log;
}

inline StateLog read_state_log(const std::filesystem::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) throw std::runtime_error("state log: cannot open " + path.string());
  const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  return parse_state_log(text);
}

// Appends checkpoints for one owner (the server holds the journal lock). An
// existing log is reopened: a torn last line from a crash is cut off, like the
// journal's partial tail, and a header with different allocation policies is
// refused because the journal would then replay into a different state.
class StateLogWriter {
 public:
  StateLogWriter(const std::filesystem::path& path, const Allocations& policies) {
    std::string text;
    if (std::ifstream in(path, std::ios::binary); in)
      text.assign(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
    const auto whole = text.rfind('\n');
    text.resize(whole == std::string::npos ? 0 : whole + 1);
    if (text.empty()) {
      text = state_header(policies) + '\n';
      std::filesystem::remove(path);
    } else {
      log_ = parse_state_log(text);
      if (log_.allocation != policies)
        throw std::runtime_error("state log: allocation " + allocation_spec(log_.allocation) +
                                 " was configured when it was written, not " +
                                 allocation_spec(policies));
      std::filesystem::resize_file(path, text.size());
      text.clear();
    }
    file_.emplace(path, O_WRONLY | O_CREAT | O_APPEND);
    if (!text.empty()) write(text);
    log_.allocation = policies;
  }
  // Records only checkpoints past the last one; returns whether it did.
  bool append(const StateRecord& r) {
    if (!log_.records.empty() && r.seq <= log_.records.back().seq) return false;
    write(state_line(r) + '\n');
    log_.records.push_back(r);
    return true;
  }
  [[nodiscard]] const StateLog& log() const { return log_; }

 private:
  void write(const std::string& text) {
    file_->write_all(std::as_bytes(std::span{text.data(), text.size()}));
    file_->sync();
  }
  StateLog log_;
  std::optional<persist_detail::File> file_;
};
}  // namespace ome
