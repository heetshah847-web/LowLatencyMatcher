#include <gtest/gtest.h>

#include <limits>

#include "ome/sim/ledger.hpp"

namespace ome::sim {
namespace {

TEST(Ledger, MidIsExactAtHalfTicks) {
  EXPECT_EQ(mid_of(100, 101), 100 * kScale + kScale / 2);
  EXPECT_EQ(mid_of(100, 102), 101 * kScale);
  EXPECT_EQ(mid_of(0, 101), 0);
  EXPECT_EQ(mid_of(100, 0), 0);
}

TEST(Ledger, RoundTripEarnsTheQuotedSpread) {
  Ledger l;
  const auto mid = mid_of(99, 101);
  l.fill(Side::Buy, 99, 10, true, mid, {});
  l.fill(Side::Sell, 101, 10, true, mid, {});
  EXPECT_EQ(l.position, 0);
  EXPECT_EQ(l.cash, 20 * kScale);
  EXPECT_EQ(l.spread, 20 * kScale);
  EXPECT_EQ(l.pnl(mid), 20 * kScale);
  EXPECT_EQ(l.inventory_pnl(mid), 0);
  EXPECT_EQ(l.fills, 2U);
  EXPECT_EQ(l.maker_fills, 2U);
  EXPECT_EQ(l.bought, 10U);
  EXPECT_EQ(l.sold, 10U);
}

TEST(Ledger, FeesAndRebatesBySide) {
  Ledger l;
  const Fees fee{-2, 5};  // Maker rebate of 2, taker fee of 5 per unit.
  l.fill(Side::Buy, 100, 4, true, mid_of(99, 101), fee);
  l.fill(Side::Sell, 100, 3, false, mid_of(99, 101), fee);
  EXPECT_EQ(l.fees, -2 * 4 + 5 * 3);
  EXPECT_EQ(l.position, 1);
  EXPECT_EQ(l.maker_fills, 1U);
  // Bought at mid, sold at mid: only fees and the open unit matter.
  EXPECT_EQ(l.pnl(money(100)), -l.fees);
  EXPECT_EQ(l.pnl(money(110)), -l.fees + 10 * kScale);
}

TEST(Ledger, MarkToMarketSplitsIntoSpreadFeesAndInventory) {
  Ledger l;
  const Fees fee{1, 3};
  l.fill(Side::Buy, 99, 5, true, mid_of(99, 101), fee);    // +1 tick edge per unit
  l.fill(Side::Buy, 102, 2, false, mid_of(101, 103), fee);  // -0 edge, paid the mid
  l.fill(Side::Sell, 98, 3, false, mid_of(97, 99), fee);    // sold at mid after a drop
  for (const Price mark : {90, 98, 100, 105}) {
    const auto m = money(mark);
    EXPECT_EQ(l.pnl(m), l.spread - l.fees + l.inventory_pnl(m)) << mark;
  }
  EXPECT_EQ(l.spread, 5 * kScale);
  EXPECT_EQ(l.position, 4);
  // Inventory P&L is each fill's quantity times the mark's move from its mid.
  const auto m = money(100);
  EXPECT_EQ(l.inventory_pnl(m), 5 * (m - mid_of(99, 101)) + 2 * (m - mid_of(101, 103)) +
                                    3 * (mid_of(97, 99) - m));
}

TEST(Ledger, OneSidedFillsWithoutAMidAreUnmarked) {
  Ledger l;
  l.fill(Side::Sell, 100, 7, true, 0, {});
  EXPECT_EQ(l.unmarked, 1U);
  EXPECT_EQ(l.spread, 0);
  EXPECT_EQ(l.position, -7);
  EXPECT_EQ(l.pnl(money(100)), 0);
  EXPECT_EQ(l.pnl(money(101)), -7 * kScale);
}

TEST(Ledger, FallbackReferenceIsCountedAsOneSided) {
  Ledger l;
  l.fill(Side::Buy, 99, 2, true, money(100), {}, true);
  l.fill(Side::Buy, 99, 2, true, mid_of(98, 102), {});
  EXPECT_EQ(l.one_sided, 1U);
  EXPECT_EQ(l.unmarked, 0U);
  EXPECT_EQ(l.spread, 2 * kScale + 2 * kScale);
}

TEST(Ledger, ExtremesStayExact) {
  Ledger l;
  const auto q = std::numeric_limits<Quantity>::max();
  l.fill(Side::Buy, kMaxPrice, q, false, mid_of(kMaxPrice - 1, kMaxPrice), {});
  l.fill(Side::Sell, kMaxPrice, q, false, mid_of(kMaxPrice - 1, kMaxPrice), {});
  EXPECT_EQ(l.cash, 0);
  EXPECT_EQ(l.position, 0);
  EXPECT_EQ(l.spread, 0);
}

}  // namespace
}  // namespace ome::sim
