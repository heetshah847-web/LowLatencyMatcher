#pragma once

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>

#include "ome/sched/wait.hpp"

namespace ome {
// The matcher half of a split deployment: the same pipeline, journal and
// session rules as ome_server, fed through a shared-memory ring instead of
// TCP sockets.
struct ShmServerConfig {
  std::string name = "/ome-shm";  // POSIX shared-memory object name
  unsigned shards = 1;
  std::filesystem::path journal = "orders.bin";
  std::size_t capacity = 1024;     // records per ring, power of two
  std::uint64_t start_index = 0;   // first ring index (tests start near 2^64)
  WaitPolicy wait{WaitKind::Block, 2000, {}};  // how the idle matcher waits for requests
  WaitPolicy workers{};                        // pipeline workers
  WaitPolicy stages{WaitKind::Block, 0, {}};   // pipeline stages
};
// Prints "READY <name>" once clients may attach; returns after `stop`, having
// checkpointed like ome_server.
void run_shm_server(const ShmServerConfig& config, const std::atomic_bool& stop);
}  // namespace ome
