#include <gtest/gtest.h>

#include <cstdlib>
#include <random>
#include <string>

#include "bench/histogram.hpp"
#include "tests/reference/differential.hpp"

namespace {
template <bool Optimized>
void exercise(std::size_t capacity, std::size_t steps, std::uint64_t seed) {
  SCOPED_TRACE("seed " + std::to_string(seed));
  std::mt19937_64 rng(seed);
  ome::reference::Differential<Optimized> diff(capacity);
  for (std::size_t i = 0; i < steps; ++i) diff.step(rng());
  diff.check();
  diff.reset();
  diff.check();
}
TEST(Differential, SeededFlow) {
  const auto* value = std::getenv("OME_STEPS");
  exercise<true>(48, value ? std::stoull(value) : 50000, 0x51ded);
}
TEST(Differential, TinyCapacity) { exercise<true>(3, 5000, 13); }
TEST(Differential, BaselineFlow) { exercise<false>(32, 10000, 610); }
TEST(Histogram, RanksAndBoundaries) {
  ome::Histogram h;
  EXPECT_EQ(h.percentile(50), 0u);
  for (int i = 1; i <= 100; ++i) h.add(i);
  EXPECT_EQ(h.count(), 100u);
  EXPECT_EQ(h.percentile(50), 50u);
  EXPECT_EQ(h.percentile(99), 99u);
  h.add(129);
  EXPECT_EQ(h.percentile(99.9), 128u);
  h.add(UINT64_MAX);
  EXPECT_EQ(h.max(), UINT64_MAX);
  EXPECT_EQ(h.percentile(99.9), UINT64_MAX << 57);
}
}  // namespace
