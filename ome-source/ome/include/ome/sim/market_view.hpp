#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <variant>

#include "ome/contracts/types.hpp"
#include "ome/sim/ledger.hpp"

namespace ome::sim {

// Aggregate depth of one symbol rebuilt from the engine's public events: a
// BookUpdate carries the new visible total at one price, a Fill the trade
// price. A trader sees only this, never the engine's internals.
class MarketView {
 public:
  explicit MarketView(Symbol symbol) : symbol_(symbol) {}

  void on(const BookUpdate& u) {
    if (u.symbol != symbol_) return;
    const auto apply = [&](auto& levels) {
      if (u.total)
        levels[u.price] = u.total;
      else
        levels.erase(u.price);
    };
    u.side == Side::Buy ? apply(bids_) : apply(asks_);
  }
  void on(const Fill& f) {
    if (f.symbol != symbol_) return;
    last_ = f.price;
    ++trades_;
  }
  template <class T>
  void on(const T&) {}
  void on(const Event& e) {
    std::visit([this](const auto& x) { on(x); }, e);
  }

  [[nodiscard]] Symbol symbol() const { return symbol_; }
  [[nodiscard]] std::uint64_t depth(Side s, Price p) const {
    const auto find = [p](const auto& levels) -> std::uint64_t {
      const auto it = levels.find(p);
      return it == levels.end() ? 0 : it->second;
    };
    return s == Side::Buy ? find(bids_) : find(asks_);
  }
  [[nodiscard]] std::size_t levels(Side s) const {
    return s == Side::Buy ? bids_.size() : asks_.size();
  }
  // Best visible price, or 0 for an empty side.
  [[nodiscard]] Price best(Side s) const { return best_excluding(s, 0, 0); }
  // Best price after removing `own` units resting at `own_price`: what the
  // rest of the market shows on that side. 0 when nothing else is there.
  [[nodiscard]] Price best_excluding(Side s, Price own_price, std::uint64_t own) const {
    const auto pick = [&](const auto& levels) -> Price {
      for (const auto& [price, total] : levels)
        if (price != own_price || total > own) return price;
      return 0;
    };
    return s == Side::Buy ? pick(bids_) : pick(asks_);
  }
  [[nodiscard]] Money mid() const { return mid_of(best(Side::Buy), best(Side::Sell)); }
  // Price of the most recent trade, 0 before the first one.
  [[nodiscard]] Price last_trade() const { return last_; }
  [[nodiscard]] std::uint64_t trades() const { return trades_; }

 private:
  using Bids = std::map<Price, std::uint64_t, std::greater<>>;
  using Asks = std::map<Price, std::uint64_t, std::less<>>;
  Symbol symbol_;
  Bids bids_;
  Asks asks_;
  Price last_ = 0;
  std::uint64_t trades_ = 0;
};

}  // namespace ome::sim
