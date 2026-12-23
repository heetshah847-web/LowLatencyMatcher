#pragma once

// P24: one hot decision written two ways. "Is this incoming limit order
// marketable against the opposite best price?" decides whether the engine
// goes down the matching path or the resting path. The kernels route a batch
// into marketable and resting index lists, as a gateway might before
// dispatch.
//
// Both kernels are noinline so their machine code can be read on its own
// (see bench/scripts/p24_disasm.sh).

#include <cstddef>
#include <cstdint>
#include <span>

#include "ome/contracts/types.hpp"

namespace ome::bench {

struct Incoming {
  Price price;
  Quantity qty;
  Side side;
};

struct Routed {
  std::size_t marketable = 0;
  std::size_t resting = 0;
};

// Readable: the condition reads like the matching rule, and the two outcomes
// go to two different lists.
inline bool crosses(const Incoming& o, Price best_bid, Price best_ask) {
  if (o.side == Side::Buy) return o.price >= best_ask;
  return o.price <= best_bid;
}

[[gnu::noinline]] inline Routed route_branchy(std::span<const Incoming> in, Price best_bid,
                                              Price best_ask, std::uint32_t* marketable,
                                              std::uint32_t* resting) {
  Routed n;
  for (std::size_t i = 0; i < in.size(); ++i) {
    if (crosses(in[i], best_bid, best_ask)) {
      marketable[n.marketable++] = static_cast<std::uint32_t>(i);
    } else {
      resting[n.resting++] = static_cast<std::uint32_t>(i);
    }
  }
  return n;
}

// Branchless: turn the side into a mask, select the edge price and flip the
// comparison with bit operations, then store the index into both lists and
// advance only one of them.
inline std::uint32_t crosses_bit(const Incoming& o, Price best_bid, Price best_ask) {
  const auto sell = static_cast<Price>(o.side);  // Buy = 0, Sell = 1
  const Price mask = -sell;                       // 0 for a buy, all ones for a sell
  const Price edge = best_ask ^ ((best_ask ^ best_bid) & mask);
  // Buy: d = price - ask. Sell: d = ~(price - bid - 1) = bid - price.
  const Price d = (o.price - edge - sell) ^ mask;
  return static_cast<std::uint32_t>(static_cast<std::uint64_t>(~d) >> 63);  // d >= 0
}

[[gnu::noinline]] inline Routed route_branchless(std::span<const Incoming> in, Price best_bid,
                                                 Price best_ask, std::uint32_t* marketable,
                                                 std::uint32_t* resting) {
  Routed n;
  for (std::size_t i = 0; i < in.size(); ++i) {
    const auto c = crosses_bit(in[i], best_bid, best_ask);
    marketable[n.marketable] = static_cast<std::uint32_t>(i);
    resting[n.resting] = static_cast<std::uint32_t>(i);
    n.marketable += c;
    n.resting += 1 - c;
  }
  return n;
}

}  // namespace ome::bench
