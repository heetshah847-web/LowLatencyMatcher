#pragma once
#include <array>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "ome/sim/generator.hpp"

namespace ome::sim {

// Running totals over a stream, enough to compare each configured
// distribution with what was actually generated.
struct Stats {
  Price half_spread = 1;  // Set from the scenario: where "inner" adds rest.
  std::uint64_t arrivals = 0, burst = 0, moved = 0;
  std::array<std::uint64_t, 4> drawn{};
  std::array<std::uint64_t, 2> gaps{};  // Calm, burst.
  std::array<double, 2> gap_sum{};
  std::uint64_t adds = 0, add_ones = 0, inner = 0;
  double add_size = 0, distance = 0;
  std::uint64_t sweeps = 0;
  double sweep_size = 0;
  std::uint64_t last_time = 0;

  void add(const Arrival& a) {
    if (arrivals) {
      gap_sum[a.burst] += double(a.time_ns - last_time);
      ++gaps[a.burst];
    }
    last_time = a.time_ns;
    ++arrivals;
    burst += a.burst;
    moved += a.moved;
    ++drawn[static_cast<int>(a.drawn)];
    const auto* n = std::get_if<NewOrder>(&a.request);
    if (!n) return;
    if (a.kind == Kind::Sweep) {
      ++sweeps;
      sweep_size += n->qty;
    } else if (a.kind == Kind::Add) {
      ++adds;
      add_ones += n->qty == 1;
      add_size += n->qty;
      const auto from_mid = std::abs(n->price - a.mid);
      distance += double(from_mid);
      inner += from_mid == half_spread;
    }
  }
};

// One comparison with its declared tolerance.
struct Check {
  std::string name;
  double observed, expected, tolerance;
  [[nodiscard]] bool ok() const { return std::abs(observed - expected) <= tolerance; }
};

// Every tolerance is five standard errors of the observed statistic, so a
// correct generator fails a given check about once in 1.7 million runs. Only
// statistics with enough samples (30+) are checked.
inline std::vector<Check> checks(const Stats& st, const Scenario& s) {
  constexpr double kSigmas = 5;
  std::vector<Check> out;
  auto proportion = [&](std::string name, std::uint64_t hits, std::uint64_t n, double p,
                        double inflation = 1) {
    if (n < 30) return;
    out.push_back({std::move(name), double(hits) / n, p,
                   kSigmas * std::sqrt(p * (1 - p) * inflation / n)});
  };
  auto mean = [&](std::string name, double sum, std::uint64_t n, double mu, double sd) {
    if (n < 30) return;
    out.push_back({std::move(name), sum / n, mu, kSigmas * sd / std::sqrt(double(n))});
  };
  const auto n = st.arrivals;
  const std::array<double, 4> mix{s.add() / 1e6, s.cancel / 1e6, s.modify / 1e6,
                                  s.sweep / 1e6};
  const std::array<const char*, 4> names{"add share", "cancel share", "modify share",
                                         "sweep share"};
  for (int k = 0; k < 4; ++k) proportion(names[k], st.drawn[k], n, mix[k]);
  proportion("mid move rate", st.moved, n, s.drift / 1e6);
  if (s.enter_burst) {
    // Successive states are correlated: a two-state chain with eigenvalue
    // lambda = 1 - a - b inflates the variance by (1 + lambda) / (1 - lambda).
    const double a = s.enter_burst / 1e6, b = s.leave_burst / 1e6, lambda = 1 - a - b;
    proportion("burst share", st.burst, n, s.burst_share(), (1 + lambda) / (1 - lambda));
  }
  // Gaps are exponential: the standard deviation equals the mean. The clock
  // is truncated to whole nanoseconds, which moves each gap by under 1 ns.
  mean("calm gap ns", st.gap_sum[0], st.gaps[0], s.calm_gap_ns, s.calm_gap_ns + 1);
  mean("burst gap ns", st.gap_sum[1], st.gaps[1], s.burst_gap_ns, s.burst_gap_ns + 1);
  // Sizes are 1 + geometric(1 / mean): P(1) = 1 / mean. The mean is only
  // checked when the cap is far enough out to be irrelevant.
  const double p_one = 1 / s.mean_size;
  proportion("add size 1 share", st.add_ones, st.adds, p_one);
  if (s.max_size >= 20 * s.mean_size)
    mean("add size mean", st.add_size, st.adds, s.mean_size, std::sqrt(1 - p_one) / p_one);
  if (s.max_size >= 20 * s.sweep_mean) {
    const double q = 1 / s.sweep_mean;
    mean("sweep size mean", st.sweep_size, st.sweeps, s.sweep_mean, std::sqrt(1 - q) / q);
  }
  // Distance beyond the half spread is geometric(concentration), so a share
  // `concentration` of adds rests exactly at the half spread.
  const double c = s.concentration;
  if (c < 1) proportion("adds at half spread", st.inner, st.adds, c);
  mean("add ticks from mid", st.distance, st.adds, s.half_spread + (1 - c) / c,
       std::sqrt(1 - c) / c);
  return out;
}

}  // namespace ome::sim
