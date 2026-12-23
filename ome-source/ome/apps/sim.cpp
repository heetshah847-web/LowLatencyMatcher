#include <bit>
#include <charconv>
#include <cstdio>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

#include "ome/core/matching_engine.hpp"
#include "ome/protocol/codec.hpp"
#include "ome/sim/stats.hpp"

namespace ome::sim {
namespace {

std::uint64_t number(std::string_view arg) {
  std::uint64_t n{};
  const auto* end = arg.data() + arg.size();
  if (auto r = std::from_chars(arg.data(), end, n); r.ec != std::errc{} || r.ptr != end)
    throw std::invalid_argument("invalid number: " + std::string(arg));
  return n;
}

void list() {
  std::printf("%-13s %8s %7s %7s %7s %6s %9s %9s\n", "scenario", "add", "cancel", "modify",
              "sweep", "conc", "calm ns", "burst");
  for (const auto& s : kPresets)
    std::printf("%-13.*s %8u %7u %7u %7u %6.2f %9.0f %8.1f%%\n", int(s.name.size()),
                s.name.data(), s.add(), s.cancel, s.modify, s.sweep, s.concentration,
                s.calm_gap_ns, 100 * s.burst_share());
}

struct Options {
  Scenario scenario;
  std::uint64_t count = 0, seed = 42;
  const char* out = nullptr;
  bool closed = false;
};

int run(const Options& o) {
  Generator g(o.scenario, o.seed);
  Stats st;
  st.half_spread = o.scenario.half_spread;
  std::ofstream file;
  if (o.out) {
    file.exceptions(std::ios::badbit | std::ios::failbit);
    file.open(o.out, std::ios::binary);
  }
  RecordingSink sink;
  // Room for every symbol's live budget, so closed loop never hits capacity.
  MatchingEngine<RecordingSink> engine(sink, std::size_t{o.scenario.max_live} + 1);
  std::uint64_t fills = 0, rejects = 0;
  for (std::uint64_t i = 1; i <= o.count; ++i) {
    const auto a = g.next();
    st.add(a);
    if (o.out) {
      const auto bytes = std::bit_cast<std::array<char, 64>>(encode(frame_of(i, a.request)));
      file.write(bytes.data(), bytes.size());
    }
    if (!o.closed) continue;
    sink.events.clear();
    engine.process(a.request);
    for (const auto& e : sink.events) {
      fills += std::holds_alternative<Fill>(e);
      rejects += std::holds_alternative<Rejected>(e);
      g.observe(e);
    }
  }
  const auto& s = o.scenario;
  std::printf("scenario=%.*s seed=%llu arrivals=%llu simulated=%.3f ms (%.0f/s mean rate)\n",
              int(s.name.size()), s.name.data(), static_cast<unsigned long long>(o.seed),
              static_cast<unsigned long long>(st.arrivals), st.last_time / 1e6,
              st.last_time ? st.arrivals / (st.last_time / 1e9) : 0.0);
  if (o.closed)
    std::printf("closed loop: fills=%llu rejects=%llu resting=%zu\n",
                static_cast<unsigned long long>(fills),
                static_cast<unsigned long long>(rejects), engine.size());
  int failed = 0;
  std::printf("%-20s %14s %14s %12s\n", "check", "observed", "expected", "tolerance");
  for (const auto& c : checks(st, s)) {
    failed += !c.ok();
    std::printf("%-20s %14.6g %14.6g %12.4g %s\n", c.name.c_str(), c.observed, c.expected,
                c.tolerance, c.ok() ? "ok" : "FAIL");
  }
  return failed ? 3 : 0;
}

}  // namespace
}  // namespace ome::sim

int main(int argc, char** argv) try {
  using namespace ome::sim;
  std::vector<std::string_view> args(argv + 1, argv + argc);
  if (args.size() == 1 && args[0] == "--list") {
    list();
    return 0;
  }
  if (args.size() < 2) {
    std::cerr
        << "usage: ome_sim --list\n"
           "       ome_sim SCENARIO COUNT [SEED] [--out FILE] [--closed] [--symbols N]\n";
    return 2;
  }
  Options o;
  const auto scenario = preset(args[0]);
  if (!scenario) throw std::invalid_argument("unknown scenario (see --list)");
  o.scenario = *scenario;
  o.count = number(args[1]);
  for (std::size_t i = 2; i < args.size(); ++i) {
    if (args[i] == "--closed") {
      o.closed = true;
    } else if (args[i] == "--out" && i + 1 < args.size()) {
      o.out = argv[1 + ++i];
    } else if (args[i] == "--symbols" && i + 1 < args.size()) {
      o.scenario.symbols = static_cast<ome::Symbol>(number(args[++i]));
    } else if (i == 2) {
      o.seed = number(args[i]);
    } else {
      throw std::invalid_argument("unexpected argument: " + std::string(args[i]));
    }
  }
  if (!valid(o.scenario)) throw std::invalid_argument("invalid scenario");
  return run(o);
} catch (const std::exception& e) {
  std::cerr << e.what() << '\n';
  return 1;
}
