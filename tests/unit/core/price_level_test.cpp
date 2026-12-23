#include "ome/core/price_level.hpp"

#include <gtest/gtest.h>

namespace ome {
namespace {

using namespace ome::literals;

Order make(OrderId id, Quantity qty) {
  Order o;
  o.id = id;
  o.qty = qty;
  o.remaining = qty;
  return o;
}

TEST(PriceLevel, StartsEmpty) {
  PriceLevel level{100_px};
  EXPECT_TRUE(level.empty());
  EXPECT_EQ(level.size(), 0u);
  EXPECT_EQ(level.total_quantity(), 0_qty);
  EXPECT_EQ(level.front(), nullptr);
  EXPECT_EQ(level.pop_front(), nullptr);
  EXPECT_EQ(level.price(), 100_px);
}

TEST(PriceLevel, PushBackKeepsFifoOrderAndTotals) {
  PriceLevel level{100_px};
  Order a = make(1_oid, 10_qty), b = make(2_oid, 20_qty),
        c = make(3_oid, 30_qty);
  level.push_back(&a);
  level.push_back(&b);
  level.push_back(&c);
  EXPECT_EQ(level.size(), 3u);
  EXPECT_EQ(level.total_quantity(), 60_qty);
  EXPECT_EQ(level.pop_front(), &a);
  EXPECT_EQ(level.pop_front(), &b);
  EXPECT_EQ(level.pop_front(), &c);
  EXPECT_TRUE(level.empty());
  EXPECT_EQ(level.total_quantity(), 0_qty);
}

TEST(PriceLevel, RemoveFromMiddleHeadAndTail) {
  PriceLevel level{100_px};
  Order a = make(1_oid, 10_qty), b = make(2_oid, 20_qty),
        c = make(3_oid, 30_qty), d = make(4_oid, 40_qty);
  for (Order* o : {&a, &b, &c, &d}) level.push_back(o);

  level.remove(&b);  // middle
  EXPECT_EQ(a.next, &c);
  EXPECT_EQ(c.prev, &a);
  level.remove(&a);  // head
  EXPECT_EQ(level.front(), &c);
  level.remove(&d);  // tail
  EXPECT_EQ(level.back(), &c);
  EXPECT_EQ(level.size(), 1u);
  EXPECT_EQ(level.total_quantity(), 30_qty);
  EXPECT_EQ(b.prev, nullptr);
  EXPECT_EQ(b.next, nullptr);
}

TEST(PriceLevel, ReduceUpdatesOrderAndTotal) {
  PriceLevel level{100_px};
  Order a = make(1_oid, 10_qty), b = make(2_oid, 20_qty);
  level.push_back(&a);
  level.push_back(&b);
  level.reduce(&a, 4_qty);
  EXPECT_EQ(a.remaining, 6_qty);
  EXPECT_EQ(level.total_quantity(), 26_qty);
  level.remove(&a);
  EXPECT_EQ(level.total_quantity(), 20_qty);
}

}  // namespace
}  // namespace ome
