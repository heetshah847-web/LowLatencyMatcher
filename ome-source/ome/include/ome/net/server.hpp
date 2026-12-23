#pragma once
#include <atomic>
#include <cstdint>
#include <filesystem>

namespace ome {
struct ServerConfig {
  std::uint16_t port = 9000;
  unsigned shards = 1;
  std::filesystem::path journal = "orders.bin";
};
void run_server(const ServerConfig& config, const std::atomic_bool& stop);
}  // namespace ome
