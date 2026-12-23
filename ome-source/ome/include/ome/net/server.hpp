#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>

#include "ome/contracts/types.hpp"
#include "ome/sched/wait.hpp"

namespace ome {
struct ServerConfig {
  std::uint16_t port = 9000;
  unsigned shards = 1;
  std::filesystem::path journal = "orders.bin";
  // Per-symbol matching policy, index symbol - 1. Keep it unchanged across
  // restarts: the journal records requests, not how they were allocated.
  std::array<Allocation, kMaxSymbol> allocation{};
  // Pre-trade limits applied to every account. Journal replay does not
  // re-check them, so tightening them later never rejects history.
  RiskLimits risk{};
  // Record the state checksum in `journal`.state every this many journal
  // records (0: only at the shutdown checkpoint). See P45 in the README.
  std::uint64_t checksum_every = 0;
  // How idle matching workers and the journal writer wait for work, and how
  // the journal, publishing and gateway stages wait for each other.
  WaitPolicy wait{};
  WaitPolicy stage_wait{WaitKind::Block, 0, {}};
};
void run_server(const ServerConfig& config, const std::atomic_bool& stop);
}  // namespace ome
