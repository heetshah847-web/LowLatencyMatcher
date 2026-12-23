#include <gtest/gtest.h>

#include "ome/core/matching_engine.hpp"
#include "ome/sim/generator.hpp"
#include "tests/reference/reference.hpp"

// The random differential fuzzer draws prices from 16 ticks and mostly tiny
// sizes. Simulated flow adds what it lacks: a moving mid, deep queues,
// multi-level sweeps and long-lived orders. Every preset must produce the
// same events from the engine and the independent reference model.
namespace ome::sim {
namespace {

template <bool Optimized>
void agree(Scenario s, std::uint64_t seed, int count) {
  s.symbols = 3;
  s.max_live = 400;  // The reference scans every order on every request.
  RecordingSink expected, actual;
  reference::Book model(expected, 1'024);
  MatchingEngine<RecordingSink, Optimized> engine(actual, 1'024);
  Generator g(s, seed);
  for (int i = 1; i <= count; ++i) {
    const auto a = g.next();
    expected.events.clear();
    actual.events.clear();
    model.process(a.request);
    engine.process(a.request);
    ASSERT_EQ(expected.events, actual.events) << s.name << " request " << i;
    for (const auto& e : actual.events) g.observe(e);
    if (i % 1'000 == 0) {
      ASSERT_TRUE(engine.valid()) << s.name;
      ASSERT_EQ(engine.snapshot(), model.snapshot()) << s.name << " request " << i;
    }
  }
}

TEST(SimFlow, EngineAgreesWithTheReferenceOnEveryPreset) {
  for (const auto& s : kPresets) agree<true>(s, 314, 20'000);
}
TEST(SimFlow, BaselineEngineAgreesToo) {
  for (const auto& s : kPresets) agree<false>(s, 271, 5'000);
}

}  // namespace
}  // namespace ome::sim
