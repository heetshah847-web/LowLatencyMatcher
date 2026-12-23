#pragma once

#include <algorithm>
#include <array>
#include <random>

#include "ome/contracts/types.hpp"

namespace ome::bench {

// Fourteen resting adds, five successful cancels and a nine-maker sweep.
// Drain every block so even a very long run measures useful work at bounded
// depth rather than hitting the engine's capacity limit.
class Flow {
 public:
  explicit Flow(std::uint64_t seed, Symbol symbols = 1) : random_(seed), symbols_(symbols) {}
  Request next() {
    if (index_ == 0) {
      symbol_ = 1 + random_() % symbols_;
      side_ = random_() % 2 ? Side::Buy : Side::Sell;
    }
    const auto i = index_;
    index_ = (index_ + 1) % 20;
    if (i < 14) {
      ids_[i] = ++id_;
      const Price price = 1000 + static_cast<Price>(random_() % 64);
      return NewOrder{id_, symbol_, side_, OrderType::Limit, TimeInForce::GTC, price, 1, 1};
    }
    if (i < 19) {
      const auto j = i - 14;
      std::swap(ids_[j], ids_[j + random_() % (ids_.size() - j)]);
      return CancelOrder{ids_[j], symbol_, 1};
    }
    return NewOrder{++id_,
                    symbol_,
                    side_ == Side::Buy ? Side::Sell : Side::Buy,
                    OrderType::Market,
                    TimeInForce::IOC,
                    0,
                    9,
                    2};
  }

 private:
  std::mt19937_64 random_;
  const Symbol symbols_;
  Symbol symbol_{};
  Side side_{};
  OrderId id_{};
  std::array<OrderId, 14> ids_{};
  unsigned index_{};
};

}  // namespace ome::bench
