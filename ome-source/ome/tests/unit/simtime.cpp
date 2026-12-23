#include <gtest/gtest.h>

#include <array>
#include <set>

#include "ome/simtime/rng.hpp"

namespace ome::simtime {
namespace {

TEST(SimRng, MatchesPublishedSplitMix64Sequence) {
  // Reference outputs of SplitMix64 from state 0. A change here would break
  // the reproducibility of every recorded simulation seed.
  Rng rng(0);
  EXPECT_EQ(rng.next(), 0xe220a8397b1dcdafULL);
  EXPECT_EQ(rng.next(), 0x6e789e6aa1b965f4ULL);
  EXPECT_EQ(rng.next(), 0x06c45d188009454fULL);
}

TEST(SimRng, SameSeedSameStream) {
  Rng a(42), b(42), c(43);
  bool differs = false;
  for (int i = 0; i < 1000; ++i) {
    const auto x = a.next();
    EXPECT_EQ(x, b.next());
    differs |= x != c.next();
  }
  EXPECT_TRUE(differs);
}

TEST(SimRng, BetweenStaysInsideInclusiveBoundsAndHitsBoth) {
  Rng rng(7);
  bool lo = false, hi = false;
  for (int i = 0; i < 10000; ++i) {
    const auto x = rng.between(-3, 3);
    ASSERT_GE(x, -3);
    ASSERT_LE(x, 3);
    lo |= x == -3;
    hi |= x == 3;
  }
  EXPECT_TRUE(lo && hi);
  EXPECT_EQ(rng.between(5, 5), 5);
  EXPECT_EQ(rng.below(0), 0U);
}

TEST(SimRng, BelowIsRoughlyUniform) {
  Rng rng(11);
  std::array<int, 10> counts{};
  constexpr int kDraws = 100000;
  for (int i = 0; i < kDraws; ++i) ++counts[rng.below(10)];
  // Each bucket expects 10,000; 5 sigma is about 475.
  for (auto c : counts) EXPECT_NEAR(c, kDraws / 10, 500);
}

TEST(SimRng, ChanceHonoursExtremesAndRate) {
  Rng rng(3);
  int hits = 0;
  for (int i = 0; i < 100000; ++i) {
    EXPECT_FALSE(rng.chance(0));
    EXPECT_TRUE(rng.chance(1'000'000));
    hits += rng.chance(250'000);
  }
  EXPECT_NEAR(hits, 25000, 700);
}

TEST(SimRng, StreamsAreIndependentAndStable) {
  std::set<std::uint64_t> firsts;
  for (std::uint64_t id = 0; id < 64; ++id) firsts.insert(Rng::stream(42, id).next());
  EXPECT_EQ(firsts.size(), 64U);
  // Deriving another stream does not disturb an existing one.
  auto a = Rng::stream(42, 5);
  auto b = Rng::stream(42, 5);
  (void)Rng::stream(42, 6).next();
  EXPECT_EQ(a.next(), b.next());
}

}  // namespace
}  // namespace ome::simtime
