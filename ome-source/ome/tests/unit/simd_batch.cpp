#include <gtest/gtest.h>

#include <algorithm>
#include <cstdint>
#include <limits>
#include <random>
#include <string>
#include <vector>

#include "ome/simd/batch.hpp"

namespace ome::simd {
namespace {

class SimdTest : public testing::TestWithParam<Isa> {
 protected:
  void SetUp() override {
    if (!supported(GetParam())) GTEST_SKIP() << name(GetParam()) << " not supported here";
  }
};
INSTANTIATE_TEST_SUITE_P(AllIsas, SimdTest, testing::Values(Isa::Scalar, Isa::Avx2, Isa::Avx512),
                         [](const auto& info) { return std::string(name(info.param)); });

constexpr Price kPrices[] = {std::numeric_limits<Price>::min(), -1, 0, 1, 2, kMaxPrice - 1,
                             kMaxPrice, kMaxPrice + 1, std::numeric_limits<Price>::max()};
constexpr Quantity kQtys[] = {0, 1, 2, 999'999'999, 1'000'000'000, 1'000'000'001,
                              0x7FFFFFFF, 0x80000000, std::numeric_limits<Quantity>::max()};

// Batches of every size from 0 to 300 at every start offset 0..3, so the
// vector loops, their scalar tails and unaligned loads are all exercised.
TEST_P(SimdTest, ValidateMatchesScalarForOddSizesAndOffsets) {
  std::mt19937_64 rng(7);
  std::vector<Price> price(304);
  std::vector<Quantity> qty(304);
  for (std::size_t i = 0; i < price.size(); ++i) {
    // Mostly boundary values, some random ones.
    price[i] = rng() % 4 ? kPrices[rng() % std::size(kPrices)] : static_cast<Price>(rng());
    qty[i] = rng() % 4 ? kQtys[rng() % std::size(kQtys)] : static_cast<Quantity>(rng());
  }
  for (std::size_t offset = 0; offset < 4; ++offset)
    for (std::size_t n = 0; n + offset <= 300; ++n) {
      std::vector<std::uint8_t> want(n + 1, 0xAA), got(n + 1, 0xAA);
      const auto w = scalar::validate_orders(&price[offset], &qty[offset], n, want.data());
      const auto g = validate_orders(GetParam(), &price[offset], &qty[offset], n, got.data());
      ASSERT_EQ(g, w) << "n " << n << " offset " << offset;
      ASSERT_EQ(got, want) << "n " << n << " offset " << offset;
      ASSERT_EQ(got[n], 0xAA) << "wrote past the batch";
    }
}

TEST_P(SimdTest, ValidateEveryBoundaryPair) {
  std::vector<Price> price;
  std::vector<Quantity> qty;
  for (auto p : kPrices)
    for (auto q : kQtys) {
      price.push_back(p);
      qty.push_back(q);
    }
  std::vector<std::uint8_t> ok(price.size());
  const auto valid = validate_orders(GetParam(), price.data(), qty.data(), price.size(), ok.data());
  std::size_t expected = 0;
  for (std::size_t i = 0; i < price.size(); ++i) {
    const bool good =
        price[i] >= 1 && price[i] <= kMaxPrice && qty[i] >= 1 && qty[i] <= 1'000'000'000;
    ASSERT_EQ(ok[i], good) << price[i] << ' ' << qty[i];
    expected += good;
  }
  EXPECT_EQ(valid, expected);
  EXPECT_EQ(valid, 4u * 4u);  // prices 1, 2, max-1, max with qty 1, 2, 999999999, 1e9
}

TEST_P(SimdTest, ValidateHonoursCustomLimits) {
  const std::vector<Price> price{1, 10, 11, 10, 5, 0, 7, 8, 9, 10, 11, 12, 1, 2, 3, 4, 5, 6};
  const std::vector<Quantity> qty{1, 5, 5, 6, 5, 5, 0, 5, 5, 5, 5, 5, 5, 5, 5, 5, 5, 6};
  const OrderLimits limits{10, 5};
  std::vector<std::uint8_t> want(price.size()), got(price.size());
  const auto w = scalar::validate_orders(price.data(), qty.data(), price.size(), want.data(), limits);
  const auto g =
      validate_orders(GetParam(), price.data(), qty.data(), price.size(), got.data(), limits);
  EXPECT_EQ(g, w);
  EXPECT_EQ(got, want);
  EXPECT_EQ(w, 11u);
  // INT64_MAX as the price limit must not overflow inside the comparison.
  const OrderLimits wide{std::numeric_limits<Price>::max(), std::numeric_limits<Quantity>::max()};
  const std::vector<Price> big(17, std::numeric_limits<Price>::max());
  const std::vector<Quantity> big_qty(17, std::numeric_limits<Quantity>::max());
  std::vector<std::uint8_t> all(17);
  EXPECT_EQ(validate_orders(GetParam(), big.data(), big_qty.data(), 17, all.data(), wide), 17u);
}

TEST_P(SimdTest, FirstNonzeroAtEveryPosition) {
  for (std::size_t offset = 0; offset < 3; ++offset)
    for (std::size_t n = 0; n <= 70; ++n) {
      std::vector<std::uint64_t> words(n + offset, 0);
      ASSERT_EQ(first_nonzero(GetParam(), words.data() + offset, n), n) << "all zero";
      for (std::size_t at = 0; at < n; ++at)
        for (std::uint64_t bit : {1ULL, 1ULL << 63}) {
          std::fill(words.begin(), words.end(), 0);
          words[offset + at] = bit;
          if (at + 1 < n) words[offset + n - 1] = ~0ULL;  // later words must not win
          ASSERT_EQ(first_nonzero(GetParam(), words.data() + offset, n), at)
              << "n " << n << " at " << at << " offset " << offset;
        }
    }
}

TEST_P(SimdTest, FirstNonzeroIgnoresWordsBeforeTheBatch) {
  std::vector<std::uint64_t> words(40, 0);
  words[0] = 5;
  EXPECT_EQ(first_nonzero(GetParam(), words.data() + 1, 39), 39u);
}

TEST(SimdDispatch, BestIsaIsSupportedAndCapped) {
  EXPECT_TRUE(supported(best_isa()));
  EXPECT_EQ(best_isa(Isa::Scalar), Isa::Scalar);
  EXPECT_LE(best_isa(Isa::Avx2), Isa::Avx2);
  EXPECT_TRUE(supported(Isa::Scalar));
}

}  // namespace
}  // namespace ome::simd
