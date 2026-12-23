#pragma once
#include <cstdint>

#include "ome/contracts/types.hpp"

// Fees, cash and position of one simulated trader (P40). All amounts are
// integers in price ticks: a fill of 3 units at 1000 moves 3000 of cash.
namespace ome::simtime {

// Fees in basis points of notional (price x qty), by liquidity role. A
// negative rate is a rebate. Rounding always favours the venue: a charge
// rounds up, a rebate rounds down, so the venue never pays out a fraction of
// a tick it did not earn.
struct FeeSchedule {
  std::int32_t maker_bps = 0;
  std::int32_t taker_bps = 0;

  // |bps| <= 10,000 keeps price x qty x bps within 64 bits for every valid
  // price (<= 65,535) and quantity (< 2^32).
  [[nodiscard]] constexpr bool valid() const {
    return maker_bps >= -10'000 && maker_bps <= 10'000 && taker_bps >= -10'000 &&
           taker_bps <= 10'000;
  }
  // Fee the trader pays for one fill; negative when it earns a rebate.
  [[nodiscard]] static constexpr std::int64_t fee(std::int64_t notional, std::int32_t bps) {
    if (bps >= 0) return (notional * bps + 9'999) / 10'000;
    return -((notional * -bps) / 10'000);
  }
  [[nodiscard]] constexpr std::int64_t charge(Price price, Quantity qty, bool maker) const {
    return fee(price * static_cast<std::int64_t>(qty), maker ? maker_bps : taker_bps);
  }
};

struct Ledger {
  std::int64_t position = 0;  // Units; positive is long.
  std::int64_t cash = 0;      // Ticks, after fees.
  std::int64_t fees = 0;      // Ticks paid; negative means net rebates.
  std::uint64_t bought = 0, sold = 0;
  std::uint64_t maker_fills = 0, taker_fills = 0;

  void fill(Side side, Price price, Quantity qty, bool maker, const FeeSchedule& schedule) {
    const auto notional = price * static_cast<std::int64_t>(qty);
    const auto fee = schedule.charge(price, qty, maker);
    if (side == Side::Buy) {
      position += qty;
      cash -= notional;
      bought += qty;
    } else {
      position -= qty;
      cash += notional;
      sold += qty;
    }
    cash -= fee;
    fees += fee;
    ++(maker ? maker_fills : taker_fills);
  }
  // Mark-to-market equity: cash plus the position valued at `mark`.
  [[nodiscard]] std::int64_t equity(Price mark) const { return cash + position * mark; }
  // Equity before fees, to separate trading edge from fee drag.
  [[nodiscard]] std::int64_t gross(Price mark) const { return equity(mark) + fees; }
};

}  // namespace ome::simtime
