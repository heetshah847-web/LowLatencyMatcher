#include "ome/contracts/types.hpp"

#include <gtest/gtest.h>

#include <sstream>
#include <type_traits>
#include <unordered_map>

namespace ome {
namespace {

using namespace ome::literals;

template <class T>
concept Addable = requires(T a, T b) { a + b; };

// Construction from the raw integer must be explicit.
static_assert(!std::is_convertible_v<std::int64_t, Price>);
static_assert(!std::is_convertible_v<std::uint64_t, OrderId>);
static_assert(std::is_constructible_v<Price, std::int64_t>);

// Different strong types never mix.
static_assert(!std::is_constructible_v<Price, Quantity>);
static_assert(!std::is_constructible_v<Quantity, Price>);
static_assert(!std::is_constructible_v<SymbolId, OrderId>);
static_assert(!std::is_constructible_v<AccountId, SymbolId>);
static_assert(!std::equality_comparable_with<Price, Quantity>);

// Only Price and Quantity do arithmetic.
static_assert(Addable<Price>);
static_assert(Addable<Quantity>);
static_assert(!Addable<OrderId>);
static_assert(!Addable<SymbolId>);
static_assert(!Addable<Sequence>);

TEST(StrongType, DefaultIsZero) {
  EXPECT_EQ(Price{}.value(), 0);
  EXPECT_EQ(OrderId{}.value(), 0u);
}

TEST(StrongType, ComparesLikeTheUnderlyingValue) {
  EXPECT_LT(99_px, 100_px);
  EXPECT_GT(Quantity{5}, Quantity{-5});
  EXPECT_EQ(7_oid, OrderId{7});
  EXPECT_NE(1_sym, 2_sym);
}

TEST(StrongType, ArithmeticOnPriceAndQuantity) {
  Quantity q = 10_qty;
  q += 5_qty;
  q -= 3_qty;
  EXPECT_EQ(q, 12_qty);
  EXPECT_EQ(100_px - 3_px, 97_px);
  EXPECT_EQ(100_px + 3_px, 103_px);
  EXPECT_EQ((-5_qty).value(), -5);
}

TEST(StrongType, UsableAsHashMapKey) {
  std::unordered_map<OrderId, int> m;
  m[1_oid] = 10;
  m[2_oid] = 20;
  EXPECT_EQ(m.at(1_oid), 10);
  EXPECT_EQ(m.at(2_oid), 20);
  EXPECT_FALSE(m.contains(3_oid));
}

TEST(StrongType, PrintsTheValue) {
  std::ostringstream os;
  os << 42_px << ' ' << 7_acct;
  EXPECT_EQ(os.str(), "42 7");
}

}  // namespace
}  // namespace ome
