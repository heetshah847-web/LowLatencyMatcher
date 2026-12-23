#pragma once
#include <array>
#include <cstdint>
#include <map>
#include <optional>
#include <utility>
#include <vector>

#include "ome/contracts/types.hpp"

namespace ome::recon {

// Aggregate visible depth: for each symbol and side, price -> total quantity.
// A deliberately simple, independent structure: nothing here shares code with
// the engine's levels.
class Depth {
 public:
  using Level = std::pair<Price, std::uint64_t>;
  void set(Symbol symbol, Side side, Price price, std::uint64_t total) {
    auto& levels = side_of(symbol, side);
    if (total)
      levels[price] = total;
    else
      levels.erase(price);
  }
  void add(Symbol symbol, Side side, Price price, std::uint64_t qty) {
    side_of(symbol, side)[price] += qty;
  }
  [[nodiscard]] std::uint64_t at(Symbol symbol, Side side, Price price) const {
    const auto& levels = side_of(symbol, side);
    auto it = levels.find(price);
    return it == levels.end() ? 0 : it->second;
  }
  // Best price first: highest bid, lowest ask.
  [[nodiscard]] std::vector<Level> top(Symbol symbol, Side side, std::size_t n) const {
    const auto& levels = side_of(symbol, side);
    std::vector<Level> out;
    auto take = [&](auto first, auto last) {
      for (; first != last && out.size() < n; ++first) out.push_back(*first);
    };
    if (side == Side::Buy)
      take(levels.rbegin(), levels.rend());
    else
      take(levels.begin(), levels.end());
    return out;
  }
  [[nodiscard]] std::optional<Level> best(Symbol symbol, Side side) const {
    auto levels = top(symbol, side, 1);
    if (levels.empty()) return std::nullopt;
    return levels.front();
  }
  [[nodiscard]] std::size_t levels() const {
    std::size_t n = 0;
    for (const auto& sides : books_)
      for (const auto& side : sides) n += side.size();
    return n;
  }
  void clear() { books_ = {}; }
  bool operator==(const Depth&) const = default;

 private:
  std::map<Price, std::uint64_t>& side_of(Symbol symbol, Side side) {
    return books_.at(symbol - 1)[side == Side::Buy ? 0 : 1];
  }
  [[nodiscard]] const std::map<Price, std::uint64_t>& side_of(Symbol symbol, Side side) const {
    return books_.at(symbol - 1)[side == Side::Buy ? 0 : 1];
  }
  std::array<std::array<std::map<Price, std::uint64_t>, 2>, kMaxSymbol> books_;
};

// The truth to check a subscriber against: visible quantity per level, read
// straight from the engine's resting orders (an iceberg counts its slice).
template <class Engine>
Depth visible_depth(const Engine& engine) {
  Depth depth;
  for (const auto& r : engine.snapshot())
    depth.add(r.order.symbol, r.order.side, r.order.price, r.shown);
  return depth;
}

}  // namespace ome::recon
