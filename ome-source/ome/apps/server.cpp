#include "ome/net/server.hpp"

#include <csignal>
#include <iostream>
#include <string>

#include "ome/contracts/types.hpp"
#include "ome/persist/state_log.hpp"

namespace {
static_assert(std::atomic_bool::is_always_lock_free);
std::atomic_bool stop = false;
void request_stop(int) { stop.store(true, std::memory_order_relaxed); }
}  // namespace
int main(int argc, char** argv) try {
  ome::ServerConfig config;
  auto port = argc > 1 ? std::stoi(argv[1]) : 9000;
  auto shards = argc > 2 ? std::stoi(argv[2]) : 1;
  if (port < 0 || port > 65535 || shards < 1 || shards > static_cast<int>(ome::kMaxSymbol) ||
      argc > 6)
    throw std::invalid_argument(
        "usage: ome_server [port] [shards] [journal] [allocation] [checksum_every]");
  config.port = port;
  config.shards = shards;
  if (argc > 3) config.journal = argv[3];
  // "2:prorata,3:split40" -> pro-rata on symbol 2, 40% FIFO split on symbol
  // 3; "-" keeps every symbol FIFO.
  if (argc > 4) config.allocation = ome::parse_allocation_spec(argv[4]);
  if (argc > 5) config.checksum_every = std::stoull(argv[5]);
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  ome::run_server(config, stop);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
