#pragma once
#include <algorithm>
#include <cstdint>
#include <vector>

#include "ome/protocol/codec.hpp"
#include "ome/simtime/latency_sim.hpp"

// Summaries of a finished LatencySim run.
namespace ome::simtime {

// FNV-1a over every request timeline and every delivery, including each
// event's wire encoding. Two runs with equal fingerprints produced the same
// timestamps, the same fills and the same delivery order.
class Fingerprint {
 public:
  void add(std::uint64_t v) {
    for (int i = 0; i < 8; ++i) byte(static_cast<std::uint8_t>(v >> (8 * i)));
  }
  void add_signed(std::int64_t v) { add(static_cast<std::uint64_t>(v)); }
  void add(const Bytes& bytes) {
    for (auto b : bytes) byte(static_cast<std::uint8_t>(b));
  }
  [[nodiscard]] std::uint64_t value() const { return hash_; }

 private:
  void byte(std::uint8_t b) {
    hash_ ^= b;
    hash_ *= 0x100000001b3ULL;
  }
  std::uint64_t hash_ = 0xcbf29ce484222325ULL;
};

[[nodiscard]] inline std::uint64_t fingerprint(const LatencySim& sim) {
  Fingerprint f;
  std::uint64_t seq = 0;
  for (const auto& r : sim.requests()) {
    f.add(r.participant);
    f.add_signed(r.sent);
    f.add_signed(r.arrived);
    f.add_signed(r.started);
    f.add_signed(r.done);
    f.add(r.events);
    f.add(encode(frame_of(++seq, r.request)));
  }
  for (const auto& d : sim.deliveries()) {
    f.add(d.request);
    f.add_signed(d.published);
    f.add_signed(d.at);
    f.add(d.participant);
    f.add(static_cast<std::uint64_t>(d.route));
    f.add(encode(frame_of(d.request + 1, d.event)));
  }
  return f.value();
}

// Nearest-rank percentiles of a sample, in nanoseconds.
struct Percentiles {
  std::size_t count{};
  Nanos min{}, p50{}, p90{}, p99{}, p999{}, max{};

  // Sorts `samples` in place.
  static Percentiles of(std::vector<Nanos>& samples) {
    Percentiles p;
    p.count = samples.size();
    if (samples.empty()) return p;
    std::sort(samples.begin(), samples.end());
    auto rank = [&](std::uint64_t per_mille) {
      // Smallest value with at least per_mille/1000 of the sample at or below.
      const auto n = samples.size();
      const auto k = (n * per_mille + 999) / 1000;
      return samples[std::max<std::size_t>(k, 1) - 1];
    };
    p.min = samples.front();
    p.p50 = rank(500);
    p.p90 = rank(900);
    p.p99 = rank(990);
    p.p999 = rank(999);
    p.max = samples.back();
    return p;
  }
};

// Where time goes, per stage.
//   entry     sent to arrived (order-entry link)
//   queue     arrived to started (waiting for the matcher)
//   service   started to done (matching)
//   response  done to delivery, private events
//   feed      done to delivery, public events
//   ack       sent to the first private delivery for that request: what the
//             sender experiences as round-trip time
struct StageReport {
  Percentiles entry, queue, service, response, feed, ack;
};

[[nodiscard]] inline StageReport stage_report(const LatencySim& sim) {
  std::vector<Nanos> entry, queue, service, response, feed, ack;
  std::vector<Nanos> first_private(sim.requests().size(), -1);
  for (const auto& r : sim.requests()) {
    if (!r.published) continue;  // Still in flight when the run stopped.
    entry.push_back(r.arrived - r.sent);
    queue.push_back(r.started - r.arrived);
    service.push_back(r.done - r.started);
  }
  for (const auto& d : sim.deliveries()) {
    const auto& r = sim.requests()[d.request];
    if (d.route == Route::Public) {
      feed.push_back(d.at - d.published);
      continue;
    }
    response.push_back(d.at - d.published);
    if (d.participant == r.participant) {
      auto& first = first_private[d.request];
      if (first < 0 || d.at < first) first = d.at;
    }
  }
  for (std::size_t i = 0; i < first_private.size(); ++i)
    if (first_private[i] >= 0) ack.push_back(first_private[i] - sim.requests()[i].sent);
  return StageReport{Percentiles::of(entry),    Percentiles::of(queue),
                     Percentiles::of(service),  Percentiles::of(response),
                     Percentiles::of(feed),     Percentiles::of(ack)};
}

}  // namespace ome::simtime
