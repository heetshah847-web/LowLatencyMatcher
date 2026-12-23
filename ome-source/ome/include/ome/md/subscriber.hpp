#pragma once
#include <array>
#include <cstdint>

#include "ome/md/depth.hpp"
#include "ome/md/feed.hpp"

namespace ome::md {

// Rebuilds aggregate depth from the public feed alone. Its book is either
// Live (every message up to last_seq() applied and self-consistent) or Stale
// (something is missing or inconsistent, so the book must not be trusted).
class Subscriber {
 public:
  enum class State { Live, Stale };
  struct Counters {
    std::uint64_t applied = 0, gaps = 0, integrity = 0;
  };

  void on(const Message& m) {
    if (state_ == State::Stale) return;
    if (m.seq != last_ + 1) {
      ++counters_.gaps;
      state_ = State::Stale;
      return;
    }
    apply(m);
  }

  [[nodiscard]] State state() const { return state_; }
  [[nodiscard]] bool live() const { return state_ == State::Live; }
  [[nodiscard]] std::uint64_t last_seq() const { return last_; }
  [[nodiscard]] const Depth& depth() const { return depth_; }
  [[nodiscard]] const Counters& counters() const { return counters_; }
  [[nodiscard]] std::uint64_t volume(Symbol symbol) const { return volume_.at(symbol - 1); }
  [[nodiscard]] Price last_price(Symbol symbol) const { return last_price_.at(symbol - 1); }

 private:
  void apply(const Message& m) {
    last_ = m.seq;
    ++counters_.applied;
    if (const auto* t = std::get_if<Trade>(&m.body)) {
      volume_.at(t->symbol - 1) += t->qty;
      last_price_.at(t->symbol - 1) = t->price;
      return;
    }
    const auto& u = std::get<LevelUpdate>(m.body);
    depth_.set(u.symbol, u.side, u.price, u.total);
    // The update states the side's best after the change. If our own book
    // disagrees, an earlier message was lost or corrupted without a visible gap.
    const auto best = depth_.best(u.symbol, u.side);
    const auto ours = best ? *best : Depth::Level{0, 0};
    if (ours != Depth::Level{u.best, u.best_total}) {
      ++counters_.integrity;
      state_ = State::Stale;
    }
  }

  State state_ = State::Live;
  std::uint64_t last_ = 0;
  Depth depth_;
  Counters counters_;
  std::array<std::uint64_t, kMaxSymbol> volume_{};
  std::array<Price, kMaxSymbol> last_price_{};
};

}  // namespace ome::md
