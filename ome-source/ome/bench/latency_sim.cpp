// Cost of the P42 simulator itself: wall time per simulated request, so a
// scenario's size can be chosen knowing how long it will take to run.
#include <benchmark/benchmark.h>

#include <vector>

#include "bench/flow.hpp"
#include "ome/simtime/trace.hpp"

namespace ome::simtime {
namespace {

std::vector<Request> stream(int n) {
  bench::Flow flow(42, 4);
  std::vector<Request> out(static_cast<std::size_t>(n));
  for (auto& r : out) r = flow.next();
  return out;
}

// range(0): participants. range(1): 1 enables jitter, spikes and a regime.
void BM_SimulateFlow(benchmark::State& state) {
  const auto participants = static_cast<std::uint32_t>(state.range(0));
  const bool noisy = state.range(1) != 0;
  const auto requests = stream(20000);
  DelayModel link = noisy ? DelayModel{.base = 3000, .jitter = 2000, .spike_ppm = 5000,
                                       .spike = 50'000}
                          : DelayModel::constant(3000);
  SimConfig config{.matching = DelayModel{.base = 400, .jitter = noisy ? 300 : 0},
                   .per_event = 20};
  if (noisy)
    config.regime = RegimeModel{.normal_min = 100'000, .normal_max = 400'000,
                                .slow_min = 10'000, .slow_max = 50'000, .slow_percent = 300};
  std::uint64_t deliveries = 0;
  for (auto _ : state) {
    std::vector<Links> links(participants, Links{.entry = link, .response = link, .feed = link});
    LatencySim sim(config, links);
    for (std::size_t i = 0; i < requests.size(); ++i) {
      const auto account = std::visit(
          [](const auto& v) -> Account {
            if constexpr (requires { v.account; }) return v.account;
            else return 0;
          },
          requests[i]);
      sim.send(account % participants, static_cast<Nanos>(i) * 2000, requests[i]);
    }
    sim.run();
    deliveries = sim.deliveries().size();
    benchmark::DoNotOptimize(sim.max_queue_depth());
  }
  state.SetItemsProcessed(state.iterations() * static_cast<std::int64_t>(requests.size()));
  state.counters["deliveries"] = static_cast<double>(deliveries);
}
BENCHMARK(BM_SimulateFlow)
    ->ArgsProduct({{2, 8, 32}, {0, 1}})
    ->Unit(benchmark::kMillisecond);

void BM_FingerprintRun(benchmark::State& state) {
  const auto requests = stream(20000);
  LatencySim sim(SimConfig{.matching = DelayModel::constant(400)},
                 std::vector<Links>(2, Links{.entry = DelayModel::constant(3000),
                                             .response = DelayModel::constant(3000),
                                             .feed = DelayModel::constant(3000)}));
  for (std::size_t i = 0; i < requests.size(); ++i)
    sim.send(static_cast<ParticipantId>(i % 2), static_cast<Nanos>(i) * 2000, requests[i]);
  sim.run();
  for (auto _ : state) benchmark::DoNotOptimize(fingerprint(sim));
  state.SetItemsProcessed(state.iterations() *
                          static_cast<std::int64_t>(sim.deliveries().size()));
}
BENCHMARK(BM_FingerprintRun)->Unit(benchmark::kMillisecond);

}  // namespace
}  // namespace ome::simtime
