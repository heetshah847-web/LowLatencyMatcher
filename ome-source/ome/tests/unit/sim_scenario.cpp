#include <gtest/gtest.h>

#include <set>
#include <string>

#include "ome/sim/scenario.hpp"

namespace ome::sim {
namespace {

TEST(SimScenario, EveryPresetIsValidAndUniquelyNamed) {
  std::set<std::string_view> names;
  for (const auto& s : kPresets) {
    EXPECT_TRUE(valid(s)) << s.name;
    EXPECT_TRUE(names.insert(s.name).second) << s.name;
    EXPECT_EQ(preset(s.name)->name, s.name);
  }
  EXPECT_FALSE(preset("missing"));
  EXPECT_TRUE(valid(Scenario{}));
}

TEST(SimScenario, DerivedRatesFollowTheParameters) {
  Scenario s;
  s.enter_burst = 1'000;
  s.leave_burst = 3'000;
  s.calm_gap_ns = 1'000;
  s.burst_gap_ns = 200;
  EXPECT_DOUBLE_EQ(s.burst_share(), 0.25);
  EXPECT_DOUBLE_EQ(s.mean_gap_ns(), 0.25 * 200 + 0.75 * 1'000);
  EXPECT_EQ(s.add(), 1'000'000u - 300'000 - 100'000 - 50'000);
  s.enter_burst = 0;
  EXPECT_DOUBLE_EQ(s.burst_share(), 0.0);
}

TEST(SimScenario, RejectsOutOfRangeParameters) {
  auto broken = [](auto change) {
    Scenario s;
    change(s);
    return !valid(s);
  };
  EXPECT_TRUE(broken([](Scenario& s) { s.symbols = 0; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.symbols = kMaxSymbol + 1; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.half_spread = 0; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.mid = 1; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.mid = kMaxPrice; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.concentration = 0; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.concentration = 1.5; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.cancel = 900'000; }));  // No room for adds.
  EXPECT_TRUE(broken([](Scenario& s) { s.mean_size = 0.5; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.max_size = 0; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.drift = 1'000'001; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.calm_gap_ns = 0; }));
  EXPECT_TRUE(broken([](Scenario& s) { s.leave_burst = 0; }));  // A burst would never end.
  EXPECT_TRUE(broken([](Scenario& s) { s.max_live = 0; }));
}

}  // namespace
}  // namespace ome::sim
