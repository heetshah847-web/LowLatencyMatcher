#include <gtest/gtest.h>

#include <algorithm>
#include <tuple>
#include <vector>

#include "ome/core/matching_engine.hpp"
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

// Closed loop: with every engine event fed back, cancels and modifies always
// find their order and the generator's view equals the engine's book.
TEST(SimGenerator, ClosedLoopBeliefMatchesTheEngineAndNothingIsRejected) {
  for (auto s : kPresets) {
    s.symbols = 3;
    s.max_live = 2'000;
    RecordingSink sink;
    MatchingEngine<RecordingSink> engine(sink, 4'096);
    Generator g(s, 99);
    std::array<int, 4> kinds{};
    for (int i = 1; i <= 60'000; ++i) {
      const auto a = g.next();
      ++kinds[static_cast<int>(a.kind)];
      sink.events.clear();
      engine.process(a.request);
      for (const auto& e : sink.events) {
        ASSERT_FALSE(std::holds_alternative<Rejected>(e)) << s.name << " request " << i;
        g.observe(e);
      }
      if (i % 10'000) continue;
      using Key = std::tuple<OrderId, Price, Quantity>;
      std::vector<Key> mine, book;
      for (const auto& o : g.believed()) mine.emplace_back(o.id, o.price, o.qty);
      for (const auto& r : engine.snapshot())
        book.emplace_back(r.order.id, r.order.price, r.order.qty);
      std::sort(mine.begin(), mine.end());
      std::sort(book.begin(), book.end());
      ASSERT_EQ(mine, book) << s.name << " request " << i;
      ASSERT_EQ(g.live(), engine.size());
    }
    for (int k = 0; k < 4; ++k) EXPECT_GT(kinds[k], 0) << s.name << " kind " << k;
    EXPECT_TRUE(engine.valid());
  }
}

// Open loop: the stream is a pure function of scenario and seed, and the
// generator never exceeds its live-order budget.
TEST(SimGenerator, OpenLoopRespectsTheLiveBudget) {
  Scenario s = *preset("calm");
  s.max_live = 50;
  Generator g(s, 5);
  for (int i = 0; i < 20'000; ++i) {
    g.next();
    ASSERT_LE(g.live(), 50u);
  }
}

}  // namespace
}  // namespace ome::sim
