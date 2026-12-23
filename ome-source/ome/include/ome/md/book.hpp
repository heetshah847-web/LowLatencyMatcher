#pragma once
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <tuple>
#include <vector>

#include "ome/md/packet.hpp"

namespace ome::md {
// A price-level (L2) book rebuilt from LevelUpdate messages: visible quantity
// per symbol, side and price. Both the publisher and every subscriber keep
// one, so "converged" means the two maps are equal.
class LevelBook {
 public:
  struct Key {
    Symbol symbol;
    Side side;
    Price price;
    auto operator<=>(const Key&) const = default;
  };
  struct Top {
    Price bid = 0, ask = 0;
    std::uint64_t bid_size = 0, ask_size = 0;
  };

  void apply(const LevelUpdate& u) {
    if (u.total)
      levels_[{u.symbol, u.side, u.price}] = u.total;
    else
      levels_.erase({u.symbol, u.side, u.price});
  }
  void clear() { levels_.clear(); }
  [[nodiscard]] std::size_t size() const { return levels_.size(); }
  [[nodiscard]] std::optional<std::uint64_t> at(Symbol s, Side side, Price p) const {
    auto it = levels_.find({s, side, p});
    if (it == levels_.end()) return std::nullopt;
    return it->second;
  }
  [[nodiscard]] Top top(Symbol s) const {
    Top t;
    auto bid = levels_.lower_bound({s, Side::Sell, 0});
    if (bid != levels_.begin() && (--bid)->first.symbol == s && bid->first.side == Side::Buy) {
      t.bid = bid->first.price;
      t.bid_size = bid->second;
    }
    auto ask = levels_.lower_bound({s, Side::Sell, 0});
    if (ask != levels_.end() && ask->first.symbol == s && ask->first.side == Side::Sell) {
      t.ask = ask->first.price;
      t.ask_size = ask->second;
    }
    return t;
  }
  [[nodiscard]] std::vector<LevelUpdate> levels() const {
    std::vector<LevelUpdate> out;
    out.reserve(levels_.size());
    for (const auto& [k, total] : levels_) out.push_back({k.symbol, k.side, k.price, total});
    return out;
  }
  // FNV-1a over the sorted levels: equal books give equal digests, so two
  // processes can compare state by printing one number.
  [[nodiscard]] std::uint64_t digest() const {
    std::uint64_t h = 1469598103934665603ULL;
    auto mix = [&h](std::uint64_t v) {
      for (int i = 0; i < 8; ++i) {
        h ^= (v >> (8 * i)) & 0xff;
        h *= 1099511628211ULL;
      }
    };
    for (const auto& [k, total] : levels_) {
      mix(k.symbol);
      mix(static_cast<std::uint64_t>(k.side));
      mix(static_cast<std::uint64_t>(k.price));
      mix(total);
    }
    return h;
  }
  bool operator==(const LevelBook&) const = default;

 private:
  std::map<Key, std::uint64_t> levels_;
};
}  // namespace ome::md
