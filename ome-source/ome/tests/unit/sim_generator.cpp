#include <gtest/gtest.h>

#include <vector>

#include "ome/sim/generator.hpp"

namespace ome::sim {
namespace {

std::vector<Arrival> run(const Scenario& s, std::uint64_t seed, int count) {
  Generator g(s, seed);
  std::vector<Arrival> out;
  for (int i = 0; i < count; ++i) out.push_back(g.next());
  return out;
}
bool same(const std::vector<Arrival>& a, const std::vector<Arrival>& b) {
  if (a.size() != b.size()) return false;
  for (std::size_t i = 0; i < a.size(); ++i)
    if (a[i].time_ns != b[i].time_ns || a[i].request != b[i].request ||
        a[i].burst != b[i].burst)
      return false;
  return true;
}

TEST(SimGenerator, RejectsAnInvalidScenario) {
  Scenario s;
  s.symbols = 0;
  EXPECT_THROW(Generator(s, 1), std::invalid_argument);
}

TEST(SimGenerator, SameSeedSameStreamDifferentSeedDifferentStream) {
  for (const auto& s : kPresets) {
    EXPECT_TRUE(same(run(s, 42, 5'000), run(s, 42, 5'000))) << s.name;
    EXPECT_FALSE(same(run(s, 42, 5'000), run(s, 43, 5'000))) << s.name;
  }
}

TEST(SimGenerator, OrdersAreWellFormedAndOnTheirSideOfTheMid) {
  Scenario s = *preset("bursty");
  s.symbols = 4;
  s.max_size = 25;
  Generator g(s, 7);
  std::uint64_t last_time = 0;
  OrderId last_id = 0;
  for (int i = 0; i < 50'000; ++i) {
    const auto a = g.next();
    ASSERT_GE(a.time_ns, last_time);
    last_time = a.time_ns;
    const auto* n = std::get_if<NewOrder>(&a.request);
    if (!n) continue;
    ASSERT_EQ(n->id, last_id + 1);
    last_id = n->id;
    ASSERT_GE(n->symbol, 1u);
    ASSERT_LE(n->symbol, 4u);
    ASSERT_GE(n->qty, 1u);
    ASSERT_LE(n->qty, 25u);
    if (n->type == OrderType::Market) {
      ASSERT_EQ(n->tif, TimeInForce::IOC);
      continue;
    }
    const auto mid = g.mid(n->symbol);
    if (n->side == Side::Buy)
      ASSERT_LE(n->price, mid - s.half_spread);
    else
      ASSERT_GE(n->price, mid + s.half_spread);
    ASSERT_GE(n->price, 1);
    ASSERT_LE(n->price, kMaxPrice);
  }
  EXPECT_GT(last_time, 0u);
}

}  // namespace
}  // namespace ome::sim
