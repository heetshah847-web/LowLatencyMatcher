#pragma once

#include <vector>

#include "bench/flow.hpp"
#include "ome/core/matching_engine.hpp"

namespace ome::bench {
#ifdef OME_BASELINE
inline constexpr bool kOptimized = false;
#else
inline constexpr bool kOptimized = true;
#endif

struct Workload {
  RecordingSink sink;
  MatchingEngine<RecordingSink, kOptimized> engine{sink, 16384};
  Workload() { sink.events.reserve(256); }
  void run(const Request& request) {
    sink.events.clear();
    engine.process(request);
  }
};

inline std::vector<Request> flow() {
  std::vector<Request> requests(20000);
  Flow generator(42);
  for (auto& r : requests) r = generator.next();
  return requests;
}
}  // namespace ome::bench
