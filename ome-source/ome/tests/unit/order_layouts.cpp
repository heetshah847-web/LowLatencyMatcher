#include <gtest/gtest.h>

#include <cstdint>
#include <deque>
#include <random>
#include <tuple>
#include <unordered_map>
#include <vector>

#include "ome/memory/order_layouts.hpp"

namespace ome::layout {
namespace {

OrderRecord order(OrderId id, Price price, Quantity qty, Account account = 1) {
  OrderRecord r;
  r.id = id;
  r.price = price;
  r.qty = qty;
  r.account = account;
  r.seq = id * 3;
  r.timestamp = id * 7;
  r.symbol = 2;
  r.display = qty / 2;
  r.original_qty = qty;
  r.side = Side::Sell;
  r.type = OrderType::Limit;
  r.tif = TimeInForce::GTC;
  r.stp = Stp::CancelOldest;
  return r;
}

using Fill = std::tuple<OrderId, Account, Quantity>;

template <class Store>
class LayoutTest : public testing::Test {};
using Stores = testing::Types<AosStore, SoaStore, HotColdStore>;
TYPED_TEST_SUITE(LayoutTest, Stores);

TYPED_TEST(LayoutTest, StoresEveryFieldExactly) {
  Book<TypeParam> book(4, 8, 100);
  const auto r = order(9, 103, 50, 77);
  const Slot s = book.add(r);
  ASSERT_NE(s, kNil);
  auto expected = r;
  expected.prev = expected.next = kNil;
  EXPECT_EQ(book.read(s), expected);
  EXPECT_TRUE(book.valid());
}

TYPED_TEST(LayoutTest, FifoSweepAcrossLevels) {
  Book<TypeParam> book(8, 8, 100);
  book.add(order(1, 102, 5, 11));
  book.add(order(2, 101, 3, 12));
  book.add(order(3, 101, 4, 13));
  book.add(order(4, 105, 9, 14));
  EXPECT_EQ(book.best_tick(), 1u);
  std::vector<Fill> fills;
  auto sink = [&](OrderId id, Account a, Quantity q) { fills.emplace_back(id, a, q); };
  EXPECT_EQ(book.sweep(10, sink), 0u);
  EXPECT_EQ(fills, (std::vector<Fill>{{2, 12, 3}, {3, 13, 4}, {1, 11, 3}}));
  EXPECT_EQ(book.level(2).total, 2u);
  EXPECT_EQ(book.best_tick(), 2u);
  fills.clear();
  EXPECT_EQ(book.sweep(100, sink), 89u);
  EXPECT_EQ(fills, (std::vector<Fill>{{1, 11, 2}, {4, 14, 9}}));
  EXPECT_EQ(book.size(), 0u);
  EXPECT_EQ(book.best_tick(), 8u);
  EXPECT_TRUE(book.valid());
}

TYPED_TEST(LayoutTest, CancelHeadMiddleTailAndBest) {
  Book<TypeParam> book(8, 4, 10);
  const Slot a = book.add(order(1, 10, 1));
  const Slot b = book.add(order(2, 10, 2));
  const Slot c = book.add(order(3, 10, 3));
  const Slot d = book.add(order(4, 12, 4));
  book.cancel(b);
  EXPECT_TRUE(book.valid());
  book.cancel(a);
  EXPECT_EQ(book.level(0).total, 3u);
  book.cancel(c);
  EXPECT_EQ(book.best_tick(), 2u);
  EXPECT_TRUE(book.valid());
  book.cancel(d);
  EXPECT_EQ(book.size(), 0u);
  EXPECT_EQ(book.best_tick(), 4u);
  EXPECT_TRUE(book.valid());
}

TYPED_TEST(LayoutTest, RejectsWhenFullOrOutOfRange) {
  Book<TypeParam> book(2, 4, 10);
  EXPECT_EQ(book.add(order(1, 9, 1)), kNil);
  EXPECT_EQ(book.add(order(1, 14, 1)), kNil);
  const Slot first = book.add(order(1, 13, 1));
  EXPECT_NE(first, kNil);
  EXPECT_NE(book.add(order(2, 10, 1)), kNil);
  EXPECT_EQ(book.add(order(3, 10, 1)), kNil);
  book.cancel(first);
  EXPECT_EQ(book.add(order(3, 11, 1)), first) << "freed slots are reused LIFO";
  EXPECT_TRUE(book.valid());
}

}  // namespace
}  // namespace ome::layout
