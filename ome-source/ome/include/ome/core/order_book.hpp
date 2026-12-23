#pragma once
#include <algorithm>
#include <array>
#include <bit>
#include <cassert>
#include <map>
#include <memory>
#include <unordered_map>
#include <utility>

#include "ome/contracts/types.hpp"
#include "ome/memory/flat_hash_map.hpp"
#include "ome/memory/object_pool.hpp"

namespace ome::detail {
// For an iceberg, data.qty is the visible slice and data.display the peak.
// The hidden reserve lives in the order store's side table, so this node
// stays within one cache line and ordinary orders never touch the reserve.
struct Order {
  NewOrder data;
  std::uint64_t seq;
  Order *prev = nullptr, *next = nullptr;
};
static_assert(sizeof(Order) <= 64);

struct PriceLevel {
  Order *head, *tail;
  std::uint64_t total;
  void append(Order* node) {
    if (tail)
      tail->next = node;
    else
      head = node;
    node->prev = tail;
    tail = node;
    total += node->data.qty;
  }
  void remove(Order* node) {
    if (node->prev)
      node->prev->next = node->next;
    else
      head = node->next;
    if (node->next)
      node->next->prev = node->prev;
    else
      tail = node->prev;
    total -= node->data.qty;
  }
};
class TreeLevels {
 public:
  PriceLevel& touch(unsigned rank) { return levels_[rank]; }
  void erase(unsigned rank) { levels_.erase(rank); }
  [[nodiscard]] const PriceLevel& at(unsigned rank) const { return levels_.at(rank); }
  [[nodiscard]] unsigned first(unsigned start = 0) const {
    auto it = start == 0 ? levels_.begin() : levels_.lower_bound(start);
    return it == levels_.end() ? 65536 : it->first;
  }

 private:
  std::map<unsigned, PriceLevel> levels_;
};

// Ranks increase from best to worst on both sides, allowing one matching loop.
constexpr unsigned rank_of(Side side, Price p) {
  return static_cast<unsigned>(side == Side::Buy ? kMaxPrice - p : p);
}
constexpr Price price_of(Side side, unsigned r) {
  return side == Side::Buy ? kMaxPrice - r : r;
}
constexpr Side opposite(Side s) { return s == Side::Buy ? Side::Sell : Side::Buy; }

class TreeOrders {
 public:
  explicit TreeOrders(std::size_t) {}
  void erase(Order* n) {
    if (n->data.display) reserve_.erase(n->data.id);
    orders_.erase(n->data.id);
  }
  // Hidden quantity of an iceberg. Only call for orders with a display.
  Quantity& reserve(const Order* n) { return reserve_[n->data.id]; }
  [[nodiscard]] Quantity reserve_of(const Order* n) const {
    if (!n->data.display) return 0;
    auto it = reserve_.find(n->data.id);
    return it == reserve_.end() ? 0 : it->second;
  }
  Order* add(const NewOrder& d, std::uint64_t seq) {
    return &orders_.emplace(d.id, Order{d, seq}).first->second;
  }
  Order* lookup(OrderId id) { return const_cast<Order*>(std::as_const(*this).lookup(id)); }
  [[nodiscard]] const Order* lookup(OrderId id) const {
    auto it = orders_.find(id);
    return it == orders_.end() ? nullptr : &it->second;
  }
  [[nodiscard]] std::size_t size() const { return orders_.size(); }

 private:
  std::unordered_map<OrderId, Order> orders_;
  std::unordered_map<OrderId, Quantity> reserve_;
};
}  // namespace ome::detail

namespace ome::detail {
// Only active slots have initialized levels. Two summaries bound the work to
// find the next nonempty tick across even a completely sparse price band.
class FlatLevels {
  using Word = std::uint64_t;
  static constexpr unsigned end = 65536;
  static constexpr Word bit(unsigned i) { return Word{1} << (i % 64); }
  static constexpr Word suffix(unsigned i) { return ~(bit(i) - 1); }

 public:
  PriceLevel& touch(unsigned r) {
    const unsigned w = r / 64, b = w / 64;
    if (!(ticks_[w] & bit(r))) {
      if (!ticks_[w]) {
        if (!words_[b]) blocks_ |= bit(b);
        words_[b] |= bit(w);
      }
      ticks_[w] |= bit(r);
      best_ = std::min(best_, r);
      slots_[r] = {};
    }
    return slots_[r];
  }
  void erase(unsigned r) {
    const unsigned w = r / 64, b = w / 64;
    ticks_[w] &= ~bit(r);
    if (!ticks_[w]) {
      words_[b] &= ~bit(w);
      if (!words_[b]) blocks_ &= ~bit(b);
    }
    if (best_ == r) best_ = next(r + 1);
  }
  [[nodiscard]] const PriceLevel& at(unsigned r) const { return slots_[r]; }
  [[nodiscard]] unsigned first(unsigned start = 0) const {
    return start <= best_ ? best_ : next(start);
  }

 private:
  [[nodiscard]] unsigned next(unsigned start) const {
    if (start >= end) return end;
    unsigned w = start / 64, b = w / 64;
    if (auto bits = ticks_[w] & suffix(start)) return w * 64 + std::countr_zero(bits);
    auto remaining = words_[b] & ~(bit(w) | (bit(w) - 1));
    if (!remaining) {
      auto blocks = blocks_ & suffix(b + 1);
      if (!blocks) return end;
      b = std::countr_zero(blocks);
      remaining = words_[b];
    }
    w = b * 64 + std::countr_zero(remaining);
    return w * 64 + std::countr_zero(ticks_[w]);
  }
  unsigned best_ = end;
  Word blocks_{};
  std::array<Word, 16> words_{};
  std::array<Word, 1024> ticks_{};
  std::unique_ptr<PriceLevel[]> slots_ = std::make_unique_for_overwrite<PriceLevel[]>(end);
};

// Fibonacci hashing: multiply by 2^64/phi and keep high bits, so IDs whose
// low bits are constant or sequential still spread across the table.
// Measured against an identity hash in docs/experiments/P21-hash-tables.md.
struct OrderIdHash {
  std::size_t operator()(OrderId id) const noexcept {
    return (id * 0x9e3779b97f4a7c15ULL) >> 32;
  }
};

class FlatOrders {
 public:
  explicit FlatOrders(std::size_t n)
      : pool_(n), index_(n), reserve_(std::make_unique<Quantity[]>(n)) {}
  Quantity& reserve(const Order* n) { return reserve_[pool_.index_of(n)]; }
  [[nodiscard]] Quantity reserve_of(const Order* n) const {
    return n->data.display ? reserve_[pool_.index_of(n)] : 0;
  }
  void erase(Order* n) {
    index_.erase(n->data.id);
    pool_.release(n);
  }
  Order* add(const NewOrder& d, std::uint64_t seq) {
    auto* n = pool_.acquire(Order{d, seq});
    assert(n);
    const bool inserted = index_.insert(d.id, n);
    assert(inserted);
    (void)inserted;
    return n;
  }
  Order* lookup(OrderId id) { return const_cast<Order*>(std::as_const(*this).lookup(id)); }
  [[nodiscard]] const Order* lookup(OrderId id) const {
    auto pp = index_.find(id);
    return pp ? *pp : nullptr;
  }
  [[nodiscard]] std::size_t size() const { return index_.size(); }

 private:
  ObjectPool<Order> pool_;
  FlatHashMap<OrderId, Order*, OrderIdHash> index_;
  std::unique_ptr<Quantity[]> reserve_;  // Indexed by pool slot.
};
}  // namespace ome::detail
