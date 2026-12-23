// P45: cost of a state checkpoint as the book deepens, split into its stages.
// Snapshot walks every level; canonical adds the per-symbol rank and sort;
// hash is FNV-1a over the canonical records; checksum is all three.
#include <benchmark/benchmark.h>

#include <memory>
#include <random>

#include "ome/core/matching_engine.hpp"
#include "ome/core/state_digest.hpp"

namespace ome::bench {
namespace {
struct NullSink {
  template <class T>
  void on(const T&) {}
};

// N resting orders over four symbols. Bids sit at 1000-1127 and asks at
// 1128-1255 so nothing trades; one order in eight is an iceberg.
struct Book {
  NullSink sink;
  std::unique_ptr<MatchingEngine<NullSink>> engine;
  explicit Book(std::size_t n) : engine(std::make_unique<MatchingEngine<NullSink>>(sink, n)) {
    std::mt19937_64 rng(45);
    for (OrderId id = 1; id <= n; ++id) {
      const bool buy = rng() % 2;
      const Price price = buy ? 1000 + rng() % 128 : 1128 + rng() % 128;
      const Quantity qty = 1 + rng() % 100;
      const Quantity display = id % 8 == 0 ? 1 + qty / 4 : 0;
      engine->process(NewOrder{id, static_cast<Symbol>(1 + rng() % 4),
                               buy ? Side::Buy : Side::Sell, OrderType::Limit,
                               TimeInForce::GTC, price, qty,
                               static_cast<Account>(rng() % 64), Stp::None, display});
    }
    if (engine->size() != n) throw std::logic_error("book did not fill");
  }
};

void BM_StateSnapshot(benchmark::State& state) {
  Book book(state.range(0));
  for (auto _ : state) benchmark::DoNotOptimize(book.engine->snapshot());
  state.SetItemsProcessed(state.iterations() * state.range(0));
}
void BM_StateCanonical(benchmark::State& state) {
  Book book(state.range(0));
  for (auto _ : state) benchmark::DoNotOptimize(canonical(*book.engine));
  state.SetItemsProcessed(state.iterations() * state.range(0));
}
void BM_StateHash(benchmark::State& state) {
  Book book(state.range(0));
  const auto canon = canonical(*book.engine);
  for (auto _ : state) benchmark::DoNotOptimize(checksum(canon));
  state.SetItemsProcessed(state.iterations() * state.range(0));
}
void BM_StateChecksum(benchmark::State& state) {
  Book book(state.range(0));
  for (auto _ : state) benchmark::DoNotOptimize(checksum(*book.engine));
  state.SetItemsProcessed(state.iterations() * state.range(0));
}
#define OME_STATE_DEPTHS ->Arg(1024)->Arg(16384)->Arg(65536)->Unit(benchmark::kMicrosecond)
BENCHMARK(BM_StateSnapshot) OME_STATE_DEPTHS;
BENCHMARK(BM_StateCanonical) OME_STATE_DEPTHS;
BENCHMARK(BM_StateHash) OME_STATE_DEPTHS;
BENCHMARK(BM_StateChecksum) OME_STATE_DEPTHS;
#undef OME_STATE_DEPTHS
}  // namespace
}  // namespace ome::bench
