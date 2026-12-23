// P47 measurements on the deterministic Raft simulator. All times are logical
// ticks (election timeout 10-20, heartbeat 3, one-way delay 1-3 by default).
//
//   ome_raft_sim [seeds] [ticks]
//
// For each loss rate and cluster size it reports, over 'seeds' runs:
//  - ticks until the first leader, and the number of terms that took;
//  - commit latency from proposal to the leader seeing it committed, with
//    one client command every 2 ticks for 'ticks' ticks;
//  - messages sent per committed command (heartbeats included);
//  - failover: ticks from crashing the leader until a new command commits.
// The safety checker runs on every 10th tick of every run.
#include <algorithm>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <vector>

#include "ome/raft/checker.hpp"
#include "ome/raft/sim.hpp"

namespace ome::raft {
namespace {

std::uint64_t number(std::string_view arg) {
  std::uint64_t n{};
  auto result = std::from_chars(arg.data(), arg.data() + arg.size(), n);
  if (result.ec != std::errc{} || result.ptr != arg.data() + arg.size() || n == 0)
    throw std::invalid_argument("invalid number");
  return n;
}

double percentile(std::vector<std::uint64_t> v, double p) {
  if (v.empty()) return 0;
  std::ranges::sort(v);
  return static_cast<double>(v[static_cast<std::size_t>(p / 100.0 * (v.size() - 1))]);
}
double mean(const std::vector<std::uint64_t>& v) {
  if (v.empty()) return 0;
  double sum = 0;
  for (auto x : v) sum += static_cast<double>(x);
  return sum / static_cast<double>(v.size());
}

struct Pending {
  Index index;
  Term term;
  NodeId leader;
  std::uint64_t at;
};

struct Result {
  std::vector<std::uint64_t> first_leader, terms, latency, failover;
  std::uint64_t sent = 0, committed = 0, proposed = 0, lost = 0, violations = 0;
};

std::vector<std::byte> command(std::uint64_t v) {
  std::vector<std::byte> out(8);
  for (auto& b : out) {
    b = std::byte(v & 0xff);
    v >>= 8;
  }
  return out;
}

void run(std::size_t n, unsigned loss, std::uint64_t seed, std::uint64_t ticks, Result& r) {
  NetConfig net{1, 3, loss, 0};
  Cluster c(n, seed, {}, net);
  SafetyChecker checker(n);
  attach(c, checker, 10);
  if (!c.run_until([&] { return c.leader().has_value(); }, 5000)) {
    ++r.violations;
    return;
  }
  r.first_leader.push_back(c.now());
  r.terms.push_back(c.node(*c.leader()).term());

  // Steady load: one command every 2 ticks to whoever leads now.
  const auto sent_before = c.stats().sent;
  std::vector<Pending> pending;
  std::uint64_t value = 0;
  std::uint64_t committed = 0;
  auto settle = [&] {
    std::erase_if(pending, [&](const Pending& p) {
      const auto& node = c.find(p.leader);
      if (!node) return false;
      if (node->log().last_index() >= p.index && node->log().term_at(p.index) != p.term) {
        ++r.lost;  // overwritten by a later leader
        return true;
      }
      if (node->commit_index() >= p.index && node->log().term_at(p.index) == p.term) {
        r.latency.push_back(c.now() - p.at);
        ++committed;
        return true;
      }
      return false;
    });
  };
  for (std::uint64_t t = 0; t < ticks; ++t) {
    if (t % 2 == 0) {
      if (auto lead = c.leader()) {
        if (auto index = c.propose(command(value++), lead)) {
          pending.push_back({*index, c.node(*lead).term(), *lead, c.now()});
          ++r.proposed;
        }
      }
    }
    c.step();
    settle();
  }
  r.sent += c.stats().sent - sent_before;
  r.committed += committed;

  // Failover: crash the leader, then keep proposing until one commits.
  if (auto old = c.leader()) {
    c.crash(*old);
    const auto crashed_at = c.now();
    pending.clear();
    std::optional<std::uint64_t> done;
    for (std::uint64_t t = 0; t < 5000 && !done; ++t) {
      if (auto lead = c.leader(); lead && *lead != *old && t % 2 == 0) {
        if (auto index = c.propose(command(value++), lead))
          pending.push_back({*index, c.node(*lead).term(), *lead, c.now()});
      }
      c.step();
      for (const auto& p : pending) {
        const auto* node = c.find(p.leader);
        if (node && node->commit_index() >= p.index && node->log().term_at(p.index) == p.term)
          done = c.now() - crashed_at;
      }
    }
    if (done) r.failover.push_back(*done);
  }
  checker.check(views(c));
  if (!checker.ok()) {
    std::printf("VIOLATION seed %llu: %s\n", static_cast<unsigned long long>(seed),
                checker.violation().c_str());
    ++r.violations;
  }
}

}  // namespace
}  // namespace ome::raft

int main(int argc, char** argv) try {
  using namespace ome::raft;
  const std::uint64_t seeds = argc > 1 ? number(argv[1]) : 200;
  const std::uint64_t ticks = argc > 2 ? number(argv[2]) : 2000;
  std::printf("ome_raft_sim seeds=%llu ticks=%llu (election 10-20, heartbeat 3, delay 1-3)\n\n",
              static_cast<unsigned long long>(seeds), static_cast<unsigned long long>(ticks));
  std::printf(
      "| nodes | loss | first leader p50/p99 | terms mean | commit p50/p90/p99 | msgs/commit | "
      "lost | failover p50/p99 | violations |\n");
  std::printf("|---|---|---|---|---|---|---|---|---|\n");
  for (std::size_t n : {3u, 5u}) {
    for (unsigned loss : {0u, 10u, 50u, 100u, 200u, 300u}) {
      Result r;
      for (std::uint64_t s = 1; s <= seeds; ++s) run(n, loss, s * 1000 + n, ticks, r);
      std::printf(
          "| %zu | %.0f%% | %.0f / %.0f | %.2f | %.0f / %.0f / %.0f | %.2f | %.2f%% | %.0f / "
          "%.0f | %llu |\n",
          n, loss / 10.0, percentile(r.first_leader, 50), percentile(r.first_leader, 99),
          mean(r.terms), percentile(r.latency, 50), percentile(r.latency, 90),
          percentile(r.latency, 99),
          r.committed ? static_cast<double>(r.sent) / static_cast<double>(r.committed) : 0.0,
          r.proposed ? 100.0 * static_cast<double>(r.lost) / static_cast<double>(r.proposed) : 0.0,
          percentile(r.failover, 50), percentile(r.failover, 99),
          static_cast<unsigned long long>(r.violations));
      std::fflush(stdout);
    }
  }
  return 0;
} catch (const std::exception& e) {
  std::fprintf(stderr, "ome_raft_sim: %s\n", e.what());
  return 1;
}
