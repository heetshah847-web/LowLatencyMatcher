#include <gtest/gtest.h>

#include <algorithm>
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

// Independent model: one deque of (id, account, qty) per tick.
struct Reference {
  struct Resting {
    OrderId id;
    Account account;
    Quantity qty;
  };
  explicit Reference(std::size_t levels) : levels(levels) {}
  std::vector<std::deque<Resting>> levels;
  void add(std::size_t tick, OrderId id, Account a, Quantity q) { levels[tick].push_back({id, a, q}); }
  void cancel(std::size_t tick, OrderId id) {
    auto& l = levels[tick];
    for (auto it = l.begin(); it != l.end(); ++it)
      if (it->id == id) {
        l.erase(it);
        return;
      }
    FAIL() << "unknown id " << id;
  }
  Quantity sweep(Quantity qty, std::vector<Fill>& fills) {
    for (auto& l : levels)
      while (qty && !l.empty()) {
        auto& r = l.front();
        const Quantity t = std::min(qty, r.qty);
        fills.emplace_back(r.id, r.account, t);
        qty -= t;
        r.qty -= t;
        if (!r.qty) l.pop_front();
      }
    return qty;
  }
};

// The same seeded add/cancel/sweep stream drives the reference model and the
// book. Fills, level totals and every stored field must agree, and all three
// layouts must produce identical fill sequences.
TYPED_TEST(LayoutTest, RandomStreamMatchesReference) {
  constexpr std::uint32_t kLevels = 32;
  constexpr std::size_t kCapacity = 600;
  for (std::uint64_t seed : {1u, 2u, 3u, 4u}) {
    Book<TypeParam> book(kCapacity, kLevels, 1000);
    Reference ref(kLevels);
    std::unordered_map<OrderId, std::pair<Slot, OrderRecord>> live;
    std::vector<OrderId> ids;
    std::mt19937_64 rng(seed);
    OrderId next = 1;
    for (int op = 0; op < 30000; ++op) {
      const auto roll = rng() % 100;
      if (roll < 55 || ids.empty()) {
        const auto tick = rng() % kLevels;
        auto r = order(next, static_cast<Price>(1000 + tick), static_cast<Quantity>(1 + rng() % 50),
                       static_cast<Account>(rng() % 8));
        const Slot s = book.add(r);
        if (live.size() == kCapacity) {
          ASSERT_EQ(s, kNil);
          continue;
        }
        ASSERT_NE(s, kNil);
        r.prev = r.next = kNil;
        live.emplace(next, std::pair{s, r});
        ids.push_back(next);
        ref.add(tick, next, r.account, r.qty);
        ++next;
      } else if (roll < 85) {
        const auto at = rng() % ids.size();
        const auto id = ids[at];
        ids[at] = ids.back();
        ids.pop_back();
        const auto [slot, r] = live.at(id);
        book.cancel(slot);
        ref.cancel(static_cast<std::size_t>(r.price - 1000), id);
        live.erase(id);
      } else {
        const auto qty = static_cast<Quantity>(1 + rng() % 200);
        std::vector<Fill> got, want;
        const auto left =
            book.sweep(qty, [&](OrderId id, Account a, Quantity q) { got.emplace_back(id, a, q); });
        ASSERT_EQ(left, ref.sweep(qty, want));
        ASSERT_EQ(got, want) << "seed " << seed << " op " << op;
        for (const auto& [id, a, q] : got) {
          auto& entry = live.at(id);
          entry.second.qty -= q;
          if (!entry.second.qty) {
            live.erase(id);
            ids.erase(std::find(ids.begin(), ids.end(), id));
          }
        }
      }
      ASSERT_EQ(book.size(), live.size());
      if (op % 1000 == 0) {
        ASSERT_TRUE(book.valid()) << "seed " << seed << " op " << op;
        for (std::size_t t = 0; t < kLevels; ++t) {
          std::uint64_t total = 0;
          for (const auto& r : ref.levels[t]) total += r.qty;
          ASSERT_EQ(book.level(t).total, total);
        }
        for (const auto& [id, entry] : live) {
          auto got = book.read(entry.first);
          got.prev = got.next = kNil;
          ASSERT_EQ(got, entry.second) << id;
        }
      }
    }
    ASSERT_TRUE(book.valid());
  }
}

}  // namespace
}  // namespace ome::layout
