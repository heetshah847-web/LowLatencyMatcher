#pragma once
#include <algorithm>
#include <array>
#include <cstdint>
#include <map>

#include "ome/recon/depth.hpp"
#include "ome/recon/feed.hpp"

namespace ome::recon {

// The visible book as of feed message `seq`: every message up to and including
// seq is reflected, none after it.
struct Snapshot {
  std::uint64_t seq{};
  Depth depth;
};
// Valid only between requests, when the publisher has emitted every message
// for the engine state it describes.
template <class Engine>
Snapshot snapshot_of(const Publisher& publisher, const Engine& engine) {
  return {publisher.seq(), visible_depth(engine)};
}

// Rebuilds aggregate depth from the public feed alone. Its book is either
// Live (every message up to last_seq() applied and self-consistent) or Stale
// (something is missing or inconsistent, so the book must not be trusted).
//
// Messages past a gap wait in a bounded buffer. If the missing ones turn up
// late (reordering), the buffer drains and the book is live again. If they
// never come, the buffer overflows, or an update contradicts the book, only a
// snapshot can make it live again.
class Subscriber {
 public:
  enum class State { Live, Stale };
  struct Counters {
    std::uint64_t applied = 0, gaps = 0, duplicates = 0, integrity = 0, overflow = 0,
                  recoveries = 0;
  };
  static constexpr std::size_t kMaxPending = 4'096;

  void on(const Message& m) {
    if (m.seq <= last_ || pending_.contains(m.seq)) {
      ++counters_.duplicates;
      return;
    }
    highest_ = std::max(highest_, m.seq);
    if (m.seq != last_ + 1) {
      if (pending_.empty()) ++counters_.gaps;  // A new hole, not one already known.
      if (pending_.size() < kMaxPending) {
        pending_.emplace(m.seq, m);
      } else {
        ++counters_.overflow;
        lost_ = true;  // Dropped for good: the hole can never close by itself.
        last_dropped_ = std::max(last_dropped_, m.seq);
      }
      state_ = State::Stale;
      return;
    }
    apply(m);
    while (!pending_.empty() && pending_.begin()->first == last_ + 1) {
      apply(pending_.begin()->second);
      pending_.erase(pending_.begin());
    }
    refresh_state();
  }
  // Replaces the book with a snapshot, then applies buffered messages that
  // follow it. A snapshot older than a dropped message cannot cover that
  // loss, so the book stays stale and a newer snapshot is needed.
  void recover(const Snapshot& snap) {
    if (live() && snap.seq <= last_) return;  // Nothing to fix.
    ++counters_.recoveries;
    depth_ = snap.depth;
    last_ = snap.seq;
    highest_ = std::max(highest_, snap.seq);
    corrupt_ = false;
    if (lost_ && snap.seq >= last_dropped_) lost_ = false;
    pending_.erase(pending_.begin(), pending_.upper_bound(snap.seq));
    while (!pending_.empty() && pending_.begin()->first == last_ + 1) {
      apply(pending_.begin()->second);
      pending_.erase(pending_.begin());
    }
    refresh_state();
  }
  [[nodiscard]] std::size_t pending() const { return pending_.size(); }
  // True when waiting cannot help and only a snapshot can recover.
  [[nodiscard]] bool needs_snapshot() const { return corrupt_ || lost_; }

  [[nodiscard]] State state() const { return state_; }
  [[nodiscard]] bool live() const { return state_ == State::Live; }
  [[nodiscard]] std::uint64_t last_seq() const { return last_; }
  [[nodiscard]] const Depth& depth() const { return depth_; }
  [[nodiscard]] const Counters& counters() const { return counters_; }
  [[nodiscard]] std::uint64_t volume(Symbol symbol) const { return volume_.at(symbol - 1); }
  [[nodiscard]] Price last_price(Symbol symbol) const { return last_price_.at(symbol - 1); }

 private:
  void refresh_state() {
    state_ = !corrupt_ && !lost_ && pending_.empty() && last_ == highest_ ? State::Live
                                                                          : State::Stale;
  }
  void apply(const Message& m) {
    last_ = m.seq;
    ++counters_.applied;
    const auto symbol = std::visit([](const auto& b) { return b.symbol; }, m.body);
    if (!symbol || symbol > kMaxSymbol) {
      fail();
      return;
    }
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
    if (ours != Depth::Level{u.best, u.best_total}) fail();
  }
  void fail() {
    ++counters_.integrity;
    corrupt_ = true;
    state_ = State::Stale;
  }

  State state_ = State::Live;
  bool corrupt_ = false, lost_ = false;
  std::uint64_t last_ = 0, highest_ = 0, last_dropped_ = 0;
  std::map<std::uint64_t, Message> pending_;
  Depth depth_;
  Counters counters_;
  std::array<std::uint64_t, kMaxSymbol> volume_{};
  std::array<Price, kMaxSymbol> last_price_{};
};

}  // namespace ome::recon
