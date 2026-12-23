// P44: what a replica restart costs. Replaying the whole command log grows
// with history; loading a snapshot grows with the live book only.
#include <benchmark/benchmark.h>

#include <cstdlib>
#include <filesystem>
#include <random>

#include "ome/replica/replica.hpp"

namespace ome::bench {
namespace {
// A primary log of `commands` accepted commands whose book holds about
// `commands` / 4 resting orders: adds, then cancels of every other one.
replica::Primary build(std::size_t commands) {
  replica::Primary primary({}, 1 << 20);
  std::mt19937_64 rng(44);
  OrderId id = 0;
  while (primary.sequence() < commands) {
    ++id;
    const bool buy = rng() % 2;
    primary.submit(NewOrder{id, static_cast<Symbol>(1 + rng() % 4),
                            buy ? Side::Buy : Side::Sell, OrderType::Limit, TimeInForce::GTC,
                            buy ? 1000 - static_cast<Price>(rng() % 100)
                                : 1001 + static_cast<Price>(rng() % 100),
                            1 + static_cast<Quantity>(rng() % 50), 1});
    if (id % 2 == 0 && primary.sequence() < commands) {
      // Cancel an earlier order (its symbol is unknown here, so try all).
      for (Symbol s = 1; s <= 4; ++s)
        if (primary.submit(CancelOrder{id - 1, s, 1}).front().index() != 1) break;
    }
  }
  return primary;
}

void BM_ReplicaReplayLog(benchmark::State& state) {
  const auto primary = build(state.range(0));
  for (auto _ : state) {
    state.PauseTiming();
    replica::Replica r({}, 1 << 20);
    state.ResumeTiming();
    benchmark::DoNotOptimize(replica::catch_up(r, primary.since(1)));
  }
  state.SetItemsProcessed(state.iterations() * state.range(0));
}

void BM_ReplicaLoadSnapshot(benchmark::State& state) {
  const auto primary = build(state.range(0));
  replica::Replica source({}, 1 << 20);
  replica::catch_up(source, primary.since(1));
  const auto path = std::filesystem::temp_directory_path() / "ome_bench_replica.snapshot";
  source.save(path);
  state.counters["resting"] = static_cast<double>(source.state().orders.size());
  for (auto _ : state) {
    state.PauseTiming();
    replica::Replica r({}, 1 << 20);
    state.ResumeTiming();
    benchmark::DoNotOptimize(r.load(path));
  }
  std::filesystem::remove(path);
  state.SetItemsProcessed(state.iterations() * state.range(0));
}
BENCHMARK(BM_ReplicaReplayLog)->Arg(10000)->Arg(100000)->Arg(400000)->Unit(benchmark::kMillisecond);
BENCHMARK(BM_ReplicaLoadSnapshot)
    ->Arg(10000)
    ->Arg(100000)
    ->Arg(400000)
    ->Unit(benchmark::kMillisecond);
}  // namespace
}  // namespace ome::bench
