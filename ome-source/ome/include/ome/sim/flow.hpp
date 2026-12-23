#pragma once
#include <algorithm>
#include <cstdint>
#include <random>
#include <string_view>
#include <unordered_map>
#include <variant>
#include <vector>

#include "ome/contracts/types.hpp"

namespace ome::sim {

// Who is pushing the market. In a one-sided regime most aggressive orders
// come from one side and the hidden fundamental price drifts that way.
enum class Regime : std::uint8_t { Balanced, Buying, Selling };
constexpr std::string_view name(Regime r) {
  switch (r) {
    case Regime::Balanced: return "balanced";
    case Regime::Buying: return "buying";
    case Regime::Selling: return "selling";
  }
  return "?";
}

struct FlowConfig {
  Symbol symbol = 1;
  Price start = 10000;          // Initial fundamental price.
  Account first_account = 1;    // Background traders use accounts
  std::uint32_t accounts = 8;   //   [first_account, first_account + accounts).
  OrderId first_id = 1;
  std::uint32_t actions = 4;    // Requests per step.
  Price passive_offset = 8;     // Resting orders 1..offset ticks from fundamental.
  Price take_reach = 6;         // Aggressive IOC limits reach this far past it.
  Quantity max_qty = 20;
  std::uint32_t cancel_percent = 30;
  std::uint32_t take_percent = 20;
  std::uint32_t bias_percent = 85;  // Pressure side's share of takers when one-sided.
  std::uint32_t drift_percent = 70; // Chance a fundamental step goes with the pressure.
  std::uint32_t move_percent = 25;  // Chance the fundamental moves at all in a step.
  std::size_t max_live = 4000;      // Cancels instead of resting beyond this.
  bool operator==(const FlowConfig&) const = default;
};
constexpr bool valid(const FlowConfig& c) {
  return c.symbol >= 1 && c.symbol <= kMaxSymbol && c.start > c.passive_offset + c.take_reach &&
         c.start + c.passive_offset + c.take_reach <= kMaxPrice && c.accounts > 0 && c.actions > 0 &&
         c.passive_offset > 0 && c.max_qty > 0 && c.cancel_percent + c.take_percent <= 100 &&
         c.bias_percent <= 100 && c.drift_percent <= 100 && c.move_percent <= 100 &&
         c.max_live > 0;
}

// Seeded background order flow for one symbol, driven by an explicit step
// count rather than a wall clock: the same seed, configuration and regimes
// give the same requests. It only uses the raw output of std::mt19937_64,
// which the standard fixes, never a distribution, so the stream is identical
// on every platform.
//
// Feed it the engine's events so that its cancels target orders that are
// still live; it never reads the book.
class Flow {
 public:
  struct Counters {
    std::uint64_t passive = 0, takes = 0, buy_takes = 0, cancels = 0;
    bool operator==(const Counters&) const = default;
  };

  Flow(const FlowConfig& config, std::uint64_t seed)
      : config_(config), rng_(seed), next_(config.first_id), fundamental_(config.start) {}

  // The next request. A step is `actions` requests and the fundamental may
  // move at the start of each. Pass the engine's events to on() before the
  // next call, or a cancel could name an order that has already filled.
  Request next(Regime regime) {
    if (action_ == 0) {
      move(regime);
      ++steps_;
    }
    action_ = (action_ + 1) % config_.actions;
    const auto roll = draw(100);
    if (!live_.empty() && (roll < config_.cancel_percent || live_.size() >= config_.max_live))
      return cancel_one();
    if (roll < config_.cancel_percent + config_.take_percent) return take(regime);
    return rest();
  }

  void on(const Event& e) {
    std::visit([this](const auto& x) { handle(x); }, e);
  }

  [[nodiscard]] Price fundamental() const { return fundamental_; }
  [[nodiscard]] std::size_t live() const { return live_.size(); }
  [[nodiscard]] std::uint64_t steps() const { return steps_; }
  [[nodiscard]] const Counters& counters() const { return counters_; }
  [[nodiscard]] const FlowConfig& config() const { return config_; }
  [[nodiscard]] bool owns(Account a) const {
    return a >= config_.first_account && a - config_.first_account < config_.accounts;
  }

 private:
  struct Live {
    std::size_t slot;  // Index in order_.
    Quantity qty;      // Open quantity.
    Account account;
  };
  std::uint64_t draw(std::uint64_t n) { return rng_() % n; }
  Account account() { return config_.first_account + static_cast<Account>(draw(config_.accounts)); }
  Quantity qty() { return 1 + static_cast<Quantity>(draw(config_.max_qty)); }

  void move(Regime regime) {
    if (draw(100) >= config_.move_percent) return;
    bool up = draw(2) == 0;
    if (regime != Regime::Balanced) {
      const bool with = draw(100) < config_.drift_percent;
      up = (regime == Regime::Buying) == with;
    }
    const auto lo = config_.passive_offset + config_.take_reach + 1;
    const auto hi = kMaxPrice - config_.passive_offset - config_.take_reach;
    fundamental_ = std::clamp<Price>(fundamental_ + (up ? 1 : -1), lo, hi);
  }
  Request rest() {
    const auto side = draw(2) == 0 ? Side::Buy : Side::Sell;
    const auto offset = 1 + static_cast<Price>(draw(static_cast<std::uint64_t>(config_.passive_offset)));
    const auto price = side == Side::Buy ? fundamental_ - offset : fundamental_ + offset;
    const NewOrder n{next_++, config_.symbol, side, OrderType::Limit, TimeInForce::GTC,
                     price, qty(), account()};
    track(n);
    ++counters_.passive;
    return n;
  }
  Request take(Regime regime) {
    bool buy = draw(2) == 0;
    if (regime != Regime::Balanced) {
      const bool pressure = draw(100) < config_.bias_percent;
      buy = (regime == Regime::Buying) == pressure;
    }
    const auto price = buy ? fundamental_ + config_.take_reach : fundamental_ - config_.take_reach;
    ++counters_.takes;
    counters_.buy_takes += buy;
    return NewOrder{next_++, config_.symbol, buy ? Side::Buy : Side::Sell, OrderType::Limit,
                    TimeInForce::IOC, price, qty(), account()};
  }
  Request cancel_one() {
    const auto id = order_[draw(order_.size())];
    const auto account = live_.at(id).account;
    ++counters_.cancels;
    forget(id);
    return CancelOrder{id, config_.symbol, account};
  }

  void track(const NewOrder& n) {
    live_[n.id] = {order_.size(), n.qty, n.account};
    order_.push_back(n.id);
  }
  void forget(OrderId id) {
    const auto it = live_.find(id);
    if (it == live_.end()) return;
    const auto slot = it->second.slot;
    order_[slot] = order_.back();
    live_[order_[slot]].slot = slot;
    order_.pop_back();
    live_.erase(id);
  }
  void reduce(OrderId id, Quantity q) {
    const auto it = live_.find(id);
    if (it == live_.end()) return;
    if (q >= it->second.qty)
      forget(id);
    else
      it->second.qty -= q;
  }
  void handle(const Fill& f) {
    if (f.symbol != config_.symbol) return;
    reduce(f.maker, f.qty);
    reduce(f.taker, f.qty);
  }
  void handle(const Cancelled& c) {
    if (c.symbol == config_.symbol) forget(c.id);
  }
  void handle(const Rejected& r) {
    if (r.symbol == config_.symbol) forget(r.id);
  }
  template <class T>
  void handle(const T&) {}

  FlowConfig config_;
  std::mt19937_64 rng_;
  OrderId next_;
  Price fundamental_;
  std::uint32_t action_ = 0;  // Position within the current step.
  std::uint64_t steps_ = 0;
  std::unordered_map<OrderId, Live> live_;
  std::vector<OrderId> order_;  // Live ids, for uniform random cancels.
  Counters counters_;
};

}  // namespace ome::sim
