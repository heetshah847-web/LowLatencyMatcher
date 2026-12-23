#pragma once
#include <cstdint>

#include "ome/contracts/types.hpp"

// Simulated-trading accounting for one account on one symbol. Nothing here
// touches the engine: the ledger is fed the account's fills and the mid price
// in force when each fill happened.
namespace ome::sim {

// Fixed-point money: kScale units per price tick per unit of quantity, so a
// mid price halfway between two ticks is still exact. With prices below 2^16
// and kScale = 100 one fill is below 2^55 units; sums over a simulation stay
// far below the int64 limit.
using Money = std::int64_t;
constexpr Money kScale = 100;
static_assert(kScale % 2 == 0, "a half-tick mid must be representable");

constexpr Money money(Price price) { return static_cast<Money>(price) * kScale; }
// The mid of a two-sided market in money units; 0 when a side is missing.
constexpr Money mid_of(Price bid, Price ask) {
  return bid > 0 && ask > 0 ? (money(bid) + money(ask)) / 2 : 0;
}

// Per-unit fees in money units. A negative fee is a rebate. The maker is the
// resting order, the taker the incoming one.
struct Fees {
  Money maker = 0;
  Money taker = 0;
  bool operator==(const Fees&) const = default;
};

struct Ledger {
  std::int64_t position = 0;  // Units held; negative is short.
  Money cash = 0;             // Trade proceeds only. Fees are kept apart.
  Money fees = 0;             // Net fees paid; negative means net rebates.
  // Edge against the reference at each fill: (ref - price) per unit bought
  // and (price - ref) per unit sold. The reference is the mid, or a fallback
  // the caller marks `one_sided` (such as the last trade) when the book has
  // only one side. Fills with no reference add nothing and count as unmarked.
  Money spread = 0;
  std::uint64_t fills = 0, maker_fills = 0, one_sided = 0, unmarked = 0;
  std::uint64_t bought = 0, sold = 0;

  void fill(Side side, Price price, Quantity qty, bool maker, Money mid, const Fees& fee,
            bool fallback = false) {
    const auto units = static_cast<std::int64_t>(qty);
    const auto value = money(price) * units;
    if (side == Side::Buy) {
      position += units;
      bought += qty;
      cash -= value;
    } else {
      position -= units;
      sold += qty;
      cash += value;
    }
    fees += (maker ? fee.maker : fee.taker) * units;
    ++fills;
    maker_fills += maker;
    if (mid) {
      one_sided += fallback;
      const auto edge = side == Side::Buy ? mid - money(price) : money(price) - mid;
      spread += edge * units;
    } else {
      ++unmarked;
    }
  }
  // Mark-to-market profit or loss at `mark` (money units per unit): what the
  // account would have if it could close its position at that price, net of
  // fees already paid. The account starts flat with no cash.
  [[nodiscard]] constexpr Money pnl(Money mark) const {
    return cash - fees + static_cast<Money>(position) * mark;
  }
  // Trading profit split as spread captured plus the move of the mark against
  // the inventory: pnl(mark) == spread - fees + inventory_pnl(mark).
  [[nodiscard]] constexpr Money inventory_pnl(Money mark) const {
    return pnl(mark) + fees - spread;
  }
  bool operator==(const Ledger&) const = default;
};

}  // namespace ome::sim
