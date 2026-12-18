#include "ome/price_level.hpp"

#include <gtest/gtest.h>

namespace ome {
namespace {

Order make(OrderId id, Quantity qty) {
  Order o;
  o.id = id;
  o.qty = qty;
  o.remaining = qty;
  return o;
}

TEST(PriceLevel, StartsEmpty) {
  PriceLevel level{100};
  EXPECT_TRUE(level.empty());
  EXPECT_EQ(level.size(), 0u);
  EXPECT_EQ(level.total_quantity(), 0);
  EXPECT_EQ(level.front(), nullptr);
  EXPECT_EQ(level.pop_front(), nullptr);
  EXPECT_EQ(level.price(), 100);
}

TEST(PriceLevel, PushBackKeepsFifoOrderAndTotals) {
  PriceLevel level{100};
  Order a = make(1, 10), b = make(2, 20), c = make(3, 30);
  level.push_back(&a);
  level.push_back(&b);
  level.push_back(&c);
  EXPECT_EQ(level.size(), 3u);
  EXPECT_EQ(level.total_quantity(), 60);
  EXPECT_EQ(level.pop_front(), &a);
  EXPECT_EQ(level.pop_front(), &b);
  EXPECT_EQ(level.pop_front(), &c);
  EXPECT_TRUE(level.empty());
  EXPECT_EQ(level.total_quantity(), 0);
}

TEST(PriceLevel, RemoveFromMiddleHeadAndTail) {
  PriceLevel level{100};
  Order a = make(1, 10), b = make(2, 20), c = make(3, 30), d = make(4, 40);
  for (Order* o : {&a, &b, &c, &d}) level.push_back(o);

  level.remove(&b);  // middle
  EXPECT_EQ(a.next, &c);
  EXPECT_EQ(c.prev, &a);
  level.remove(&a);  // head
  EXPECT_EQ(level.front(), &c);
  level.remove(&d);  // tail
  EXPECT_EQ(level.back(), &c);
  EXPECT_EQ(level.size(), 1u);
  EXPECT_EQ(level.total_quantity(), 30);
  EXPECT_EQ(b.prev, nullptr);
  EXPECT_EQ(b.next, nullptr);
}

TEST(PriceLevel, ReduceUpdatesOrderAndTotal) {
  PriceLevel level{100};
  Order a = make(1, 10), b = make(2, 20);
  level.push_back(&a);
  level.push_back(&b);
  level.reduce(&a, 4);
  EXPECT_EQ(a.remaining, 6);
  EXPECT_EQ(level.total_quantity(), 26);
  level.remove(&a);
  EXPECT_EQ(level.total_quantity(), 20);
}

}  // namespace
}  // namespace ome
