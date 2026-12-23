#pragma once

#include <bit>
#include <cstddef>
#include <functional>
#include <limits>
#include <memory>
#include <optional>
#include <stdexcept>
#include <type_traits>
#include <utility>

#include "ome/memory/hash_detail.hpp"

namespace ome {

// Fixed capacity, single owner. By default at most half the buckets are
// occupied; probing always reaches an empty slot. Erase may relocate values.
template <typename K, typename V, typename Hash = std::hash<K>>
class FlatHashMap {
  using Entry = std::pair<K, V>;
  using Bucket = std::optional<Entry>;
  static_assert(std::is_nothrow_move_constructible_v<Entry>);

 public:
  explicit FlatHashMap(std::size_t max_entries, unsigned max_load_percent = 50)
      : limit_(max_entries),
        mask_(hash_detail::buckets_for(max_entries, max_load_percent) - 1),
        slots_(std::make_unique<Bucket[]>(mask_ + 1)) {}

  [[nodiscard]] const V* find(const K& key) const {
    const auto& slot = slots_[probe(key)];
    return slot ? &slot->second : nullptr;
  }
  [[nodiscard]] V* find(const K& key) {
    auto& slot = slots_[probe(key)];
    return slot ? &slot->second : nullptr;
  }

  bool insert(K key, V value) {
    if (size_ >= limit_) return false;
    auto& slot = slots_[probe(key)];
    if (slot) return false;
    slot.emplace(std::move(key), std::move(value));
    ++size_;
    return true;
  }

  bool erase(const K& key) {
    auto hole = probe(key);
    if (!slots_[hole]) return false;
    // Move a key back iff the hole lies along its probe sequence.
    // Distances are modulo the table size, including at the wrap point.
    for (auto i = next(hole);; i = next(i)) {
      auto& bucket = slots_[i];
      if (!bucket) break;
      auto home = hash_(bucket->first) & mask_;
      if (((hole - home) & mask_) < ((i - home) & mask_)) {
        slots_[hole].emplace(std::move(*bucket));
        hole = i;
      }
    }
    slots_[hole].reset();
    --size_;
    return true;
  }

  // Diagnostics, off the hot path: buckets erase(key) would read, including
  // the empty bucket that ends its shift scan. Zero when the key is absent.
  [[nodiscard]] std::size_t erase_cost(const K& key) const {
    auto i = hash_(key) & mask_;
    std::size_t cost = 1;
    for (; slots_[i] && slots_[i]->first != key; i = next(i)) ++cost;
    if (!slots_[i]) return 0;
    for (i = next(i); slots_[i]; i = next(i)) ++cost;
    return cost + 1;
  }

  template <typename Fn>
  void for_each(Fn&& visit) const {
    for (std::size_t i = 0; i <= mask_; ++i) {
      const auto& bucket = slots_[i];
      if (bucket) visit(bucket->first, bucket->second);
    }
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return limit_; }

 private:
  [[nodiscard]] std::size_t next(std::size_t i) const noexcept { return (i + 1) & mask_; }
  [[nodiscard]] std::size_t probe(const K& key) const {
    auto i = hash_(key) & mask_;
    while (const auto& bucket = slots_[i]) {
      if (bucket->first == key) break;
      i = next(i);
    }
    return i;
  }

  [[no_unique_address]] Hash hash_{};
  std::size_t limit_;
  std::size_t mask_;
  std::size_t size_{};
  std::unique_ptr<Bucket[]> slots_;
};

}  // namespace ome
