#include <gtest/gtest.h>

#include "ome/core/matching_engine.hpp"
#include "ome/recon/depth.hpp"

namespace ome::recon {
namespace {

using Levels = std::vector<Depth::Level>;

TEST(MdDepth, KeepsLevelsInBestFirstOrder) {
  Depth d;
  d.set(1, Side::Buy, 99, 5);
  d.set(1, Side::Buy, 101, 7);
  d.set(1, Side::Buy, 100, 3);
  d.set(1, Side::Sell, 104, 2);
  d.set(1, Side::Sell, 102, 4);
  EXPECT_EQ(d.top(1, Side::Buy, 2), (Levels{{101, 7}, {100, 3}}));
  EXPECT_EQ(d.top(1, Side::Sell, 5), (Levels{{102, 4}, {104, 2}}));
  EXPECT_EQ(d.best(1, Side::Buy), (Depth::Level{101, 7}));
  EXPECT_EQ(d.levels(), 5u);
  d.set(1, Side::Buy, 101, 0);
  EXPECT_EQ(d.best(1, Side::Buy), (Depth::Level{100, 3}));
  EXPECT_EQ(d.at(1, Side::Buy, 101), 0u);
  EXPECT_FALSE(d.best(2, Side::Sell));
  d.clear();
  EXPECT_EQ(d.levels(), 0u);
  EXPECT_EQ(d, Depth{});
}

TEST(MdDepth, VisibleDepthCountsOnlyTheShownSlice) {
  RecordingSink sink;
  MatchingEngine<RecordingSink> engine(sink, 16);
  engine.process(NewOrder{1, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 500, 1,
                          Stp::None, 20});
  engine.process(NewOrder{2, 1, Side::Buy, OrderType::Limit, TimeInForce::GTC, 100, 5, 2});
  engine.process(NewOrder{3, 2, Side::Sell, OrderType::Limit, TimeInForce::GTC, 50, 9, 2});
  const auto d = visible_depth(engine);
  EXPECT_EQ(d.at(1, Side::Buy, 100), 25u);
  EXPECT_EQ(d.at(2, Side::Sell, 50), 9u);
  EXPECT_EQ(d.levels(), 2u);
}

}  // namespace
}  // namespace ome::recon
