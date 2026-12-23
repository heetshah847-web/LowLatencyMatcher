#pragma once
#include <algorithm>
#include <cstdint>

#include "ome/contracts/types.hpp"
#include "ome/sim/ledger.hpp"

namespace ome::sim {

struct QuoteConfig {
  Price half_spread = 2;  // Ticks from the reservation price to each quote.
  Quantity size = 10;     // Units per side before the inventory limit applies.
  // Hard limit on |position|. A side is sized so that even if every resting
  // unit filled, the position would stay within it.
  std::int64_t limit = 100;
  // The reservation price moves one tick against the inventory per `skew`
  // units held. 0 disables skew.
  std::int64_t skew = 20;
  Price start = 10000;  // Fair value before any market data.
  bool operator==(const QuoteConfig&) const = default;
};
constexpr bool valid(const QuoteConfig& c) {
  return c.half_spread >= 0 && c.half_spread < kMaxPrice && c.size > 0 && c.limit > 0 &&
         c.skew >= 0 && c.start >= 1 && c.start <= kMaxPrice;
}

// A two-sided target. A zero quantity means no order on that side.
struct Quote {
  Price bid = 0;
  Quantity bid_qty = 0;
  Price ask = 0;
  Quantity ask_qty = 0;
  bool operator==(const Quote&) const = default;
};

namespace detail {
constexpr Money floor_div(Money a, Money b) { return a / b - (a % b != 0 && (a < 0) != (b < 0)); }
constexpr Money ceil_div(Money a, Money b) { return -floor_div(-a, b); }
}  // namespace detail

// What to quote around `fair` (money units) while holding `position`.
// `touch_bid` and `touch_ask` are the best prices the rest of the market
// shows (0 if none): quotes never cross them, so the maker never takes.
//
// reservation = fair - position * kScale / skew
// bid = floor(reservation) - half_spread, ask = ceil(reservation) + half_spread
// bid size = min(size, limit - position), ask size = min(size, limit + position)
constexpr Quote quote(const QuoteConfig& c, Money fair, std::int64_t position,
                      Price touch_bid = 0, Price touch_ask = 0) {
  Money reservation = fair;
  if (c.skew) reservation -= detail::floor_div(position * kScale, c.skew);
  const auto spread = money(c.half_spread);
  auto bid = detail::floor_div(reservation - spread, kScale);
  auto ask = detail::ceil_div(reservation + spread, kScale);
  if (ask <= bid) ask = bid + 1;  // half_spread 0 on an exact tick.
  if (touch_ask) bid = std::min<Money>(bid, touch_ask - 1);
  if (touch_bid) ask = std::max<Money>(ask, touch_bid + 1);

  Quote q;
  const auto room = [&](std::int64_t free) -> Quantity {
    return free <= 0 ? 0 : static_cast<Quantity>(std::min<std::int64_t>(c.size, free));
  };
  if (const auto n = room(c.limit - position); n && bid >= 1 && bid <= kMaxPrice) {
    q.bid = static_cast<Price>(bid);
    q.bid_qty = n;
  }
  if (const auto n = room(c.limit + position); n && ask >= 1 && ask <= kMaxPrice) {
    q.ask = static_cast<Price>(ask);
    q.ask_qty = n;
  }
  return q;
}

}  // namespace ome::sim
