#include <benchmark/benchmark.h>

#include <numeric>
#include <random>

#include "ome/core/order_book.hpp"

namespace ome::bench {
namespace {
// Experimental sorted vector for comparing price indexes in isolation.
// No order nodes are moved. Each entry stores the two links and total.
class SortedLevels {
  using Entry = std::pair<unsigned, detail::PriceLevel>;
  std::vector<Entry> levels_;
  auto lower(unsigned rank) {
    return std::lower_bound(
        levels_.begin(), levels_.end(), rank,
        [](const Entry& level, unsigned key) { return level.first < key; });
  }

 public:
  detail::PriceLevel& touch(unsigned rank) {
    auto it = lower(rank);
    if (it == levels_.end() || it->first != rank) it = levels_.insert(it, Entry{rank, {}});
    return it->second;
  }
  unsigned first() const { return levels_.empty() ? 65536 : levels_.front().first; }
  void erase(unsigned rank) { levels_.erase(lower(rank)); }
};
template <class Index>
void BM_LevelChurn(benchmark::State& state) {
  Index levels;
  std::vector<unsigned> ranks(state.range(0));
  std::iota(ranks.begin(), ranks.end(), 1000);
  std::mt19937 rng(42);
  std::shuffle(ranks.begin(), ranks.end(), rng);
  while (state.KeepRunningBatch(ranks.size())) {
    for (auto r : ranks) levels.touch(r).total = 1;
    benchmark::ClobberMemory();
    for (auto r : ranks) {
      auto best = levels.first();
      benchmark::DoNotOptimize(best);
      levels.erase(r);
    }
  }
}
BENCHMARK_TEMPLATE(BM_LevelChurn, detail::FlatLevels)->Arg(16)->Arg(1024);
BENCHMARK_TEMPLATE(BM_LevelChurn, detail::TreeLevels)->Arg(16)->Arg(1024);
BENCHMARK_TEMPLATE(BM_LevelChurn, SortedLevels)->Arg(16)->Arg(1024);
}  // namespace
}  // namespace ome::bench
