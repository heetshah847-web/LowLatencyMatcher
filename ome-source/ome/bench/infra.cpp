#include <benchmark/benchmark.h>

#include <array>
#include <cstdint>
#include <mutex>
#include <queue>
#include <unordered_map>

#include "ome/concurrency/spsc_queue.hpp"
#include "ome/concurrency/thread_utils.hpp"
#include "ome/memory/flat_hash_map.hpp"
#include "ome/memory/object_pool.hpp"

namespace ome {
namespace {
using Payload = std::array<std::uint64_t, 8>;
void BM_Pool_vs_New(benchmark::State& state) {
  ObjectPool<Payload> pool(1024);
  const bool pooled = state.range(0);
  for (auto _ : state) {
    auto* ptr = pooled ? pool.acquire() : new Payload{};
    benchmark::DoNotOptimize(ptr);
    benchmark::ClobberMemory();
    if (pooled)
      pool.release(ptr);
    else
      delete ptr;
  }
}
BENCHMARK(BM_Pool_vs_New)->ArgName("pool")->Arg(0)->Arg(1);

void BM_FlatMap_vs_Unordered(benchmark::State& state) {
  FlatHashMap<std::uint64_t, std::uint64_t> flat(1024);
  std::unordered_map<std::uint64_t, std::uint64_t> standard;
  standard.reserve(1024);
  std::uint64_t key = 1;
  const bool use_flat = state.range(0);
  for (auto _ : state) {
    if (use_flat) {
      flat.insert(key, key);
      auto* ptr = flat.find(key);
      benchmark::DoNotOptimize(ptr);
      flat.erase(key);
    } else {
      standard.emplace(key, key);
      auto it = standard.find(key);
      benchmark::DoNotOptimize(it);
      standard.erase(key);
    }
    ++key;
  }
}
BENCHMARK(BM_FlatMap_vs_Unordered)->ArgName("flat")->Arg(0)->Arg(1);

struct LockedQueue {
  bool push(std::uint64_t x) {
    std::lock_guard lock(mutex);
    if (queue.size() == 1024) return false;
    queue.push(x);
    return true;
  }
  bool pop(std::uint64_t& x) {
    std::lock_guard lock(mutex);
    if (queue.empty()) return false;
    x = queue.front();
    queue.pop();
    return true;
  }
  std::mutex mutex;
  std::queue<std::uint64_t> queue;
};

template <class Queue>
void transfer(benchmark::State& state, Queue& q) {
  cpu_set_t original;
  const auto saved = pthread_getaffinity_np(pthread_self(), sizeof(original), &original);
  pin_thread(state.thread_index());
  std::uint64_t item = 0;
  if (state.thread_index() == 0) {
    for (auto _ : state) {
      ++item;
      while (!q.push(item)) spin_pause();
    }
    state.SetItemsProcessed(state.iterations());
  } else {
    for (auto _ : state) {
      while (!q.pop(item)) spin_pause();
      benchmark::DoNotOptimize(item);
    }
    state.SetItemsProcessed(0);
  }
  if (saved == 0) pthread_setaffinity_np(pthread_self(), sizeof(original), &original);
}
void BM_SpscThroughput(benchmark::State& state) {
  static SpscQueue<std::uint64_t> q(1024);
  transfer(state, q);
}
void BM_LockedQueueThroughput(benchmark::State& state) {
  static LockedQueue q;
  transfer(state, q);
}
BENCHMARK(BM_SpscThroughput)->Threads(2)->UseRealTime();
BENCHMARK(BM_LockedQueueThroughput)->Threads(2)->UseRealTime();
}  // namespace
}  // namespace ome
