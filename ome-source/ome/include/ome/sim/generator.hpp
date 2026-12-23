#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <stdexcept>
#include <unordered_map>
#include <vector>

#include "ome/sim/random.hpp"
#include "ome/sim/scenario.hpp"

namespace ome::sim {

// One request and the simulated time it arrives. The clock is explicit: it
// starts at zero and advances only by drawn gaps, never by reading the host.
enum class Kind : std::uint8_t { Add, Cancel, Modify, Sweep };
struct Arrival {
  std::uint64_t time_ns{};
  Request request;
  Kind kind{};
  Kind drawn{};  // The draw before a fallback (nothing live, or no room left).
  bool burst{};  // Drawn in the burst state.
  Price mid{};   // The drawn symbol's mid when this arrival was drawn.
  bool moved{};  // That mid moved one tick on this arrival.
};

// Deterministic stream of requests for one scenario and seed.
//
// Cancels and modifies target orders the generator believes are resting. Run
// open loop and that belief only reflects its own requests, so some targets
// will already have traded (the engine rejects those as Unknown). Pass every
// engine event to observe() and the belief is exact, so nothing is rejected;
// the stream then depends on the engine's behaviour, which is deterministic.
class Generator {
 public:
  Generator(const Scenario& scenario, std::uint64_t seed) : s_(scenario), random_(seed) {
    if (!valid(s_)) throw std::invalid_argument("invalid scenario");
    mids_.fill(s_.mid);
  }

  Arrival next() {
    advance_clock();
    const auto symbol = static_cast<Symbol>(1 + random_.below(s_.symbols));
    const bool moved = drift(symbol);
    const auto roll = random_.below(1'000'000);
    const auto drawn = roll < s_.cancel                          ? Kind::Cancel
                       : roll < s_.cancel + s_.modify            ? Kind::Modify
                       : roll < s_.cancel + s_.modify + s_.sweep ? Kind::Sweep
                                                                 : Kind::Add;
    // Nothing to touch yet, or no room left: fall back so every draw is used.
    auto kind = drawn;
    if ((kind == Kind::Cancel || kind == Kind::Modify) && live_.empty()) kind = Kind::Add;
    if (kind == Kind::Add && live_.size() >= s_.max_live) kind = Kind::Cancel;
    Arrival out{static_cast<std::uint64_t>(clock_ns_),
                {},
                kind,
                drawn,
                burst_,
                mids_[symbol - 1],
                moved};
    switch (kind) {
      case Kind::Add:
        out.request = add(symbol);
        break;
      case Kind::Cancel:
        out.request = cancel();
        break;
      case Kind::Modify:
        out.request = modify();
        break;
      case Kind::Sweep:
        out.request = sweep(symbol);
        break;
    }
    return out;
  }
  // Closed-loop feedback: keeps the set of resting orders exact.
  void observe(const Event& event) {
    if (const auto* f = std::get_if<Fill>(&event)) {
      for (auto id : {f->maker, f->taker}) {
        auto it = where_.find(id);
        if (it == where_.end()) continue;
        auto& order = live_[it->second];
        order.qty -= std::min(order.qty, f->qty);
        if (!order.qty) forget(id);
      }
    } else if (const auto* c = std::get_if<Cancelled>(&event)) {
      forget(c->id);
    } else if (const auto* r = std::get_if<Rejected>(&event)) {
      forget(r->id);
    }
  }
  [[nodiscard]] std::size_t live() const { return live_.size(); }
  // Orders believed to rest, with their believed remaining quantity.
  [[nodiscard]] std::vector<NewOrder> believed() const {
    std::vector<NewOrder> out;
    for (const auto& o : live_)
      out.push_back({o.id, o.symbol, o.side, OrderType::Limit, TimeInForce::GTC, o.price,
                     o.qty, o.account});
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
  bool drift(Symbol symbol) {
    if (!random_.chance(s_.drift)) return false;
    auto& mid = mids_[symbol - 1];
    const auto step = random_.below(2) ? 1 : -1;
    mid = std::clamp<Price>(mid + step, 1 + s_.half_spread, kMaxPrice - s_.half_spread);
    return true;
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
    const NewOrder order{++id_, symbol, side,     OrderType::Limit, TimeInForce::GTC,
                         price, qty,    account()};
    remember({order.id, symbol, side, price, qty, order.account});
    return order;
  }
  CancelOrder cancel() {
    const auto target = live_[random_.below(live_.size())];
    forget(target.id);
    return {target.id, target.symbol, target.account};
  }
  // Moves a resting order 1-3 ticks either way. It may cross and trade.
  ModifyOrder modify() {
    auto& target = live_[random_.below(live_.size())];
    const auto step = static_cast<Price>(1 + random_.below(3));
    const auto price = random_.below(2) ? target.price + step : target.price - step;
    target.price = std::clamp<Price>(price, 1, kMaxPrice);
    return {target.id, target.symbol, target.price, target.qty, target.account};
  }
  NewOrder sweep(Symbol symbol) {
    const auto side = this->side();
    const auto qty = size(s_.sweep_mean);
    return NewOrder{++id_, symbol, side,     OrderType::Market, TimeInForce::IOC,
                    0,     qty,    account()};
  }

  struct Live {
    OrderId id;
    Symbol symbol;
    Side side;
    Price price;
    Quantity qty;
    Account account;
  };
  // Vector for uniform random choice, index map for O(1) swap-removal. The
  // map is only searched, never iterated, so its order cannot leak into the
  // stream.
  void remember(const Live& order) {
    where_[order.id] = live_.size();
    live_.push_back(order);
  }
  void forget(OrderId id) {
    auto it = where_.find(id);
    if (it == where_.end()) return;
    const auto index = it->second;
    where_.erase(it);
    if (index + 1 != live_.size()) {
      live_[index] = live_.back();
      where_[live_[index].id] = index;
    }
    live_.pop_back();
  }

  Scenario s_;
  Random random_;
  std::vector<Live> live_;
  std::unordered_map<OrderId, std::size_t> where_;
  double clock_ns_ = 0;
  bool burst_ = false;
  OrderId id_ = 0;
  std::array<Price, kMaxSymbol> mids_{};
};

}  // namespace ome::sim
