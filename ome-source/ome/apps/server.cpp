#include "ome/net/server.hpp"

#include <csignal>
#include <iostream>
#include <string>

#include "ome/contracts/types.hpp"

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
      argc > 4)
    throw std::invalid_argument("usage: ome_server [port] [shards] [journal]");
  config.port = port;
  config.shards = shards;
  if (argc > 3) config.journal = argv[3];
  std::signal(SIGINT, request_stop);
  std::signal(SIGTERM, request_stop);
  ome::run_server(config, stop);
  return 0;
} catch (const std::exception& error) {
  std::cerr << error.what() << '\n';
  return 1;
}
