#pragma once
#include <algorithm>
#include <cstdint>
#include <memory>
#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/sim/flow.hpp"
#include "ome/sim/market_maker.hpp"

namespace ome::sim {

struct Period {
  Regime regime = Regime::Balanced;
  std::uint32_t steps = 0;
  bool operator==(const Period&) const = default;
};

struct MakerScenario {
  std::vector<Period> periods;
  FlowConfig flow;
  QuoteConfig quote;
  Fees fees;
  Account bot = 99;
  OrderId bot_first_id = OrderId{1} << 40;  // Far above the flow's ids.
  std::uint32_t requote_every = 1;          // Steps between bot decisions.
  std::uint64_t seed = 42;
};
inline bool valid(const MakerScenario& s) {
  return valid(s.flow) && valid(s.quote) && s.requote_every > 0 && (s.bot < s.flow.first_account || s.bot - s.flow.first_account >= s.flow.accounts) &&
         s.bot_first_id > s.flow.first_id && !s.periods.empty() &&
         std::all_of(s.periods.begin(), s.periods.end(), [](auto& p) { return p.steps > 0; });
}

// The bot's state at the end of one period. Ledger values are cumulative
// from the start of the run; subtract the previous checkpoint for one period.
struct Checkpoint {
  Period period;
  std::uint64_t requests = 0;  // Requests submitted so far, all traders.
  Ledger ledger;
  Money mark = 0;
  std::int64_t min_position = 0, max_position = 0;  // Within the period, any event.
  Price fundamental = 0;
  bool operator==(const Checkpoint&) const = default;
};
struct Report {
  std::vector<Checkpoint> checkpoints;
  MarketMaker::Counters counters;
  Flow::Counters flow;
  std::uint64_t requests = 0, events = 0, rejects = 0;
  std::int64_t worst_long = 0, worst_short = 0;  // Over every event.
  bool book_valid = true;
  bool operator==(const Report&) const = default;
};

namespace detail {
struct SimulationSink {
  Flow* flow;
  MarketMaker* bot;
  Report* report;
  Checkpoint* period = nullptr;
  template <class T>
  void on(const T& e) {
    ++report->events;
    if constexpr (std::is_same_v<T, Rejected>) ++report->rejects;
    flow->on(e);
    bot->on(e);
    report->worst_long = std::max(report->worst_long, bot->worst_long());
    report->worst_short = std::min(report->worst_short, bot->worst_short());
    if (period) {
      period->min_position = std::min(period->min_position, bot->ledger().position);
      period->max_position = std::max(period->max_position, bot->ledger().position);
    }
  }
};
}  // namespace detail

// Runs a scenario in process: background flow and the market maker share one
// engine. Each step is `flow.actions` background requests, then (every
// `requote_every` steps) the bot's requote. Every request is passed to
// `record` before it is processed, so a recorded stream replays the run.
// At the end the bot withdraws its quotes.
template <class Record>
Report simulate(const MakerScenario& s, Record&& record) {
  Report report;
  Flow flow(s.flow, s.seed);
  MarketMaker bot(s.flow.symbol, s.bot, s.quote, s.fees, s.bot_first_id);
  detail::SimulationSink sink{&flow, &bot, &report, nullptr};
  const auto capacity = s.flow.max_live + 2 * kMaxSymbol;
  auto engine = std::make_unique<MatchingEngine<detail::SimulationSink>>(sink, capacity);
  const auto submit = [&](const Request& r) {
    record(r);
    ++report.requests;
    engine->process(r);
  };
  std::uint64_t step = 0;
  for (const auto& period : s.periods) {
    Checkpoint c;
    c.period = period;
    c.min_position = c.max_position = bot.ledger().position;
    sink.period = &c;
    for (std::uint32_t i = 0; i < period.steps; ++i, ++step) {
      for (std::uint32_t a = 0; a < s.flow.actions; ++a) submit(flow.next(period.regime));
      if (step % s.requote_every == 0)
        for (const auto& r : bot.requote()) submit(r);
    }
    c.requests = report.requests;
    c.ledger = bot.ledger();
    c.mark = bot.mark();
    c.fundamental = flow.fundamental();
    report.checkpoints.push_back(c);
    sink.period = nullptr;
  }
  for (const auto& r : bot.withdraw()) submit(r);
  report.counters = bot.counters();
  report.flow = flow.counters();
  report.book_valid = engine->valid();
  return report;
}
inline Report simulate(const MakerScenario& s) {
  return simulate(s, [](const Request&) {});
}

}  // namespace ome::sim
