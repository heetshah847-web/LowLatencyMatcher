#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace ome {

// Nanoseconds. Keep 64 buckets per power of two. The first 128 ns are exact,
// then the bucket floor underestimates by less than 1.5625%.
class Histogram {
 public:
  void add(std::uint64_t ns) noexcept {
    const auto shift = std::max(7, static_cast<int>(std::bit_width(ns))) - 7;
    ++bins_[shift * 64ULL + (ns >> shift)];
    ++count_;
    max_ = std::max(max_, ns);
  }

  [[nodiscard]] std::uint64_t count() const noexcept { return count_; }
  [[nodiscard]] std::uint64_t max() const noexcept { return max_; }

  // Nearest-rank percentile in [0,100]. An empty histogram returns zero.
  [[nodiscard]] std::uint64_t percentile(double p) const noexcept {
    if (count_ == 0) return 0;
    if (p >= 100) return max_;
    auto rank = p > 0 ? static_cast<std::uint64_t>(std::ceil(count_ * (p / 100.0))) : 1;
    for (std::size_t i = 0; i < bins_.size(); ++i) {
      if (rank <= bins_[i]) {
        if (i < 128) return i;
        return static_cast<std::uint64_t>(64 + i % 64) << (i / 64 - 1);
      }
      rank -= bins_[i];
    }
    return max_;
  }

 private:
  std::array<std::uint64_t, 59ULL * 64ULL> bins_{};
  std::uint64_t count_{};
  std::uint64_t max_{};
};

}  // namespace ome
