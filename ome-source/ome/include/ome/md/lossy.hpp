#pragma once
#include <cstdint>
#include <functional>
#include <random>
#include <span>
#include <vector>

#include "ome/md/packet.hpp"

namespace ome::md {
// Probabilities per packet. A reordered packet is held back and released
// after 1 to `max_delay` later packets have gone through.
struct Faults {
  double drop = 0, duplicate = 0, reorder = 0;
  unsigned max_delay = 4;
};
struct FaultStats {
  std::uint64_t offered = 0, dropped = 0, duplicated = 0, delayed = 0, delivered = 0;
};

// A deterministic unreliable link for tests and fault injection: the same
// seed and packet sequence always produce the same deliveries.
class LossyChannel {
 public:
  using Deliver = std::function<void(std::span<const std::byte>)>;
  LossyChannel(Faults faults, std::uint64_t seed, Deliver deliver)
      : faults_(faults), random_(seed), deliver_(std::move(deliver)) {}

  void send(std::span<const std::byte> bytes) {
    ++stats_.offered;
    ++clock_;
    if (chance(faults_.drop)) {
      ++stats_.dropped;
    } else {
      const int copies = chance(faults_.duplicate) ? 2 : 1;
      if (copies == 2) ++stats_.duplicated;
      for (int i = 0; i < copies; ++i) {
        if (faults_.max_delay && chance(faults_.reorder)) {
          ++stats_.delayed;
          held_.push_back({{bytes.begin(), bytes.end()},
                           clock_ + 1 + random_() % faults_.max_delay});
        } else {
          deliver(bytes);
        }
      }
    }
    release(false);
  }
  // Delivers everything still held back.
  void flush() { release(true); }
  [[nodiscard]] const FaultStats& stats() const { return stats_; }

 private:
  struct Held {
    Buffer bytes;
    std::uint64_t due;
  };
  bool chance(double p) {
    return p > 0 && std::uniform_real_distribution<>(0, 1)(random_) < p;
  }
  void deliver(std::span<const std::byte> bytes) {
    ++stats_.delivered;
    deliver_(bytes);
  }
  void release(bool all) {
    for (std::size_t i = 0; i < held_.size();) {
      if (all || held_[i].due <= clock_) {
        auto bytes = std::move(held_[i].bytes);
        held_.erase(held_.begin() + static_cast<std::ptrdiff_t>(i));
        deliver(bytes);
      } else {
        ++i;
      }
    }
  }
  Faults faults_;
  std::mt19937_64 random_;
  Deliver deliver_;
  std::vector<Held> held_;
  std::uint64_t clock_ = 0;
  FaultStats stats_;
};
}  // namespace ome::md
