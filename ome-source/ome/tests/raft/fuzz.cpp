// Randomized fault schedules over many seeds. Each seed picks a cluster size,
// a network fault model and a stream of crashes, restarts, partitions and
// proposals; the safety checker runs after every tick. After the chaos the
// cluster is healed and must converge and make progress.
//
//   OME_RAFT_SEEDS=N   number of seeds (default 300)
//   OME_RAFT_SEED=S    run only seed S, e.g. to replay a reported failure
#include <gtest/gtest.h>

#include <cstdint>
#include <cstdlib>
#include <string>
#include <vector>

#include "ome/raft/checker.hpp"
#include "ome/raft/sim.hpp"

namespace ome::raft {
namespace {

std::uint64_t env(const char* name, std::uint64_t fallback) {
  const auto* value = std::getenv(name);
  return value ? std::stoull(value) : fallback;
}

bool converged(Cluster& c) {
  auto lead = c.leader();
  if (!lead) return false;
  const auto& log = c.node(*lead).log();
  for (NodeId i = 0; i < c.size(); ++i) {
    const auto& n = c.node(i);
    if (n.log() != log || n.commit_index() != log.last_index()) return false;
  }
  return true;
}

// Returns an empty string on success, otherwise what went wrong.
std::string run_seed(std::uint64_t seed) {
  Rng rng(seed);
  const std::size_t n = rng.next() % 2 ? 5 : 3;
  NetConfig net;
  net.max_delay = rng.between(1, 10);
  net.drop_permille = rng.between(0, 300);
  net.duplicate_permille = rng.between(0, 200);
  Config config;
  config.heartbeat = rng.between(1, 4);
  config.max_batch = rng.between(1, 16);
  Cluster c(n, rng.next(), config, net);
  SafetyChecker checker(n);
  attach(c, checker);
  std::uint64_t value = 0;
  for (std::uint64_t t = 0; t < 2000 && checker.ok(); ++t) {
    const auto roll = rng.next() % 1000;
    const auto id = static_cast<NodeId>(rng.next() % n);
    if (roll < 4) {
      c.crash(id);
    } else if (roll < 12) {
      c.restart(id);
    } else if (roll < 16) {
      std::vector<NodeId> side;
      for (NodeId i = 0; i < n; ++i)
        if (rng.next() % 2) side.push_back(i);
      c.partition({side});
    } else if (roll < 22) {
      c.heal();
    } else if (roll < 350) {
      // Proposals go to a random node, so stale leaders get some too.
      if (c.alive(id)) (void)c.propose(std::vector<std::byte>(1 + value % 8, std::byte(value)), id);
      ++value;
    }
    c.step();
  }
  if (!checker.ok()) return checker.violation();
  for (NodeId i = 0; i < n; ++i) c.restart(i);
  c.heal();
  c.set_net({});
  if (!c.run_until([&] { return converged(c); }, 2000)) return "no convergence after healing";
  const auto before = checker.committed();
  if (!c.propose({std::byte{0xEE}})) return "no leader after convergence";
  if (!c.run_until([&] { return converged(c) && checker.committed() > before; }, 500))
    return "no progress after healing";
  if (!checker.ok()) return checker.violation();
  return {};
}

TEST(RaftFuzz, RandomFaultSchedulesStaySafeAndConverge) {
  const auto only = std::getenv("OME_RAFT_SEED");
  const auto first = only ? env("OME_RAFT_SEED", 1) : 1;
  const auto count = only ? 1 : env("OME_RAFT_SEEDS", 300);
  for (auto seed = first; seed < first + count; ++seed) {
    const auto failure = run_seed(seed);
    if (!failure.empty()) {
      ADD_FAILURE() << "seed " << seed << ": " << failure << "\nreplay with OME_RAFT_SEED="
                    << seed << " ome_raft_tests --gtest_filter=RaftFuzz.*";
      return;
    }
  }
}

TEST(RaftFuzz, SeedsAreReproducible) { EXPECT_EQ(run_seed(7), run_seed(7)); }
}  // namespace
}  // namespace ome::raft
