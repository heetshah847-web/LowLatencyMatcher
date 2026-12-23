#pragma once
#include <array>
#include <cstdint>
#include <optional>
#include <string_view>

#include "ome/contracts/types.hpp"

namespace ome::sim {

// Everything a synthetic stream depends on, apart from the seed. Probabilities
// are integers per million arrivals so a scenario is exact and printable.
struct Scenario {
  std::string_view name = "custom";
  Symbol symbols = 1;  // Orders spread uniformly over symbols 1..symbols.
  Price mid = 1000;    // Starting mid price in ticks, one per symbol.
  // A passive add rests half_spread + d ticks from the mid, where d is
  // geometric with success probability `concentration`: mean (1-c)/c ticks.
  // High concentration piles orders onto a few prices near the touch.
  Price half_spread = 1;
  double concentration = 0.3;
  // Event mix per million arrivals; whatever is left over is adds.
  std::uint32_t cancel = 300'000;
  std::uint32_t modify = 100'000;  // Price change of 1-3 ticks, same quantity.
  std::uint32_t sweep = 50'000;    // Market IOC that may walk several levels.
  // Sizes: 1 + geometric, so the mean is exactly mean_size before the cap.
  double mean_size = 10;
  double sweep_mean = 40;
  Quantity max_size = 10'000;
  // Each arrival moves the symbol's mid one tick up or down with this chance.
  std::uint32_t drift = 20'000;
  // Arrival clock: a calm and a burst state, each with exponential gaps.
  // Before each arrival the state switches with these chances.
  double calm_gap_ns = 10'000;
  double burst_gap_ns = 500;
  std::uint32_t enter_burst = 1'000;
  std::uint32_t leave_burst = 20'000;
  // The generator stops adding once it believes this many orders rest, so a
  // long run stays within an engine's capacity.
  std::uint32_t max_live = 20'000;

  // Long-run share of arrivals generated in the burst state.
  [[nodiscard]] double burst_share() const {
    return enter_burst ? double(enter_burst) / (enter_burst + leave_burst) : 0.0;
  }
  [[nodiscard]] double mean_gap_ns() const {
    return burst_share() * burst_gap_ns + (1 - burst_share()) * calm_gap_ns;
  }
  [[nodiscard]] std::uint32_t add() const { return 1'000'000 - cancel - modify - sweep; }
};

[[nodiscard]] inline bool valid(const Scenario& s) {
  const auto in = [](double v, double low, double high) { return v >= low && v <= high; };
  return s.symbols >= 1 && s.symbols <= kMaxSymbol && s.half_spread >= 1 &&
         s.mid - s.half_spread >= 1 && s.mid + s.half_spread <= kMaxPrice &&
         in(s.concentration, 1e-3, 1.0) &&
         std::uint64_t{s.cancel} + s.modify + s.sweep < 1'000'000 &&
         in(s.mean_size, 1.0, 1e6) && in(s.sweep_mean, 1.0, 1e6) && s.max_size >= 1 &&
         s.drift <= 1'000'000 && in(s.calm_gap_ns, 1.0, 1e12) &&
         in(s.burst_gap_ns, 1.0, 1e12) && s.enter_burst <= 1'000'000 &&
         s.leave_burst <= 1'000'000 && (s.enter_burst == 0 || s.leave_burst > 0) &&
         s.max_live >= 1;
}

// Named starting points. Each differs from `calm` in one main dimension so a
// benchmark across them isolates that dimension.
inline constexpr std::array<Scenario, 5> kPresets = [] {
  Scenario calm;
  calm.name = "calm";
  calm.enter_burst = 0;
  Scenario bursty;
  bursty.name = "bursty";
  bursty.enter_burst = 5'000;
  bursty.leave_burst = 5'000;
  bursty.burst_gap_ns = 200;
  Scenario concentrated;
  concentrated.name = "concentrated";
  concentrated.enter_burst = 0;
  concentrated.concentration = 0.8;
  Scenario wide;
  wide.name = "wide";
  wide.enter_burst = 0;
  wide.concentration = 0.02;
  wide.half_spread = 5;
  Scenario sweepy;
  sweepy.name = "sweepy";
  sweepy.enter_burst = 0;
  sweepy.cancel = 150'000;
  sweepy.sweep = 200'000;
  sweepy.sweep_mean = 120;
  return std::array{calm, bursty, concentrated, wide, sweepy};
}();

[[nodiscard]] inline std::optional<Scenario> preset(std::string_view name) {
  for (const auto& s : kPresets)
    if (s.name == name) return s;
  return std::nullopt;
}

}  // namespace ome::sim
