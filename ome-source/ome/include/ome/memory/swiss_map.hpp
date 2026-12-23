#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <stdexcept>
#include <type_traits>
#include <utility>
#if defined(__SSE2__)
#include <emmintrin.h>
#endif

namespace ome {

// Swiss-table-style open addressing. Each slot has a control byte holding a
// 7-bit hash tag or an empty/deleted marker, and a lookup compares a whole
// group of 16 tags with one SSE2 instruction before touching any key.
//
// Groups are aligned and probed triangularly. A lookup stops at the first
// group containing an empty slot, so erase may mark a slot empty only when
// its group already has one: such a group has never been full, so no probe
// ever continued past it. Otherwise erase leaves a tombstone. When live
// entries plus tombstones reach 7/8 of the slots, insert rebuilds into a
// spare table allocated up front. The map never allocates after
// construction, but that insert pays an O(slots) pause.
template <typename K, typename V, typename Hash = std::hash<K>>
class SwissMap {
  static_assert(std::is_trivially_copyable_v<K> && std::is_trivially_copyable_v<V>);
  using Ctrl = std::int8_t;
  static constexpr Ctrl kEmpty = -128;
  static constexpr Ctrl kDeleted = -2;
  static constexpr std::size_t kGroup = 16;
  struct Entry {
    K key;
    V value;
  };
  struct Table {
    std::unique_ptr<Ctrl[]> ctrl;
    std::unique_ptr<Entry[]> slots;
  };

 public:
  explicit SwissMap(std::size_t max_entries)
      : limit_(max_entries),
        groups_(group_count(max_entries)),
        growth_(groups_ * kGroup / 8 * 7),
        live_(make_table(groups_)),
        spare_(make_table(groups_)) {}

  [[nodiscard]] const V* find(const K& key) const {
    const auto i = locate(key);
    return i == kNone ? nullptr : &live_.slots[i].value;
  }
  [[nodiscard]] V* find(const K& key) {
    const auto i = locate(key);
    return i == kNone ? nullptr : &live_.slots[i].value;
  }

  bool insert(K key, V value) {
    if (size_ >= limit_ || locate(key) != kNone) return false;
    if (size_ + deleted_ >= growth_) rebuild();
    const auto h = hash_(key);
    const auto i = free_slot(live_, h);
    if (live_.ctrl[i] == kDeleted) --deleted_;
    live_.ctrl[i] = tag(h);
    live_.slots[i] = {key, value};
    ++size_;
    return true;
  }

  bool erase(const K& key) {
    const auto i = locate(key);
    if (i == kNone) return false;
    if (match(&live_.ctrl[i / kGroup * kGroup], kEmpty)) {
      live_.ctrl[i] = kEmpty;
    } else {
      live_.ctrl[i] = kDeleted;
      ++deleted_;
    }
    --size_;
    return true;
  }

  // Diagnostics: groups of 16 control bytes erase(key) would scan, zero when
  // the key is absent. One group costs one vector compare.
  [[nodiscard]] std::size_t erase_cost(const K& key) const {
    const auto h = hash_(key);
    std::size_t cost = 1;
    for (std::size_t g = first_group(h), step = 0;; g = (g + ++step) & (groups_ - 1), ++cost) {
      const auto* ctrl = &live_.ctrl[g * kGroup];
      for (auto m = match(ctrl, tag(h)); m; m &= m - 1) {
        if (live_.slots[g * kGroup + std::countr_zero(m)].key == key) return cost;
      }
      if (match(ctrl, kEmpty)) return 0;
    }
  }

  template <typename Fn>
  void for_each(Fn&& visit) const {
    for (std::size_t i = 0; i < groups_ * kGroup; ++i) {
      if (live_.ctrl[i] >= 0) visit(live_.slots[i].key, live_.slots[i].value);
    }
  }

  [[nodiscard]] std::size_t size() const noexcept { return size_; }
  [[nodiscard]] std::size_t capacity() const noexcept { return limit_; }
  [[nodiscard]] std::size_t tombstones() const noexcept { return deleted_; }
  [[nodiscard]] std::uint64_t rebuilds() const noexcept { return rebuilds_; }

 private:
  static constexpr std::size_t kNone = ~std::size_t{0};

  static std::size_t group_count(std::size_t max_entries) {
    if (max_entries > (std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 8))) {
      throw std::length_error("swiss map too large");
    }
    const auto wanted = (max_entries * 8 + 6) / 7;
    return std::bit_ceil(std::max(wanted, kGroup)) / kGroup;
  }
  static Table make_table(std::size_t groups) {
    Table table{std::make_unique<Ctrl[]>(groups * kGroup),
                std::make_unique<Entry[]>(groups * kGroup)};
    std::fill_n(table.ctrl.get(), groups * kGroup, kEmpty);
    return table;
  }
  static Ctrl tag(std::size_t h) noexcept { return static_cast<Ctrl>(h & 0x7f); }
  [[nodiscard]] std::size_t first_group(std::size_t h) const noexcept {
    return (h >> 7) & (groups_ - 1);
  }

  // Bit i is set when control byte i of the group equals value.
  static std::uint32_t match(const Ctrl* group, Ctrl value) noexcept {
#if defined(__SSE2__)
    const auto bytes = _mm_loadu_si128(reinterpret_cast<const __m128i*>(group));
    return static_cast<std::uint32_t>(
        _mm_movemask_epi8(_mm_cmpeq_epi8(bytes, _mm_set1_epi8(value))));
#else
    std::uint32_t bits = 0;
    for (std::size_t i = 0; i < kGroup; ++i) bits |= std::uint32_t{group[i] == value} << i;
    return bits;
#endif
  }
  // Bit i is set when slot i is empty or deleted (sign bit of its control byte).
  static std::uint32_t match_free(const Ctrl* group) noexcept {
#if defined(__SSE2__)
    return static_cast<std::uint32_t>(
        _mm_movemask_epi8(_mm_loadu_si128(reinterpret_cast<const __m128i*>(group))));
#else
    std::uint32_t bits = 0;
    for (std::size_t i = 0; i < kGroup; ++i) bits |= std::uint32_t{group[i] < 0} << i;
    return bits;
#endif
  }

  [[nodiscard]] std::size_t locate(const K& key) const {
    const auto h = hash_(key);
    for (std::size_t g = first_group(h), step = 0;; g = (g + ++step) & (groups_ - 1)) {
      const auto* ctrl = &live_.ctrl[g * kGroup];
      for (auto m = match(ctrl, tag(h)); m; m &= m - 1) {
        const auto i = g * kGroup + std::countr_zero(m);
        if (live_.slots[i].key == key) return i;
      }
      if (match(ctrl, kEmpty)) return kNone;
    }
  }
  [[nodiscard]] std::size_t free_slot(const Table& table, std::size_t h) const {
    for (std::size_t g = first_group(h), step = 0;; g = (g + ++step) & (groups_ - 1)) {
      if (auto m = match_free(&table.ctrl[g * kGroup])) {
        return g * kGroup + std::countr_zero(m);
      }
    }
  }
  void rebuild() {
    std::fill_n(spare_.ctrl.get(), groups_ * kGroup, kEmpty);
    for (std::size_t i = 0; i < groups_ * kGroup; ++i) {
      if (live_.ctrl[i] < 0) continue;
      const auto h = hash_(live_.slots[i].key);
      const auto j = free_slot(spare_, h);
      spare_.ctrl[j] = tag(h);
      spare_.slots[j] = live_.slots[i];
    }
    std::swap(live_, spare_);
    deleted_ = 0;
    ++rebuilds_;
  }

  [[no_unique_address]] Hash hash_{};
  std::size_t limit_;
  std::size_t groups_;
  std::size_t growth_;
  std::size_t size_{};
  std::size_t deleted_{};
  std::uint64_t rebuilds_{};
  Table live_;
  Table spare_;
};

}  // namespace ome
