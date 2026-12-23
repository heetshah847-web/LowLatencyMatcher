#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <type_traits>
#include <utility>

#include "ome/memory/hash_detail.hpp"

namespace ome {

// Linear probing with Robin Hood displacement: an insert takes the bucket of
// any entry that sits closer to its home than the newcomer would. That keeps
// displacement even, and lets a lookup stop as soon as it meets an entry
// closer to home than itself. Erase shifts the following run back one bucket.
// Fixed capacity, single owner, interface matching FlatHashMap.
template <typename K, typename V, typename Hash = std::hash<K>>
class RobinHoodMap {
  static_assert(std::is_trivially_copyable_v<K> && std::is_trivially_copyable_v<V>);
  struct Bucket {
    K key;
    V value;
    std::uint32_t dist;  // 0 marks an empty bucket, otherwise 1 + displacement.
  };

 public:
  explicit RobinHoodMap(std::size_t max_entries, unsigned max_load_percent = 50)
      : limit_(max_entries),
        mask_(hash_detail::buckets_for(max_entries, max_load_percent) - 1),
        slots_(std::make_unique<Bucket[]>(mask_ + 1)) {}

  [[nodiscard]] const V* find(const K& key) const {
    const auto i = locate(key);
    return i == kNone ? nullptr : &slots_[i].value;
  }
  [[nodiscard]] V* find(const K& key) {
    const auto i = locate(key);
    return i == kNone ? nullptr : &slots_[i].value;
  }

  bool insert(K key, V value) {
    if (size_ >= limit_ || locate(key) != kNone) return false;
    Bucket carry{key, value, 1};
    for (auto i = home(carry.key);; i = next(i), ++carry.dist) {
      auto& bucket = slots_[i];
      if (!bucket.dist) {
        bucket = carry;
        break;
      }
      if (bucket.dist < carry.dist) std::swap(bucket, carry);
    }
    ++size_;
    return true;
  }

  bool erase(const K& key) {
    auto hole = locate(key);
    if (hole == kNone) return false;
    for (auto i = next(hole); slots_[i].dist > 1; i = next(i)) {
      slots_[hole] = slots_[i];
      --slots_[hole].dist;
      hole = i;
    }
    slots_[hole].dist = 0;
    --size_;
    return true;
  }

  // Diagnostics: buckets erase(key) would read, zero when the key is absent.
  [[nodiscard]] std::size_t erase_cost(const K& key) const {
    auto i = home(key);
    std::size_t cost = 1;
    for (std::uint32_t d = 1;; i = next(i), ++d, ++cost) {
      const auto& bucket = slots_[i];
      if (bucket.dist < d) return 0;
      if (bucket.dist == d && bucket.key == key) break;
    }
    for (i = next(i); slots_[i].dist > 1; i = next(i)) ++cost;
    return cost + 1;
  }

  template <typename Fn>
  void for_each(Fn&& visit) const {
    for (std::size_t i = 0; i <= mask_; ++i) {
      if (slots_[i].dist) visit(slots_[i].key, slots_[i].value);
    }
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return limit_; }

 private:
  static constexpr std::size_t kNone = ~std::size_t{0};
  [[nodiscard]] std::size_t home(const K& key) const { return hash_(key) & mask_; }
  [[nodiscard]] std::size_t next(std::size_t i) const noexcept { return (i + 1) & mask_; }
  [[nodiscard]] std::size_t locate(const K& key) const {
    auto i = home(key);
    for (std::uint32_t d = 1;; i = next(i), ++d) {
      const auto& bucket = slots_[i];
      if (bucket.dist < d) return kNone;
      if (bucket.dist == d && bucket.key == key) return i;
    }
  }

  [[no_unique_address]] Hash hash_{};
  std::size_t limit_;
  std::size_t mask_;
  std::size_t size_{};
  std::unique_ptr<Bucket[]> slots_;
};

}  // namespace ome
