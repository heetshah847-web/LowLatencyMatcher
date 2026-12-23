#include <gtest/gtest.h>

#include <array>
#include <cmath>
#include <cstdint>

#include "ome/sim/random.hpp"

namespace ome::sim {
namespace {

// Published SplitMix64 outputs for state 0 (Vigna's reference implementation).
TEST(SimRandom, SplitMixMatchesTheReferenceOutputs) {
  std::uint64_t state = 0;
  EXPECT_EQ(splitmix64(state), 0xe220a8397b1dcdafULL);
  EXPECT_EQ(splitmix64(state), 0x6e789e6aa1b965f4ULL);
  EXPECT_EQ(splitmix64(state), 0x06c45d188009454fULL);
}

TEST(SimRandom, SameSeedSameSequenceDifferentSeedDifferent) {
  Random a(42), b(42), c(43);
  bool differs = false;
  for (int i = 0; i < 1000; ++i) {
    const auto x = a.next();
    ASSERT_EQ(x, b.next());
    differs |= x != c.next();
  }
  EXPECT_TRUE(differs);
}

// The whole sequence is pinned so an accidental change to the generator is
// caught: every stream built on it would silently change too.
TEST(SimRandom, SequenceIsPinned) {
  Random r(42);
  std::uint64_t hash = 0;
  for (int i = 0; i < 1000; ++i) hash = hash * 31 + r.next();
  EXPECT_EQ(hash, 0xc7423169f915524fULL);
}

TEST(SimRandom, BelowStaysInRangeAndIsUniform) {
  Random r(7);
  constexpr int kBuckets = 10, kDraws = 200'000;
  std::array<int, kBuckets> count{};
  for (int i = 0; i < kDraws; ++i) {
    const auto v = r.below(kBuckets);
    ASSERT_LT(v, kBuckets);
    ++count[v];
  }
  // Chi-square with 9 degrees of freedom: 27.9 is the 0.1% critical value.
  double chi = 0;
  for (auto c : count) {
    const double expected = double(kDraws) / kBuckets;
    chi += (c - expected) * (c - expected) / expected;
  }
  EXPECT_LT(chi, 27.9);
  EXPECT_EQ(r.below(1), 0u);
}

TEST(SimRandom, ChanceAndUnitHaveTheirDeclaredMeans) {
  Random r(9);
  constexpr int kDraws = 400'000;
  int hits = 0;
  double sum = 0;
  for (int i = 0; i < kDraws; ++i) {
    hits += r.chance(250'000);
    const auto u = r.unit();
    ASSERT_GE(u, 0.0);
    ASSERT_LT(u, 1.0);
    sum += u;
  }
  // Five standard errors: sqrt(p(1-p)/n) and sqrt(1/12/n).
  EXPECT_NEAR(double(hits) / kDraws, 0.25, 5 * std::sqrt(0.25 * 0.75 / kDraws));
  EXPECT_NEAR(sum / kDraws, 0.5, 5 * std::sqrt(1.0 / 12 / kDraws));
  EXPECT_FALSE(r.chance(0));
  EXPECT_TRUE(r.chance(1'000'000));
}

TEST(SimRandom, GeometricAndExponentialHaveTheirDeclaredMeans) {
  Random r(11);
  constexpr int kDraws = 400'000;
  const double p = 0.2;
  double geo = 0, expo = 0;
  int zeros = 0;
  for (int i = 0; i < kDraws; ++i) {
    const auto g = r.geometric(p);
    geo += double(g);
    zeros += g == 0;
    expo += r.exponential(3.0);
  }
  const double mean = (1 - p) / p, sd = std::sqrt(1 - p) / p;
  EXPECT_NEAR(geo / kDraws, mean, 5 * sd / std::sqrt(kDraws));
  EXPECT_NEAR(double(zeros) / kDraws, p, 5 * std::sqrt(p * (1 - p) / kDraws));
  EXPECT_NEAR(expo / kDraws, 3.0, 5 * 3.0 / std::sqrt(kDraws));
  EXPECT_EQ(r.geometric(1.0), 0u);
}

}  // namespace
}  // namespace ome::sim
