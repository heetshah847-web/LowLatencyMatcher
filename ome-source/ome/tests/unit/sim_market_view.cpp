#include <gtest/gtest.h>

#include <map>
#include <random>

#include "ome/core/matching_engine.hpp"
#include "ome/sim/market_view.hpp"

namespace ome::sim {
namespace {

struct ViewSink {
  MarketView view{1};
  template <class T>
  void on(const T& e) {
    view.on(e);
  }
};

NewOrder limit(OrderId id, Side side, Price price, Quantity qty, Symbol symbol = 1) {
  return {id, symbol, side, OrderType::Limit, TimeInForce::GTC, price, qty};
}

TEST(MarketView, FollowsBookUpdatesAndTrades) {
  ViewSink sink;
  MatchingEngine<ViewSink> engine(sink, 64);
  engine.process(limit(1, Side::Buy, 99, 5));
  engine.process(limit(2, Side::Buy, 98, 7));
  engine.process(limit(3, Side::Sell, 102, 4));
  engine.process(limit(4, Side::Sell, 101, 6, 2));  // Another symbol: ignored.
  const auto& v = sink.view;
  EXPECT_EQ(v.best(Side::Buy), 99);
  EXPECT_EQ(v.best(Side::Sell), 102);
  EXPECT_EQ(v.depth(Side::Buy, 98), 7U);
  EXPECT_EQ(v.levels(Side::Sell), 1U);
  EXPECT_EQ(v.mid(), mid_of(99, 102));
  EXPECT_EQ(v.last_trade(), 0);

  engine.process(limit(5, Side::Sell, 99, 5));  // Takes the whole 99 level.
  EXPECT_EQ(v.best(Side::Buy), 98);
  EXPECT_EQ(v.depth(Side::Buy, 99), 0U);
  EXPECT_EQ(v.last_trade(), 99);
  EXPECT_EQ(v.trades(), 1U);

  engine.process(CancelOrder{3, 1, 0});
  EXPECT_EQ(v.best(Side::Sell), 0);
  EXPECT_EQ(v.mid(), 0);
}

TEST(MarketView, ExcludesOwnQuantity) {
  ViewSink sink;
  MatchingEngine<ViewSink> engine(sink, 64);
  engine.process(limit(1, Side::Buy, 100, 10));  // Ours.
  engine.process(limit(2, Side::Buy, 99, 3));
  const auto& v = sink.view;
  EXPECT_EQ(v.best_excluding(Side::Buy, 100, 10), 99);
  engine.process(limit(3, Side::Buy, 100, 2));  // Someone joins our price.
  EXPECT_EQ(v.best_excluding(Side::Buy, 100, 10), 100);
  EXPECT_EQ(v.best_excluding(Side::Sell, 0, 0), 0);
  engine.process(CancelOrder{2, 1, 0});
  engine.process(CancelOrder{3, 1, 0});
  EXPECT_EQ(v.best_excluding(Side::Buy, 100, 10), 0);
}

// The view must equal the engine's visible book after any request sequence.
TEST(MarketView, MatchesTheEngineUnderRandomFlow) {
  for (std::uint64_t seed = 1; seed <= 20; ++seed) {
    ViewSink sink;
    MatchingEngine<ViewSink> engine(sink, 4096);
    std::mt19937_64 rng(seed);
    OrderId next = 1;
    for (int i = 0; i < 3000; ++i) {
      const auto pick = rng() % 10;
      const auto side = rng() % 2 ? Side::Buy : Side::Sell;
      const auto price = static_cast<Price>(990 + rng() % 21);
      const auto qty = static_cast<Quantity>(1 + rng() % 20);
      if (pick < 6) {
        auto n = limit(next++, side, price, qty);
        if (rng() % 8 == 0) n.display = 1 + qty / 3;  // Some icebergs.
        engine.process(n);
      } else if (pick < 8 && next > 1) {
        engine.process(CancelOrder{1 + rng() % (next - 1), 1, 0});
      } else if (pick < 9 && next > 1) {
        engine.process(ModifyOrder{1 + rng() % (next - 1), 1, price, qty, 0});
      } else {
        auto n = limit(next++, side, price, qty);
        n.tif = TimeInForce::IOC;
        engine.process(n);
      }
    }
    std::map<std::pair<Side, Price>, std::uint64_t> book;
    for (const auto& r : engine.snapshot()) book[{r.order.side, r.order.price}] += r.shown;
    std::size_t levels = 0;
    for (const auto& [key, total] : book) {
      EXPECT_EQ(sink.view.depth(key.first, key.second), total) << "seed " << seed;
      ++levels;
    }
    EXPECT_EQ(sink.view.levels(Side::Buy) + sink.view.levels(Side::Sell), levels)
        << "seed " << seed;
  }
}

}  // namespace
}  // namespace ome::sim
