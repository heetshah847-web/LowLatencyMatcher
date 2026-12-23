#pragma once

#include <random>
#include <utility>
#include <vector>

#include "ome/contracts/types.hpp"

namespace ome::bench {

// Market-data workload: resting limits around a common mid (60%), cancels
// (28%), modifies (12%) and a few market orders, on `symbols` symbols. Unlike
// Flow it leaves a standing book of a few hundred levels, so snapshots and
// level updates resemble a live feed.
class BookFlow {
 public:
  explicit BookFlow(std::uint64_t seed, Symbol symbols = 4)
      : random_(seed), symbols_(symbols) {}
  Request next() {
    const auto k = random_() % 100;
    if (k < 60 || live_.size() < 8) {
      const Symbol symbol = 1 + random_() % symbols_;
      const auto side = random_() % 2 ? Side::Buy : Side::Sell;
      const Price offset = static_cast<Price>(random_() % 40) - 4;
      const Price price = side == Side::Buy ? 1000 - offset : 1000 + offset;
      const Quantity qty = 1 + random_() % 20;
      if (live_.size() > 4096) live_.erase(live_.begin(), live_.begin() + 1024);
      live_.push_back({++id_, symbol});
      if (k < 4)
        return NewOrder{id_, symbol, side, OrderType::Market, TimeInForce::IOC, 0, qty * 3, 2};
      return NewOrder{id_, symbol, side, OrderType::Limit, TimeInForce::GTC, price, qty, 1};
    }
    const auto i = random_() % live_.size();
    const auto [id, symbol] = live_[i];
    if (k < 88) {
      live_[i] = live_.back();
      live_.pop_back();
      return CancelOrder{id, symbol, 1};
    }
    return ModifyOrder{id, symbol, 980 + static_cast<Price>(random_() % 40),
                       static_cast<Quantity>(1 + random_() % 20), 1};
  }

 private:
  std::mt19937_64 random_;
  Symbol symbols_;
  std::vector<std::pair<OrderId, Symbol>> live_;
  OrderId id_ = 0;
};

}  // namespace ome::bench
