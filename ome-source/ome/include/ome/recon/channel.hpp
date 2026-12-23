#pragma once
#include <cstdint>
#include <map>
#include <vector>

#include "ome/recon/feed.hpp"
#include "ome/sim/random.hpp"

namespace ome::recon {

// Fault rates per million messages sent.
struct Faults {
  std::uint32_t drop = 0;
  std::uint32_t duplicate = 0;
  std::uint32_t delay = 0;    // Held back 1..max_delay sends, so it arrives late.
  std::uint32_t corrupt = 0;  // A LevelUpdate's total is changed.
  std::uint32_t max_delay = 8;
};

// A seeded, unreliable link between publisher and subscriber, like a UDP
// multicast feed. Same faults and seed: same deliveries.
class Channel {
 public:
  Channel(Faults faults, std::uint64_t seed) : faults_(faults), random_(seed) {}

  // Sends one message and appends whatever arrives now to `out`.
  void send(Message m, std::vector<Message>& out) {
    ++tick_;
    if (random_.chance(faults_.drop)) {
      ++dropped_;
    } else {
      if (random_.chance(faults_.corrupt)) {
        if (auto* u = std::get_if<LevelUpdate>(&m.body)) {
          u->total += 1 + random_.below(5);
          ++corrupted_;
        }
      }
      const auto copies = random_.chance(faults_.duplicate) ? 2 : 1;
      for (int i = 0; i < copies; ++i) {
        const bool late = random_.chance(faults_.delay);
        held_.emplace(late ? tick_ + 1 + random_.below(faults_.max_delay) : tick_, m);
      }
    }
    release(tick_, out);
  }
  // Delivers everything still held, in release order.
  void flush(std::vector<Message>& out) { release(UINT64_MAX, out); }
  [[nodiscard]] std::uint64_t dropped() const { return dropped_; }
  [[nodiscard]] std::uint64_t corrupted() const { return corrupted_; }

 private:
  void release(std::uint64_t until, std::vector<Message>& out) {
    // Equal release ticks keep insertion order (multimap guarantee).
    auto end = held_.upper_bound(until);
    for (auto it = held_.begin(); it != end; ++it) out.push_back(it->second);
    held_.erase(held_.begin(), end);
  }
  Faults faults_;
  sim::Random random_;
  std::uint64_t tick_ = 0, dropped_ = 0, corrupted_ = 0;
  std::multimap<std::uint64_t, Message> held_;
};

}  // namespace ome::recon
