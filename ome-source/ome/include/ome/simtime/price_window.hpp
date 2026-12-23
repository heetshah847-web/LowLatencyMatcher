#pragma once
#include <deque>
#include <optional>
#include <stdexcept>

#include "ome/contracts/types.hpp"
#include "ome/simtime/rng.hpp"

// Trade prices a trader has received, keyed by the time it received them
// (P40). The time is the delivery time, not the matcher's, so the window holds
// exactly what the trader could know.
namespace ome::simtime {

class PriceWindow {
 public:
  explicit PriceWindow(Nanos lookback) : lookback_(lookback) {
    if (lookback <= 0) throw std::invalid_argument("lookback must be positive");
  }

  // Observations must arrive in non-decreasing time order.
  void observe(Nanos at, Price price) {
    if (!points_.empty() && at < points_.back().at)
      throw std::logic_error("observations out of order");
    points_.push_back({at, price});
  }

  // Price change over the lookback: the latest price at or before `now`
  // minus the latest price at or before `now - lookback`. Empty until some
  // observation is at least `lookback` old. Queries must not go back in time.
  //
  // An observation stamped after `now` means the caller is reading the
  // future; that is a bug in the caller, so it throws rather than guess.
  std::optional<std::int64_t> move(Nanos now) {
    if (!points_.empty() && points_.back().at > now)
      throw std::logic_error("observation from the future");
    const auto start = now - lookback_;
    // Keep exactly one point at or before the window start: the reference.
    while (points_.size() >= 2 && points_[1].at <= start) points_.pop_front();
    if (points_.empty() || points_.front().at > start) return std::nullopt;
    return points_.back().price - points_.front().price;
  }

  [[nodiscard]] std::optional<Price> last() const {
    if (points_.empty()) return std::nullopt;
    return points_.back().price;
  }
  [[nodiscard]] Nanos lookback() const { return lookback_; }
  [[nodiscard]] std::size_t size() const { return points_.size(); }

 private:
  struct Point {
    Nanos at;
    Price price;
  };
  Nanos lookback_;
  std::deque<Point> points_;
};

}  // namespace ome::simtime
