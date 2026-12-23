#pragma once
#include <algorithm>
#include <cstdint>
#include <format>
#include <string>
#include <vector>

#include "ome/sim/replay.hpp"
#include "ome/sim/simulation.hpp"

namespace ome::sim {

// One line of a profit-and-loss table: the account at the end of a period.
// Ledger values are cumulative; the table prints each row's change from the
// row before, except position, which is the level at the end of the row.
struct Row {
  std::string label;
  std::uint64_t requests = 0;
  Ledger ledger;
  Money mark = 0;
  std::int64_t min_position = 0, max_position = 0;
  bool operator==(const Row&) const = default;
};

inline std::vector<Row> rows(const Report& r) {
  std::vector<Row> out;
  for (const auto& c : r.checkpoints)
    out.push_back({std::string(name(c.period.regime)), c.requests, c.ledger, c.mark,
                   c.min_position, c.max_position});
  return out;
}
// Replay points carry no regime; label them by request count, or with
// `labels` when the caller knows the periods.
inline std::vector<Row> rows(const ReplayResult& r, const std::vector<std::string>& labels = {}) {
  std::vector<Row> out;
  for (std::size_t i = 0; i < r.points.size(); ++i) {
    const auto& p = r.points[i];
    auto label = i < labels.size() ? labels[i] : std::format("to {}", p.requests);
    out.push_back({std::move(label), p.requests, p.ledger, p.mark, p.min_position,
                   p.max_position});
  }
  return out;
}

// Money as ticks with two decimals, e.g. -12.50.
inline std::string format_money(Money m) {
  const auto magnitude = m < 0 ? -static_cast<std::uint64_t>(m) : static_cast<std::uint64_t>(m);
  return std::format("{}{}.{:02}", m < 0 ? "-" : "", magnitude / kScale, magnitude % kScale);
}

// A fixed-width table, one row per period plus a total. Spread, fees and P&L
// are in ticks x units; P&L is marked to market at the end of each row.
inline std::string format_table(const std::vector<Row>& rows) {
  std::string out = std::format("{:<10} {:>8} {:>6} {:>7} {:>7} {:>6} {:>13} {:>10} {:>9} {:>11} {:>11} {:>9}\n",
                                "period", "requests", "fills", "bought", "sold", "inv",
                                "inv range", "spread", "fees", "pnl", "cum pnl", "1-sided");
  Ledger prev;
  Money prev_pnl = 0;
  std::uint64_t prev_requests = 0;
  const auto line = [&](const std::string& label, std::uint64_t requests, const Ledger& l,
                        Money pnl, std::int64_t lo, std::int64_t hi, const Ledger& base,
                        Money base_pnl, std::uint64_t base_requests) {
    out += std::format("{:<10} {:>8} {:>6} {:>7} {:>7} {:>6} {:>13} {:>10} {:>9} {:>11} {:>11} {:>9}\n",
                       label, requests - base_requests, l.fills - base.fills,
                       l.bought - base.bought, l.sold - base.sold, l.position,
                       std::format("[{},{}]", lo, hi), format_money(l.spread - base.spread),
                       format_money(l.fees - base.fees), format_money(pnl - base_pnl),
                       format_money(pnl), l.one_sided - base.one_sided);
  };
  std::int64_t lo = 0, hi = 0;
  for (const auto& r : rows) {
    const auto pnl = r.ledger.pnl(r.mark);
    line(r.label, r.requests, r.ledger, pnl, r.min_position, r.max_position, prev, prev_pnl,
         prev_requests);
    lo = std::min(lo, r.min_position);
    hi = std::max(hi, r.max_position);
    prev = r.ledger;
    prev_pnl = pnl;
    prev_requests = r.requests;
  }
  if (!rows.empty()) {
    const auto& last = rows.back();
    line("total", last.requests, last.ledger, last.ledger.pnl(last.mark), lo, hi, Ledger{}, 0,
         0);
  }
  return out;
}

}  // namespace ome::sim
