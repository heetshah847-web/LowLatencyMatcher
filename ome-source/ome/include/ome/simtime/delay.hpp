#pragma once
#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

#include "ome/simtime/rng.hpp"

namespace ome::simtime {

// A window [start, end) in which a link is congested: every message sent in
// it waits `extra` nanoseconds more. Models a scheduled microburst.
struct Burst {
  Nanos start{};
  Nanos end{};
  Nanos extra{};
};

// How long one link takes to carry a message. The delay of a message sent at
// time t is
//   (base + U[0, jitter] + spike? + bursts covering t) * regime(t) / 100
// where `spike?` adds `spike` with probability spike_ppm / 1e6.
struct DelayModel {
  Nanos base = 0;
  Nanos jitter = 0;
  std::uint32_t spike_ppm = 0;
  Nanos spike = 0;
  std::vector<Burst> bursts{};
  // A stream link such as TCP never reorders: a message is delivered no
  // earlier than the one sent before it. Turn off for a datagram link.
  bool fifo = true;

  [[nodiscard]] bool valid() const {
    if (base < 0 || jitter < 0 || spike < 0 || spike_ppm > 1'000'000) return false;
    return std::all_of(bursts.begin(), bursts.end(), [](const Burst& b) {
      return b.start <= b.end && b.extra >= 0;
    });
  }
  static DelayModel constant(Nanos d) { return DelayModel{.base = d}; }
};

// Alternating normal and slow periods shared by several links. Links that
// hold the same Regime slow down together, which is how a correlated slowdown
// (a busy host, a congested switch) differs from independent jitter.
struct RegimeModel {
  Nanos normal_min = 0, normal_max = 0;  // Duration of a normal period.
  Nanos slow_min = 0, slow_max = 0;      // Duration of a slow period.
  std::uint32_t slow_percent = 100;      // Delay scale while slow; 100 = none.

  [[nodiscard]] bool enabled() const { return normal_max > 0 && slow_max > 0; }
  [[nodiscard]] bool valid() const {
    if (!enabled()) return true;
    return normal_min > 0 && normal_min <= normal_max && slow_min > 0 &&
           slow_min <= slow_max && slow_percent >= 1;
  }
};

class Regime {
 public:
  Regime(RegimeModel model, Rng rng) : model_(model), rng_(rng) {}

  // Percentage applied to delays of messages sent at t. The schedule is drawn
  // in time order as far as needed, so the answer for any t does not depend
  // on which times were asked about before.
  std::uint32_t percent(Nanos t) { return slow(t) ? model_.slow_percent : 100; }
  bool slow(Nanos t) {
    if (!model_.enabled() || t < 0) return false;
    while (ends_.empty() || ends_.back() <= t)
      ends_.push_back((ends_.empty() ? 0 : ends_.back()) + next_duration(ends_.size() % 2));
    const auto period = std::upper_bound(ends_.begin(), ends_.end(), t) - ends_.begin();
    return period % 2 == 1;  // Periods alternate normal, slow, normal, ...
  }
  // Ends of the periods drawn so far; period i is slow when i is odd.
  [[nodiscard]] const std::vector<Nanos>& boundaries() const { return ends_; }

 private:
  Nanos next_duration(bool slow) {
    return slow ? rng_.between(model_.slow_min, model_.slow_max)
                : rng_.between(model_.normal_min, model_.normal_max);
  }
  RegimeModel model_;
  Rng rng_;
  std::vector<Nanos> ends_;
};

// One direction of one link. Owns its random stream, so the draws a link
// makes depend only on its own traffic.
class Channel {
 public:
  Channel(DelayModel model, Rng rng, Regime* regime = nullptr)
      : model_(std::move(model)), rng_(rng), regime_(regime) {}

  // The time a message handed to the link at `send` comes out. Messages must
  // be handed over in non-decreasing send order.
  Nanos deliver(Nanos send) {
    Nanos d = model_.base;
    if (model_.jitter) d += rng_.between(0, model_.jitter);
    if (model_.spike_ppm && rng_.chance(model_.spike_ppm)) d += model_.spike;
    for (const auto& b : model_.bursts)
      if (send >= b.start && send < b.end) d += b.extra;
    if (regime_) d = d * regime_->percent(send) / 100;
    auto at = send + d;
    if (model_.fifo) at = std::max(at, last_);
    last_ = at;
    return at;
  }
  [[nodiscard]] const DelayModel& model() const { return model_; }

 private:
  DelayModel model_;
  Rng rng_;
  Regime* regime_;
  Nanos last_ = 0;
};

}  // namespace ome::simtime
