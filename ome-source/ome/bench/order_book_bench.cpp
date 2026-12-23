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
