#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <limits>
#include <stdexcept>

namespace ome::hash_detail {

// Smallest power-of-two bucket count that keeps max_entries at or below
// max_load_percent and always leaves at least one empty bucket, so a probe
// for an absent key terminates.
inline std::size_t buckets_for(std::size_t max_entries, unsigned max_load_percent) {
  if (max_load_percent == 0 || max_load_percent > 90) {
    throw std::invalid_argument("hash map load must be 1-90%");
  }
  if (max_entries > (std::size_t{1} << (std::numeric_limits<std::size_t>::digits - 8))) {
    throw std::length_error("hash map too large");
  }
  const auto wanted = (max_entries * 100 + max_load_percent - 1) / max_load_percent;
  return std::bit_ceil(std::max(wanted, max_entries + 1));
}

}  // namespace ome::hash_detail
