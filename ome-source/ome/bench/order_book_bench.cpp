#include <benchmark/benchmark.h>

#include "bench/workload.hpp"

namespace {
using namespace ome;
using namespace ome::bench;

NewOrder bid(OrderId id, Price p) {
  return {id, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, p, 1};
}

void BM_AddRestingOrder(benchmark::State& state) {
  Workload w;
  while (state.KeepRunningBatch(1024)) {
    for (OrderId id = 1; id <= 1024; ++id) w.run(bid(id, 1000 - static_cast<Price>(id % 100)));
    benchmark::ClobberMemory();
    state.PauseTiming();
    for (OrderId id = 1; id <= 1024; ++id) w.run(CancelOrder{id, 1});
    state.ResumeTiming();
  }
}
BENCHMARK(BM_AddRestingOrder);

void BM_CancelOrder(benchmark::State& state) {
  Workload w;
  while (state.KeepRunningBatch(1024)) {
    state.PauseTiming();
    for (OrderId id = 1; id <= 1024; ++id) w.run(bid(id, 1000 - static_cast<Price>(id % 100)));
    state.ResumeTiming();
    for (OrderId id = 1; id <= 1024; ++id) w.run(CancelOrder{id, 1});
    benchmark::ClobberMemory();
  }
}
BENCHMARK(BM_CancelOrder);

void sweep(benchmark::State& state, Quantity depth) {
  Workload w;
  const NewOrder sell{20000, 1, Side::Sell, OrderType::Market, TimeInForce::IOC, 0, depth};
  // Give each market order a disjoint run of depth one-lot price levels.
  while (state.KeepRunningBatch(128)) {
    state.PauseTiming();
    for (OrderId id = 1; id <= depth * 128; ++id)
      w.run(bid(id, 10000 - static_cast<Price>(id)));
    state.ResumeTiming();
    for (int i = 0; i < 128; ++i) w.run(sell);
    benchmark::ClobberMemory();
  }
}
void BM_MatchSingleLevel(benchmark::State& state) { sweep(state, 1); }
BENCHMARK(BM_MatchSingleLevel);
void BM_SweepLevels(benchmark::State& state) { sweep(state, state.range(0)); }
BENCHMARK(BM_SweepLevels)->RangeMultiplier(2)->Range(1, 64);

void BM_MixedFlow(benchmark::State& state) {
  Workload w;
  const auto requests = flow();
  while (state.KeepRunningBatch(requests.size())) {
    for (const auto& request : requests) w.run(request);
    benchmark::ClobberMemory();
  }
}
BENCHMARK(BM_MixedFlow);

// P14: market orders for half a level of `makers` equal 10-lot orders, so
// FIFO fills half the queue while pro-rata touches every maker.
void share(benchmark::State& state, Allocation policy) {
  Workload w;
  if (!w.engine.set_allocation(1, policy)) state.SkipWithError("bad policy");
  const auto makers = static_cast<Quantity>(state.range(0));
  const NewOrder taker{OrderId{1} << 62, 1,        Side::Buy, OrderType::Market,
                       TimeInForce::IOC, Price{0}, makers * 5};
  OrderId id = 0;
  while (state.KeepRunningBatch(64)) {
    state.PauseTiming();
    for (Price level = 0; level < 32; ++level)
      for (Quantity m = 0; m < makers; ++m)
        w.run(NewOrder{++id, 1, Side::Sell, OrderType::Limit, TimeInForce::GTC, 100 + level,
                       10});
    state.ResumeTiming();
    for (int i = 0; i < 64; ++i) w.run(taker);
    benchmark::ClobberMemory();
  }
}
void BM_ShareFifo(benchmark::State& state) { share(state, {}); }
void BM_ShareProRata(benchmark::State& state) { share(state, {Allocation::Kind::ProRata, 0}); }
BENCHMARK(BM_ShareFifo)->Arg(4)->Arg(16)->Arg(64);
BENCHMARK(BM_ShareProRata)->Arg(4)->Arg(16)->Arg(64);
}  // namespace

// P15: the same 2N crossing limit orders (bids 100-131, asks 90-121) either
// match on arrival or rest in a call phase and uncross at one price. Time is
// per order entered; the auction variant includes its uncross.
NewOrder crossing(OrderId id, Quantity n) {
  const auto i = static_cast<Price>((id - 1) % n);
  if (id <= n)
    return {id, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100 + i % 32,
            static_cast<Quantity>(1 + i % 7)};
  return {id, 1, Side::Sell, OrderType::Limit, TimeInForce::GTC, 90 + (i * 7) % 32,
          static_cast<Quantity>(1 + (i * 3) % 5)};
}
void clear(Workload& w) {
  for (const auto& r : w.engine.snapshot()) w.run(CancelOrder{r.order.id, 1});
}
void call(benchmark::State& state, bool auction) {
  Workload w;
  const auto n = static_cast<Quantity>(state.range(0));
  auto once = [&](auto&& each) {
    if (auction) each(SetPhase{1, Phase::Auction, 0});
    for (OrderId id = 1; id <= 2 * n; ++id) each(crossing(id, n));
    if (auction) each(SetPhase{1, Phase::Continuous, 110});
  };
  // Untimed pass: how many fills and events one batch produces.
  double fills = 0, events = 0;
  once([&](const Request& r) {
    w.run(r);
    for (const auto& e : w.sink.events) fills += std::holds_alternative<Fill>(e);
    events += static_cast<double>(w.sink.events.size());
  });
  clear(w);
  state.counters["fills"] = fills;
  state.counters["events"] = events;
  while (state.KeepRunningBatch(2 * n)) {
    once([&](const Request& r) { w.run(r); });
    benchmark::ClobberMemory();
    state.PauseTiming();
    clear(w);
    state.ResumeTiming();
  }
}
void BM_EnterContinuous(benchmark::State& state) { call(state, false); }
void BM_EnterAuction(benchmark::State& state) { call(state, true); }
BENCHMARK(BM_EnterContinuous)->Arg(64)->Arg(512)->Arg(4096);
BENCHMARK(BM_EnterAuction)->Arg(64)->Arg(512)->Arg(4096);

// The indicative price on a crossed call book of 2N orders, which a venue
// publishes repeatedly during the call. Time is per query.
void BM_Indicative(benchmark::State& state) {
  Workload w;
  const auto n = static_cast<Quantity>(state.range(0));
  w.run(SetPhase{1, Phase::Auction, 0});
  for (OrderId id = 1; id <= 2 * n; ++id) w.run(crossing(id, n));
  for (auto _ : state) benchmark::DoNotOptimize(w.engine.indicative(1, 110));
}
BENCHMARK(BM_Indicative)->Arg(64)->Arg(512)->Arg(4096);
