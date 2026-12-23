#pragma once
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>

#include "ome/contracts/types.hpp"

namespace ome {
struct ServerConfig {
  std::uint16_t port = 9000;
  unsigned shards = 1;
  std::filesystem::path journal = "orders.bin";
  // Per-symbol matching policy, index symbol - 1. Keep it unchanged across
  // restarts: the journal records requests, not how they were allocated.
  std::array<Allocation, kMaxSymbol> allocation{};
};
void run_server(const ServerConfig& config, const std::atomic_bool& stop);
}  // namespace ome
