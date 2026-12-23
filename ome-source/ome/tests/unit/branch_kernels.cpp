#include <gtest/gtest.h>

#include <cstdint>
#include <random>
#include <vector>

#include "bench/branch_kernels.hpp"

namespace ome::bench {
namespace {
TEST(BranchKernels, DecisionsAgreeOnEveryPriceAndSide) {
  const std::pair<Price, Price> tops[] = {{999, 1001}, {1000, 1001}, {0, 1}, {0, kMaxPrice + 1},
                                          {kMaxPrice - 1, kMaxPrice}, {500, 500}};
  for (const auto& [bid, ask] : tops) {
    for (Price p = 0; p <= kMaxPrice + 1; ++p) {
      for (Side side : {Side::Buy, Side::Sell}) {
        const Incoming o{p, 1, side};
        const bool expected = side == Side::Buy ? p >= ask : p <= bid;
        ASSERT_EQ(crosses(o, bid, ask), expected) << p;
        ASSERT_EQ(crosses_bit(o, bid, ask), expected ? 1U : 0U) << p;
      }
    }
  }
}

TEST(BranchKernels, RoutesIdenticalListsForOddBatches) {
  std::mt19937_64 rng(42);
  for (std::size_t size : {0U, 1U, 2U, 3U, 7U, 63U, 64U, 65U, 1000U, 4099U}) {
    std::vector<Incoming> in(size);
    for (auto& o : in) {
      o.side = rng() & 1 ? Side::Buy : Side::Sell;
      o.price = 995 + static_cast<Price>(rng() % 11);  // straddles 999 / 1001
      o.qty = 1;
    }
    std::vector<std::uint32_t> am(size + 1), ar(size + 1), bm(size + 1), br(size + 1);
    const auto a = route_branchy(in, 999, 1001, am.data(), ar.data());
    const auto b = route_branchless(in, 999, 1001, bm.data(), br.data());
    ASSERT_EQ(a.marketable, b.marketable);
    ASSERT_EQ(a.resting, b.resting);
    ASSERT_EQ(a.marketable + a.resting, size);
    for (std::size_t i = 0; i < a.marketable; ++i) {
      ASSERT_EQ(am[i], bm[i]);
      EXPECT_TRUE(crosses(in[am[i]], 999, 1001));
    }
    for (std::size_t i = 0; i < a.resting; ++i) {
      ASSERT_EQ(ar[i], br[i]);
      EXPECT_FALSE(crosses(in[ar[i]], 999, 1001));
    }
  }
}
}  // namespace
}  // namespace ome::bench
