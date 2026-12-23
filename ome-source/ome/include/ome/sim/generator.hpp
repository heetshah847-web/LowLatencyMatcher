#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>

#include "ome/sim/random.hpp"
#include "ome/sim/scenario.hpp"

namespace ome::sim {

// One request and the simulated time it arrives. The clock is explicit: it
// starts at zero and advances only by drawn gaps, never by reading the host.
struct Arrival {
  std::uint64_t time_ns{};
  Request request;
  bool burst{};  // Drawn in the burst state.
};

// Deterministic stream of requests for one scenario and seed.
class Generator {
 public:
  Generator(const Scenario& scenario, std::uint64_t seed) : s_(scenario), random_(seed) {
    if (!valid(s_)) throw std::invalid_argument("invalid scenario");
    mids_.fill(s_.mid);
  }

  Arrival next() {
    advance_clock();
    const auto symbol = static_cast<Symbol>(1 + random_.below(s_.symbols));
    drift(symbol);
    const auto roll = random_.below(1'000'000);
    Arrival out{static_cast<std::uint64_t>(clock_ns_), {}, burst_};
    if (roll >= s_.cancel + s_.modify && roll < s_.cancel + s_.modify + s_.sweep)
      out.request = sweep(symbol);
    else
      out.request = add(symbol);
    return out;
  }

  [[nodiscard]] Price mid(Symbol symbol) const { return mids_.at(symbol - 1); }
  [[nodiscard]] const Scenario& scenario() const { return s_; }

 private:
  void advance_clock() {
    if (burst_ ? random_.chance(s_.leave_burst) : random_.chance(s_.enter_burst))
      burst_ = !burst_;
    // Kept in double so rounding never accumulates; reported truncated.
    clock_ns_ += random_.exponential(burst_ ? s_.burst_gap_ns : s_.calm_gap_ns);
  }
  // The mid stays far enough from both ends that every passive price is valid.
  void drift(Symbol symbol) {
    if (!random_.chance(s_.drift)) return;
    auto& mid = mids_[symbol - 1];
    const auto step = random_.below(2) ? 1 : -1;
    mid = std::clamp<Price>(mid + step, 1 + s_.half_spread, kMaxPrice - s_.half_spread);
  }
  Quantity size(double mean) {
    const auto extra = random_.geometric(1.0 / mean);
    return static_cast<Quantity>(std::min<std::uint64_t>(s_.max_size, 1 + extra));
  }
  Account account() { return static_cast<Account>(1 + random_.below(8)); }
  Side side() { return random_.below(2) ? Side::Buy : Side::Sell; }

  NewOrder add(Symbol symbol) {
    const auto side = this->side();
    const auto distance = static_cast<Price>(
        std::min<std::uint64_t>(random_.geometric(s_.concentration), kMaxPrice));
    const auto offset = s_.half_spread + distance;
    const auto mid = mids_[symbol - 1];
    const auto price =
        std::clamp<Price>(side == Side::Buy ? mid - offset : mid + offset, 1, kMaxPrice);
    const auto qty = size(s_.mean_size);
    return NewOrder{++id_, symbol, side,     OrderType::Limit, TimeInForce::GTC,
                    price, qty,    account()};
  }
  NewOrder sweep(Symbol symbol) {
    const auto side = this->side();
    const auto qty = size(s_.sweep_mean);
    return NewOrder{++id_, symbol, side,     OrderType::Market, TimeInForce::IOC,
                    0,     qty,    account()};
  }

  Scenario s_;
  Random random_;
  double clock_ns_ = 0;
  bool burst_ = false;
  OrderId id_ = 0;
  std::array<Price, kMaxSymbol> mids_{};
};

}  // namespace ome::sim
