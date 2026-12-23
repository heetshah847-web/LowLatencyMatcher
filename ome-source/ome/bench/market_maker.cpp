// P39 benchmarks: what the market maker costs per decision and per request,
// and how much the simulation spends on the bot compared with the engine.
#include <benchmark/benchmark.h>

#include <cstdint>
#include <memory>

#include "ome/core/matching_engine.hpp"
#include "ome/sim/simulation.hpp"

namespace ome::sim {
namespace {

// The pure quoting rule: rounding, skew, clamps and sizing.
void BM_Quote(benchmark::State& state) {
  const QuoteConfig c{.half_spread = 2, .size = 10, .limit = 100, .skew = 20};
  std::int64_t position = -100;
  Money fair = money(10000);
  for (auto _ : state) {
    benchmark::DoNotOptimize(quote(c, fair, position, 9990, 10010));
    position = position == 100 ? -100 : position + 1;
    fair += 37;
  }
}
BENCHMARK(BM_Quote);

// One BookUpdate into the aggregate view, with `levels` prices per side.
void BM_ViewUpdate(benchmark::State& state) {
  const auto levels = static_cast<Price>(state.range(0));
  MarketView view(1);
  for (Price p = 0; p < levels; ++p) {
    view.on(BookUpdate{1, Side::Buy, 10000 - p, 10, 0, 0});
    view.on(BookUpdate{1, Side::Sell, 10001 + p, 10, 0, 0});
  }
  std::uint64_t total = 1;
  Price p = 0;
  for (auto _ : state) {
    view.on(BookUpdate{1, Side::Buy, 10000 - p, total, 0, 0});
    benchmark::DoNotOptimize(view.best(Side::Buy));
    p = p + 1 == levels ? 0 : p + 1;
    total = total % 50 + 1;
  }
}
BENCHMARK(BM_ViewUpdate)->ArgName("levels")->Arg(8)->Arg(64)->Arg(512);

struct BotSink {
  MarketMaker* bot;
  template <class T>
  void on(const T& e) {
    bot->on(e);
  }
};

// A decision that moves both quotes: the background touch shifts by one
// tick, then requote() and the engine apply the two modifications.
void BM_RequoteAndModify(benchmark::State& state) {
  MarketMaker bot(1, 99, QuoteConfig{.half_spread = 2, .size = 10, .limit = 100, .skew = 20},
                  {}, OrderId{1} << 40);
  BotSink sink{&bot};
  auto engine = std::make_unique<MatchingEngine<BotSink>>(sink, 1024);
  OrderId next = 1;
  for (Price p = 0; p < 32; ++p) {
    engine->process(NewOrder{next++, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC,
                             9990 - p, 10, 1});
    engine->process(NewOrder{next++, 1, Side::Sell, OrderType::Limit, TimeInForce::GTC,
                             10010 + p, 10, 1});
  }
  for (const auto& r : bot.requote()) engine->process(r);
  // Two background orders that alternately tighten one side, moving fair.
  const OrderId a = next++;
  bool up = true;
  std::uint64_t requests = 0;
  for (auto _ : state) {
    if (up)
      engine->process(NewOrder{a, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 9994, 1, 1});
    else
      engine->process(CancelOrder{a, 1, 1});
    up = !up;
    for (const auto& r : bot.requote()) {
      engine->process(r);
      ++requests;
    }
  }
  state.counters["bot_requests"] =
      benchmark::Counter(static_cast<double>(requests), benchmark::Counter::kAvgIterations);
}
BENCHMARK(BM_RequoteAndModify);

MakerScenario scenario(std::uint32_t requote_every) {
  MakerScenario s;
  s.periods = {{Regime::Balanced, 2000}, {Regime::Selling, 1000}, {Regime::Buying, 1000}};
  s.flow.take_percent = 30;
  s.requote_every = requote_every;
  return s;
}

// The whole simulation per request (background and bot), with the bot
// deciding every `requote` steps.
void BM_Simulate(benchmark::State& state) {
  const auto s = scenario(static_cast<std::uint32_t>(state.range(0)));
  std::uint64_t requests = 0;
  Report last;
  for (auto _ : state) {
    last = simulate(s);
    requests += last.requests;
  }
  state.SetItemsProcessed(static_cast<std::int64_t>(requests));
  const auto& end = last.checkpoints.back();
  state.counters["fills"] = static_cast<double>(end.ledger.fills);
  state.counters["pnl_ticks"] = static_cast<double>(end.ledger.pnl(end.mark)) / kScale;
  state.counters["bot_share"] =
      static_cast<double>(last.counters.news + last.counters.modifies + last.counters.cancels) /
      static_cast<double>(last.requests);
}
BENCHMARK(BM_Simulate)->ArgName("requote")->Arg(1)->Arg(4)->Arg(16)->Unit(benchmark::kMillisecond);

struct FlowSink {
  Flow* flow;
  template <class T>
  void on(const T& e) {
    flow->on(e);
  }
};

// The same background flow without the bot: the engine and flow alone.
void BM_FlowOnly(benchmark::State& state) {
  const auto s = scenario(1);
  std::uint64_t requests = 0;
  for (auto _ : state) {
    Flow flow(s.flow, s.seed);
    FlowSink sink{&flow};
    auto engine = std::make_unique<MatchingEngine<FlowSink>>(sink, s.flow.max_live + 32);
    for (const auto& p : s.periods)
      for (std::uint32_t i = 0; i < p.steps * s.flow.actions; ++i) {
        engine->process(flow.next(p.regime));
        ++requests;
      }
    benchmark::DoNotOptimize(engine->size());
  }
  state.SetItemsProcessed(static_cast<std::int64_t>(requests));
}
BENCHMARK(BM_FlowOnly)->Unit(benchmark::kMillisecond);

}  // namespace
}  // namespace ome::sim
