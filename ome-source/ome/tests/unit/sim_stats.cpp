#include <gtest/gtest.h>

#include "ome/sim/stats.hpp"

namespace ome::sim {
namespace {

Stats collect(const Scenario& s, std::uint64_t seed, int count) {
  Generator g(s, seed);
  Stats st;
  st.half_spread = s.half_spread;
  for (int i = 0; i < count; ++i) st.add(g.next());
  return st;
}

// Done when: observed distributions match the configured scenario within
// declared tolerances (five standard errors each, see checks()).
TEST(SimStats, EveryPresetMatchesItsConfiguration) {
  for (const auto& s : kPresets) {
    const auto st = collect(s, 2024, 400'000);
    const auto results = checks(st, s);
    EXPECT_GE(results.size(), 10u) << s.name;
    for (const auto& c : results)
      EXPECT_TRUE(c.ok()) << s.name << ": " << c.name << " observed " << c.observed
                          << " expected " << c.expected << " +/- " << c.tolerance;
  }
}

// The tolerances are not vacuous: a stream checked against a scenario it was
// not drawn from fails.
TEST(SimStats, AMismatchedScenarioFailsItsChecks) {
  const auto calm = *preset("calm");
  for (const auto* other : {"bursty", "concentrated", "wide", "sweepy"}) {
    const auto st = collect(*preset(other), 2024, 400'000);
    int failed = 0;
    for (const auto& c : checks(st, calm)) failed += !c.ok();
    EXPECT_GT(failed, 0) << other;
  }
}

TEST(SimStats, SmallSamplesAreNotChecked) {
  const auto s = *preset("bursty");
  EXPECT_TRUE(checks(collect(s, 1, 10), s).empty());
}

}  // namespace
}  // namespace ome::sim
