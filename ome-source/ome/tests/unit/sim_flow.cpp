#include <gtest/gtest.h>

#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/sim/flow.hpp"

namespace ome::sim {
namespace {

struct ToFlow {
  Flow* flow = nullptr;
  std::vector<Event> events{};
  template <class T>
  void on(const T& e) {
    events.emplace_back(e);
    flow->on(e);
  }
};

// Runs `steps` steps per regime through an engine and returns every request.
std::vector<Request> run(const FlowConfig& c, std::uint64_t seed,
                         std::initializer_list<Regime> regimes, int steps,
                         Flow* out = nullptr, std::size_t* rejects = nullptr) {
  Flow flow(c, seed);
  ToFlow sink{&flow};
  MatchingEngine<ToFlow> engine(sink, 65536);
  std::vector<Request> all;
  for (const auto regime : regimes) {
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(steps) * c.actions; ++i) {
      all.push_back(flow.next(regime));
      engine.process(all.back());
    }
  }
  EXPECT_EQ(flow.steps(), static_cast<std::uint64_t>(steps) * regimes.size());
  EXPECT_TRUE(engine.valid());
  EXPECT_EQ(engine.size(), flow.live());
  if (rejects) {
    *rejects = 0;
    for (const auto& e : sink.events) *rejects += std::holds_alternative<Rejected>(e);
  }
  if (out) *out = flow;
  return all;
}

TEST(Flow, SameSeedSameStream) {
  const FlowConfig c;
  const auto regimes = {Regime::Balanced, Regime::Buying, Regime::Selling};
  const auto a = run(c, 7, regimes, 500);
  const auto b = run(c, 7, regimes, 500);
  const auto other = run(c, 8, regimes, 500);
  EXPECT_EQ(a.size(), 1500U * c.actions);
  EXPECT_EQ(a, b);
  EXPECT_NE(a, other);
}

TEST(Flow, CancelsOnlyLiveOrdersAndNothingIsRejected) {
  FlowConfig c;
  c.cancel_percent = 50;
  std::size_t rejects = 99;
  Flow flow(c, 1);
  const auto requests = run(c, 3, {Regime::Balanced, Regime::Selling}, 2000, &flow, &rejects);
  EXPECT_EQ(rejects, 0U);
  EXPECT_GT(flow.counters().cancels, 1000U);
}

TEST(Flow, LiveOrdersStayBounded) {
  FlowConfig c;
  c.cancel_percent = 0;
  c.take_percent = 0;
  c.max_live = 300;
  Flow flow(c, 1);
  run(c, 5, {Regime::Balanced}, 2000, &flow);
  EXPECT_LE(flow.live(), c.max_live);
  EXPECT_GT(flow.counters().cancels, 0U);
}

TEST(Flow, OneSidedRegimesBiasTakersAndDriftThePrice) {
  const FlowConfig c;
  const auto share = [](const Flow& f) {
    return static_cast<double>(f.counters().buy_takes) / static_cast<double>(f.counters().takes);
  };
  Flow buying(c, 1), selling(c, 1), balanced(c, 1);
  run(c, 11, {Regime::Buying}, 5000, &buying);
  run(c, 11, {Regime::Selling}, 5000, &selling);
  run(c, 11, {Regime::Balanced}, 5000, &balanced);
  // About 4,000 takers each: a 3-point tolerance is several standard errors.
  EXPECT_NEAR(share(buying), 0.85, 0.03);
  EXPECT_NEAR(share(selling), 0.15, 0.03);
  EXPECT_NEAR(share(balanced), 0.50, 0.03);
  // 5,000 steps, a 25% move rate and a 70/30 drift: about +500 ticks expected.
  EXPECT_GT(buying.fundamental(), c.start + 300);
  EXPECT_LT(selling.fundamental(), c.start - 300);
  EXPECT_LT(std::abs(balanced.fundamental() - c.start), 300);
}

TEST(Flow, ValidatesConfig) {
  EXPECT_TRUE(valid(FlowConfig{}));
  FlowConfig c;
  c.cancel_percent = 90;
  c.take_percent = 20;
  EXPECT_FALSE(valid(c));
  c = {};
  c.start = 5;
  EXPECT_FALSE(valid(c));
  c = {};
  c.symbol = 0;
  EXPECT_FALSE(valid(c));
  c = {};
  c.start = kMaxPrice;
  EXPECT_FALSE(valid(c));
  EXPECT_EQ(name(Regime::Selling), "selling");
}

}  // namespace
}  // namespace ome::sim
