#include <gtest/gtest.h>

#include <vector>

#include "ome/simtime/ledger.hpp"
#include "ome/simtime/rng.hpp"

namespace ome::simtime {
namespace {

TEST(Fees, ChargesRoundUpAndRebatesRoundDown) {
  EXPECT_EQ(FeeSchedule::fee(10'000, 1), 1);
  EXPECT_EQ(FeeSchedule::fee(10'001, 1), 2);   // 1.0001 ticks -> 2.
  EXPECT_EQ(FeeSchedule::fee(1, 1), 1);        // Any charge costs at least a tick.
  EXPECT_EQ(FeeSchedule::fee(0, 5), 0);
  EXPECT_EQ(FeeSchedule::fee(19'999, -1), -1);  // 1.9999 ticks rebate -> 1.
  EXPECT_EQ(FeeSchedule::fee(9'999, -1), 0);
  EXPECT_EQ(FeeSchedule::fee(10'000, 0), 0);
}

TEST(Fees, ExtremeValuesStayInRange) {
  const FeeSchedule max{.maker_bps = -10'000, .taker_bps = 10'000};
  ASSERT_TRUE(max.valid());
  const Quantity q = 0xffffffffU;
  EXPECT_EQ(max.charge(kMaxPrice, q, false), kMaxPrice * static_cast<std::int64_t>(q));
  EXPECT_EQ(max.charge(kMaxPrice, q, true), -kMaxPrice * static_cast<std::int64_t>(q));
  EXPECT_FALSE((FeeSchedule{.maker_bps = 10'001}.valid()));
  EXPECT_FALSE((FeeSchedule{.taker_bps = -10'001}.valid()));
}

TEST(LedgerTest, TracksPositionCashAndRoles) {
  const FeeSchedule fees{.maker_bps = -2, .taker_bps = 5};
  Ledger l;
  l.fill(Side::Buy, 1000, 30, false, fees);  // Taker: 30,000 notional, fee 15.
  EXPECT_EQ(l.position, 30);
  EXPECT_EQ(l.cash, -30'015);
  EXPECT_EQ(l.fees, 15);
  l.fill(Side::Sell, 1010, 30, true, fees);  // Maker: 30,300, rebate 6.
  EXPECT_EQ(l.position, 0);
  EXPECT_EQ(l.cash, -30'015 + 30'300 + 6);
  EXPECT_EQ(l.fees, 9);
  EXPECT_EQ(l.maker_fills, 1U);
  EXPECT_EQ(l.taker_fills, 1U);
  EXPECT_EQ(l.bought, 30U);
  EXPECT_EQ(l.sold, 30U);
  EXPECT_EQ(l.equity(5000), 291);  // Flat, so the mark does not matter.
  EXPECT_EQ(l.gross(5000), 300);
}

TEST(LedgerTest, MarkToMarketOfAnOpenPosition) {
  Ledger l;
  l.fill(Side::Sell, 200, 5, false, FeeSchedule{});
  EXPECT_EQ(l.equity(200), 0);
  EXPECT_EQ(l.equity(190), 50);  // Short gains when the price falls.
  EXPECT_EQ(l.equity(210), -50);
}

TEST(LedgerTest, TradesBetweenTradersConserveCashAndUnits) {
  // Every fill debits one side and credits the other. With fees, the venue's
  // account is the third party: traders' cash plus the fees sums to zero.
  const FeeSchedule fees{.maker_bps = -1, .taker_bps = 3};
  std::vector<Ledger> traders(4);
  std::int64_t venue = 0;
  Rng rng(1);
  for (int i = 0; i < 10'000; ++i) {
    const auto maker = rng.below(4), taker = (maker + 1 + rng.below(3)) % 4;
    const auto side = rng.below(2) ? Side::Buy : Side::Sell;
    const auto other = side == Side::Buy ? Side::Sell : Side::Buy;
    const auto price = static_cast<Price>(rng.between(1, kMaxPrice));
    const auto qty = static_cast<Quantity>(rng.between(1, 1000));
    traders[taker].fill(side, price, qty, false, fees);
    traders[maker].fill(other, price, qty, true, fees);
    venue += fees.charge(price, qty, false) + fees.charge(price, qty, true);
  }
  std::int64_t cash = 0, units = 0, paid = 0;
  for (const auto& t : traders) {
    cash += t.cash;
    units += t.position;
    paid += t.fees;
  }
  EXPECT_EQ(units, 0);
  EXPECT_EQ(paid, venue);
  EXPECT_EQ(cash + venue, 0);
}

}  // namespace
}  // namespace ome::simtime
