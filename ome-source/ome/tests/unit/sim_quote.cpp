#include <gtest/gtest.h>

#include <random>

#include "ome/sim/quote.hpp"

namespace ome::sim {
namespace {

constexpr QuoteConfig kConfig{.half_spread = 2, .size = 10, .limit = 100, .skew = 20};

static_assert(detail::floor_div(-7, 2) == -4 && detail::floor_div(7, 2) == 3);
static_assert(detail::ceil_div(-7, 2) == -3 && detail::ceil_div(7, 2) == 4);
static_assert(detail::floor_div(-6, 2) == -3 && detail::ceil_div(6, 2) == 3);
static_assert(quote(kConfig, money(10000), 0) == Quote{9998, 10, 10002, 10});

TEST(Quote, SymmetricWhenFlat) {
  EXPECT_EQ(quote(kConfig, money(10000), 0), (Quote{9998, 10, 10002, 10}));
  // A half-tick fair value rounds each quote away from it.
  auto tight = kConfig;
  tight.half_spread = 1;
  EXPECT_EQ(quote(tight, mid_of(100, 101), 0), (Quote{99, 10, 102, 10}));
}

TEST(Quote, SkewsAgainstInventory) {
  // One tick per 20 units: long 40 shifts both quotes down two ticks.
  EXPECT_EQ(quote(kConfig, money(10000), 40), (Quote{9996, 10, 10000, 10}));
  EXPECT_EQ(quote(kConfig, money(10000), -40), (Quote{10000, 10, 10004, 10}));
  // Partial ticks: long 30 is 1.5 ticks, so the reservation is 9998.5.
  EXPECT_EQ(quote(kConfig, money(10000), 30), (Quote{9996, 10, 10001, 10}));
  auto flat = kConfig;
  flat.skew = 0;
  EXPECT_EQ(quote(flat, money(10000), 90), (Quote{9998, 10, 10002, 10}));
}

TEST(Quote, HardLimitShrinksAndRemovesASide) {
  auto flat = kConfig;
  flat.skew = 0;
  EXPECT_EQ(quote(flat, money(10000), 95), (Quote{9998, 5, 10002, 10}));
  EXPECT_EQ(quote(flat, money(10000), 100), (Quote{0, 0, 10002, 10}));
  EXPECT_EQ(quote(flat, money(10000), -100), (Quote{9998, 10, 0, 0}));
  // Already past the limit (never by quoting): only the reducing side.
  EXPECT_EQ(quote(flat, money(10000), 130), (Quote{0, 0, 10002, 10}));
  EXPECT_EQ(quote(flat, money(10000), -95), (Quote{9998, 10, 10002, 5}));
}

TEST(Quote, NeverCrossesTheRestOfTheMarket) {
  EXPECT_EQ(quote(kConfig, money(10000), 0, 0, 10001).bid, 9998);
  EXPECT_EQ(quote(kConfig, money(10000), 0, 0, 9998).bid, 9997);
  EXPECT_EQ(quote(kConfig, money(10000), 0, 10003, 0).ask, 10004);
  // A heavily long maker wants to sell below the bid; it joins one tick above.
  EXPECT_EQ(quote(kConfig, money(10000), 100, 9999, 10001).ask, 10000);
}

TEST(Quote, PriceRangeEdges) {
  EXPECT_EQ(quote(kConfig, money(1), 0), (Quote{0, 0, 3, 10}));
  EXPECT_EQ(quote(kConfig, money(kMaxPrice), 0), (Quote{kMaxPrice - 2, 10, 0, 0}));
  auto zero = kConfig;
  zero.half_spread = 0;
  EXPECT_EQ(quote(zero, money(500), 0), (Quote{500, 10, 501, 10}));
}

TEST(Quote, ValidatesConfig) {
  EXPECT_TRUE(valid(kConfig));
  EXPECT_FALSE(valid(QuoteConfig{.size = 0}));
  EXPECT_FALSE(valid(QuoteConfig{.limit = 0}));
  EXPECT_FALSE(valid(QuoteConfig{.skew = -1}));
  EXPECT_FALSE(valid(QuoteConfig{.half_spread = -1}));
  EXPECT_FALSE(valid(QuoteConfig{.start = 0}));
}

// Properties over random inputs: a quote is never crossed, never crosses the
// market, never exceeds `size`, and cannot breach the limit if it all fills.
TEST(Quote, RandomInputsKeepEveryGuarantee) {
  std::mt19937_64 rng(39);
  for (int i = 0; i < 200000; ++i) {
    QuoteConfig c;
    c.half_spread = static_cast<Price>(rng() % 6);
    c.size = static_cast<Quantity>(1 + rng() % 50);
    c.limit = static_cast<std::int64_t>(1 + rng() % 200);
    c.skew = static_cast<std::int64_t>(rng() % 40);
    const auto position = static_cast<std::int64_t>(rng() % 401) - 200;
    const auto fair = static_cast<Money>(rng() % (money(kMaxPrice) + 1));
    Price tb = static_cast<Price>(rng() % (kMaxPrice + 1));
    Price ta = static_cast<Price>(rng() % (kMaxPrice + 1));
    if (tb && ta && tb >= ta) std::swap(tb, ta);
    if (tb && tb == ta) ta = 0;
    const auto q = quote(c, fair, position, tb, ta);
    ASSERT_EQ(q.bid == 0, q.bid_qty == 0);
    ASSERT_EQ(q.ask == 0, q.ask_qty == 0);
    if (q.bid && q.ask) {
      ASSERT_LT(q.bid, q.ask);
    }
    ASSERT_LE(q.bid_qty, c.size);
    ASSERT_LE(q.ask_qty, c.size);
    if (q.bid_qty) {
      ASSERT_LE(position + q.bid_qty, c.limit);
    }
    if (q.ask_qty) {
      ASSERT_GE(position - q.ask_qty, -c.limit);
    }
    if (q.bid && ta) {
      ASSERT_LT(q.bid, ta);
    }
    if (q.ask && tb) {
      ASSERT_GT(q.ask, tb);
    }
    ASSERT_LE(q.bid, kMaxPrice);
    ASSERT_LE(q.ask, kMaxPrice);
  }
}

}  // namespace
}  // namespace ome::sim
